#ifndef BROOK_GLASS_STRESS_H
#define BROOK_GLASS_STRESS_H

#include <signal.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define STRESS_MAX_DURATION 1800u
#define STRESS_MAX_CPU_COUNT 1024u
#define STRESS_MAX_MEMORY_MIB 1024u
#define STRESS_MAX_PROCESSES 256u
#define STRESS_MAX_THREADS_PER_CPU 64u
#define STRESS_NICE_BANDS 5u
#define STRESS_PRIORITY_BANDS (STRESS_NICE_BANDS + 1u)
#define STRESS_WAKE_BUCKETS (32u + 16u * 16u + 1u)
#define STRESS_ERRNO_COUNT 256u

enum stress_priority { STRESS_PRIORITY_EQUAL, STRESS_PRIORITY_MOSTLY_NORMAL,
                       STRESS_PRIORITY_WIDE_SPREAD, STRESS_PRIORITY_COUNT };

struct stress_config {
    unsigned cpu_percent;
    unsigned workers;
    unsigned wakes_per_second;
    unsigned interactive_percent;
    unsigned memory_mib;
    unsigned duration_sec;
    unsigned processes;
    enum stress_priority priority;
};

struct stress_core {
    unsigned id;
    double busy_percent;
};

struct stress_priority_band {
    unsigned workers_started, priority_fallbacks;
    double cpu_share_percent, expected_share_percent;
    double runs_per_second, max_runnable_gap_us;
    double service_events_per_second, max_runnable_checkpoint_delay_us;
    uint64_t wake_count, wake_p50_us, wake_p99_us, wake_max_us;
    uint64_t wake_histogram[STRESS_WAKE_BUCKETS];
};

struct stress_sample {
    double elapsed_sec;
    double cpu_percent;
    struct stress_core cores[STRESS_MAX_CPU_COUNT];
    unsigned core_count;
    unsigned workers_started;
    unsigned workers_reaped;
    unsigned processes_started, processes_reaped;
    unsigned idle_admission_failures;
    unsigned process_spawn_failures[STRESS_ERRNO_COUNT];
    unsigned thread_spawn_failures[STRESS_ERRNO_COUNT];
    bool spawn_cap_reached;
    unsigned worker_errors;
    int first_worker_error_pid;
    int first_worker_exit_status;
    int first_worker_signal;
    uint64_t memory_touched_bytes;
    uint64_t wakes;
    uint64_t wake_p50_us;
    uint64_t wake_p99_us;
    uint64_t wake_max_us;
    double stop_ms;
    double context_switches_per_second;
    double runnable;
    double tagged_io_blocked;
    double run_queue_depth;
    double rain_intensity;
    double fairness_index;
    struct stress_priority_band priority_bands[STRESS_PRIORITY_BANDS];
    const char *reason;
};

struct stress_live_update {
    unsigned id, cpu_percent, wakes_per_second, interactive_percent;
};

struct stress_control {
    /* Poll without waiting. Return 1 for a valid update, 0 when idle, -1 on close. */
    int (*take)(void *, struct stress_live_update *);
    void (*applied)(void *, const struct stress_live_update *);
    bool (*closed)(void *);
};

typedef void (*stress_observe_fn)(const struct stress_sample *, void *);

unsigned stress_cpu_count(void);
const char *stress_priority_name(enum stress_priority priority);
int stress_priority_parse(const char *name, enum stress_priority *priority);
int stress_band_nice(unsigned band);
uint64_t stress_wake_bucket_upper(unsigned bucket);
unsigned stress_wake_bucket_index(uint64_t us);
int stress_count_online_cpus(FILE *file, const cpu_set_t *affinity);
int stress_preset(const char *name, unsigned cpus, struct stress_config *config);
int stress_validate(const struct stress_config *config, unsigned cpus,
                    uint64_t available_bytes, char *error, size_t error_size);
uint64_t stress_available_memory(void);

/* Run in a dedicated foreground process. The callback receives one-second
 * snapshots and a final sample. SIGINT/SIGTERM can set the stop flag in the
 * caller's handler. A UI can start the CLI and consume the same samples. */
int stress_run(const struct stress_config *config, const volatile sig_atomic_t *stop,
               stress_observe_fn observe, void *context, struct stress_sample *result);

/* Controlled mode consumes one update at a time. The applied callback runs
 * after every worker has observed the new tuple at a duty-window boundary.
 * config contains the last acknowledged settings for telemetry and export. */
int stress_run_controlled(struct stress_config *config, const volatile sig_atomic_t *stop,
                          stress_observe_fn observe, void *context,
                          struct stress_sample *result, const struct stress_control *control);

#endif
