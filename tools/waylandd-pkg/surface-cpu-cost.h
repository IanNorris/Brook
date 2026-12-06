#ifndef BROOK_SURFACE_CPU_COST_H
#define BROOK_SURFACE_CPU_COST_H

#include <stdint.h>

enum brook_cpu_stage { BROOK_CPU_SHRINK, BROOK_CPU_STRAIGHT, BROOK_CPU_STAGES };

struct brook_cpu_stage_cost {
    uint64_t calls, pixels, elapsed_us, max_us, clock_misses;
};

struct brook_cpu_cost {
    uint32_t window, output, scale120;
    uint64_t segment, last_commit;
    struct brook_cpu_stage_cost stage[BROOK_CPU_STAGES];
};

static inline uint64_t brook_cost_add(uint64_t a, uint64_t b)
{
    return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}

static inline void brook_cpu_cost_record(struct brook_cpu_cost *cost, enum brook_cpu_stage stage,
        uint32_t window, uint32_t output, uint32_t scale120, uint64_t commit,
        uint64_t pixels, uint64_t started, uint64_t ended)
{
    if (!window || !pixels || (unsigned)stage>=BROOK_CPU_STAGES) return;
    if (!cost->segment || cost->window != window || cost->output != output || cost->scale120 != scale120) {
        const uint64_t segment = brook_cost_add(cost->segment, 1);
        *cost = (struct brook_cpu_cost){.window=window, .output=output, .scale120=scale120, .segment=segment};
    }
    cost->last_commit = commit;
    struct brook_cpu_stage_cost *record = &cost->stage[stage];
    record->calls = brook_cost_add(record->calls, 1);
    record->pixels = brook_cost_add(record->pixels, pixels);
    if (!started || ended < started) {
        record->clock_misses = brook_cost_add(record->clock_misses, 1);
        return;
    }
    const uint64_t elapsed = ended - started;
    record->elapsed_us = brook_cost_add(record->elapsed_us, elapsed);
    if (elapsed > record->max_us) record->max_us = elapsed;
}

#endif
