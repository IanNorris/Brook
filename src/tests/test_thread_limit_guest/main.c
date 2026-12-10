// Thread/process creation limit probe (static; musl or glibc).
//
// Finds the first thread or process creation that fails and reports errno and
// the step that failed, so a Wine "error 8" (STATUS_NO_MEMORY) can be traced to
// clone, the stack mmap/mprotect, or a pipe.
//
//   tlprobe census                      read-only: task counts, rlimits
//   tlprobe pthread N [stack_mib]       up to N parked pthreads (default 8 MiB stacks)
//   tlprobe clone N [stack_mib]         up to N raw clone() threads, glibc/Wine flags
//   tlprobe clone3 N [stack_mib]        same through clone3 (glibc >= 2.34 path)
//   tlprobe wine N [stack_mib]          per thread: pipe + NORESERVE reserve +
//                                       mprotect commit + guard + clone3
//   tlprobe fork N                      up to N parked child processes
//   tlprobe churn K                     K create/join cycles, then census delta
//   tlprobe burst K                     K detached threads that exit at once
//   tlprobe task-capacity               QEMU only: exhaust, reap and refill 4096 IDs
//   tlprobe suite                       QEMU only: every mode to exhaustion, then
//                                       pthread again to check that IDs came back
//
// Every mode stops at the first failure, releases everything it created and
// prints TLP_RESULT. N bounds how many tasks it may hold at once: on a live
// machine choose N below the remaining headroom shown by census, because other
// programs share the same system-wide task pool while the probe holds it.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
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

#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x00001000
#endif

// glibc's pthread_create clone flags (sysdeps/unix/sysv/linux/createthread.c);
// Wine's NtCreateThreadEx reaches them through pthread_create.
#define THREAD_FLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | \
                      CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID)

enum { MaxTasks = 4096 };

static volatile int g_release; // futex word: children park until it is 1

// ---- raw clone/clone3 trampolines -------------------------------------------
// The child runs on its own stack, touches no libc state and exits with a raw
// syscall, so sharing the parent's TLS base is harmless.
long tlp_clone(unsigned long flags, void* stackTop, int* ptid, int* ctid, unsigned long tls,
               int (*fn)(void*), void* arg);
long tlp_clone3(void* args, unsigned long size);
__asm__(
    ".text\n"
    ".globl tlp_clone\n"
    ".type tlp_clone,@function\n"
    "tlp_clone:\n"
    "  mov 8(%rsp), %rax\n"   // arg (7th parameter)
    "  and $-16, %rsi\n"
    "  sub $16, %rsi\n"
    "  mov %r9, (%rsi)\n"     // fn
    "  mov %rax, 8(%rsi)\n"   // arg
    "  mov %rcx, %r10\n"      // ctid
    "  mov $56, %eax\n"
    "  syscall\n"
    "  test %rax, %rax\n"
    "  jnz 1f\n"
    "  xor %ebp, %ebp\n"
    "  pop %rax\n"
    "  pop %rdi\n"
    "  call *%rax\n"
    "  mov %eax, %edi\n"
    "  mov $60, %eax\n"
    "  syscall\n"
    "  hlt\n"
    "1: ret\n"
    ".globl tlp_clone3\n"
    ".type tlp_clone3,@function\n"
    "tlp_clone3:\n"           // fn/arg were stored at stack+stack_size by the caller
    "  mov $435, %eax\n"
    "  syscall\n"
    "  test %rax, %rax\n"
    "  jnz 2f\n"
    "  xor %ebp, %ebp\n"
    "  pop %rax\n"
    "  pop %rdi\n"
    "  call *%rax\n"
    "  mov %eax, %edi\n"
    "  mov $60, %eax\n"
    "  syscall\n"
    "  hlt\n"
    "2: ret\n");

static long raw_syscall6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

static int parked_child(void* unused)
{
    (void)unused;
    while (__atomic_load_n(&g_release, __ATOMIC_ACQUIRE) == 0)
        raw_syscall6(SYS_futex, (long)&g_release, FUTEX_WAIT, 0, 0, 0, 0);
    return 0;
}

struct clone_args_v0 {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
};

// ---- census ----------------------------------------------------------------
static int is_number(const char* s) { if (!*s) return 0; for (; *s; ++s) if (*s < '0' || *s > '9') return 0; return 1; }

