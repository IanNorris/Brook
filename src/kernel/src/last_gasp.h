#pragma once
// Last-gasp breadcrumbs in reset-surviving RAM (last_gasp_model.h has the why
// and the layout). Every writer is lock-free, uses only non-temporal stores
// and is safe from NMI, #DF and #MC context. Calls before the region is armed,
// or for a CPU index past lastgasp::MaxCpus, are no-ops.
#include <stdint.h>
#include "last_gasp_model.h"

namespace brook {

// After VmmInit (direct map up), before anything else writes high memory:
// copy out and judge the previous boot's region, print the "lastgasp:" boot
// report, then arm the region for this boot.
void LastGaspBootLoad();
// Late boot (elapsed clock selected): record the TSC rate for the report.
void LastGaspLateBoot();

// LAPIC timer, every CPU: heartbeat, interrupted RIP/RSP/CS, current task and
// its syscall state (from the per-task fields syscall entry already writes).
void LastGaspTick(uint32_t cpu, uint64_t rip, uint64_t cs, uint64_t rsp);
// Syscall entry (only when `lastgasp syscalls on`; off by default).
void LastGaspSyscall(uint32_t cpu, uint64_t nr, uint32_t tid, uint32_t tgid);
extern "C" uint8_t g_lastGaspSyscalls;
// An exception or NMI reached a handler.
void LastGaspVector(uint32_t cpu, uint32_t vector, uint32_t errorCode, uint64_t rip);
void LastGaspNmi(uint32_t cpu, uint64_t rip);
// #DF / #MC / nested exception: first thing the handler does.
void LastGaspFatal(uint32_t cpu, uint32_t vector, uint64_t rip, uint64_t rsp, uint64_t cr2);
// This CPU's index for the calls above, safe on any exception path: ~0u
// (a no-op index) before the region is armed, 0 until SMP is up (BSP only),
// then the GS-relative index when GS holds a kernel base (else ~0u).
uint32_t LastGaspCpu();
// One event into this CPU's ring.
void LastGaspEvent(uint32_t cpu, lastgasp::Event kind, uint32_t pid, uint32_t otherPid, uint64_t a, uint64_t b);
// Deliberate end of this boot (reset, power-off, panic): written before the
// reset write so the next boot can tell it from a silent reset.
void LastGaspSetState(lastgasp::State state, uint32_t detail = 0);

// The lastlog section: this boot's per-CPU state and newest events, plus the
// previous boot's report.
uint32_t LastGaspFormat(char* out, uint32_t capacity, bool withPrevious = true);
// How the previous boot ended per its RAM region (Unknown if it did not survive).
lastgasp::ResetClass LastGaspPreviousClass();
// Bridge: "lastgasp status|previous|syscalls on|syscalls off|test-state".
bool LastGaspHandleCommand(const char* cmd);

} // namespace brook
