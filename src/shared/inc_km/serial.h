#pragma once
#include <stdint.h>

namespace brook {

// All functions have C linkage so driver modules can call them
// by unmangled name via the kernel symbol table (KsymLookup).

extern "C" void SerialInit();
extern "C" void SerialPutChar(char c);
extern "C" void SerialPuts(const char* str);
// Nonblocking with respect to the serial lock and bounded on a stuck UART.
void SerialPanicBegin();
void SerialPanicPutChar(char c);
void SerialPanicPuts(const char* str);
// Exception-handler output. Outside a declared panic the byte is only appended
// to the serial tail (never waits for the UART once deferred output is on, and
// takes no lock); during a panic it takes the polled panic path. See
// fault_output.h.
void SerialFaultPutChar(char c);
// Keep appending to the serial tail after a declared panic (see serial.cpp).
void SerialTailKeepAfterPanic();
// True once a CPU-local fatal path kept the tail: callers that would take the
// serial ticket lock (KPrintf, KPuts) append to the tail unlocked instead, so a
// lock held by the halted CPU cannot wedge the survivors with interrupts off.
bool SerialTailOnlyAfterPanic();
bool SerialPanicInProgress();
// Minimal printf-like: supports %s %d %u %x %lu %lx %ld %p %c %%
extern "C" void SerialPrintf(const char* fmt, ...);
extern "C" void SerialVPrintf(const char* fmt, __builtin_va_list args);

// Every byte accepted by SerialPutChar is also kept in a 64 KiB in-memory
// tail, so machines without a usable UART (the Dell) still retain recent
// serial diagnostics for the last-log record. Lock-free; a snapshot taken
// while writers lap it may contain a few torn bytes near the oldest end.
uint64_t SerialTailTotal();
#ifdef __BROOK_KERNEL__
void SerialDeferredEnable();
void SerialDeferredDrain(); // bounded, nonblocking; boot CPU timer
bool SerialDeferredPendingThrough(uint64_t tailPosition);
// Drain the captured serial tail up to the hardware TX shifter, bounded
// even when the BSP timer cannot run. Shares the timer's exclusive UART owner.
bool SerialWaitForPowerOff();
#endif
// Copy up to capacity newest bytes, oldest first, starting after the first
// newline in the window when one exists. Returns bytes copied (no NUL).
uint32_t SerialTailSnapshot(char* out, uint32_t capacity);

// Lock/unlock for callers that want to do atomic multi-call sequences
// (e.g. KPrintf serialises serial + TTY output together).
void SerialLock();
void SerialUnlock();

// BRO-179 stress-test toggle: when true, high-frequency hot-path SerialPrintf
// callers (TLB-shootdown forgiveness, per-execve PROFILE, compositor stats)
// skip their output. Serial is ~11KB/s and these per-operation logs throttle
// SMP throughput to serial speed; silencing them is required to drive the
// 64-CPU quarantine stress test at real speed. Set in PmmInit (co-located with
// the other stress toggles). Default false = normal verbose behaviour.
extern volatile bool g_hotLogQuiet;

} // namespace brook

// Debug-only logging — compiles to nothing in Release builds.
#ifdef NDEBUG
#define DbgPrintf(...) ((void)0)
#else
#define DbgPrintf(...) brook::SerialPrintf(__VA_ARGS__)
#endif
