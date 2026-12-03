#include <cassert>
#include "../../kernel/src/hard_lockup_model.h"

int main()
{
    using namespace brook::hardlockup;
    constexpr uint64_t period = 3000000000ULL;
    assert(CanClaim(4, 3, 48, 6, true, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(1, 3, 48, 6, true, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(4, 2, 48, 6, true, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(4, 3, 0, 6, true, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(4, 3, 48, 3, true, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(4, 3, 48, 6, false, period, 0, 0, 0, ApicMask));
    assert(!CanClaim(4, 3, 48, 6, true, period, FixedEnable, 0, 0, ApicMask));
    assert(!CanClaim(4, 3, 48, 6, true, period, 0, FixedControl, 0, ApicMask));
    assert(!CanClaim(4, 3, 48, 6, true, period, 0, 0, FixedEnable, ApicMask));
    assert(!CanClaim(4, 3, 48, 6, true, period, 0, 0, 0, ApicNmi));
    assert(!CanClaim(4, 3, 32, 6, true, period, 0, 0, 0, ApicMask));
    assert(ReloadValue(48, period) + period == (uint64_t{1} << 48));

    Heartbeat heartbeat;
    assert(!heartbeat.Observe(27));
    assert(!heartbeat.Observe(27));
    assert(!heartbeat.Observe(27));
    assert(heartbeat.Observe(27));
    for (unsigned i = 0; i < 20; ++i) assert(!heartbeat.Observe(27));
    assert(!heartbeat.Observe(29));
    assert(!heartbeat.Observe(29));
    assert(!heartbeat.Observe(30));
    assert(!heartbeat.Observe(30));
    assert(!heartbeat.Observe(30));
    assert(heartbeat.Observe(30));

    constexpr uint64_t base = 0xffff800012340000ull;
    constexpr uint64_t top = base + 8 * 4096;
    assert(FrameInsideStack(base + 4080, base + 3000, base, top));
    assert(!FrameInsideStack(base + 4088, base + 3000, base, top));
    assert(!FrameInsideStack(base + 4096, base + 3000, base, top));
    assert(!FrameInsideStack(base + 3001, base + 3000, base, top));
    assert(!FrameInsideStack(base + 1000, base + 3000, base, top));
    assert(!FrameInsideStack(top - 8, top - 32, base, top));
    assert(!FrameInsideStack(0x1234, 0x1000, 0, 0x3000));
}
