#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) {                                \
    int error = errno;                                                          \
    dprintf(STDOUT_FILENO, "FAIL line %d (%s) errno=%d\n", __LINE__, #condition, error); \
    _exit(1);                                                                   \
} } while (0)

// Some musl builds intentionally stub these POSIX wrappers. Test the Linux
// syscall ABI directly so the fixture works with either static libc.
#define brook_getscheduler(pid) syscall(SYS_sched_getscheduler, pid)
#define brook_setscheduler(pid, policy, param) syscall(SYS_sched_setscheduler, pid, policy, param)
#define brook_setparam(pid, param) syscall(SYS_sched_setparam, pid, param)
#define brook_rr_interval(pid, quantum) syscall(SYS_sched_rr_get_interval, pid, quantum)
#define brook_priority_max(policy) syscall(SYS_sched_get_priority_max, policy)

struct sched_attr_test {
    uint32_t size, policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t util_min, util_max;
    uint64_t extra;
};

static int64_t now_ms(void)
{
    struct timespec time;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec time = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&time, &time))
        CHECK(errno == EINTR);
}

static void wait_success(pid_t child)
{
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void stat_values(int nice, int priority, unsigned rt, unsigned policy)
{
    char data[512];
    FILE *file = fopen("/proc/self/stat", "r");
    CHECK(file != NULL);
    CHECK(fgets(data, sizeof(data), file) != NULL);
    fclose(file);
    char *field = strrchr(data, ')');
    CHECK(field != NULL);
    char *save = NULL;
    char *word = strtok_r(field + 2, " ", &save);
    for (int number = 3; number <= 41; ++number) {
        CHECK(word != NULL);
        if (number == 18) CHECK(atoi(word) == priority);
        if (number == 19) CHECK(atoi(word) == nice);
        if (number == 40) CHECK(atoi(word) == (int)rt);
        if (number == 41) CHECK(atoi(word) == (int)policy);
        word = strtok_r(NULL, " ", &save);
    }
}

static void *inherit_thread(void *value)
{
    const int expected = *(const int *)value;
    CHECK(getpriority(PRIO_PROCESS, 0) == expected);
    return NULL;
}

static void test_abi(void)
{
    CHECK(getpriority(PRIO_PROCESS, 0) == 0);
    CHECK(getpriority(PRIO_PGRP, 0) <= 0);
    CHECK(getpriority(PRIO_USER, 0) <= 0);
    CHECK(syscall(SYS_getpriority, 99, 0) == -1 && errno == EINVAL);
    CHECK(brook_priority_max(99) == -1 && errno == EINVAL);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setpriority(PRIO_PROCESS, 0, 12) == 0);
        CHECK(getpriority(PRIO_PROCESS, 0) == 12);
        stat_values(12, 32, 0, SCHED_OTHER);
        CHECK(setpriority(PRIO_PROCESS, 0, 0) == -1 && errno == EACCES);
        const int expected = 12;
        pthread_t thread;
        CHECK(pthread_create(&thread, NULL, inherit_thread, (void *)&expected) == 0);
        CHECK(pthread_join(thread, NULL) == 0);
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            CHECK(getpriority(PRIO_PROCESS, 0) == 12);
            _exit(0);
        }
        wait_success(grandchild);
        struct sched_attr_test attr = {.size = 48, .policy = SCHED_BATCH, .nice = 12};
        CHECK(syscall(SYS_sched_setattr, 0, &attr, 0) == 0);
        CHECK(brook_getscheduler(0) == SCHED_BATCH);
        memset(&attr, 0, sizeof(attr));
        CHECK(syscall(SYS_sched_getattr, 0, &attr, 48, 0) == 0);
        CHECK(attr.size == 48 && attr.policy == SCHED_BATCH && attr.nice == 12);
        attr.size = sizeof(attr);
        attr.extra = 1;
        CHECK(syscall(SYS_sched_setattr, 0, &attr, 0) == -1 && errno == E2BIG && attr.size == 56);
        attr.size = sizeof(attr);
        attr.extra = 0;
        CHECK(syscall(SYS_sched_setattr, 0, &attr, 0) == 0);
        struct sched_param param = {0};
        CHECK(brook_setscheduler(0, SCHED_IDLE, &param) == 0);
        CHECK(brook_setscheduler(0, SCHED_OTHER, &param) == -1 && errno == EPERM);
        _exit(0);
    }
    wait_success(child);
    CHECK(getpriority(PRIO_PROCESS, 0) == 0);
    printf("ABI PASS nice permissions, selectors, stat, thread/fork inheritance, sched_attr and IDLE\n");
}

