#pragma once
#include <stdint.h>

namespace brook {

constexpr bool FeatureConfirmationExpired(uint64_t deadline, uint64_t now)
{
    return !deadline || now >= deadline;
}

constexpr bool FeatureConfirmationAcceptsKey(bool localPress, bool visible, uint64_t sequence,
                                             uint64_t visibleAfter, uint64_t deadline, uint64_t now)
{
    return localPress && visible && sequence > visibleAfter &&
           !FeatureConfirmationExpired(deadline, now);
}

enum class FeatureEditKind { Ordinary, GlassKeep, HighresLive };

struct FeatureConfirmationCompletion {
    uint64_t owner = 0, token = 0, admission = 0;
    int result = 0;
    FeatureEditKind kind = FeatureEditKind::Ordinary;

    bool Matches(uint64_t caller, uint64_t request) const {
        return request && owner == caller && token == request;
    }

    int Read(uint64_t* admitted) const {
        if (!admitted || result) return result;
        if (!admission) return -22;
        *admitted = admission;
        return 0;
    }
};

} // namespace brook
