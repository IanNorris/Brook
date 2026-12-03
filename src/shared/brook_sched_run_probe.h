#ifndef BROOK_SCHED_RUN_PROBE_H
#define BROOK_SCHED_RUN_PROBE_H

#include <stdint.h>

/* Self-only. START resets the counters, READ copies them, STOP disables the
 * probe. READ takes a struct brook_sched_run_sample and its exact byte size.
 * A missing stable clock is ENOTSUP. No sample is available before START.
 * SLOTS returns the current number of free task IDs for the caller. */
#define BROOK_SYS_SCHED_RUN_PROBE 0xB2F
enum {
    BROOK_SCHED_RUN_START = 0,
    BROOK_SCHED_RUN_READ = 1,
    BROOK_SCHED_RUN_STOP = 2,
    BROOK_SCHED_RUN_SLOTS = 3,
};

struct brook_sched_run_sample {
    uint64_t dispatches;
    uint64_t max_runnable_ns;
};

#endif
