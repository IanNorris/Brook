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

struct FeatureConfirmationCompletion {
    uint64_t owner = 0, token = 0, glassId = 0;
    int result = 0;

    bool Matches(uint64_t caller, uint64_t request) const {
        return request && owner == caller && token == request;
    }

    int Read(uint64_t* admittedGlassId) const {
        if (!admittedGlassId || result) return result;
        if (!glassId) return -22; // The successful result is a generic edit.
        *admittedGlassId = glassId;
        return 0;
    }
};

} // namespace brook
