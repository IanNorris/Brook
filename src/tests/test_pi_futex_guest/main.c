#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { workers = 8, iterations = 1000 };
static const char *case_name;
static pthread_mutex_t mutex;
static _Thread_local volatile sig_atomic_t delivered;
static atomic_uint started, attempts, held, allow_exit;
static unsigned successes, timeouts, signalled;

static void check(int actual, int expected, int line)
{
    if (actual == expected)
        return;
    fprintf(stderr, "PI_STRESS_ERROR case=%s line=%d actual=%d expected=%d errno=%d\n",
            case_name, line, actual, expected, errno);
    _exit(2);
}

#define CHECK(call) check((call), 0, __LINE__)
#define EXPECT(call, expected) check((call), (expected), __LINE__)
#define REQUIRE(condition) check(!(condition), 0, __LINE__)

static void mutex_init(bool robust)
{
    pthread_mutexattr_t attr;
    CHECK(pthread_mutexattr_init(&attr));
    CHECK(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT));
    CHECK(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK));
    if (robust)
        CHECK(pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST));
    CHECK(pthread_mutex_init(&mutex, &attr));
    CHECK(pthread_mutexattr_destroy(&attr));
}

static struct timespec deadline(clockid_t clock, unsigned milliseconds)
{
    struct timespec at;
    CHECK(clock_gettime(clock, &at));
    at.tv_sec += milliseconds / 1000;
    at.tv_nsec += (milliseconds % 1000) * 1000000L;
    if (at.tv_nsec >= 1000000000L) {
        ++at.tv_sec;
        at.tv_nsec -= 1000000000L;
    }
    return at;
}

static void pause_us(long microseconds)
{
    struct timespec span = {0, microseconds * 1000L};
    while (nanosleep(&span, &span) && errno == EINTR)
        continue;
}

static void wait_until(atomic_uint *value, unsigned target)
{
    for (unsigned i = 0; atomic_load_explicit(value, memory_order_acquire) != target; ++i) {
        REQUIRE(i < 10000);
        pause_us(100);
    }
}

static unsigned mutex_word(void)
{
    // This acceptance fixture deliberately runs on glibc. Inspect its Linux
    // PI futex word to verify it contains the PID namespace's caller TID.
    return (unsigned)__atomic_load_n(&mutex.__data.__lock, __ATOMIC_ACQUIRE);
}

static void verify_owner(void)
{
    REQUIRE((mutex_word() & FUTEX_TID_MASK) == (unsigned)syscall(SYS_gettid));
}

static void wait_for_waiters(void)
{
    for (unsigned i = 0; !(mutex_word() & FUTEX_WAITERS); ++i) {
        REQUIRE(i < 10000);
        pause_us(100);
    }
}

static void on_signal(int sig)
{
    (void)sig;
    ++delivered;
}

struct race_stats { unsigned locks, timeouts, signals; };

static void *race_worker(void *arg)
{
    struct race_stats *stats = arg;
    atomic_fetch_add(&started, 1);
    for (unsigned i = 0; i < iterations; ++i) {
        const clockid_t clock = i % 2 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
        struct timespec at = deadline(clock, i % 3 ? 10 : 1);
        int error = pthread_mutex_clocklock(&mutex, clock, &at);
        if (error == ETIMEDOUT) {
            ++stats->timeouts;
        } else {
            CHECK(error);
            verify_owner();
            EXPECT(atomic_fetch_add(&held, 1), 0);
            if (i % 17 == 0)
                pause_us(250);
            EXPECT(atomic_fetch_sub(&held, 1), 1);
            CHECK(pthread_mutex_unlock(&mutex));
            ++stats->locks;
        }
    }
    atomic_fetch_add(&attempts, 1);
    wait_until(&allow_exit, 1);
    stats->signals = (unsigned)delivered;
    return NULL;
}

static void contention(void)
{
    mutex_init(false);
    const struct sigaction sa = { .sa_handler = on_signal };
    CHECK(sigaction(SIGUSR1, &sa, NULL));
    CHECK(pthread_mutex_lock(&mutex));
    struct race_stats stats[workers] = {0};
    pthread_t threads[workers];
    for (unsigned i = 0; i < workers; ++i)
        CHECK(pthread_create(&threads[i], NULL, race_worker, &stats[i]));
    wait_until(&started, workers);
    wait_for_waiters();
    pause_us(15000);
    for (unsigned i = 0; i < workers; ++i)
        CHECK(pthread_kill(threads[i], SIGUSR1));
    CHECK(pthread_mutex_unlock(&mutex));
    for (unsigned n = 0; n < 10; ++n) {
        pause_us(200);
        CHECK(pthread_kill(threads[n % workers], SIGUSR1));
    }
    wait_until(&attempts, workers);
    atomic_store(&allow_exit, 1);
    for (unsigned i = 0; i < workers; ++i) {
        CHECK(pthread_join(threads[i], NULL));
        successes += stats[i].locks;
        timeouts += stats[i].timeouts;
        signalled += stats[i].signals;
    }
    REQUIRE(successes + timeouts == workers * iterations);
    REQUIRE(successes && timeouts && signalled >= workers);
    CHECK(pthread_mutex_destroy(&mutex));
}

