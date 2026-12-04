#pragma once

#include <stdint.h>
#include "timer_wakeup_timing.h"

// APIC subsystem — Local APIC init, PIC disable, LAPIC timer.
//
// Sequence:
//   1. PIC disabled (8259 masked): legacy IRQs no longer fire.
//   2. LAPIC enabled via IA32_APIC_BASE MSR (or MMIO-mapped base from MADT).
//   3. LAPIC timer calibrated against PIT channel 2 (~10ms window).
//   4. LAPIC timer set to periodic mode, vector 32 (IRQ0 equivalent).
//
// All LAPIC MMIO access goes through a virtual mapping set up during ApicInit().
// Must be called after VmmInit(), HeapInit(), PmmEnableTracking(), AcpiInit().

namespace brook {

// LAPIC register offsets (byte offsets from LAPIC base).
namespace LapicReg {
    static constexpr uint32_t ID             = 0x020;
    static constexpr uint32_t VERSION        = 0x030;
    static constexpr uint32_t TPR            = 0x080;  // Task Priority
    static constexpr uint32_t EOI            = 0x0B0;  // End of Interrupt
    static constexpr uint32_t SVR            = 0x0F0;  // Spurious Interrupt Vector
    static constexpr uint32_t ICR_LO         = 0x300;  // Interrupt Command (low)
    static constexpr uint32_t ICR_HI         = 0x310;  // Interrupt Command (high)
    static constexpr uint32_t LVT_PERF       = 0x340;
    static constexpr uint32_t LVT_TIMER      = 0x320;  // LVT Timer entry
    static constexpr uint32_t TIMER_INIT_CNT = 0x380;  // Timer Initial Count
    static constexpr uint32_t TIMER_CUR_CNT  = 0x390;  // Timer Current Count
    static constexpr uint32_t TIMER_DIVIDE   = 0x3E0;  // Timer Divide Config
}  // namespace LapicReg

// SVR bit: LAPIC software enable.
static constexpr uint32_t LAPIC_SVR_ENABLE       = (1u << 8);
// SVR spurious vector (bottom byte).
static constexpr uint32_t LAPIC_SPURIOUS_VECTOR  = 0xFF;

// LVT Timer mode bits.
static constexpr uint32_t LAPIC_TIMER_PERIODIC   = (1u << 17);
static constexpr uint32_t LAPIC_TIMER_MASKED      = (1u << 16);

// LAPIC timer IRQ vector.
static constexpr uint8_t  LAPIC_TIMER_VECTOR     = 32;

// Initialise the APIC subsystem.
// localApicPhysical: physical address from AcpiGetMadt().localApicPhysical.
// Returns false if the LAPIC is absent or init fails.
bool ApicInit(uint64_t localApicPhysical);

// Optional local LAPIC one-shot multiplexing with the periodic scheduler tick.
bool ApicEnableHighresDeadlines();
bool ApicHighresDeadlinesEnabled();
bool ApicReadHighresLocalClock(uint64_t& now);
void ApicAdvanceHighresDeadline(uint64_t deadline);
#if defined(BROOK_HIGHRES_TRANSIENT)
enum class HighresModeResult : uint8_t { Accepted, Busy, Unavailable, Stale };
struct HighresModeStatus {
    uint64_t epoch;
    bool requested;
    uint32_t participants;
    uint32_t periodic;
    uint32_t oneShot;
    uint32_t pending;
    uint32_t clockFallback;
    bool canEnable;
    bool canDisable;
};
HighresModeStatus ApicHighresModeStatus();
HighresModeResult ApicRequestHighresModeLocked(bool on, const uint64_t* expectedEpoch,
                                             uint64_t* admittedEpoch);
#endif


// Send End-of-Interrupt to the LAPIC.  Must be called at the end of every
// LAPIC-sourced interrupt handler.
extern "C" void ApicSendEoi();

// Read the LAPIC ID of the current CPU.
extern "C" uint8_t ApicGetId();

// Return the calibrated LAPIC timer ticks per millisecond.
// Valid only after ApicInit().
uint32_t ApicGetTimerTicksPerMs();
// Boot CPU TSC rate (median of the LAPIC calibration PIT windows), 0 if unknown.
uint32_t ApicGetTscKhz();
uint8_t ApicWatchdogMaxLvt();
uint32_t ApicWatchdogLvt();
void ApicSetWatchdogLvt(uint32_t value);

// Adjust LAPIC periodic timer rate. `observedTicksPerSec` is ISR increments
// observed in the last real wall-clock second (measured against CMOS RTC).
// Expected is 1000. Called from RTC recalibration path.
void ApicAdjustTimerRate(uint32_t observedTicksPerSec);

// Return the virtual base address used to access LAPIC registers.
uint64_t ApicGetLapicVirtBase();

// ---------------------------------------------------------------------------
// I/O APIC
// ---------------------------------------------------------------------------

// Map the I/O APIC MMIO and store internal state.
// Must be called before IoApicUnmaskIrq/IoApicMaskIrq.
bool IoApicInit(uint64_t ioApicPhysical, uint32_t gsiBase);

// Select an opt-in boot trigger override before first unmask through this API.
// Caller starts from IoApicInit's masked table; direct hardware writers are outside this policy.
// Polarity is unchanged; this is a routed pin, not a PCI nominal IRQ lookup.
bool IoApicSelectBootLevelPin(uint8_t pin);
// Resolve a GSI on the boot I/O APIC without changing routing policy.
bool IoApicResolvePin(uint32_t gsi,uint8_t& pin);
// Translate an ACPI GSI into this I/O APIC's registration pin and stage its
// level/polarity before the first handler unmasks it. Performs no MMIO.
bool IoApicSelectBootLevelGsi(uint32_t gsi,bool activeLow,uint8_t& pin);

// Program an I/O APIC redirection table entry to deliver irq at vector.
// Defaults remain edge/high from init; boot trigger selection persists.
// First unmask targets this BSP; subsequent unmask preserves destination.
// irq is the ISA IRQ number (0-based from GSI base).
extern "C" void IoApicUnmaskIrq(uint8_t irq, uint8_t vector);

// Mask (disable) an I/O APIC IRQ line.
void IoApicMaskIrq(uint8_t irq);

// Start the LAPIC timer on the calling AP. Uses the BSP's calibrated
// ticks-per-ms value. Must be called after the AP has enabled its LAPIC.
void ApicInitTimerOnAp();

// Monotonic elapsed milliseconds. Stable KVM pvclock is selected after its
// initialization, the invariant TSC on admitted bare metal (TscClockSelect);
// otherwise this is an approximate delivered-IRQ clock.
uint64_t ApicTickCount();
uint64_t ApicReadVmwareElapsedNs();
// Diagnostic raw BSP timer interrupt count. Unlike ApicTickCount this never
// switches to a paravirtual or VMware elapsed clock and can undercount stalls.
uint64_t ApicRawBspIrqCount();

// BSP only. Preserve the existing origin when selecting stable elapsed time.
// A BSP timer interrupt retries if the initial elapsed-source sample is unavailable.
bool ApicInitElapsedClock();
// TscClockSelect only, interrupts disabled: elapsed ms follow the TSC clock.
void ApicSelectTscElapsedClock();
// The five per-window TSC rates from the boot LAPIC/PIT calibration.
void ApicGetTscKhzSamples(uint32_t (&samples)[5]);

struct ApicClockSnapshot {
    bool pvclock;
    bool vmwareTsc;
    bool nativeTsc;
    uint64_t elapsedMs;
    uint64_t rawBspIrqs;
    uint64_t originNs;
    uint64_t originMs;
    uint64_t rejectedSamples;
    uint64_t rateAdjustments;
    uint32_t timerTicksPerMs;
    uint32_t initialTimerTicksPerMs;
    uint64_t originTsc;
    uint32_t tscKhz;
};
ApicClockSnapshot ApicGetClockSnapshot();

// Send an NMI to a specific CPU by LAPIC ID.
void ApicSendNmi(uint8_t targetApicId);
// Panic path: refuse an unavailable/busy LAPIC rather than waiting forever.
bool ApicSendNmiBounded(uint8_t targetApicId);

// Broadcast NMI to all CPUs except self (for panic halt).
void ApicBroadcastNmi();

// Reschedule IPI vector — a fixed-delivery IPI used to kick idle CPUs into
// running the scheduler immediately rather than waiting for the next LAPIC
// timer tick.
static constexpr uint8_t LAPIC_RESCHED_VECTOR = 0xFE;

// Send a reschedule IPI to the specified CPU (by LAPIC ID).
void ApicSendRescheduleIpi(uint8_t targetApicId);
#ifdef BROOK_REGISTER_TEST_HOOKS
bool ApicTestTryRescheduleIpi(uint8_t targetApicId);
#endif

// Register the reschedule IPI handler in the IDT. Called once during init.
void ApicInitReschedIpi();

// ---------------------------------------------------------------------------
// TLB Shootdown
// ---------------------------------------------------------------------------

// TLB shootdown IPI vector — sent to remote CPUs to invalidate stale TLB
// entries after PTE modifications (unmap, COW, mprotect, exec).
static constexpr uint8_t TLB_SHOOTDOWN_VECTOR = 0xFC;

// Register the TLB shootdown IPI handler in the IDT. Called once during init.
void ApicInitTlbShootdown();

// Invalidate a single page on remote CPUs whose bits are set in cpuMask
// (typically proc->tlbCpuMask). Does a local invlpg first, then sends IPIs.
// Pass ~0ULL to target all online CPUs (e.g. kernel address space).
void TlbShootdown(uint64_t targetCr3, uint64_t virtualAddr, uint64_t cpuMask);

// Full TLB flush (CR3 reload) on remote CPUs whose bits are set in cpuMask.
// Used after bulk PTE changes (exec, fork PTE downgrade).
void TlbShootdownFull(uint64_t targetCr3, uint64_t cpuMask);
// A user context switched away from this root already flushed it. Address
// zero requests a full flush, otherwise invalidate the given user page.
void TlbShootdownUser(uint64_t targetCr3, uint64_t address, uint64_t cpuMask);

// Synchronous full memory barriers, stronger than process-private scope.
// No caller locks; IF must be enabled. False means acknowledgement timed out.
bool ApicMemoryBarrierAllCpus();

// BRO-179: unconditional full-TLB-flush barrier across ALL online CPUs (incl.
// idle), with positive acknowledgement and NO forgiveness (panics on timeout).
// The PMM quarantine drain calls this before releasing freed frames so no CPU
// can hold a stale 4KiB translation for a frame about to be reissued. MUST be
// called with IF=1 and no IrqSpinLock held (it busy-waits for remote ACKs).
void TlbFlushAllCpusBarrier();

// Run TLB shootdown self-test (call after SMP is fully online).
// Returns true if all tests pass, false on failure.
bool TlbShootdownSelfTest();

} // namespace brook
