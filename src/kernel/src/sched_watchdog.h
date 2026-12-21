#pragma once
// Scheduling-progress watchdog (diagnostic; on by default from late boot at
// 100 ms, `sched watchdog off` turns it off for this boot).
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

enum class SchedWatchdogHardAction : uint8_t { Record, Panic, Reset };

struct SchedWatchdogStatus {
    bool enabled;
    uint32_t thresholdMs;
    uint64_t events, nmiSent, nmiCaptured, nmiFailed;
    uint32_t hardMs;                 // 0: no hard-stall escalation
    SchedWatchdogHardAction hardAction;
    bool recordEnabled;              // periodic RAM record (stall_record.h)
    uint64_t recordsWritten, recordsSkipped;
};

// Layout of a stall record payload (stall_record.h): one summary, then
// `ringSize` raw events, then `cpuCount` CPU entries, then serial tail bytes.
struct SchedWatchdogRecordSummary {
    uint16_t eventBytes, cpuBytes;   // layout check for the reader
    uint32_t cpuCount, ringSize;
    uint32_t thresholdMs, hardMs;
    uint32_t triggerCpu, stuckCpu;   // ~0u when not applicable
    uint32_t serialBytes, haltedCount;
    uint8_t readyLockBusy, allProcLockBusy, enabled, hardAction;
    uint64_t events, nmiSent, nmiCaptured, nmiFailed;
    uint64_t nowNs, uptimeMs, serialTotal;
    char build[24];
};
struct SchedWatchdogRecordCpu {
    uint64_t progressNs, lastTickNs, tickRip;
    uint64_t haltRip, haltRsp;       // NMI capture during a hard stall (halted=1)
    uint32_t pid;
    uint8_t idle, halted, online, frames;
    char comm[schedwd::CommBytes];
    uint64_t trace[schedwd::MaxFrames];
};

void SchedWatchdogTick(uint64_t interruptedRip, uint64_t interruptedCs);  // LAPIC timer, every CPU
void SchedWatchdogProgress();            // task switch on this CPU (IF=0)
void SchedWatchdogIdle(bool entering);   // idle loop around the idle wait
void SchedWatchdogControl(int mode, bool reset);  // -1 unchanged, 0 off, 1 on
bool SchedWatchdogSetThresholdMs(uint32_t ms);
SchedWatchdogStatus SchedWatchdogReadStatus();
bool SchedWatchdogSetHard(uint32_t ms, SchedWatchdogHardAction action);  // ms 0: off
void SchedWatchdogSetRecord(bool enabled);
// Late boot: turn the watchdog on at the default threshold and start the
// periodic RAM record. Also runs the QEMU-only fw_cfg self-test.
void SchedWatchdogBootStart();
// Diagnostic: hold this CPU with interrupts off for `ms` (bounded).
void SchedWatchdogTestStall(uint32_t ms);
// Write a record now (bridge `sched watchdog record now`). False if busy/unavailable.
bool SchedWatchdogRecordNow();
// Text summary of the previous boot's record for lastlog; returns bytes written.
uint32_t SchedWatchdogFormatPrevious(char* out, uint32_t capacity);
// The serial tail carried by the previous boot's RAM record (not NUL-terminated).
bool SchedWatchdogPreviousSerial(const char*& text, uint32_t& bytes);
// Copy the event with this 1-based sequence if it is still in the ring.
bool SchedWatchdogRead(uint64_t sequence, SchedWatchdogEvent& out);

} // namespace brook

extern "C" uint8_t g_schedWatchdogNmiActive;
extern "C" void SchedWatchdogNmi(uint64_t cpu, const uint64_t* frame, uint64_t rbp);
