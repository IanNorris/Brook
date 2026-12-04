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

} // namespace brook
