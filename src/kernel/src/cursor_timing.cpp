// SPDX-License-Identifier: MIT
#include "cursor_timing.h"

#include "kernel_constinit.h"
#include "kprintf.h"
#include "smp.h"
#include "spinlock.h"
#include "tsc_clock.h"

using namespace brook;

namespace {
struct alignas(64) CpuTiming {
    IrqSpinLock lock;
    CursorTimingWindows windows;
    uint64_t drops;
};

BROOK_CONSTINIT CpuTiming cpuTiming[MAX_CPUS]{};
uint32_t control; // Low bit enables sampling; upper bits distinguish sessions.

template<class Add>
void Record(uint32_t generation, Add add)
{
    // Stay on this CPU while touching its bank. A status reader can delay
    // measurement, but never makes a HID writer wait in the IRQ path.
    uint64_t irq;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    const unsigned cpu = SmpCurrentCpuIndex();
    if (cpu < MAX_CPUS) {
        auto& state = cpuTiming[cpu];
        uint64_t saved;
        if (IrqSpinLockTryAcquire(&state.lock, &saved)) {
            uint64_t ns;
            if (generation == CursorTimingMode() && ReadStableElapsedClockNs(&ns))
                add(state.windows.bank(generation, ns / CursorTimingWindowNs), ns, cpu);
            IrqSpinLockRelease(&state.lock, saved);
        } else {
            __atomic_fetch_add(&state.drops, 1, __ATOMIC_RELAXED);
        }
    }
    if (irq & 0x200) __asm__ volatile("sti" ::: "memory");
}
}

uint32_t CursorTimingMode()
{
    const auto value = __atomic_load_n(&control, __ATOMIC_RELAXED);
    return value & 1 ? value : 0;
}

bool CursorTimingSet(bool on)
{
    uint64_t ns;
    if (on && !ReadStableElapsedClockNs(&ns)) return false;
    auto old = __atomic_load_n(&control, __ATOMIC_RELAXED);
    while (bool(old & 1) != on) {
        const uint32_t next = ((old & ~1u) + 2) | unsigned(on);
        if (__atomic_compare_exchange_n(&control, &old, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    return true;
}

void CursorTimingHidReport(CursorReportStamp* previous, CursorReportStamp* stamp)
{
    const auto generation = CursorTimingMode();
    if (!generation) return;
    const auto prior = *previous;
    *previous = {};
    Record(generation, [&](CursorTimingWindow& window, uint64_t ns, unsigned cpu) {
        ++window.reports;
        if (prior.generation == generation && prior.ns <= ns)
            window.gap.add(ns - prior.ns);
        *stamp = *previous = CursorReportStamp{ns, generation, cpu};
    });
}

void CursorTimingDrain(uint32_t generation, unsigned controller, unsigned events, unsigned storageEvents)
{
    if (!generation || controller >= CursorTimingControllers || !events) return;
    Record(generation, [&](CursorTimingWindow& window, uint64_t, unsigned) {
        auto& row = window.drain[controller];
        ++row.drains;
        row.events += events;
        row.storageEvents += storageEvents;
        if (events > row.peak) row.peak = events;
    });
}

void CursorTimingDelivered(const CursorMotionBatch& batch, bool visibleAndCopied)
{
    if (!batch.motions) return;
    Record(batch.first.generation, [&](CursorTimingWindow& window, uint64_t ns, unsigned) {
        if (!visibleAndCopied || ns < batch.last.ns) {
            window.undisplayedMotions += batch.motions;
            return;
        }
        window.deliveredMotions += batch.motions;
        window.sourceCpus |= batch.sourceCpus;
        const uint64_t oldestAge = ns - batch.first.ns;
        if (oldestAge > CursorTimingStallNs) {
            if (!window.stalledBatches) window.firstStallNs = batch.first.ns;
            ++window.stalledBatches;
        }
        window.oldest.add(oldestAge);
        window.newest.add(ns - batch.last.ns);
    });
}

bool CursorTimingRead(unsigned cpu, bool previous, CursorTimingWindow& out, uint64_t& drops)
{
    const auto generation = CursorTimingMode();
    uint64_t ns;
    if (!generation || cpu >= SmpGetCpuCount() || cpu >= MAX_CPUS ||
        !ReadStableElapsedClockNs(&ns)) return false;
    const auto index = ns / CursorTimingWindowNs;
    if (previous && !index) return false;
    const auto wanted = index - unsigned(previous);
    auto& state = cpuTiming[cpu];
    const auto saved = IrqSpinLockAcquire(&state.lock);
    const auto& bank = state.windows.banks[wanted % 2];
    out = {};
    out.index = wanted;
    out.generation = generation;
    if (bank.index == wanted && bank.generation == generation) out = bank;
    drops = __atomic_load_n(&state.drops, __ATOMIC_RELAXED);
    IrqSpinLockRelease(&state.lock, saved);
    return generation == CursorTimingMode();
}


CursorStallStart CursorTimingBeginStall()
{
    CursorStallStart start{};
    start.generation = CursorTimingMode();
    if (start.generation && !ReadStableElapsedClockNs(&start.ns)) return {};
    return start;
}

bool CursorTimingTakeMarker(uint64_t& last, uint64_t now)
{
    uint64_t prior = __atomic_load_n(&last, __ATOMIC_RELAXED);
    return (!prior || (now > prior && now - prior >= CursorTimingWindowNs)) &&
           __atomic_compare_exchange_n(&last, &prior, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void CursorTimingEndStall(CursorStallStart start, CursorStallStage stage,
                          int head, uint64_t token, int64_t result)
{
    uint64_t now;
    if (!start.generation || start.generation != CursorTimingMode() ||
        !ReadStableElapsedClockNs(&now) || now <= start.ns ||
        now - start.ns <= CursorTimingStallNs) return;

    // Two present heads, one fallback bucket and one desktop-wide chrome
    // bucket. Limit repeated events to one marker per source per five seconds.
    constexpr int Heads = 2;
    static uint64_t last[Heads + 2]{};
    const bool chrome = stage == CursorStallStage::ChromeCapture;
    auto& slot = last[chrome ? Heads + 1 : head >= 0 && head < Heads ? head : Heads];
    if (!CursorTimingTakeMarker(slot, now)) return;
    KPrintf("desktop-stall: stage=%s head=%d generation=%u token=%lu since_ns=%lu elapsed_ns=%lu result=%ld\n",
            chrome ? "chrome_capture" : "present_handoff", head, start.generation,
            token, start.ns, now - start.ns, result);
}
