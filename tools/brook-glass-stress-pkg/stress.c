#define _GNU_SOURCE
#include "stress.h"
#include "stress_metrics.h"
#include "brook_sched_run_probe.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_SEC UINT64_C(1000000000)
#define NS_PER_MS UINT64_C(1000000)
#define MIB UINT64_C(1048576)
#define RAMP_NS NS_PER_SEC
#define DUTY_WINDOW_NS (20 * NS_PER_MS)
#define SOFT_STOP_NS (100 * NS_PER_MS)
#define STOP_LIMIT_NS (250 * NS_PER_MS)
#define WORKER_STACK_BYTES (128u * 1024u)

struct worker_sample {
    _Atomic unsigned revision;
    atomic_bool admitted;
    atomic_bool finished;
    atomic_bool idle_admitted;
    atomic_bool idle_refused;
    atomic_bool priority_fallback;
    _Atomic int effective_nice;
    _Atomic uint64_t cpu_ns;
    _Atomic uint64_t service_events;
    _Atomic uint64_t checkpoint_delay_ns;
    _Atomic unsigned run_probe_sequence;
    _Atomic uint64_t scheduler_runs;
    _Atomic uint64_t scheduler_max_gap_ns;
    _Atomic uint64_t scheduler_observed_ns;
    _Atomic uint64_t max_us;
    _Atomic uint64_t memory_touched;
    _Atomic uint32_t histogram[STRESS_WAKE_BUCKETS];
};

struct process_sample {
    atomic_bool prepared;
    _Atomic unsigned live;
    _Atomic int thread_error;
    _Atomic int worker_error;
};

struct shared_run {
    bool brook;
    _Atomic uint64_t started;
    atomic_bool launch;
    atomic_bool stop;
    _Atomic uint64_t effort;
    _Atomic unsigned active_workers;
    struct process_sample groups[STRESS_MAX_PROCESSES];
    struct worker_sample workers[];
};

struct cpu_ticks {
    uint64_t total;
    uint64_t idle;
};

struct cpu_snapshot {
    struct cpu_ticks ticks;
    struct stress_proc_stats process;
    uint64_t observed_ns;
};

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec now;
    if (clock_gettime(clock, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * NS_PER_SEC + (uint64_t)now.tv_nsec;
}

static int sleep_until(uint64_t ns)
{
    struct timespec deadline = { (time_t)(ns / NS_PER_SEC), (long)(ns % NS_PER_SEC) };
    return clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
}

static int cpu_id(const char *name)
{
    const char *suffix = name + 3;
    if (*suffix < '0' || *suffix > '9')
        return -1;
    char *end;
    unsigned long id = strtoul(suffix, &end, 10);
    return *end == '\0' && id < STRESS_MAX_CPU_COUNT ? (int)id : -1;
}

/* An empty intersection is different from an unavailable online CPU list. */
int stress_count_online_cpus(FILE *file, const cpu_set_t *affinity)
{
    cpu_set_t online;
    CPU_ZERO(&online);
    char line[512];
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "cpu", 3) != 0)
            continue;
        char name[24];
        unsigned long long u, n, s, idle;
        if (sscanf(line, "%23s %llu %llu %llu %llu", name, &u, &n, &s, &idle) != 5)
            continue;
        int id = cpu_id(name);
        if (id >= 0)
            CPU_SET(id, &online);
    }
    if (ferror(file) || !CPU_COUNT(&online))
        return -1;
    if (affinity)
        CPU_AND(&online, &online, affinity);
    return CPU_COUNT(&online);
}

unsigned stress_cpu_count(void)
{
    cpu_set_t affinity;
    bool have_affinity = sched_getaffinity(0, sizeof(affinity), &affinity) == 0;
    FILE *file = fopen("/proc/stat", "r");
    if (file) {
        int online = stress_count_online_cpus(file, have_affinity ? &affinity : NULL);
        fclose(file);
        if (online >= 0)
            return (unsigned)online;
    }
    if (have_affinity)
        return (unsigned)CPU_COUNT(&affinity);
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 && count <= STRESS_MAX_CPU_COUNT ? (unsigned)count : 1;
}

int stress_preset(const char *name, unsigned cpus, struct stress_config *config)
{
    if (strcmp(name, "calm") == 0)
        *config = (struct stress_config){20, cpus, 100, 75, 0, 60, 1, STRESS_PRIORITY_EQUAL};
    else if (strcmp(name, "busy") == 0 || strcmp(name, "busy-desktop") == 0)
        *config = (struct stress_config){55, 2 * cpus, 2000, 50, 0, 60, 1, STRESS_PRIORITY_EQUAL};
    else if (strcmp(name, "storm") == 0)
        *config = (struct stress_config){100, 4 * cpus, 10000, 50, 0, 60,
                                         cpus < 2 ? 4 : 8, STRESS_PRIORITY_EQUAL};
    else if (strcmp(name, "beyond-limits") == 0)
        *config = (struct stress_config){100, STRESS_MAX_THREADS_PER_CPU * cpus, 10000, 50, 0, 60,
                                         STRESS_MAX_PROCESSES, STRESS_PRIORITY_EQUAL};
    else
        return -1;
    return 0;
}

static const char *const priority_names[] = {"equal", "mostly-normal", "wide-spread"};
static const int band_nice[] = {-10, -5, 0, 10, 19};

const char *stress_priority_name(enum stress_priority priority)
{
    return (unsigned)priority < STRESS_PRIORITY_COUNT ? priority_names[priority] : NULL;
}

