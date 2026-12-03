#pragma once

#include <stdint.h>

namespace brook {

enum class WaitFamily : uint8_t { Sleep, Futex, Poll, Epoll, Count };
enum class WaitBucket : uint8_t {
    Unknown, Zero, Under100Us, Under500Us, Under1Ms, Under2Ms,
    Under10Ms, Under100Ms, Long, Indefinite, Count
};
enum class WaitOutcome : uint8_t { Expired, Woken, Interrupted, Immediate, Error, Count };
enum class WaitScope : uint8_t { All, Process, Thread };

inline constexpr unsigned WaitFamilies = static_cast<unsigned>(WaitFamily::Count);
inline constexpr unsigned WaitBuckets = static_cast<unsigned>(WaitBucket::Count);
inline constexpr unsigned WaitOutcomes = static_cast<unsigned>(WaitOutcome::Count);

struct WaitStatsIdentity {
    uint16_t tid = 0;
    uint16_t tgid = 0;
    uint64_t incarnation = 0;
    uint64_t groupIncarnation = 0;
};

struct WaitStatsFilter {
    WaitScope scope = WaitScope::All;
    uint16_t id = 0;
    uint64_t incarnation = 0;

    bool Matches(const WaitStatsIdentity& task) const
    {
        if (scope == WaitScope::Process)
            return id == task.tgid && incarnation == task.groupIncarnation;
        if (scope == WaitScope::Thread)
            return id == task.tid && incarnation == task.incarnation;
        return true;
    }
};

struct WaitStatsSnapshot {
    WaitStatsFilter filter{};
    uint64_t generation = 0;
    bool enabled = false;
    bool saturated = false;
    uint64_t count[WaitFamilies][WaitBuckets][WaitOutcomes]{};
};

inline constexpr WaitBucket WaitRequestedBucket(uint64_t ns)
{
    if (!ns) return WaitBucket::Zero;
    if (ns < 100000) return WaitBucket::Under100Us;
    if (ns < 500000) return WaitBucket::Under500Us;
    if (ns < 1000000) return WaitBucket::Under1Ms;
    if (ns < 2000000) return WaitBucket::Under2Ms;
    if (ns < 10000000) return WaitBucket::Under10Ms;
    if (ns < 100000000) return WaitBucket::Under100Ms;
    return WaitBucket::Long;
}

inline constexpr WaitOutcome WaitResult(WaitFamily family, int64_t result, bool immediate = false)
{
    if (result == -4 || (result <= -512 && result >= -516))
        return WaitOutcome::Interrupted;
    if (result == -110)
        return WaitOutcome::Expired;
    if (family == WaitFamily::Futex && result == -11)
        return WaitOutcome::Immediate;
    if (result < 0)
        return WaitOutcome::Error;
    if (immediate)
        return WaitOutcome::Immediate;
    if (family == WaitFamily::Sleep ||
        ((family == WaitFamily::Poll || family == WaitFamily::Epoll) && result == 0))
        return WaitOutcome::Expired;
    return WaitOutcome::Woken;
}

// These state transitions run under the same lock in the kernel. Disabled
// readers use a separate fast-path hint and always recheck the generation.
inline bool WaitStatsAdvance(WaitStatsSnapshot& state)
{
    if (state.generation == ~uint64_t{0}) {
        state.enabled = false;
        return false;
    }
    ++state.generation;
    return true;
}

inline void WaitStatsCount(WaitStatsSnapshot& state, uint64_t generation, WaitFamily family,
                           WaitBucket bucket, WaitOutcome outcome)
{
    if (!state.enabled || !generation || generation != state.generation)
        return;
    auto& count = state.count[static_cast<unsigned>(family)][static_cast<unsigned>(bucket)]
                             [static_cast<unsigned>(outcome)];
    if (count == ~uint64_t{0})
        state.saturated = true;
    else
        ++count;
}

extern bool g_waitStatsActive;
uint64_t WaitStatsBegin();
void WaitStatsEnd(uint64_t generation, WaitFamily family, WaitBucket bucket, WaitOutcome outcome);
void DebugWaitStatsStatus();
void DebugWaitStatsControl(const char* arguments);

class WaitStatsCall {
public:
    explicit WaitStatsCall(WaitFamily family, bool wait = true)
        : generation_(wait && __atomic_load_n(&g_waitStatsActive, __ATOMIC_RELAXED)
                          ? WaitStatsBegin() : 0), family_(family) {}

    WaitStatsCall(const WaitStatsCall&) = delete;
    WaitStatsCall& operator=(const WaitStatsCall&) = delete;

    void Relative(uint64_t ns) { if (generation_) bucket_ = WaitRequestedBucket(ns); }
    void Absolute(uint64_t deadline, uint64_t now) { Relative(deadline > now ? deadline - now : 0); }
    void Indefinite() { if (generation_) bucket_ = WaitBucket::Indefinite; }
    void ReadyWithoutQueue() { if (generation_) immediate_ = true; }

    void Milliseconds(int32_t ms)
    {
        if (ms < 0)
            Indefinite();
        else
            Relative(static_cast<uint64_t>(ms) * 1000000);
    }

    // For parsers which have already validated seconds and fractional units.
    void Parts(uint64_t seconds, uint64_t fractionNs)
    {
        if (generation_)
            bucket_ = seconds ? WaitBucket::Long : WaitRequestedBucket(fractionNs);
    }

    int64_t Finish(int64_t result)
    {
        if (generation_) {
            WaitStatsEnd(generation_, family_, bucket_, WaitResult(family_, result, immediate_));
            generation_ = 0;
        }
        return result;
    }

private:
    uint64_t generation_;
    WaitFamily family_;
    WaitBucket bucket_ = WaitBucket::Unknown;
    bool immediate_ = false;
};

} // namespace brook
