#pragma once

#include "../../shared/brook_sched_run_probe.h"

namespace brook {

// Owned by the scheduler ready lock. Queue moves preserve a pending interval.
struct SchedRunProbe {
    brook_sched_run_sample sample;
    uint64_t readyAt;
    bool enabled;
    bool clockFailed;

    void Queue(uint64_t now) {
        if (!readyAt) {
            if (now) readyAt = now;
            else clockFailed = true;
        }
    }

    void Cancel() { readyAt = 0; }

    void Dispatch(uint64_t now) {
        ++sample.dispatches;
        if (!now || (readyAt && now < readyAt)) clockFailed = true;
        if (readyAt && now >= readyAt) {
            const uint64_t gap = now - readyAt;
            if (gap > sample.max_runnable_ns) sample.max_runnable_ns = gap;
        }
        Cancel();
    }
};

} // namespace brook