int stress_priority_parse(const char *name, enum stress_priority *priority)
{
    for (unsigned i = 0; i < STRESS_PRIORITY_COUNT; ++i) {
        if (!strcmp(name, priority_names[i])) {
            *priority = (enum stress_priority)i;
            return 0;
        }
    }
    return -1;
}

int stress_band_nice(unsigned band)
{
    return band_nice[band];
}

static unsigned priority_band(enum stress_priority priority, unsigned index)
{
    static const unsigned mostly_normal[] = {2, 2, 2, 2, 1, 2, 2, 2, 2, 3};
    if (priority == STRESS_PRIORITY_WIDE_SPREAD)
        return index % STRESS_PRIORITY_BANDS;
    if (priority == STRESS_PRIORITY_MOSTLY_NORMAL)
        return mostly_normal[index % (sizeof(mostly_normal) / sizeof(mostly_normal[0]))];
    return 2;
}

uint64_t stress_available_memory(void)
{
    FILE *file = fopen("/proc/meminfo", "r");
    if (!file)
        return 0;
    uint64_t bytes = 0;
    char line[128];
    while (fgets(line, sizeof(line), file)) {
        unsigned long long kib;
        if (sscanf(line, "MemAvailable: %llu kB", &kib) == 1) {
            if (kib <= UINT64_MAX / 1024)
                bytes = (uint64_t)kib * 1024;
            break;
        }
    }
    fclose(file);
    return bytes;
}

int stress_validate(const struct stress_config *config, unsigned cpus,
                    uint64_t available_bytes, char *error, size_t error_size)
{
    const char *message = NULL;
    if (!cpus || cpus > STRESS_MAX_CPU_COUNT || !config->workers ||
        config->workers > STRESS_MAX_THREADS_PER_CPU * cpus)
        message = "total threads must be from 1 to 64 times the available CPUs";
    else if (!config->processes || config->processes > STRESS_MAX_PROCESSES)
        message = "processes must be from 1 to 256";
    else if (!stress_priority_name(config->priority))
        message = "priority must be equal, mostly-normal, or wide-spread";
    else if (config->cpu_percent > 100 || config->interactive_percent > 100)
        message = "CPU and mix percentages must be from 0 to 100";
    else if (config->wakes_per_second > 10000)
        message = "wakeups must be from 0 to 10000 per second per thread";
    else if (!config->duration_sec || config->duration_sec > STRESS_MAX_DURATION)
        message = "duration must be from 1 to 1800 seconds";
    else if (config->memory_mib > STRESS_MAX_MEMORY_MIB)
        message = "memory must be from 0 to 1024 MiB";
    else if ((uint64_t)config->memory_mib * MIB > available_bytes / 2)
        message = "memory request exceeds half of MemAvailable";
    if (!message)
        return 0;
    snprintf(error, error_size, "%s", message);
    return -1;
}

/* Whole microseconds below 32 us, then sixteen bins per octave. No finite
 * upper bucket above 32 us is wider than 1/16 of its lower bound. */
unsigned stress_wake_bucket_index(uint64_t us)
{
    if (us < 32)
        return (unsigned)us;
    unsigned shift = 63u - (unsigned)__builtin_clzll(us);
    unsigned bucket = 32 + (shift - 5) * 16 + (unsigned)(us >> (shift - 4)) - 16;
    return bucket < STRESS_WAKE_BUCKETS ? bucket : STRESS_WAKE_BUCKETS - 1;
}

uint64_t stress_wake_bucket_upper(unsigned bucket)
{
    if (bucket < 32)
        return bucket;
    if (bucket >= STRESS_WAKE_BUCKETS - 1)
        return UINT64_MAX;
    unsigned index = bucket - 32;
    return ((uint64_t)(17 + index % 16) << (1 + index / 16)) - 1;
}

static void record_wake(struct worker_sample *sample, uint64_t us)
{
    uint64_t max = atomic_load_explicit(&sample->max_us, memory_order_relaxed);
    if (us > max)
        atomic_store_explicit(&sample->max_us, us, memory_order_relaxed);
    atomic_fetch_add_explicit(&sample->histogram[stress_wake_bucket_index(us)], 1, memory_order_relaxed);
}

static uint64_t min_u64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static bool interactive_worker(unsigned index, unsigned percent)
{
    return ((index + 1) * percent / 100) != (index * percent / 100);
}

static uint64_t pack_effort(const struct stress_live_update *update)
{
    /* 7 bits CPU, 14 bits wakes and 7 bits mix. The high half is the revision. */
    return (uint64_t)update->id << 32 | (uint64_t)update->interactive_percent << 21 |
           (uint64_t)update->wakes_per_second << 7 | update->cpu_percent;
}

static void set_worker_priority(struct worker_sample *sample, unsigned band)
{
    if (band == STRESS_NICE_BANDS) {
#ifdef SCHED_IDLE
        struct sched_param idle = {0};
        if (sched_setscheduler(0, SCHED_IDLE, &idle) == 0) {
            atomic_store_explicit(&sample->idle_admitted, true, memory_order_relaxed);
            return;
        }
#endif
        atomic_store_explicit(&sample->idle_refused, true, memory_order_relaxed);
        band = 2;
    }
    int requested = band_nice[band];
    bool fallback = setpriority(PRIO_PROCESS, 0, requested) != 0;
    if (fallback && requested < 0)
        (void)setpriority(PRIO_PROCESS, 0, 0);
    errno = 0;
    int effective = getpriority(PRIO_PROCESS, 0);
    atomic_store_explicit(&sample->priority_fallback, fallback, memory_order_relaxed);
    atomic_store_explicit(&sample->effective_nice, errno ? 0 : effective, memory_order_relaxed);
}

