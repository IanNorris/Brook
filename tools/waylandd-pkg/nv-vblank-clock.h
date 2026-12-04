#pragma once

#include <errno.h>
#include "nv_glass_vblank_phase.h"

enum { NV_CLOCK_PROBE, NV_CLOCK_TAGGED, NV_CLOCK_LEGACY, NV_CLOCK_UNSUPPORTED };
enum { NV_CLOCK_RETRY_US = 100000 };

struct nv_vblank_clock {
    int abi;
    int glass;
    int acknowledged;
    uint64_t poll_after_us;
    uint64_t glass_deadline_us;
    struct BrookGpuNvVblankClock current;
};

static inline int nv_clock_same_generation(const struct BrookGpuNvVblankClock *a,
                                           const struct BrookGpuNvVblankClock *b)
{
    return a->epoch == b->epoch && a->provider == b->provider && a->display == b->display;
}

static inline void nv_clock_probe_result(struct nv_vblank_clock *clock, int error)
{
    if (clock->abi != NV_CLOCK_PROBE) return;
    if (error == EINVAL)
        clock->abi = NV_CLOCK_LEGACY; /* old op 50 rejects its nonzero a */
    else if (error == ENOSYS || error == ENODEV || error == EPERM)
        clock->abi = NV_CLOCK_UNSUPPORTED;
    else
        clock->abi = NV_CLOCK_TAGGED; /* includes transient and failed user copies */
}

static inline int nv_clock_sample(struct nv_vblank_clock *clock,
                                  const struct BrookGpuNvVblankClock *sample,
                                  uint64_t dispatched_us, uint64_t now_us)
{
    const int same = nv_clock_same_generation(&clock->current, sample);
    /* AUX contention can defer observation without invalidating a measured
     * phase from the same request and provider. Its normal freshness cap applies. */
    if (same && clock->glass && sample->state == BROOK_GPU_NV_VBLANK_CLOCK_BUSY)
        sample = &clock->current;
    if (!same || clock->current.state != sample->state) {
        clock->glass_deadline_us = 0;
        clock->acknowledged = 0;
    }
    clock->current = *sample;
    clock->glass = 0;
    if (sample->state == BROOK_GPU_NV_VBLANK_CLOCK_READY) {
        const int delay = BrookNvVblankDelayAfterMs(&sample->phase, &clock->glass_deadline_us,
                                                    now_us, dispatched_us + sample->phase.periodUs / 2);
        if (delay) {
            clock->glass = 1;
            clock->poll_after_us = 0;
            return delay;
        }
        clock->acknowledged = 0;
    }
    clock->glass_deadline_us = 0;
    clock->poll_after_us = now_us + NV_CLOCK_RETRY_US;
    return 0;
}

static inline void nv_clock_failed_sample(struct nv_vblank_clock *clock, uint64_t now_us)
{
    clock->glass = 0;
    clock->acknowledged = 0;
    clock->current.state = BROOK_GPU_NV_VBLANK_CLOCK_WAITING;
    clock->glass_deadline_us = 0;
    clock->poll_after_us = now_us + NV_CLOCK_RETRY_US;
}

static inline int nv_clock_free_run_ms(uint64_t *deadline_us, uint64_t dispatched_us,
                                       uint64_t now_us, uint64_t period_us, int leaving_glass)
{
    if (leaving_glass || !*deadline_us) *deadline_us = dispatched_us;
    /* Drop missed slots and leave at least half a tick after dispatch. */
    const uint64_t earliest = dispatched_us + period_us / 2;
    const uint64_t after = now_us > earliest ? now_us : earliest;
    const uint64_t base = *deadline_us > after ? dispatched_us : *deadline_us;
    *deadline_us = after + period_us - (after - base) % period_us;
    return (int)((*deadline_us - now_us + 999) / 1000);
}

static inline int nv_clock_ack_pending(const struct nv_vblank_clock *clock)
{
    return clock->abi == NV_CLOCK_TAGGED && !clock->acknowledged &&
        (clock->glass || clock->current.state == BROOK_GPU_NV_VBLANK_CLOCK_OFF);
}