struct workload {
    _Atomic unsigned ready, stop;
    _Atomic uint64_t count[2];
};

static struct workload *new_workload(void)
{
    struct workload *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    memset(shared, 0, sizeof(*shared));
    return shared;
}

static pid_t start_worker(struct workload *shared, unsigned index, int policy,
                          int priority, int nice, int yield)
{
    pid_t worker = fork();
    CHECK(worker >= 0);
    if (worker) return worker;
    if (nice) CHECK(setpriority(PRIO_PROCESS, 0, nice) == 0);
    if (policy) {
        struct sched_param param = {.sched_priority = priority};
        CHECK(brook_setscheduler(0, policy, &param) == 0);
        CHECK(brook_getscheduler(0) == policy);
    }
    atomic_fetch_or(&shared->ready, 1U << index);
    while (!atomic_load_explicit(&shared->stop, memory_order_relaxed)) {
        atomic_fetch_add_explicit(&shared->count[index], 1, memory_order_relaxed);
        if (yield) CHECK(sched_yield() == 0);
    }
    _exit(0);
}

static void wait_ready(struct workload *shared, unsigned mask)
{
    int64_t deadline = now_ms() + 5000;
    while ((atomic_load(&shared->ready) & mask) != mask) {
        CHECK(now_ms() < deadline);
        sleep_ms(1);
    }
}

static void test_fair(void)
{
    struct workload *shared = new_workload();
    pid_t background = start_worker(shared, 0, SCHED_OTHER, 0, 19, 0);
    pid_t normal = start_worker(shared, 1, SCHED_OTHER, 0, 0, 0);
    wait_ready(shared, 3);
    int64_t worst = 0;
    for (int i = 0; i < 50; ++i) {
        int64_t start = now_ms();
        sleep_ms(5);
        int64_t wait = now_ms() - start;
        if (wait > worst) worst = wait;
    }
    atomic_store(&shared->stop, 1);
    wait_success(background);
    wait_success(normal);
    uint64_t n0 = atomic_load(&shared->count[0]), n1 = atomic_load(&shared->count[1]);
    CHECK(n0 > 0 && n1 > n0 * 5 && worst < 150);
    printf("FAIR PASS nice19=%llu nice0=%llu wake_max_ms=%lld\n",
           (unsigned long long)n0, (unsigned long long)n1, (long long)worst);
    CHECK(munmap(shared, sizeof(*shared)) == 0);
}

static void test_fifo_head()
{
    struct workload *shared = new_workload();
    struct sched_param high = {.sched_priority = 4};
    CHECK(brook_setscheduler(0, SCHED_FIFO, &high) == 0);
    pid_t tasks[2];
    for (unsigned i = 0; i < 2; ++i) {
        tasks[i] = fork();
        CHECK(tasks[i] >= 0);
        if (!tasks[i]) {
            atomic_store(&shared->count[i], 1 + atomic_fetch_add(&shared->ready, 1));
            _exit(0);
        }
        struct sched_param lower = {.sched_priority = (int)i + 2};
        CHECK(brook_setparam(tasks[i], &lower) == 0);
    }
    struct sched_param head = {.sched_priority = 1};
    CHECK(brook_setparam(tasks[0], &head) == 0);
    CHECK(brook_setparam(tasks[1], &head) == 0);
    struct sched_param normal = {0};
    CHECK(brook_setscheduler(0, SCHED_OTHER, &normal) == 0);
    wait_success(tasks[0]);
    wait_success(tasks[1]);
    CHECK(atomic_load(&shared->count[0]) == 2 && atomic_load(&shared->count[1]) == 1);
    puts("FIFO HEAD PASS successive priority decreases ran newest first");
    CHECK(munmap(shared, sizeof(*shared)) == 0);
}