static void record_service(struct worker_sample *sample, uint64_t *events)
{
    atomic_store_explicit(&sample->service_events, ++*events, memory_order_relaxed);
}

static void record_checkpoint(struct worker_sample *sample, uint64_t wall, uint64_t cpu)
{
    uint64_t delay = wall > cpu ? wall - cpu : 0;
    if (delay > atomic_load_explicit(&sample->checkpoint_delay_ns, memory_order_relaxed))
        atomic_store_explicit(&sample->checkpoint_delay_ns, delay, memory_order_relaxed);
}

static long run_probe(unsigned operation, struct brook_sched_run_sample *result)
{
    return syscall(BROOK_SYS_SCHED_RUN_PROBE, (long)operation, result,
                   result ? (long)sizeof(*result) : 0L, 0L, 0L, 0L);
}

static bool update_run_probe(struct worker_sample *sample, uint64_t started_ns)
{
    struct brook_sched_run_sample snapshot = {0};
    bool enabled = run_probe(BROOK_SCHED_RUN_READ, &snapshot) == 0;
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    if (!enabled || now <= started_ns)
        (void)run_probe(BROOK_SCHED_RUN_STOP, NULL);
    uint64_t observed_ns = enabled && now > started_ns ? now - started_ns : 0;
    atomic_fetch_add_explicit(&sample->run_probe_sequence, 1, memory_order_acq_rel);
    atomic_store_explicit(&sample->scheduler_runs, snapshot.dispatches, memory_order_relaxed);
    atomic_store_explicit(&sample->scheduler_max_gap_ns, snapshot.max_runnable_ns, memory_order_relaxed);
    atomic_store_explicit(&sample->scheduler_observed_ns, observed_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&sample->run_probe_sequence, 1, memory_order_release);
    return observed_ns != 0;
}

static bool read_run_probe(const struct worker_sample *sample, double *rate, uint64_t *gap)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        unsigned sequence = atomic_load_explicit(&sample->run_probe_sequence, memory_order_acquire);
        if (sequence & 1u)
            continue;
        uint64_t observed_ns = atomic_load_explicit(&sample->scheduler_observed_ns, memory_order_relaxed);
        uint64_t runs = atomic_load_explicit(&sample->scheduler_runs, memory_order_relaxed);
        uint64_t max_gap = atomic_load_explicit(&sample->scheduler_max_gap_ns, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&sample->run_probe_sequence, memory_order_relaxed) != sequence)
            continue;
        if (!observed_ns)
            return false;
        *rate = (double)runs * NS_PER_SEC / observed_ns;
        *gap = max_gap;
        return true;
    }
    return false;
}