static void *time_out(void *arg)
{
    (void)arg;
    EXPECT(pthread_mutex_trylock(&mutex), EBUSY);
    struct timespec at = deadline(CLOCK_REALTIME, 25);
    EXPECT(pthread_mutex_timedlock(&mutex, &at), ETIMEDOUT);
    return NULL;
}

static void expired_waiter(void)
{
    pthread_t thread;
    mutex_init(false);
    CHECK(pthread_mutex_lock(&mutex));
    CHECK(pthread_create(&thread, NULL, time_out, NULL));
    wait_for_waiters();
    CHECK(pthread_join(thread, NULL));
    verify_owner();
    CHECK(pthread_mutex_unlock(&mutex));
    EXPECT(mutex_word(), 0);
    CHECK(pthread_mutex_destroy(&mutex));
}

static void *robust_owner(void *arg)
{
    (void)arg;
    CHECK(pthread_mutex_lock(&mutex));
    verify_owner();
    atomic_store(&started, 1);
    wait_until(&allow_exit, 1);
    return NULL;
}

static void *robust_successor(void *arg)
{
    (void)arg;
    struct timespec at = deadline(CLOCK_REALTIME, 3000);
    EXPECT(pthread_mutex_timedlock(&mutex, &at), EOWNERDEAD);
    verify_owner();
    CHECK(pthread_mutex_consistent(&mutex));
    CHECK(pthread_mutex_unlock(&mutex));
    return NULL;
}

static void owner_death(bool cancel, bool contended)
{
    pthread_t owner, successor;
    void *result = NULL;
    mutex_init(true);
    CHECK(pthread_create(&owner, NULL, robust_owner, NULL));
    wait_until(&started, 1);
    if (contended) {
        CHECK(pthread_create(&successor, NULL, robust_successor, NULL));
        wait_for_waiters();
    }
    if (cancel)
        CHECK(pthread_cancel(owner)); // the owner waits in nanosleep
    else
        atomic_store(&allow_exit, 1);
    CHECK(pthread_join(owner, &result));
    REQUIRE(result == (cancel ? PTHREAD_CANCELED : NULL));
    if (contended)
        CHECK(pthread_join(successor, NULL));
    else
        robust_successor(NULL);
    CHECK(pthread_mutex_lock(&mutex));
    CHECK(pthread_mutex_unlock(&mutex));
    CHECK(pthread_mutex_destroy(&mutex));
}

static void robust_idle(void) { owner_death(false, false); }
static void robust_waiter(void) { owner_death(false, true); }
static void robust_cancel(void) { owner_death(true, true); }

static uint32_t requeue_source, requeue_target;
static atomic_int requeue_wait_errno;

static long futex_call(uint32_t *word, int cmd, unsigned val, uintptr_t arg4,
                       uint32_t *target, unsigned val3)
{
    return syscall(SYS_futex, word, cmd | FUTEX_PRIVATE_FLAG, val, arg4, target, val3);
}

static void zero_unlock_probe(void)
{
    // glibc probes PI support by unlocking a zero, unowned private word.
    // Linux returns EPERM. Success or ENOSYS would be a compatibility bug.
    uint32_t word = 0;
    REQUIRE(futex_call(&word, FUTEX_UNLOCK_PI, 0, 0, NULL, 0) == -1);
    EXPECT(errno, EPERM);
    EXPECT(word, 0);
}

static void *requeue_waiter(void *arg)
{
    (void)arg;
    const struct timespec at = deadline(CLOCK_MONOTONIC, 2000);
    long rc = futex_call(&requeue_source, FUTEX_WAIT_REQUEUE_PI, 0,
                         (uintptr_t)&at, &requeue_target, 0);
    if (rc < 0) {
        atomic_store(&requeue_wait_errno, errno);
        return NULL;
    }
    REQUIRE((__atomic_load_n(&requeue_target, __ATOMIC_ACQUIRE) & FUTEX_TID_MASK) ==
            (unsigned)syscall(SYS_gettid));
    REQUIRE(futex_call(&requeue_target, FUTEX_UNLOCK_PI, 0, 0, NULL, 0) == 0);
    return NULL;
}

static void requeue(void)
{
    // Admit one waiter from the condition word to the PI mutex while this
    // thread owns it, then test direct handoff and unlock by the successor.
    pthread_t thread;
    REQUIRE(futex_call(&requeue_target, FUTEX_LOCK_PI, 0, 0, NULL, 0) == 0);
    CHECK(pthread_create(&thread, NULL, requeue_waiter, NULL));
    long rc;
    for (unsigned i = 0;; ++i) {
        rc = futex_call(&requeue_source, FUTEX_CMP_REQUEUE_PI, 1, 0, &requeue_target, 0);
        if (rc)
            break;
        REQUIRE(i < 10000);
        pause_us(100);
    }
    const bool unsupported = rc == -1 && errno == ENOSYS;
    REQUIRE(unsupported || rc == 1);
    REQUIRE(futex_call(&requeue_target, FUTEX_UNLOCK_PI, 0, 0, NULL, 0) == 0);
    CHECK(pthread_join(thread, NULL));
    EXPECT(atomic_load(&requeue_wait_errno), unsupported ? ENOSYS : 0);
    EXPECT(requeue_target, 0);
    if (unsupported)
        _exit(77);
}

