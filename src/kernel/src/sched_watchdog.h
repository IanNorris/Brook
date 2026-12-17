#pragma once
// Scheduling-progress watchdog (diagnostic, default off; `sched watchdog on`).
// See sched_watchdog_model.h for the detection rule. A detected CPU is sent an
// NMI that records its RIP, flags and a short kernel stack; when the NMI cannot
// be sent the last timer-interrupted RIP stands in.
#include <stdint.h>
#include "sched_watchdog_model.h"

namespace brook {

struct SchedWatchdogEvent {
    uint64_t sequence;           // 1-based event number
    uint32_t cpu, detector;
    uint64_t progressNs;         // stuck CPU's last progress stamp
    uint64_t detectNs;           // detector clock at detection
    uint64_t endNs;              // first progress after the stall (0 while open)
    uint64_t detectorGapNs;      // detector's own tick gap (large: all CPUs stalled)
    uint32_t pid, tgid;
    char comm[schedwd::CommBytes];
    uint64_t tickRip;            // last timer-interrupted RIP of the stuck CPU
    uint8_t nmi;                 // 0 not sent, 1 sent, 2 captured, 3 send failed
    uint8_t readyLockBusy, allProcLockBusy;
    uint64_t rip, rsp, flags, cs;
    uint32_t frames;
    uint64_t trace[schedwd::MaxFrames];
};

struct SchedWatchdogStatus {
    bool enabled;
    uint32_t thresholdMs;
    uint64_t events, nmiSent, nmiCaptured, nmiFailed;
};

void SchedWatchdogTick(uint64_t interruptedRip, uint64_t interruptedCs);  // LAPIC timer, every CPU
void SchedWatchdogProgress();            // task switch on this CPU (IF=0)
void SchedWatchdogIdle(bool entering);   // idle loop around the idle wait
void SchedWatchdogControl(int mode, bool reset);  // -1 unchanged, 0 off, 1 on
bool SchedWatchdogSetThresholdMs(uint32_t ms);
SchedWatchdogStatus SchedWatchdogReadStatus();
// Copy the event with this 1-based sequence if it is still in the ring.
bool SchedWatchdogRead(uint64_t sequence, SchedWatchdogEvent& out);

} // namespace brook

extern "C" uint8_t g_schedWatchdogNmiActive;
extern "C" void SchedWatchdogNmi(uint64_t cpu, const uint64_t* frame, uint64_t rbp);
