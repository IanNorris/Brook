#pragma once

#include "highres_deadline.h"

namespace brook {

enum class HighresTimerMode : uint8_t { Unseen, Periodic, OneShot, ClockFallback };
enum class HighresTimerAction : uint8_t { KeepPeriodic, BeginOneShot, KeepOneShot, RestorePeriodic };

struct HighresIrqPlan {
    HighresTimerAction action;
    bool coarseTick;
};

constexpr HighresIrqPlan HighresPlanIrq(uint64_t boundary, uint64_t programmed,
                                       bool requested, bool stable, uint64_t now)
{
    if (!boundary)
        return {requested && stable ? HighresTimerAction::BeginOneShot :
                                       HighresTimerAction::KeepPeriodic, true};
    const bool due = HighresCoarseTickDue(boundary, stable ? now : programmed);
    return {!stable || (!requested && due) ? HighresTimerAction::RestorePeriodic :
                                             HighresTimerAction::KeepOneShot, due};
}

// Anchor the first transient one-shot to the remaining hardware interval.
// On the ordinary boot path, callers retain the original first IRQ phase.
constexpr uint64_t HighresPeriodicRemainderNs(uint32_t remaining, uint32_t ticksPerMs)
{
    if (!remaining || remaining > ticksPerMs) return HighresPeriodNs;
    return (uint64_t(remaining) * HighresPeriodNs + ticksPerMs - 1) / ticksPerMs;
}

constexpr uint64_t HighresModeRequest(uint64_t epoch, bool oneShot)
{
    return (epoch << 1) | uint64_t(oneShot);
}

constexpr uint64_t HighresModeEpoch(uint64_t request) { return request >> 1; }
constexpr bool HighresModeRequested(uint64_t request) { return request & 1; }

// Called while the scheduler's ready lock serializes requests and admission.
// A repeated request retains its generation so a waiter follows existing ACKs.
constexpr bool HighresModeMatches(uint64_t current, const uint64_t* expectedEpoch)
{
    return !expectedEpoch || HighresModeEpoch(current) == *expectedEpoch;
}

constexpr uint64_t HighresModeNext(uint64_t current, bool on)
{
    return HighresModeRequested(current) == on ? current :
        HighresModeRequest(HighresModeEpoch(current) + 1, on);
}

constexpr uint64_t HighresModeAck(uint64_t request, HighresTimerMode local)
{
    return (HighresModeEpoch(request) << 2) | static_cast<uint64_t>(local);
}

struct HighresModeTotals {
    uint32_t participants = 0;
    uint32_t periodic = 0;
    uint32_t oneShot = 0;
    uint32_t pending = 0;
    uint32_t clockFallback = 0;

    void Observe(uint64_t request, uint64_t ack)
    {
        ++participants;
        if ((ack >> 2) != HighresModeEpoch(request)) {
            ++pending;
            return;
        }
        switch (static_cast<HighresTimerMode>(ack & 3)) {
        case HighresTimerMode::Unseen: ++pending; return;
        case HighresTimerMode::ClockFallback: ++clockFallback; [[fallthrough]];
        case HighresTimerMode::Periodic:
            ++periodic;
            if (HighresModeRequested(request)) ++pending;
            return;
        case HighresTimerMode::OneShot:
            ++oneShot;
            if (!HighresModeRequested(request)) ++pending;
            return;
        }
    }
};

} // namespace brook