static int run_cases(const char *view)
{
    static const struct {
        const char *name;
        void (*test)(void);
    } cases[] = {
        {"zero-unlock-probe", zero_unlock_probe},
        {"contention", contention},
        {"expired-waiter", expired_waiter},
        {"robust-idle", robust_idle},
        {"robust-waiter", robust_waiter},
        {"robust-cancel", robust_cancel},
        {"requeue", requeue},
    };
    unsigned failed = 0;
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        case_name = cases[i].name;
        fprintf(stderr, "PI_STRESS_START view=%s case=%s\n", view, case_name);
        pid_t child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            alarm(25);
            cases[i].test();
            fprintf(stderr, "PI_STRESS_PASS view=%s case=%s locks=%u timeouts=%u signals=%u\n",
                    view, case_name, successes, timeouts, signalled);
            _exit(0);
        }
        int status;
        REQUIRE(waitpid(child, &status, 0) == child);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
            fprintf(stderr, "PI_STRESS_UNSUPPORTED view=%s case=%s errno=%d\n", view, case_name, ENOSYS);
        else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "PI_STRESS_CASE_FAIL view=%s case=%s wait_status=%d\n",
                    view, case_name, status);
            ++failed;
        }
    }
    return failed != 0;
}

static int namespace_cases(void)
{
    case_name = "enter-pid-namespace";
    if (unshare(CLONE_NEWPID) < 0 &&
        (errno != EPERM || unshare(CLONE_NEWUSER) < 0 || unshare(CLONE_NEWPID) < 0)) {
        fprintf(stderr, "PI_STRESS_NAMESPACE_FAIL errno=%d\n", errno);
        return 1;
    }
    pid_t init = fork();
    REQUIRE(init >= 0);
    if (init == 0) {
        REQUIRE(getpid() == 1 && syscall(SYS_gettid) == 1 && getppid() == 0);
        _exit(run_cases("pidns"));
    }
    int status;
    REQUIRE(waitpid(init, &status, 0) == init);
    return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

static atomic_int cow_waiter_result;

static void *cow_waiter(void *address)
{
    uint32_t *word = address;
    const long result = futex_call(word, FUTEX_LOCK_PI, 0, 0, NULL, 0);
    atomic_store(&cow_waiter_result, result ? errno : 0);
    if (!result) CHECK(futex_call(word, FUTEX_UNLOCK_PI, 0, 0, NULL, 0));
    return NULL;
}

static int fork_after_pi_prefault(void)
{
    case_name = "fork-after-pi-prefault";
    alarm(20);
    const long control = 0xB30; // BROOK_MAPPING_TEST_HOOKS only
    uint32_t *word = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    REQUIRE(word != MAP_FAILED);
    *word = 0;
    CHECK(futex_call(word, FUTEX_LOCK_PI, 0, 0, NULL, 0));
    const uint32_t child_word = *word;
    CHECK(syscall(control, 0L, word, 4096L, 5L, 1L, 0L));
    atomic_store(&cow_waiter_result, -1);
    pthread_t waiter;
    CHECK(pthread_create(&waiter, NULL, cow_waiter, word));
    long phase;
    do {
        phase = syscall(control, 1L, 0L, 0L, 0L, 0L, 0L);
        REQUIRE(phase >= 0);
        if (!(phase & (1 << 16))) sched_yield();
    } while (!(phase & (1 << 16)));

    int gate[2];
    CHECK(pipe(gate));
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        close(gate[1]);
        char byte;
        _exit(read(gate[0], &byte, 1) == 1 && *word == child_word ? 0 : 1);
    }
    close(gate[0]);
    CHECK(syscall(control, 2L, 0L, 0L, 0L, 0L, 0L));
    while (atomic_load(&cow_waiter_result) < 0 &&
           !(__atomic_load_n(word, __ATOMIC_ACQUIRE) & FUTEX_WAITERS))
        sched_yield();
    CHECK(futex_call(word, FUTEX_UNLOCK_PI, 0, 0, NULL, 0));
    CHECK(pthread_join(waiter, NULL));
    REQUIRE(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    REQUIRE(waitpid(child, &status, 0) == child);
    const int error = atomic_load(&cow_waiter_result);
    fprintf(stderr, "PI_STRESS_COW waiter_errno=%d child_unchanged=%d\n", error, status == 0);
    return error || status || *word != 0;
}

int main(int argc, char **argv)
{
    int failed;
    if (argc == 2 && !strcmp(argv[1], "--mapping-cow")) {
        failed = fork_after_pi_prefault();
    } else {
        failed = run_cases("initial");
        failed |= namespace_cases();
    }
    fprintf(stderr, "PI_STRESS_END result=%s\n", failed ? "fail" : "pass");
    return failed;
}