static int worker(const struct stress_config *config, unsigned cpus, unsigned index,
                  size_t page_size, struct shared_run *run, pid_t supervisor, bool controlled)
{
    struct worker_sample *sample = &run->workers[index];
    bool interactive = interactive_worker(index, config->interactive_percent);
    set_worker_priority(sample, priority_band(config->priority, index));

    size_t pages = (size_t)((uint64_t)config->memory_mib * MIB / page_size);
    size_t own_pages = pages / config->workers + (index < pages % config->workers);
    volatile unsigned char *memory = NULL;
    if (own_pages) {
        void *region = mmap(NULL, own_pages * page_size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (region == MAP_FAILED)
            return 2;
        memory = region;
    }
    uint64_t started;
    while (!(started = atomic_load_explicit(&run->started, memory_order_acquire))) {
        if (atomic_load_explicit(&run->stop, memory_order_relaxed) ||
            getppid() != supervisor)
            return 0;
        int error = sleep_until(clock_ns(CLOCK_MONOTONIC) + 10 * NS_PER_MS);
        if (error && error != EINTR)
            return 3;
    }

    uint64_t end = started + (uint64_t)config->duration_sec * NS_PER_SEC;
    unsigned wakes = config->wakes_per_second;
    unsigned revision = 0;
    const unsigned active = atomic_load_explicit(&run->active_workers, memory_order_relaxed);
    if (!active)
        return 0;
    uint64_t max_budget = min_u64(DUTY_WINDOW_NS,
        DUTY_WINDOW_NS * config->cpu_percent * cpus / (100u * active));
    /* Spread duty windows so every worker doesn't spin and sleep together. */
    uint64_t phase = DUTY_WINDOW_NS * index / config->workers;
    const uint64_t initial_cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    const uint64_t probe_start = clock_ns(CLOCK_MONOTONIC);
    bool probing = run->brook && run_probe(BROOK_SCHED_RUN_START, NULL) == 0;
    uint64_t probe_at = started + ((uint64_t)(index % 128) * NS_PER_SEC / 128);
    uint64_t epoch = UINT64_MAX, cpu_start = 0, events = 0;
    size_t touched = 0, page = 0;
    volatile uint64_t work = (uint64_t)index + 1;
    for (;;) {
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (atomic_load_explicit(&run->stop, memory_order_relaxed) || now >= end)
            break;
        uint64_t elapsed = now - started;
        uint64_t window = (elapsed + phase) / DUTY_WINDOW_NS;
        if (window != epoch) {
            if (getppid() != supervisor)
                break;
            epoch = window;
            if (controlled) {
                uint64_t value = atomic_load_explicit(&run->effort, memory_order_acquire);
                unsigned current = (unsigned)(value >> 32);
                if (current != revision) {
                    unsigned percent = value & 127u;
                    wakes = (value >> 7) & 16383u;
                    interactive = interactive_worker(index, (value >> 21) & 127u);
                    max_budget = min_u64(DUTY_WINDOW_NS,
                        DUTY_WINDOW_NS * percent * cpus / (100u * active));
                    revision = current;
                    atomic_store_explicit(&sample->revision, revision, memory_order_release);
                }
            }
            cpu_start = clock_ns(CLOCK_THREAD_CPUTIME_ID);
            atomic_store_explicit(&sample->cpu_ns, cpu_start - initial_cpu, memory_order_relaxed);
            if (probing && now >= probe_at) {
                probing = update_run_probe(sample, probe_start);
                probe_at = now + NS_PER_SEC;
            }
        }
        uint64_t ramp = min_u64(elapsed, RAMP_NS);
        uint64_t cap = max_budget * ramp / RAMP_NS;
        size_t touch_limit = (size_t)((uint64_t)own_pages * ramp / RAMP_NS);
        if (touched < touch_limit) {
            for (unsigned i = 0; i < 16 && touched < touch_limit; ++i)
                memory[touched++ * page_size] = 1;
            atomic_store_explicit(&sample->memory_touched, touched * page_size,
                                  memory_order_relaxed);
            now = clock_ns(CLOCK_MONOTONIC);
        }

        uint64_t window_end = min_u64(started + (window + 1) * DUTY_WINDOW_NS - phase, end);
        if (now >= window_end)
            continue;
        uint64_t cpu_ns = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        uint64_t consumed = cpu_ns - cpu_start;
        if (consumed < cap) {
            uint64_t burst_end = interactive ? min_u64(now + 250000, window_end) : window_end;
            const uint64_t burst_start = now;
            do {
                for (unsigned i = 0; i < 64; ++i)
                    work = work * UINT64_C(6364136223846793005) + 1;
                if (touched) {
                    memory[page * page_size]++;
                    if (++page >= touched)
                        page = 0;
                }
                now = clock_ns(CLOCK_MONOTONIC);
            } while (now < burst_end &&
                     clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start < cap &&
                     !atomic_load_explicit(&run->stop, memory_order_relaxed));
            if (interactive) {
                sched_yield();
                record_service(sample, &events);
            }
            uint64_t observed = clock_ns(CLOCK_MONOTONIC);
            uint64_t cpu_end = clock_ns(CLOCK_THREAD_CPUTIME_ID);
            if (observed >= burst_start && cpu_end >= cpu_ns)
                record_checkpoint(sample, observed - burst_start, cpu_end - cpu_ns);
            continue;
        }
        if (touched < touch_limit)
            continue;
        /* Measure requested wakes during the remainder of the duty window.
         * A short wake interval must not cut into the CPU budget. */
        uint64_t rate = wakes * ramp / RAMP_NS;
        uint64_t wake = rate ? now + NS_PER_SEC / rate : UINT64_MAX;
        bool measure = wake <= window_end;
        uint64_t next_sleep = measure ? wake : window_end;
        int error = sleep_until(next_sleep);
        if (error && error != EINTR)
            return 3;
        if (!error)
            record_service(sample, &events);
        if (!error && measure) {
            uint64_t actual = clock_ns(CLOCK_MONOTONIC);
            record_wake(sample, actual > next_sleep ? (actual - next_sleep + 999) / 1000 : 0);
        }
    }
    atomic_store_explicit(&sample->cpu_ns, clock_ns(CLOCK_THREAD_CPUTIME_ID) - initial_cpu,
                          memory_order_relaxed);
    if (probing && update_run_probe(sample, probe_start))
        (void)run_probe(BROOK_SCHED_RUN_STOP, NULL);
    if (memory)
        munmap((void *)memory, own_pages * page_size);
    return 0;
}

struct worker_start {
    const struct stress_config *config;
    struct shared_run *run;
    struct process_sample *group;
    pid_t supervisor;
    unsigned cpus, index;
    size_t page_size;
    bool controlled;
};

static void *run_thread(void *opaque)
{
    const struct worker_start *start = opaque;
    int status = worker(start->config, start->cpus, start->index, start->page_size,
                        start->run, start->supervisor, start->controlled);
    if (status)
        atomic_store_explicit(&start->group->worker_error, status, memory_order_relaxed);
    atomic_store_explicit(&start->run->workers[start->index].finished, true, memory_order_release);
    atomic_fetch_sub_explicit(&start->group->live, 1, memory_order_release);
    return NULL;
}

static void run_group(const struct stress_config *config, unsigned cpus, size_t page_size,
                      struct shared_run *run, unsigned id, unsigned processes,
                      pid_t parent, bool controlled)
{
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    while (!atomic_load_explicit(&run->launch, memory_order_acquire)) {
        if (getppid() != parent)
            _exit(0);
        sleep_until(clock_ns(CLOCK_MONOTONIC) + NS_PER_MS);
    }

    struct process_sample *group = &run->groups[id];
    unsigned slots = 1 + (config->workers - 1 - id) / processes;
    struct worker_start *starts = calloc(slots, sizeof(*starts));
    pthread_attr_t attr;
    int error = starts ? pthread_attr_init(&attr) : ENOMEM;
    if (!error) {
        error = pthread_attr_setstacksize(&attr, WORKER_STACK_BYTES);
        if (!error)
            error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        for (unsigned slot = 0; !error && slot < slots; ++slot) {
            if (atomic_load_explicit(&run->stop, memory_order_acquire) || getppid() != parent)
                break;
            unsigned index = slot * processes + id;
            starts[slot] = (struct worker_start){config, run, group, parent, cpus,
                                                index, page_size, controlled};
            atomic_fetch_add_explicit(&group->live, 1, memory_order_relaxed);
            pthread_t thread;
            error = pthread_create(&thread, &attr, run_thread, &starts[slot]);
            if (error)
                atomic_fetch_sub_explicit(&group->live, 1, memory_order_relaxed);
            else
                atomic_store_explicit(&run->workers[index].admitted, true, memory_order_release);
        }
        pthread_attr_destroy(&attr);
    }
    atomic_store_explicit(&group->thread_error, error, memory_order_relaxed);
    atomic_store_explicit(&group->prepared, true, memory_order_release);
    while (atomic_load_explicit(&group->live, memory_order_acquire) ||
           (!atomic_load_explicit(&run->started, memory_order_acquire) &&
            !atomic_load_explicit(&run->stop, memory_order_acquire))) {
        if (getppid() != parent)
            _exit(0);
        sleep_until(clock_ns(CLOCK_MONOTONIC) + 5 * NS_PER_MS);
    }
    free(starts);
    _exit(atomic_load_explicit(&group->worker_error, memory_order_relaxed));
}

static void read_cpu_ticks(struct cpu_snapshot *total, struct cpu_ticks cores[])
{
    FILE *file = fopen("/proc/stat", "r");
    if (!file)
        return;
    char line[512];
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "cpu", 3) != 0) {
            if (strchr(line, '\n'))
                stress_proc_stats_line(&total->process, line);
            continue;
        }
        char name[24];
        unsigned long long u, n, s, idle, wait = 0, irq = 0, soft = 0, steal = 0;
        int fields = sscanf(line, "%23s %llu %llu %llu %llu %llu %llu %llu %llu",
                            name, &u, &n, &s, &idle, &wait, &irq, &soft, &steal);
        if (fields < 5)
            continue;
        struct cpu_ticks ticks = {.total = u + n + s + idle + wait + irq + soft + steal,
                                  .idle = idle + wait};
        if (strcmp(name, "cpu") == 0) {
            total->ticks = ticks;
        } else {
            int id = cpu_id(name);
            if (id >= 0)
                cores[id] = ticks;
        }
    }
    if (!ferror(file))
        total->observed_ns = clock_ns(CLOCK_MONOTONIC);
    else
        memset(&total->process, 0, sizeof(total->process));
    fclose(file);
}

