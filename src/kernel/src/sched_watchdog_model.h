#pragma once
// Scheduling-progress watchdog: pure decision logic (host tested).
//
// Each CPU stamps "progress" when it switches tasks, takes a timer tick
// while idle or in user mode, or enters/leaves idle. Other CPUs' timer ticks
// look for a CPU whose last progress is older than the threshold: that CPU
// has run kernel code (possibly with interrupts off) without scheduling.
// One event is recorded per episode, keyed by the stale progress stamp.
#include <stdint.h>

namespace brook::schedwd {

inline constexpr uint32_t RingSize = 64;                 // recorded events (power of two)
inline constexpr uint32_t MaxFrames = 12;                // RBP-chain return addresses per event
inline constexpr uint32_t CommBytes = 16;
inline constexpr uint64_t NsPerMs = 1000000ull;
inline constexpr uint32_t DefaultThresholdMs = 100;
inline constexpr uint32_t MinThresholdMs = 1;
inline constexpr uint32_t MaxThresholdMs = 60000;
// Detection scans other CPUs at most this often per detecting CPU.
inline constexpr uint64_t ScanIntervalNs = 5 * NsPerMs;
inline constexpr uint64_t KernelHalf = 0xffff800000000000ull;
static_assert((RingSize & (RingSize - 1)) == 0, "ring index wraps by mask");

// A CPU stalls when it is not idle, has a progress stamp, has gone longer than
// the threshold without progress, and this episode was not already recorded.
inline constexpr bool IsNewStall(uint64_t nowNs, uint64_t progressNs, bool idle,
                                 uint64_t reportedProgressNs, uint64_t thresholdNs)
{
    return progressNs != 0 && !idle && nowNs > progressNs &&
        nowNs - progressNs > thresholdNs && reportedProgressNs != progressNs;
}

// Timer tick progress: a tick that interrupted user mode or the idle task
// proves this CPU is not stuck in the kernel.
inline constexpr bool TickIsProgress(uint64_t interruptedRip, uint64_t interruptedCs, bool idleTask)
{
    return idleTask || (interruptedCs & 3) == 3 || interruptedRip < KernelHalf;
}

inline constexpr uint32_t RingSlot(uint64_t sequence) { return uint32_t(sequence & (RingSize - 1)); }

// Decimal milliseconds, 1..60000, digits only.
inline bool ParseThresholdMs(const char* text, uint32_t* ms)
{
    if (!text || !*text) return false;
    uint64_t value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        value = value * 10 + uint64_t(*text - '0');
        if (value > MaxThresholdMs) return false;
    }
    if (value < MinThresholdMs) return false;
    *ms = uint32_t(value);
    return true;
}

} // namespace brook::schedwd
