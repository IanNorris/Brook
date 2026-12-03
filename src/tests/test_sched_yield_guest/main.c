// QEMU guest benchmark for sched_yield and futex wake latency
// (scripts/test_sched_yield_qemu.py, int30p sched-yield-fast / sched-wake-idle).
//
// BG3's job system spin-waits with sched_yield while its workers sleep on
// futexes. This models it:
//   solo    one thread calls sched_yield with nothing else runnable;
//   jobsys  S spinners loop on sched_yield; spinner 0 is the job scheduler: it
//           posts a job (bumps a futex generation, FUTEX_WAKE all) and spins with
//           sched_yield until W workers have each done ~work_us of work; the
//           other spinners spin-yield watching the generation, like BG3's
//           WorkerThreadSch/ServerWorker. Workers sleep in FUTEX_WAIT between jobs.
// Reported (microseconds): yield call duration (yield-to-run: from the call to
// running again), futex wake-to-run (post to the worker running), job time
// (post to all workers done), jobs completed.
//
// Usage: SCHEDYLD.ELF <mode> <seconds> <work_us> <name>=<spinners>:<workers> ...
// Prints SCHED_YIELD_RESULT <mode>:<name> {json} per workload, then
// SCHED_YIELD_DONE <mode>.
// A Linux run of the same binary is the reference.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES 400000
#define MAX_THREADS 64

static uint64_t NowNs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct Samples { uint64_t* v; uint32_t n, cap; uint64_t total; };
static void Add(struct Samples* s, uint64_t ns)
{
    s->total++;
    if (s->n < s->cap) s->v[s->n++] = ns;
}
static int Cmp(const void* a, const void* b)
{
    const uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}
static void Print(const char* name, struct Samples* s, int comma)
{
    qsort(s->v, s->n, sizeof(uint64_t), Cmp);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < s->n; ++i) sum += s->v[i];
    #define P(q) (s->n ? s->v[(uint32_t)((double)(s->n - 1) * (q))] / 1000.0 : 0.0)
    printf("\"%s\":{\"n\":%llu,\"mean\":%.2f,\"p50\":%.1f,\"p90\":%.1f,\"p99\":%.1f,\"p999\":%.1f,\"max\":%.1f}%s",
           name, (unsigned long long)s->total, s->n ? sum / 1000.0 / s->n : 0.0, P(.5), P(.9), P(.99), P(.999), P(1),
           comma ? "," : "");
    #undef P
}
static void CountOver(struct Samples* s, uint32_t* ge1, uint32_t* ge10)
{
    *ge1 = *ge10 = 0;
    for (uint32_t i = 0; i < s->n; ++i) { *ge1 += s->v[i] >= 1000000; *ge10 += s->v[i] >= 10000000; }
}

static long Futex(atomic_uint* addr, int op, unsigned val)
{
    return syscall(SYS_futex, addr, op | FUTEX_PRIVATE_FLAG, val, NULL, NULL, 0);
}

static void Burn(uint64_t ns)
{
    const uint64_t end = NowNs() + ns;
    while (NowNs() < end) { for (volatile int i = 0; i < 200; ++i) {} }
}

// Shared job-system state.
static atomic_uint g_generation;     // futex word
static atomic_uint g_remaining;      // workers still busy on the current job
static atomic_ullong g_postNs;       // when the current job was posted
static atomic_int g_stop;
static uint64_t g_workNs = 200000;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct Samples g_yield, g_wake, g_job;

struct ThreadStats { struct Samples yield, wake; };

static void Merge(struct Samples* into, struct Samples* from)
{
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < from->n && into->n < into->cap; ++i) into->v[into->n++] = from->v[i];
    into->total += from->total;
    pthread_mutex_unlock(&g_lock);
    free(from->v);
}

static void TimedYield(struct Samples* s)
{
    const uint64_t t0 = NowNs();
    sched_yield();
    Add(s, NowNs() - t0);
}

static void* Worker(void* arg)
{
    (void)arg;
    struct ThreadStats st = {{malloc(MAX_SAMPLES / 8 * 8), 0, MAX_SAMPLES / 8, 0}, {malloc(65536 * 8), 0, 65536, 0}};
    unsigned seen = atomic_load(&g_generation);
    while (!atomic_load(&g_stop)) {
        while (atomic_load(&g_generation) == seen && !atomic_load(&g_stop))
            Futex(&g_generation, FUTEX_WAIT, seen);
        if (atomic_load(&g_stop)) break;
        seen = atomic_load(&g_generation);
        Add(&st.wake, NowNs() - atomic_load(&g_postNs));
        Burn(g_workNs);
        atomic_fetch_sub(&g_remaining, 1);
    }
    Merge(&g_wake, &st.wake);
    free(st.yield.v);
    return NULL;
}