static double cpu_busy(struct cpu_ticks previous, struct cpu_ticks now)
{
    if (now.total <= previous.total || now.idle < previous.idle)
        return NAN;
    uint64_t total = now.total - previous.total, idle = now.idle - previous.idle;
    return idle <= total ? 100.0 * (double)(total - idle) / (double)total : NAN;
}

static void sample_system(struct stress_sample *sample, struct cpu_snapshot *last,
                          struct cpu_ticks prior_cores[], bool brook)
{
    struct cpu_snapshot total = {0};
    struct cpu_ticks now_cores[STRESS_MAX_CPU_COUNT] = {{0}};
    read_cpu_ticks(&total, now_cores);
    sample->cpu_percent = cpu_busy(last->ticks, total.ticks);
    sample->context_switches_per_second = stress_context_switch_rate(
        last->process, last->observed_ns, total.process, total.observed_ns);
    sample->runnable = stress_runnable(total.process);
    sample->tagged_io_blocked = stress_tagged_io_blocked(total.process, brook);
    sample->rain_intensity = stress_rain_intensity(STRESS_DESKTOP_STATS_PATH, clock_ns(CLOCK_MONOTONIC));
    sample->core_count = 0;
    for (unsigned i = 0; i < STRESS_MAX_CPU_COUNT; ++i) {
        if (now_cores[i].total) {
            sample->cores[sample->core_count++] =
                (struct stress_core){i, cpu_busy(prior_cores[i], now_cores[i])};
        }
    }
    *last = total;
    memcpy(prior_cores, now_cores, sizeof(now_cores));
}

static unsigned nice_weight(int nice)
{
    static const unsigned weights[] = {
        88761,71755,56483,46273,36291,29154,23254,18705,14949,11916,
        9548,7620,6100,4904,3906,3121,2501,1991,1586,1277,
        1024,820,655,526,423,335,272,215,172,137,
        110,87,70,56,45,36,29,23,18,15
    };
    return weights[nice < -20 ? 0 : nice > 19 ? 39 : nice + 20];
}

static uint64_t wake_percentile(const uint64_t histogram[], uint64_t count,
                                unsigned percent, uint64_t max)
{
    uint64_t target = (count * percent + 99) / 100, cumulative = 0;
    for (unsigned i = 0; i < STRESS_WAKE_BUCKETS; ++i) {
        cumulative += histogram[i];
        if (cumulative >= target)
            return min_u64(stress_wake_bucket_upper(i), max);
    }
    return max;
}

