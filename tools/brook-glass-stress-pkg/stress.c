#define _GNU_SOURCE
#include "stress.h"
#include "stress_metrics.h"

#include <errno.h>
#include <math.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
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
#define STOP_LIMIT_NS (200 * NS_PER_MS)
#define HIST_SIZE 144u

struct worker_sample {
    _Atomic unsigned revision;
    _Atomic uint64_t max_us;
    _Atomic uint64_t memory_touched;
    _Atomic uint64_t histogram[HIST_SIZE];
};

struct shared_run {
    _Atomic uint64_t started;
    atomic_bool stop;
    _Atomic uint64_t effort;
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
        *config = (struct stress_config){20, cpus, 100, 75, 0, 60};
    else if (strcmp(name, "busy") == 0 || strcmp(name, "busy-desktop") == 0)
        *config = (struct stress_config){55, 2 * cpus, 2000, 50, 0, 60};
    else if (strcmp(name, "storm") == 0)
        *config = (struct stress_config){100, 4 * cpus, 10000, 50, 0, 60};
    else
        return -1;
    return 0;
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
    if (!cpus || cpus > STRESS_MAX_CPU_COUNT || !config->workers || config->workers > 4 * cpus)
        message = "threads must be from 1 to 4 times the available CPUs";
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

/* Exact for the first 15 us, then use eight sub-buckets per power of two.
 * A percentile reports its bucket's inclusive upper bound, capped at max. */
static unsigned hist_bucket(uint64_t us)
{
    if (us < 16)
        return (unsigned)us;
    unsigned shift = 63u - (unsigned)__builtin_clzll(us);
    unsigned bucket = 16 + (shift - 4) * 8 + (unsigned)(us >> (shift - 3)) - 8;
    return bucket < HIST_SIZE ? bucket : HIST_SIZE - 1;
}

static uint64_t bucket_upper(unsigned bucket)
{
    if (bucket < 16)
        return bucket;
    if (bucket == HIST_SIZE - 1)
        return UINT64_MAX;
    unsigned index = bucket - 16;
    return ((uint64_t)(9 + index % 8) << (1 + index / 8)) - 1;
}

static void record_wake(struct worker_sample *sample, uint64_t us)
{
    uint64_t max = atomic_load_explicit(&sample->max_us, memory_order_relaxed);
    if (us > max)
        atomic_store_explicit(&sample->max_us, us, memory_order_relaxed);
    atomic_fetch_add_explicit(&sample->histogram[hist_bucket(us)], 1, memory_order_relaxed);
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

static int worker(const struct stress_config *config, unsigned cpus, unsigned index,
                  size_t page_size, struct shared_run *run, pid_t supervisor, bool controlled)
{
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    bool interactive = interactive_worker(index, config->interactive_percent);
    /* Spread priorities within each class. Unprivileged nice changes are
     * positive and relative to the supervisor's inherited priority. */
    errno = 0;
    int inherited = getpriority(PRIO_PROCESS, 0);
    /* Interactive/batch behavior can change live. In that mode keep a
     * fixed range of nice levels across workers, without privileged raises. */
    int nice = inherited + (controlled ? (int)(index % 9) :
                            interactive ? (int)(index % 3) : 4 + (int)(index % 5));
    if (errno || setpriority(PRIO_PROCESS, 0, nice < 19 ? nice : 19) != 0)
        return 1;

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
        int error = sleep_until(clock_ns(CLOCK_MONOTONIC) + NS_PER_MS);
        if (error && error != EINTR)
            return 3;
    }

    struct worker_sample *sample = &run->workers[index];
    uint64_t end = started + (uint64_t)config->duration_sec * NS_PER_SEC;
    unsigned wakes = config->wakes_per_second;
    unsigned revision = 0;
    uint64_t max_budget = min_u64(DUTY_WINDOW_NS,
        DUTY_WINDOW_NS * config->cpu_percent * cpus / (100 * config->workers));
    /* Spread duty windows so every worker doesn't spin and sleep together. */
    uint64_t phase = DUTY_WINDOW_NS * index / config->workers;
    uint64_t epoch = UINT64_MAX, cpu_start = 0;
    size_t touched = 0, page = 0;
    volatile uint64_t work = (uint64_t)index + 1;
    for (;;) {
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (atomic_load_explicit(&run->stop, memory_order_relaxed) || now >= end)
            return 0;
        uint64_t elapsed = now - started;
        uint64_t window = (elapsed + phase) / DUTY_WINDOW_NS;
        if (window != epoch) {
            if (getppid() != supervisor)
                return 0;
            epoch = window;
            if (controlled) {
                uint64_t value = atomic_load_explicit(&run->effort, memory_order_acquire);
                unsigned current = (unsigned)(value >> 32);
                if (current != revision) {
                    unsigned percent = value & 127u;
                    wakes = (value >> 7) & 16383u;
                    interactive = interactive_worker(index, (value >> 21) & 127u);
                    max_budget = min_u64(DUTY_WINDOW_NS,
                        DUTY_WINDOW_NS * percent * cpus / (100 * config->workers));
                    revision = current;
                    atomic_store_explicit(&sample->revision, revision, memory_order_release);
                }
            }
            cpu_start = clock_ns(CLOCK_THREAD_CPUTIME_ID);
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
            if (interactive)
                sched_yield();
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
        if (!error && measure) {
            uint64_t actual = clock_ns(CLOCK_MONOTONIC);
            record_wake(sample, actual > next_sleep ? (actual - next_sleep + 999) / 1000 : 0);
        }
    }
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

static void sample_workers(const struct shared_run *run, struct stress_sample *sample)
{
    uint64_t histogram[HIST_SIZE] = {0};
    sample->wakes = 0;
    sample->wake_max_us = 0;
    sample->memory_touched_bytes = 0;
    for (unsigned i = 0; i < sample->workers_started; ++i) {
        const struct worker_sample *worker_sample = &run->workers[i];
        sample->memory_touched_bytes += atomic_load_explicit(&worker_sample->memory_touched,
                                                            memory_order_relaxed);
        uint64_t max = atomic_load_explicit(&worker_sample->max_us, memory_order_relaxed);
        if (max > sample->wake_max_us)
            sample->wake_max_us = max;
        for (unsigned bucket = 0; bucket < HIST_SIZE; ++bucket) {
            uint64_t count = atomic_load_explicit(&worker_sample->histogram[bucket],
                                                  memory_order_relaxed);
            histogram[bucket] += count;
            sample->wakes += count;
        }
    }
    unsigned p50 = 0, p99 = 0;
    uint64_t count = 0;
    for (unsigned bucket = 0; bucket < HIST_SIZE && sample->wakes; ++bucket) {
        count += histogram[bucket];
        if (count < (sample->wakes + 1) / 2)
            p50 = bucket + 1;
        if (count < (sample->wakes * 99 + 99) / 100)
            p99 = bucket + 1;
    }
    sample->wake_p50_us = min_u64(bucket_upper(p50), sample->wake_max_us);
    sample->wake_p99_us = min_u64(bucket_upper(p99), sample->wake_max_us);
}

static void reap_workers(pid_t pids[], struct stress_sample *sample,
                         bool stopping, uint64_t deadline)
{
    for (unsigned i = 0; i < sample->workers_started; ++i) {
        if (pids[i] <= 0)
            continue;
        int status;
        pid_t got = waitpid(pids[i], &status, WNOHANG);
        if (got == 0 || (got < 0 && errno == EINTR))
            continue;
        bool exited = got == pids[i] && WIFEXITED(status);
        bool signalled = got == pids[i] && WIFSIGNALED(status);
        if (!exited || WEXITSTATUS(status) != 0 ||
            (!stopping && clock_ns(CLOCK_MONOTONIC) < deadline)) {
            if (!sample->worker_errors) {
                sample->first_worker_error_pid = pids[i];
                sample->first_worker_exit_status = exited ? WEXITSTATUS(status) : -1;
                sample->first_worker_signal = signalled ? WTERMSIG(status) : 0;
            }
            ++sample->worker_errors;
        }
        pids[i] = 0;
        ++sample->workers_reaped;
    }
}

static bool all_workers_applied(const struct shared_run *run, unsigned workers, unsigned revision)
{
    for (unsigned i = 0; i < workers; ++i) {
        if (atomic_load_explicit(&run->workers[i].revision, memory_order_acquire) != revision)
            return false;
    }
    return true;
}

int stress_run_controlled(struct stress_config *config, const volatile sig_atomic_t *stop,
                          stress_observe_fn observe, void *context, struct stress_sample *result,
                          const struct stress_control *control)
{
    *result = (struct stress_sample){
        .cpu_percent = NAN, .stop_ms = NAN, .context_switches_per_second = NAN,
        .runnable = NAN, .tagged_io_blocked = NAN, .run_queue_depth = NAN,
        .rain_intensity = NAN, .reason = "setup-error",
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
    atomic_init(&run->started, 0);
    atomic_init(&run->stop, false);
    atomic_init(&run->effort, 0);
    for (unsigned i = 0; i < config->workers; ++i) {
        atomic_init(&run->workers[i].revision, 0);
        atomic_init(&run->workers[i].max_us, 0);
        atomic_init(&run->workers[i].memory_touched, 0);
        for (unsigned bucket = 0; bucket < HIST_SIZE; ++bucket)
            atomic_init(&run->workers[i].histogram[bucket], 0);
    }
    pid_t *pids = calloc(config->workers, sizeof(*pids));
    if (!pids) {
        int saved = errno;
        munmap(run, bytes);
        errno = saved;
        return -1;
    }
    struct utsname identity;
    const bool brook = uname(&identity) == 0 && !strcmp(identity.version, "#1 Brook");
    struct cpu_snapshot first = {0};
    struct cpu_ticks first_cores[STRESS_MAX_CPU_COUNT] = {{0}};
    read_cpu_ticks(&first, first_cores);
    struct cpu_snapshot last = first;
    struct cpu_ticks prior_cores[STRESS_MAX_CPU_COUNT];
    memcpy(prior_cores, first_cores, sizeof(prior_cores));

    pid_t supervisor = getpid();
    const char *reason = NULL;
    int spawn_error = 0;
    for (unsigned i = 0; i < config->workers; ++i) {
        if (*stop) {
            reason = "stopped";
            break;
        }
        pid_t pid = fork();
        if (pid == 0)
            _exit(worker(config, cpus, i, (size_t)page_size, run, supervisor, control != NULL));
        if (pid < 0) {
            spawn_error = errno;
            reason = "spawn-error";
            break;
        }
        pids[i] = pid;
        ++result->workers_started;
    }
    uint64_t started = clock_ns(CLOCK_MONOTONIC);
    uint64_t end = started + (uint64_t)config->duration_sec * NS_PER_SEC;
    uint64_t next_sample = started + NS_PER_SEC;
    if (!reason)
        atomic_store_explicit(&run->started, started, memory_order_release);
    uint64_t now = started;
    struct stress_live_update pending = {0};
    while (!reason) {
        now = clock_ns(CLOCK_MONOTONIC);
        reap_workers(pids, result, *stop != 0, end);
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
            sample_workers(run, result);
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
        reap_workers(pids, result, true, end);
        if (result->workers_reaped == result->workers_started)
            break;
        uint64_t check = clock_ns(CLOCK_MONOTONIC);
        if (!forced && check - stop_started >= SOFT_STOP_NS) {
            forced = true;
            for (unsigned i = 0; i < result->workers_started; ++i) {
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
    else if (result->worker_errors && strcmp(reason, "spawn-error") != 0)
        result->reason = "worker-error";
    else
        result->reason = reason;
    sample_system(result, &first, first_cores, brook);
    sample_workers(run, result);
    if (observe)
        observe(result, context);
    free(pids);
    munmap(run, bytes);
    if (spawn_error) {
        errno = spawn_error;
        return -1;
    }
    return result->worker_errors || stop_elapsed >= STOP_LIMIT_NS;
}

int stress_run(const struct stress_config *config, const volatile sig_atomic_t *stop,
               stress_observe_fn observe, void *context, struct stress_sample *result)
{
    struct stress_config unchanged = *config;
    return stress_run_controlled(&unchanged, stop, observe, context, result, NULL);
}