// The processes holding the most tasks (census only; at-failure lines skip it).
enum { TopCount = 20 };
static struct { int pid; unsigned tasks; char comm[32]; } g_top[TopCount];
static unsigned g_topUsed;
static void note_top(int pid, unsigned tasks)
{
    if (g_topUsed == TopCount && tasks <= g_top[TopCount - 1].tasks) return;
    unsigned slot = g_topUsed < TopCount ? g_topUsed++ : TopCount - 1;
    while (slot > 0 && g_top[slot - 1].tasks < tasks) { g_top[slot] = g_top[slot - 1]; --slot; }
    g_top[slot].pid = pid;
    g_top[slot].tasks = tasks;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/comm", pid);
    g_top[slot].comm[0] = 0;
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, g_top[slot].comm, sizeof g_top[slot].comm - 1);
        close(fd);
        g_top[slot].comm[n > 0 ? n : 0] = 0;
        char* nl = strchr(g_top[slot].comm, '\n');
        if (nl) *nl = 0;
    }
}
static void print_top(const char* tag)
{
    for (unsigned i = 0; i < g_topUsed; ++i)
        printf("TLP_TOP tag=%s rank=%u pid=%d tasks=%u comm=%s\n", tag, i + 1, g_top[i].pid, g_top[i].tasks,
               g_top[i].comm);
    g_topUsed = 0;
}

static void census_impl(const char* tag, int top)
{
    unsigned processes = 0, threads = 0, zombies = 0;
    DIR* proc = opendir("/proc");
    struct dirent* entry;
    while (proc && (entry = readdir(proc))) {
        if (!is_number(entry->d_name)) continue;
        ++processes;
        char path[sizeof entry->d_name + 16];
        snprintf(path, sizeof path, "/proc/%s/task", entry->d_name);
        DIR* tasks = opendir(path);
        unsigned here = 0;
        struct dirent* t;
        while (tasks && (t = readdir(tasks))) if (is_number(t->d_name)) ++here;
        if (tasks) closedir(tasks);
        threads += here ? here : 1;
        if (top) note_top(atoi(entry->d_name), here ? here : 1);
        snprintf(path, sizeof path, "/proc/%s/stat", entry->d_name);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            char buf[512];
            ssize_t n = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (n > 0) {
                buf[n] = 0;
                char* close_paren = strrchr(buf, ')');
                if (close_paren && close_paren[1] == ' ' && close_paren[2] == 'Z') ++zombies;
            }
        }
    }
    if (proc) closedir(proc);
    if (top) print_top(tag);
    char loadavg[128] = "?";
    int fd = open("/proc/loadavg", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, loadavg, sizeof loadavg - 1);
        close(fd);
        loadavg[n > 0 ? n : 0] = 0;
        char* nl = strchr(loadavg, '\n');
        if (nl) *nl = 0;
    }
    printf("TLP_CENSUS tag=%s proc_dirs=%u visible_tasks=%u zombies=%u loadavg=\"%s\"\n",
           tag, processes, threads, zombies, loadavg);
    fflush(stdout);
}

static void census(const char* tag) { census_impl(tag, 0); }

static void limits(void)
{
    static const struct { int id; const char* name; } ids[] = {
        {RLIMIT_NPROC, "nproc"}, {RLIMIT_AS, "as"}, {RLIMIT_STACK, "stack"},
        {RLIMIT_NOFILE, "nofile"}, {RLIMIT_DATA, "data"}, {RLIMIT_MEMLOCK, "memlock"}};
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        struct rlimit r;
        if (getrlimit(ids[i].id, &r)) { printf("TLP_RLIMIT %s errno=%d\n", ids[i].name, errno); continue; }
        printf("TLP_RLIMIT %s soft=%lld hard=%lld\n", ids[i].name, (long long)r.rlim_cur, (long long)r.rlim_max);
    }
    const char* files[] = {"/proc/sys/kernel/threads-max", "/proc/sys/kernel/pid_max", "/proc/sys/vm/max_map_count",
                           "/proc/sys/vm/overcommit_memory"};
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; ++i) {
        char buf[64] = "";
        int fd = open(files[i], O_RDONLY);
        if (fd < 0) { printf("TLP_SYSCTL %s errno=%d\n", files[i], errno); continue; }
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        buf[n > 0 ? n : 0] = 0;
        char* nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        printf("TLP_SYSCTL %s %s\n", files[i], buf);
    }
    printf("TLP_IDENTITY uid=%u pid=%d\n", (unsigned)getuid(), (int)getpid());
    fflush(stdout);
}