static void sample_workers(const struct shared_run *run, const struct stress_config *config,
                           struct stress_sample *sample)
{
    uint64_t histogram[STRESS_WAKE_BUCKETS] = {0};
    uint64_t cpu[STRESS_PRIORITY_BANDS] = {0}, weight[STRESS_PRIORITY_BANDS] = {0};
    uint64_t events[STRESS_PRIORITY_BANDS] = {0}, checkpoint[STRESS_PRIORITY_BANDS] = {0};
    double run_rates[STRESS_PRIORITY_BANDS] = {0};
    uint64_t runnable_gap[STRESS_PRIORITY_BANDS] = {0};
    unsigned probe_workers[STRESS_PRIORITY_BANDS] = {0};
    uint64_t total_cpu = 0, total_weight = 0;
    unsigned normal_workers = 0;
    double sum = 0, squared = 0;
    sample->workers_started = sample->wakes = sample->wake_max_us = sample->memory_touched_bytes = 0;
    sample->idle_admission_failures = 0;
    memset(sample->priority_bands, 0, sizeof(sample->priority_bands));
    for (unsigned i = 0; i < config->workers; ++i) {
        const struct worker_sample *w = &run->workers[i];
        if (!atomic_load_explicit(&w->admitted, memory_order_acquire))
            continue;
        unsigned b = priority_band(config->priority, i);
        bool refused_idle = atomic_load_explicit(&w->idle_refused, memory_order_relaxed);
        bool idle = atomic_load_explicit(&w->idle_admitted, memory_order_relaxed);
        if (b == STRESS_NICE_BANDS && !idle)
            b = 2;
        sample->idle_admission_failures += refused_idle;
        struct stress_priority_band *band = &sample->priority_bands[b];
        ++sample->workers_started;
        ++band->workers_started;
        band->priority_fallbacks += refused_idle ||
                                     atomic_load_explicit(&w->priority_fallback, memory_order_relaxed);
        int effective = atomic_load_explicit(&w->effective_nice, memory_order_relaxed);
        unsigned w_weight = nice_weight(effective);
        uint64_t used = atomic_load_explicit(&w->cpu_ns, memory_order_relaxed);
        double normalized = (double)used / w_weight;
        if (!idle) {
            ++normal_workers;
            sum += normalized;
            squared += normalized * normalized;
            total_weight += w_weight;
            weight[b] += w_weight;
        }
        total_cpu += used;
        cpu[b] += used;
        events[b] += atomic_load_explicit(&w->service_events, memory_order_relaxed);
        uint64_t delay = atomic_load_explicit(&w->checkpoint_delay_ns, memory_order_relaxed);
        if (delay > checkpoint[b])
            checkpoint[b] = delay;
        double rate;
        uint64_t gap;
        if (read_run_probe(w, &rate, &gap)) {
            ++probe_workers[b];
            run_rates[b] += rate;
            if (gap > runnable_gap[b])
                runnable_gap[b] = gap;
        }
        sample->memory_touched_bytes += atomic_load_explicit(&w->memory_touched, memory_order_relaxed);
        uint64_t max = atomic_load_explicit(&w->max_us, memory_order_relaxed);
        if (max > band->wake_max_us)
            band->wake_max_us = max;
        for (unsigned bucket = 0; bucket < STRESS_WAKE_BUCKETS; ++bucket) {
            uint64_t count = atomic_load_explicit(&w->histogram[bucket], memory_order_relaxed);
            band->wake_histogram[bucket] += count;
            band->wake_count += count;
            histogram[bucket] += count;
        }
    }
    for (unsigned b = 0; b < STRESS_PRIORITY_BANDS; ++b) {
        struct stress_priority_band *band = &sample->priority_bands[b];
        uint64_t wakes = band->wake_count, max = band->wake_max_us;
        sample->wakes += wakes;
        if (max > sample->wake_max_us)
            sample->wake_max_us = max;
        band->wake_p50_us = wake_percentile(band->wake_histogram, wakes, 50, max);
        band->wake_p99_us = wake_percentile(band->wake_histogram, wakes, 99, max);
        band->cpu_share_percent = total_cpu ? 100.0 * cpu[b] / total_cpu : NAN;
        band->expected_share_percent = total_weight && b < STRESS_NICE_BANDS ?
                                       100.0 * weight[b] / total_weight : NAN;
        band->runs_per_second = band->max_runnable_gap_us = NAN;
        if (probe_workers[b] && probe_workers[b] == band->workers_started) {
            band->runs_per_second = run_rates[b];
            band->max_runnable_gap_us = runnable_gap[b] / 1000.0;
        }
        band->service_events_per_second = band->workers_started && sample->elapsed_sec > 0 ?
                                          events[b] / sample->elapsed_sec : NAN;
        band->max_runnable_checkpoint_delay_us = checkpoint[b] ? checkpoint[b] / 1000.0 : NAN;
    }
    double jain = squared ? sum * sum / (normal_workers * squared) : NAN;
    sample->fairness_index = jain > 1.0 ? 1.0 : jain;
    sample->wake_p50_us = wake_percentile(histogram, sample->wakes, 50, sample->wake_max_us);
    sample->wake_p99_us = wake_percentile(histogram, sample->wakes, 99, sample->wake_max_us);
}

static void record_group_exit(pid_t pid, int status, struct stress_sample *sample,
                              bool stopping, uint64_t deadline)
{
    bool exited = WIFEXITED(status), signalled = WIFSIGNALED(status);
    if (!exited || WEXITSTATUS(status) != 0 ||
        (!stopping && clock_ns(CLOCK_MONOTONIC) < deadline)) {
        if (!sample->worker_errors) {
            sample->first_worker_error_pid = pid;
            sample->first_worker_exit_status = exited ? WEXITSTATUS(status) : -1;
            sample->first_worker_signal = signalled ? WTERMSIG(status) : 0;
        }
        ++sample->worker_errors;
    }
    ++sample->processes_reaped;
}

