#pragma once
// Pure CPU-selection and sched_yield decisions for the scheduler (int30p).
//
// Brook keeps one global ready queue under g_readyLock, so "placing" a task
// means choosing which idle CPU to kick: that CPU's dispatch takes the queue
// head. These helpers make the choice from lock-free masks and are shared by
// the kernel and the host tests (no kernel dependencies).
#include <stdint.h>

namespace brook {

static constexpr uint32_t SchedCpuSelectMax = 64;

inline uint32_t SchedPopCount(uint64_t mask) { return static_cast<uint32_t>(__builtin_popcountll(mask)); }

// SMT topology: core[cpu] identifies the physical core; SMT siblings share it.
struct SchedCpuTopology {
    uint32_t count = 0;
    uint16_t core[SchedCpuSelectMax]{};

    uint64_t All() const { return count >= 64 ? ~uint64_t{0} : (uint64_t{1} << count) - 1; }
    uint64_t Siblings(uint32_t cpu) const {
        uint64_t mask = 0;
        if (cpu >= count) return 0;
        for (uint32_t i = 0; i < count; ++i)
            if (core[i] == core[cpu]) mask |= uint64_t{1} << i;
        return mask;
    }
    // Every SMT thread of cpu's core is in `idle`.
    bool CoreIdle(uint32_t cpu, uint64_t idle) const {
        const uint64_t siblings = Siblings(cpu);
        return siblings && (siblings & idle) == siblings;
    }
};

// Build the topology from x2APIC/xAPIC ids: SMT siblings differ only in the
// low `smtShift` bits (CPUID leaf 0Bh, level 0). smtShift 0 = no SMT.
inline void SchedTopologyFromApicIds(SchedCpuTopology& topology, const uint32_t* apicIds,
                                     uint32_t count, uint32_t smtShift)
{
    topology.count = count > SchedCpuSelectMax ? SchedCpuSelectMax : count;
    for (uint32_t i = 0; i < topology.count; ++i)
        topology.core[i] = static_cast<uint16_t>(smtShift < 32 ? apicIds[i] >> smtShift : 0);
}

// Scan `candidates` starting after `start` (wrapping), returning the first
// CPU or -1. Rotating the start spreads wakeups instead of always filling
// CPU 0 first (the int30o profile showed BG3 packed onto CPUs 0-2).
inline int SchedScanFrom(uint64_t candidates, int start, uint32_t count)
{
    if (!candidates || !count) return -1;
    const uint32_t first = start < 0 ? 0 : (static_cast<uint32_t>(start) + 1) % count;
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t cpu = (first + k) % count;
        if (candidates & (uint64_t{1} << cpu)) return static_cast<int>(cpu);
    }
    return -1;
}

// Choose an idle CPU for a task that just became runnable (wake, requeue,
// yield hand-off). Linux select_idle_sibling order, single LLC:
//   1. prev (the task's last CPU) if idle and its whole core is idle (warm cache, no SMT contention);
//   2. a fully idle physical core, scanning from prev to spread load;
//   3. prev if idle (shares its core with a busy sibling);
//   4. any idle CPU.
// `avoid` CPUs (the BSP, which runs timer housekeeping, and CPUs already
// kicked) are used only when nothing else qualifies. `self` is never chosen.
enum class SchedIdlePick : uint8_t { None, PrevCore, IdleCore, PrevThread, AnyIdle };
inline int SchedSelectIdleCpu(const SchedCpuTopology& topology, uint64_t idle, uint64_t allowed,
                              int prev, int self, uint64_t avoid = 0, SchedIdlePick* why = nullptr,
                              bool* avoided = nullptr)
{
    if (why) *why = SchedIdlePick::None;
    if (avoided) *avoided = false;
    uint64_t usable = idle & allowed & topology.All();
    if (self >= 0 && self < 64) usable &= ~(uint64_t{1} << self);
    if (!usable) return -1;
    const uint64_t passes[2] = {usable & ~avoid, usable};
    for (unsigned pass = 0; pass < 2; ++pass) {
        const uint64_t candidates = passes[pass];
        if (!candidates) continue;
        if (avoided) *avoided = pass == 1;
        auto pick = [why](int cpu, SchedIdlePick reason) { if (why) *why = reason; return cpu; };
        const bool prevOk = prev >= 0 && static_cast<uint32_t>(prev) < topology.count &&
                            (candidates & (uint64_t{1} << prev));
        if (prevOk && topology.CoreIdle(static_cast<uint32_t>(prev), idle)) return pick(prev, SchedIdlePick::PrevCore);
        uint64_t fullCores = 0;
        for (uint64_t bits = candidates; bits; bits &= bits - 1) {
            const uint32_t cpu = static_cast<uint32_t>(__builtin_ctzll(bits));
            if (topology.CoreIdle(cpu, idle)) fullCores |= uint64_t{1} << cpu;
        }
        const int core = SchedScanFrom(fullCores, prev, topology.count);
        if (core >= 0) return pick(core, SchedIdlePick::IdleCore);
        if (prevOk) return pick(prev, SchedIdlePick::PrevThread);
        const int any = SchedScanFrom(candidates, prev, topology.count);
        if (any >= 0) return pick(any, SchedIdlePick::AnyIdle);
    }
    return -1;
}

// sched_yield with a ready peer of equal or higher rank.
enum class SchedYieldAction : uint8_t {
    Return, // nothing to yield to: return at once, keep the CPU and the slice
    Kick,   // every queued task has an idle CPU coming for it: wake one, keep running here
    Switch, // the peer can only run here (or no idle CPU is free): rotate to the tail
};

// queued: ready-queue length; idleOthers: idle CPUs other than this one that
// may run the peer; peerPinnedHere: the best peer can run only on this CPU.
inline SchedYieldAction SchedYieldDecide(bool peerCandidate, bool peerPinnedHere,
                                         uint32_t queued, uint32_t idleOthers)
{
    if (!peerCandidate) return SchedYieldAction::Return;
    if (peerPinnedHere) return SchedYieldAction::Switch;
    if (idleOthers && queued <= idleOthers) return SchedYieldAction::Kick;
    return SchedYieldAction::Switch;
}

// How many further idle CPUs to kick so that `queued` tasks each have one,
// given `inFlight` kicks already sent and not yet taken.
inline uint32_t SchedKicksNeeded(uint32_t queued, uint32_t inFlight, uint32_t idleUnkicked)
{
    if (queued <= inFlight) return 0;
    const uint32_t need = queued - inFlight;
    return need < idleUnkicked ? need : idleUnkicked;
}

// Read-mostly toggles (boot features sched-yield-fast / sched-wake-idle,
// runtime `sched yield-fast|wake-idle on|off`).
struct SchedYieldCounters {
    uint64_t fastEmpty = 0;   // returned without the ready lock (queue empty)
    uint64_t noPeer = 0;      // locked, no eligible peer of equal or higher rank
    uint64_t kicked = 0;      // peer left to an idle CPU, caller kept running
    uint64_t switched = 0;    // rotated to the tail
    uint64_t legacy = 0;      // sched-yield-fast off
};
struct SchedWakeCounters {
    uint64_t prevCore = 0, idleCore = 0, prevThread = 0, anyIdle = 0, none = 0, avoided = 0;
    uint64_t inFlight = 0;    // no new IPI: enough kicks already pending
    uint64_t requeueKicks = 0;
};

} // namespace brook