// ---- modes -----------------------------------------------------------------
struct task {
    void* stack;
    size_t stackBytes;
    int ctid, ptid;
    int pipe[2];
};
static struct task g_tasks[MaxTasks];

static void report(const char* mode, unsigned created, unsigned requested, const char* step, int error,
                   uint64_t elapsedUs)
{
    printf("TLP_RESULT mode=%s created=%u requested=%u first_failure=%s errno=%d (%s) elapsed_us=%llu\n",
           mode, created, requested, step ? step : "none", error, error ? strerror(error) : "ok",
           (unsigned long long)elapsedUs);
    fflush(stdout);
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void arm(void) { __atomic_store_n(&g_release, 0, __ATOMIC_RELEASE); }

static void release_all(void)
{
    __atomic_store_n(&g_release, 1, __ATOMIC_RELEASE);
    raw_syscall6(SYS_futex, (long)&g_release, FUTEX_WAKE, 0x7fffffff, 0, 0, 0);
}

static void* pthread_parked(void* unused) { parked_child(unused); return NULL; }

static int task_count(void)
{
    int fd = open("/proc/loadavg", O_RDONLY);
    if (fd < 0) return -1;
    char buf[128];
    ssize_t length = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (length <= 0) return -1;
    buf[length] = 0;
    const char* slash = strchr(buf, '/');
    return slash ? atoi(slash + 1) : -1;
}

struct PthreadWave { unsigned created; int error, occupied; };

static int mode_pthread(unsigned n, size_t stack, struct PthreadWave* wave)
{
    static pthread_t ids[MaxTasks];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    arm();
    unsigned created = 0;
    int error = 0;
    uint64_t start = now_us();
    while (created < n) {
        error = pthread_create(&ids[created], &attr, pthread_parked, NULL);
        if (error) break;
        ++created;
    }
    if (error) census("at-failure");
    if (wave) *wave = (struct PthreadWave){created, error, task_count()};
    report("pthread", created, n, error ? "pthread_create" : NULL, error, now_us() - start);
    release_all();
    for (unsigned i = 0; i < created; ++i) pthread_join(ids[i], NULL);
    return error ? 1 : 0;
}

// Wine reserves the whole stack with MAP_NORESERVE, commits it with mprotect and
// keeps a PROT_NONE guard page at the bottom (virtual_alloc_thread_stack).
static const char* alloc_stack(struct task* t, size_t bytes, int wineStyle, int* error)
{
    const size_t guard = 4096;
    t->stackBytes = bytes + guard;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | (wineStyle ? MAP_NORESERVE : (MAP_STACK | MAP_GROWSDOWN));
    t->stack = mmap(NULL, t->stackBytes, wineStyle ? PROT_NONE : PROT_READ | PROT_WRITE, flags, -1, 0);
    if (t->stack == MAP_FAILED) { *error = errno; t->stack = NULL; return "mmap-stack"; }
    if (wineStyle) {
        if (mprotect((char*)t->stack + guard, bytes, PROT_READ | PROT_WRITE)) { *error = errno; return "mprotect-commit"; }
    } else if (mprotect(t->stack, guard, PROT_NONE)) { *error = errno; return "mprotect-guard"; }
    return NULL;
}

static unsigned long current_fs(void)
{
    unsigned long fs = 0;
    syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, &fs);
    return fs;
}