static void reap_groups(pid_t pids[], unsigned processes, struct shared_run *run,
                        struct stress_sample *sample, bool stopping, uint64_t deadline)
{
    for (;;) {
        int status = 0;
        pid_t got = waitpid(-1, &status, WNOHANG);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        for (unsigned i = 0; i < processes; ++i) {
            if (pids[i] == got) {
                pids[i] = 0;
                atomic_store_explicit(&run->groups[i].prepared, true, memory_order_release);
                record_group_exit(got, status, sample, stopping, deadline);
                break;
            }
        }
    }
}

static bool all_workers_applied(const struct shared_run *run, unsigned workers, unsigned revision)
{
    for (unsigned i = 0; i < workers; ++i) {
        const struct worker_sample *sample = &run->workers[i];
        if (atomic_load_explicit(&sample->admitted, memory_order_acquire) &&
            !atomic_load_explicit(&sample->finished, memory_order_acquire) &&
            atomic_load_explicit(&sample->revision, memory_order_acquire) != revision)
            return false;
    }
    return true;
}

static unsigned errno_slot(int error)
{
    return error > 0 && error < (int)STRESS_ERRNO_COUNT ? (unsigned)error : 0;
}

static bool cap_error(int error)
{
    return error == EAGAIN || error == ENOMEM || error == ENOSPC || error == EMFILE || error == ENFILE;
}

static void collect_spawn_limits(const struct shared_run *run, unsigned processes,
                                 struct stress_sample *sample)
{
    memset(sample->thread_spawn_failures, 0, sizeof(sample->thread_spawn_failures));
    for (unsigned i = 0; i < processes; ++i) {
        int error = atomic_load_explicit(&run->groups[i].thread_error, memory_order_relaxed);
        if (error) {
            ++sample->thread_spawn_failures[errno_slot(error)];
            sample->spawn_cap_reached |= cap_error(error);
        }
    }
}