static void* Spinner(void* arg)
{
    const int scheduler = (int)(intptr_t)arg == 0;
    struct Samples ys = {malloc(MAX_SAMPLES / 4 * 8), 0, MAX_SAMPLES / 4, 0};
    struct Samples js = {malloc(65536 * 8), 0, 65536, 0};
    extern int g_workers;
    unsigned seen = atomic_load(&g_generation);
    while (!atomic_load(&g_stop)) {
        if (scheduler) {
            atomic_store(&g_remaining, (unsigned)g_workers);
            const uint64_t post = NowNs();
            atomic_store(&g_postNs, post);
            atomic_fetch_add(&g_generation, 1);
            Futex(&g_generation, FUTEX_WAKE, 0x7fffffff);
            while (atomic_load(&g_remaining) && !atomic_load(&g_stop)) TimedYield(&ys);
            Add(&js, NowNs() - post);
            // Frame gap: keep spinning (yield) briefly before the next job.
            const uint64_t until = NowNs() + 500000;
            while (NowNs() < until && !atomic_load(&g_stop)) TimedYield(&ys);
        } else {
            // Helpers: spin-yield until a new job appears, then help briefly.
            if (atomic_load(&g_generation) != seen) { seen = atomic_load(&g_generation); Burn(20000); }
            TimedYield(&ys);
        }
    }
    Merge(&g_yield, &ys);
    Merge(&g_job, &js);
    return NULL;
}

int g_workers = 8;

static int RunWorkload(const char* label, int spinners, int seconds)
{
    if (spinners < 1 || g_workers < 1 || spinners + g_workers > MAX_THREADS) return -1;
    printf("SCHED_YIELD_START %s cpus=%ld spinners=%d workers=%d seconds=%d work_us=%llu\n", label,
           sysconf(_SC_NPROCESSORS_ONLN), spinners, g_workers, seconds, (unsigned long long)(g_workNs / 1000));
    atomic_store(&g_stop, 0);
    // Solo: nothing else runnable (from this program).
    struct Samples solo = {malloc(200000 * 8), 0, 200000, 0};
    for (int i = 0; i < 200000; ++i) TimedYield(&solo);

    g_yield = (struct Samples){malloc(MAX_SAMPLES * 8), 0, MAX_SAMPLES, 0};
    g_wake = (struct Samples){malloc(MAX_SAMPLES * 8), 0, MAX_SAMPLES, 0};
    g_job = (struct Samples){malloc(65536 * 8), 0, 65536, 0};
    pthread_t threads[MAX_THREADS];
    int n = 0;
    for (int i = 0; i < g_workers; ++i) pthread_create(&threads[n++], NULL, Worker, NULL);
    usleep(50000); // workers asleep on the futex
    const uint64_t t0 = NowNs();
    for (int i = 0; i < spinners; ++i) pthread_create(&threads[n++], NULL, Spinner, (void*)(intptr_t)i);
    sleep((unsigned)seconds);
    atomic_store(&g_stop, 1);
    atomic_fetch_add(&g_generation, 1);
    Futex(&g_generation, FUTEX_WAKE, 0x7fffffff);
    for (int i = 0; i < n; ++i) pthread_join(threads[i], NULL);
    const double elapsed = (NowNs() - t0) / 1e9;

    uint32_t s1, s10, y1, y10, w1, w10, j1, j10;
    CountOver(&solo, &s1, &s10); CountOver(&g_yield, &y1, &y10);
    CountOver(&g_wake, &w1, &w10); CountOver(&g_job, &j1, &j10);
    printf("SCHED_YIELD_RESULT %s {\"spinners\":%d,\"workers\":%d,\"seconds\":%.2f,\"jobs\":%llu,\"jobs_per_s\":%.1f,",
           label, spinners, g_workers, elapsed, (unsigned long long)g_job.total, g_job.total / elapsed);
    Print("solo_yield_us", &solo, 1);
    Print("yield_us", &g_yield, 1);
    Print("wake_to_run_us", &g_wake, 1);
    Print("job_us", &g_job, 1);
    printf("\"over\":{\"solo\":[%u,%u],\"yield\":[%u,%u],\"wake\":[%u,%u],\"job\":[%u,%u]}}\n",
           s1, s10, y1, y10, w1, w10, j1, j10);
    free(solo.v); free(g_yield.v); free(g_wake.v); free(g_job.v);
    return 0;
}

static int YieldFilterEnforced(void)
{
    struct sock_filter instructions[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_sched_yield, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog filter = {sizeof(instructions) / sizeof(instructions[0]), instructions};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) ||
        syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &filter)) return 0;
    return syscall(SYS_sched_yield) == -1 && errno == EPERM;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 5) { printf("SCHED_YIELD_FAILED (usage)\n"); return 2; }
    const char* mode = argv[1];
    const int seconds = atoi(argv[2]);
    g_workNs = (uint64_t)atoi(argv[3]) * 1000;
    for (int i = 4; i < argc; ++i) {
        char name[64]; int spinners = 0, workers = 0;
        if (sscanf(argv[i], "%63[^=]=%d:%d", name, &spinners, &workers) != 3 || seconds < 1) {
            printf("SCHED_YIELD_FAILED (bad workload %s)\n", argv[i]);
            return 2;
        }
        char label[160];
        snprintf(label, sizeof(label), "%s:%s", mode, name);
        g_workers = workers;
        if (RunWorkload(label, spinners, seconds)) { printf("SCHED_YIELD_FAILED (bad workload %s)\n", argv[i]); return 2; }
    }
    if (!YieldFilterEnforced()) {
        puts("SCHED_YIELD_FAILED (seccomp sched_yield denial)");
        return 1;
    }
    puts("SCHED_YIELD_SECCOMP_PASS");
    printf("SCHED_YIELD_DONE %s\n", mode);
    return 0;
}