static int mode_raw(const char* name, unsigned n, size_t stack, int useClone3, int wine)
{
    unsigned created = 0;
    int error = 0;
    const char* step = NULL;
    const unsigned long tls = current_fs();
    if (wine) {
        // Proton raises the soft descriptor limit to the hard limit (esync).
        struct rlimit r;
        if (!getrlimit(RLIMIT_NOFILE, &r)) { r.rlim_cur = r.rlim_max; setrlimit(RLIMIT_NOFILE, &r); }
    }
    arm();
    uint64_t start = now_us();
    for (; created < n; ++created) {
        struct task* t = &g_tasks[created];
        t->pipe[0] = t->pipe[1] = -1;
        if (wine && pipe2(t->pipe, O_CLOEXEC)) { error = errno; step = "pipe"; break; }
        if ((step = alloc_stack(t, stack, wine, &error))) break;
        t->ctid = 1;
        char* top = (char*)t->stack + t->stackBytes;
        long rc;
        if (useClone3) {
            top = (char*)((uintptr_t)top & ~(uintptr_t)15) - 16;
            ((void**)top)[0] = (void*)parked_child;
            ((void**)top)[1] = NULL;
            struct clone_args_v0 args = {THREAD_FLAGS, 0, (uint64_t)&t->ctid, (uint64_t)&t->ptid, 0,
                                         (uint64_t)t->stack, (uint64_t)(top - (char*)t->stack), tls};
            rc = tlp_clone3(&args, sizeof args);
        } else {
            rc = tlp_clone(THREAD_FLAGS, top, &t->ptid, &t->ctid, tls, parked_child, NULL);
        }
        if (rc < 0) { error = (int)-rc; step = useClone3 ? "clone3" : "clone"; break; }
    }
    if (step) census("at-failure");
    report(name, created, n, step, error, now_us() - start);
    release_all();
    // CLONE_CHILD_CLEARTID zeroes ctid and wakes it when the thread is gone.
    for (unsigned i = 0; i < created; ++i) {
        while (__atomic_load_n(&g_tasks[i].ctid, __ATOMIC_ACQUIRE))
            raw_syscall6(SYS_futex, (long)&g_tasks[i].ctid, FUTEX_WAIT, g_tasks[i].ctid, 0, 0, 0);
    }
    for (unsigned i = 0; i <= created && i < n; ++i) {
        if (g_tasks[i].stack) munmap(g_tasks[i].stack, g_tasks[i].stackBytes);
        if (g_tasks[i].pipe[0] >= 0) { close(g_tasks[i].pipe[0]); close(g_tasks[i].pipe[1]); }
        g_tasks[i].stack = NULL;
    }
    return step ? 1 : 0;
}

static volatile sig_atomic_t seen_usr1;
static void mark_usr1(int signal) { seen_usr1 = signal; }

static int mode_fork(unsigned n, int exercise_signals)
{
    static pid_t pids[MaxTasks];
    int wake[2];
    if (pipe(wake)) { perror("pipe"); return 2; }
    unsigned created = 0;
    int error = 0;
    uint64_t start = now_us();
    for (; created < n; ++created) {
        pid_t pid = fork();
        if (pid == 0) {
            char c;
            close(wake[1]);
            while (read(wake[0], &c, 1) < 0 && errno == EINTR) {}
            if (exercise_signals && (raise(SIGUSR1) != 0 || seen_usr1 != SIGUSR1)) _exit(2);
            _exit(0);
        }
        if (pid < 0) { error = errno; break; }
        pids[created] = pid;
    }
    if (error) census("at-failure");
    report("fork", created, n, error ? "fork" : NULL, error, now_us() - start);
    close(wake[1]);
    close(wake[0]);
    for (unsigned i = 0; i < created; ++i) {
        int status;
        pid_t waited;
        do {
            waited = waitpid(pids[i], &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited != pids[i] || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "TLP_BAD_CHILD pid=%d wait_result=%d\n", pids[i], waited);
            error = ECHILD;
        }
    }
    return error ? 1 : 0;
}

static void* quick(void* unused) { return unused; }

// Detached threads that exit immediately, created back to back. On Linux the
// IDs return as each thread exits; a failure here means exited threads still
// hold task IDs (reap latency) while new ones are requested.
static int mode_burst(unsigned n)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    unsigned done = 0, failures = 0;
    int error = 0, first = 0;
    uint64_t start = now_us();
    for (; done < n; ++done) {
        pthread_t t;
        if ((error = pthread_create(&t, &attr, quick, NULL))) {
            if (!failures++) { first = error; census("burst-first-failure"); }
            struct timespec pause = {0, 1000 * 1000};
            nanosleep(&pause, NULL);
        }
    }
    printf("TLP_BURST created_attempts=%u failures=%u\n", n, failures);
    report("burst", n - failures, n, failures ? "pthread_create" : NULL, first, now_us() - start);
    return failures ? 1 : 0;
}