int stress_run_controlled(struct stress_config *config, const volatile sig_atomic_t *stop,
                          stress_observe_fn observe, void *context, struct stress_sample *result,
                          const struct stress_control *control)
{
    *result = (struct stress_sample){
        .cpu_percent = NAN, .stop_ms = NAN, .context_switches_per_second = NAN,
        .runnable = NAN, .tagged_io_blocked = NAN, .run_queue_depth = NAN,
        .rain_intensity = NAN, .fairness_index = NAN, .reason = "setup-error",
    };
    unsigned cpus = stress_cpu_count();
    char error[128];
    if (stress_validate(config, cpus, stress_available_memory(), error, sizeof(error))) {
        errno = EINVAL;
        return -1;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || !clock_ns(CLOCK_MONOTONIC)) {
        errno = EIO;
        return -1;
    }

    size_t bytes = sizeof(struct shared_run) + config->workers * sizeof(struct worker_sample);
    struct shared_run *run = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (run == MAP_FAILED)
        return -1;
    /* Anonymous shared pages start zeroed. Initialise every atomic before
       publishing any slot to a child process or thread. */
    atomic_init(&run->started, 0);
    atomic_init(&run->launch, false);
    atomic_init(&run->stop, false);
    atomic_init(&run->effort, 0);
    atomic_init(&run->active_workers, 0);
    unsigned processes = config->processes;
    if (processes > config->workers)
        processes = config->workers;
    for (unsigned i = 0; i < processes; ++i) {
        atomic_init(&run->groups[i].prepared, false);
        atomic_init(&run->groups[i].live, 0);
        atomic_init(&run->groups[i].thread_error, 0);
        atomic_init(&run->groups[i].worker_error, 0);
    }
    for (unsigned i = 0; i < config->workers; ++i) {
        struct worker_sample *w = &run->workers[i];
        atomic_init(&w->revision, 0);
        atomic_init(&w->admitted, false);
        atomic_init(&w->finished, false);
        atomic_init(&w->idle_admitted, false);
        atomic_init(&w->idle_refused, false);
        atomic_init(&w->priority_fallback, false);
        atomic_init(&w->effective_nice, 0);
        atomic_init(&w->cpu_ns, 0);
        atomic_init(&w->service_events, 0);
        atomic_init(&w->checkpoint_delay_ns, 0);
        atomic_init(&w->run_probe_sequence, 0);
        atomic_init(&w->scheduler_runs, 0);
        atomic_init(&w->scheduler_max_gap_ns, 0);
        atomic_init(&w->scheduler_observed_ns, 0);
        atomic_init(&w->max_us, 0);
        atomic_init(&w->memory_touched, 0);
        for (unsigned bucket = 0; bucket < STRESS_WAKE_BUCKETS; ++bucket)
            atomic_init(&w->histogram[bucket], 0);
    }
    pid_t pids[STRESS_MAX_PROCESSES] = {0};
    struct utsname identity;
    const bool brook = uname(&identity) == 0 && !strcmp(identity.version, "#1 Brook");
    run->brook = brook;
    struct cpu_snapshot first = {0};
    struct cpu_ticks first_cores[STRESS_MAX_CPU_COUNT] = {{0}};
    read_cpu_ticks(&first, first_cores);
    struct cpu_snapshot last = first;
    struct cpu_ticks prior_cores[STRESS_MAX_CPU_COUNT];
    memcpy(prior_cores, first_cores, sizeof(prior_cores));

    pid_t supervisor = getpid();
    const char *reason = NULL;
    /* Fork the leaders before they compete for the task limit themselves. */
    for (unsigned i = 0; i < processes && !*stop; ++i) {
        pid_t pid = fork();
        if (pid == 0)
            run_group(config, cpus, (size_t)page_size, run, i, processes, supervisor, control != NULL);
        if (pid < 0) {
            int error = errno;
            ++result->process_spawn_failures[errno_slot(error)];
            result->spawn_cap_reached |= cap_error(error);
            atomic_store_explicit(&run->groups[i].prepared, true, memory_order_release);
            continue;
        }
        pids[i] = pid;
        ++result->processes_started;
    }
    atomic_store_explicit(&run->launch, true, memory_order_release);
    while (!*stop && !(control && control->closed(context))) {
        reap_groups(pids, processes, run, result, false, UINT64_MAX);
        bool prepared = true;
        for (unsigned i = 0; i < processes; ++i)
            prepared &= atomic_load_explicit(&run->groups[i].prepared, memory_order_acquire);
        if (prepared || result->worker_errors)
            break;
        sleep_until(clock_ns(CLOCK_MONOTONIC) + 2 * NS_PER_MS);
    }

    uint64_t started = clock_ns(CLOCK_MONOTONIC);
    uint64_t end = started + (uint64_t)config->duration_sec * NS_PER_SEC;
    uint64_t next_sample = started + NS_PER_SEC;
    unsigned workers = 0;
    for (unsigned i = 0; i < config->workers; ++i)
        workers += atomic_load_explicit(&run->workers[i].admitted, memory_order_acquire);
    collect_spawn_limits(run, processes, result);
    if (*stop)
        reason = "stopped";
    else if (control && control->closed(context))
        reason = "controller-closed";
    else if (result->worker_errors)
        reason = "worker-error";
    else if (!workers)
        reason = result->spawn_cap_reached ? "spawn-cap" : "spawn-error";
    if (!reason) {
        atomic_store_explicit(&run->active_workers, workers, memory_order_relaxed);
        atomic_store_explicit(&run->started, started, memory_order_release);
    }
    uint64_t now = started;
    struct stress_live_update pending = {0};
    while (!reason) {
        now = clock_ns(CLOCK_MONOTONIC);
        reap_groups(pids, processes, run, result, *stop != 0, end);
        for (unsigned i = 0; i < processes; ++i) {
            if (atomic_load_explicit(&run->groups[i].worker_error, memory_order_relaxed))
                reason = "worker-error";
        }
        if (result->worker_errors)
            reason = "worker-error";
        else if (*stop)
            reason = "stopped";
        else if (now >= end)
            reason = config->duration_sec == STRESS_MAX_DURATION ? "time-cap" : "duration";
        if (!reason && control) {
            if (pending.id && all_workers_applied(run, config->workers, pending.id)) {
                config->cpu_percent = pending.cpu_percent;
                config->wakes_per_second = pending.wakes_per_second;
                config->interactive_percent = pending.interactive_percent;
                control->applied(context, &pending);
                pending.id = 0;
            }
            if (pending.id && control->closed(context)) {
                reason = "controller-closed";
            } else if (!pending.id) {
                int update = control->take(context, &pending);
                if (update > 0)
                    atomic_store_explicit(&run->effort, pack_effort(&pending), memory_order_release);
                else if (update < 0)
                    reason = "controller-closed";
            }
        }
        if (!reason && now >= next_sample) {
            result->elapsed_sec = (double)(now - started) / (double)NS_PER_SEC;
            sample_system(result, &last, prior_cores, brook);
            sample_workers(run, config, result);
            result->reason = "running";
            if (observe)
                observe(result, context);
            next_sample += NS_PER_SEC;
        }
        if (!reason)
            sleep_until(min_u64(now + 5 * NS_PER_MS, end));
    }

    uint64_t stop_started = clock_ns(CLOCK_MONOTONIC);
    atomic_store_explicit(&run->stop, true, memory_order_release);
    bool forced = false;
    for (;;) {
        reap_groups(pids, processes, run, result, true, end);
        if (result->processes_reaped == result->processes_started)
            break;
        uint64_t check = clock_ns(CLOCK_MONOTONIC);
        if (!forced && check - stop_started >= SOFT_STOP_NS) {
            forced = true;
            for (unsigned i = 0; i < processes; ++i) {
                if (pids[i] > 0)
                    kill(pids[i], SIGKILL);
            }
        }
        sleep_until(check + NS_PER_MS);
    }
    uint64_t stop_elapsed = clock_ns(CLOCK_MONOTONIC) - stop_started;
    result->stop_ms = (double)stop_elapsed / (double)NS_PER_MS;
    result->elapsed_sec = (double)(min_u64(now, end) - started) / (double)NS_PER_SEC;
    if (stop_elapsed >= STOP_LIMIT_NS)
        result->reason = "stop-timeout";
    else if (result->worker_errors)
        result->reason = "worker-error";
    else
        result->reason = reason;
    sample_system(result, &first, first_cores, brook);
    collect_spawn_limits(run, processes, result);
    sample_workers(run, config, result);
    result->workers_reaped = result->workers_started;
    if (observe)
        observe(result, context);
    munmap(run, bytes);
    return result->worker_errors || stop_elapsed >= STOP_LIMIT_NS || !strcmp(reason, "spawn-error");
}

int stress_run(const struct stress_config *config, const volatile sig_atomic_t *stop,
               stress_observe_fn observe, void *context, struct stress_sample *result)
{
    struct stress_config unchanged = *config;
    return stress_run_controlled(&unchanged, stop, observe, context, result, NULL);
}