static void test_realtime(void)
{
    struct rlimit limit;
    CHECK(getrlimit(RLIMIT_RTPRIO, &limit) == 0);
    CHECK(limit.rlim_cur == 0 && limit.rlim_max == 10);
    struct sched_param param = {.sched_priority = 1};
    CHECK(brook_setscheduler(0, SCHED_FIFO, &param) == -1 && errno == EPERM);
    limit.rlim_cur = 4;
    CHECK(setrlimit(RLIMIT_RTPRIO, &limit) == 0);
    param.sched_priority = 5;
    CHECK(brook_setscheduler(0, SCHED_FIFO, &param) == -1 && errno == EPERM);

    pid_t check = fork();
    CHECK(check >= 0);
    if (!check) {
        struct sched_attr_test attr = {
            .size = 48, .policy = SCHED_RR, .flags = 1, .nice = -20, .priority = 2,
        };
        CHECK(syscall(SYS_sched_setattr, 0, &attr, 0) == 0);
        CHECK(getpriority(PRIO_PROCESS, 0) == 0);
        stat_values(0, -3, 2, SCHED_RR);
        struct timespec quantum = {};
        CHECK(brook_rr_interval(0, &quantum) == 0 && quantum.tv_sec == 0 &&
              quantum.tv_nsec == 100000000L);
        int old = brook_getscheduler(0);
        CHECK((old & SCHED_RESET_ON_FORK) != 0);
        pid_t ordinary = fork();
        CHECK(ordinary >= 0);
        if (!ordinary) {
            CHECK(brook_getscheduler(0) == SCHED_OTHER);
            _exit(0);
        }
        wait_success(ordinary);
        _exit(0);
    }
    wait_success(check);
    test_fifo_head();

    struct workload *shared = new_workload();
    pid_t fifo = start_worker(shared, 0, SCHED_FIFO, 4, 0, 1);
    int64_t start = now_ms();
    wait_ready(shared, 1);
    int64_t ready_time = now_ms() - start;
    uint64_t first = atomic_load(&shared->count[0]);
    int64_t worst = 0;
    while (now_ms() - start < 2200) {
        int64_t before = now_ms();
        sleep_ms(5);
        int64_t wait = now_ms() - before;
        if (wait > worst) worst = wait;
    }
    uint64_t last = atomic_load(&shared->count[0]);
    atomic_store(&shared->stop, 1);
    wait_success(fifo);
    CHECK(last > first && worst >= 100 && worst < 1200);
    printf("FIFO PASS runnable_after_ms=%lld longest_normal_wait_ms=%lld iterations=%llu\n",
           (long long)ready_time, (long long)worst, (unsigned long long)last);
    CHECK(munmap(shared, sizeof(*shared)) == 0);

    shared = new_workload();
    pid_t first_rr = start_worker(shared, 0, SCHED_RR, 3, 0, 0);
    pid_t second_rr = start_worker(shared, 1, SCHED_RR, 3, 0, 1);
    wait_ready(shared, 3);
    sleep_ms(100);
    atomic_store(&shared->stop, 1);
    wait_success(first_rr);
    wait_success(second_rr);
    CHECK(atomic_load(&shared->count[0]) && atomic_load(&shared->count[1]));
    printf("RR PASS equal-priority quantum and yield both ran\n");
    CHECK(munmap(shared, sizeof(*shared)) == 0);
}

int main(void)
{
    CHECK(getuid() == 1000);
    test_abi();
    test_fair();
    test_realtime();
    puts("USER_SCHED_PASS");
    return 0;
}