static int mode_churn(unsigned cycles)
{
    census("churn-before");
    unsigned done = 0;
    int error = 0;
    uint64_t start = now_us();
    for (; done < cycles; ++done) {
        pthread_t t;
        if ((error = pthread_create(&t, NULL, quick, NULL))) break;
        pthread_join(t, NULL);
        if ((done % 64) == 63) {
            pid_t pid = fork();
            if (pid == 0) _exit(0);
            if (pid < 0) { error = errno; break; }
            waitpid(pid, NULL, 0);
        }
    }
    report("churn", done, cycles, error ? "create" : NULL, error, now_us() - start);
    census("churn-after");
    return error ? 1 : 0;
}

static void settle(void)
{
    // Exited tasks are reaped by the kernel's cleanup path, not synchronously.
    struct timespec pause = {0, 500 * 1000 * 1000};
    nanosleep(&pause, NULL);
}

static int capacity_wave(void)
{
    int before = task_count();
    if (before <= 0 || before >= MaxTasks) return 1;
    // Brook reserves 256 KiB of kernel stack per task. Use small userspace
    // stacks so the proof hits the task-ID pool before RAM pressure.
    struct PthreadWave wave;
    mode_pthread(MaxTasks, 64u << 10, &wave);
    int after;
    for (unsigned i = 0; ; ++i) {
        settle();
        after = task_count();
        if (after <= before || i == 9) break;
    }
    printf("TLP_CAPACITY before=%d occupied=%d after=%d created=%u\n",
           before, wave.occupied, after, wave.created);
    return wave.error != EAGAIN || wave.occupied != MaxTasks ||
           wave.created <= 1024 || after <= 0 || after > before;
}

static int task_capacity(void)
{
    settle();
    if (capacity_wave()) return 1;
    // Old and wide task IDs exercise both address-space ownership and the
    // inherited signal-action table. Each child must handle its own signal.
    struct sigaction action = {.sa_handler = mark_usr1};
    if (sigemptyset(&action.sa_mask) || sigaction(SIGUSR1, &action, NULL)) return 1;
    if (mode_fork(1100, 1)) return 1;
    settle();
    return capacity_wave();
}

static int suite(void)
{
    const size_t stack = 8u << 20;
    mode_pthread(MaxTasks, stack, NULL); settle();
    mode_raw("clone", MaxTasks, stack, 0, 0); settle();
    mode_raw("clone3", MaxTasks, stack, 1, 0); settle();
    mode_raw("wine", MaxTasks, stack, 1, 1); settle();
    mode_fork(MaxTasks, 0); settle();
    mode_churn(20000); settle();
    mode_burst(20000); settle();
    mode_pthread(MaxTasks, stack, NULL); settle();
    return 0;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char* mode = argc > 1 ? argv[1] : "census";
    unsigned n = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 256;
    size_t stack = (argc > 3 ? strtoul(argv[3], NULL, 0) : 8) * 1024 * 1024;
    if (n > MaxTasks) n = MaxTasks;
    limits();
    census_impl("start", !strcmp(mode, "census"));
    int rc = 2;
    if (!strcmp(mode, "census")) rc = 0;
    else if (!strcmp(mode, "pthread")) rc = mode_pthread(n, stack, NULL);
    else if (!strcmp(mode, "clone")) rc = mode_raw("clone", n, stack, 0, 0);
    else if (!strcmp(mode, "clone3")) rc = mode_raw("clone3", n, stack, 1, 0);
    else if (!strcmp(mode, "wine")) rc = mode_raw("wine", n, stack, 1, 1);
    else if (!strcmp(mode, "fork")) rc = mode_fork(n, 0);
    else if (!strcmp(mode, "churn")) rc = mode_churn(n);
    else if (!strcmp(mode, "burst")) rc = mode_burst(n);
    else if (!strcmp(mode, "suite")) rc = suite();
    else if (!strcmp(mode, "task-capacity")) rc = task_capacity();
    else fprintf(stderr, "unknown mode %s\n", mode);
    census("end");
    printf("TLP_DONE mode=%s rc=%d\n", mode, rc);
    return rc;
}
