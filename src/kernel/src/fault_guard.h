#pragma once
// Fault guard: triple-fault hardening and breadcrumbs (fault_guard_model.h
// has the why and the pure logic).
//
// Everything here is diagnostic plus fail-loud: a check that finds a state
// that would end in a triple fault logs it, asks lastlog for a durable record
// and only then panics. Default on; `faultguard off` (bridge) turns the CR3
// guard and the periodic check off for this boot, breadcrumbs stay on.
#include <stdint.h>
#include "fault_guard_model.h"

namespace brook {

struct Process;

// Late boot (after the scheduler and lastlog start): take the kernel-half
// snapshot, arm the checks and run the QEMU-only fw_cfg self-test
// (opt/brook/fault-guard-test = df|mc|cr3|free|idt|stress).
void FaultGuardBootStart();

// Context switch, IF=0, before the CPU's tracked CR3 is updated: records an
// address-space change and refuses a root that would fault on load.
// `from` may be null (first dispatch). `exiting`: `from` never runs again.
void FaultGuardBeforeLoad(uint32_t cpu, const Process* from, const Process* to, bool exiting);

// A user page-table root is about to be freed (VmmDestroyUserPageTable).
void FaultGuardRootFree(uint64_t root);

// exec dropped the old image's root for the kernel root on this CPU.
void FaultGuardExecRoot(uint32_t cpu, uint32_t pid, uint64_t oldRoot);

// LAPIC timer, every CPU (IF=0). Rate-limited to once a second per CPU plus
// one global pass a second.
void FaultGuardTick(uint32_t cpu);

// Interrupt and fault safe; `clock` false skips the elapsed-clock read (the
// #DF/#MC paths, which must not depend on GS).
void FaultGuardCrumb(uint32_t cpu, faultguard::Crumb kind, uint32_t pid, uint32_t otherPid,
                     uint64_t a, uint64_t b, bool clock = true);

// Lock-free text of the newest `perCpu` breadcrumbs of every CPU (fatal paths).
void FaultGuardDumpCrumbs(void (*put)(const char*), uint32_t perCpu);

// The lastlog section: status counters and the newest breadcrumbs.
uint32_t FaultGuardFormat(char* out, uint32_t capacity);

// Log `what`, wait (bounded) for lastlog to persist it, then panic.
[[noreturn]] void FaultGuardFatal(const char* what);

// Bridge: "faultguard status|on|off". False when not a faultguard command.
bool FaultGuardHandleCommand(const char* cmd);

// The #MC handler (idt.cpp) on IST3. Returns when the CPU may continue.
struct InterruptFrameView { uint64_t ip, cs, flags, sp, ss; };
void FaultGuardMachineCheck(const InterruptFrameView& frame, void (*put)(const char*), void (*hex)(uint64_t));

// IST CPU index from an address on one of the #DF or #MC stacks (~0u if none).
uint32_t FaultGuardCpuFromIstAddress(uint64_t address);

} // namespace brook
