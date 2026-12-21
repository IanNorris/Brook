#include <cassert>
#include <cstdio>
#include "../../kernel/src/sched_watchdog_model.h"

int main()
{
    using namespace brook::schedwd;
    constexpr uint64_t ms = NsPerMs, threshold = 100 * ms;
    // No stamp yet, idle, or within the threshold: not a stall.
    assert(!IsNewStall(1000 * ms, 0, false, 0, threshold));
    assert(!IsNewStall(1000 * ms, 500 * ms, true, 0, threshold));
    assert(!IsNewStall(600 * ms, 500 * ms, false, 0, threshold));
    assert(!IsNewStall(600 * ms + 0, 500 * ms, false, 0, threshold));  // exactly the threshold
    // Over the threshold: one event per episode.
    assert(IsNewStall(600 * ms + 1, 500 * ms, false, 0, threshold));
    assert(!IsNewStall(900 * ms, 500 * ms, false, 500 * ms, threshold));
    // A later episode (new stale stamp) is reported again.
    assert(IsNewStall(1200 * ms, 1000 * ms, false, 500 * ms, threshold));
    // Another CPU's clock slightly behind the stamp: never a stall.
    assert(!IsNewStall(499 * ms, 500 * ms, false, 0, threshold));

    // Tick progress: user mode or idle; kernel ticks are not progress.
    assert(TickIsProgress(0x401000, 0x33, false));
    assert(TickIsProgress(0x401000, 0x08, false));       // user-half RIP
    assert(TickIsProgress(0xffffffff80100000ull, 0x08, true));
    assert(!TickIsProgress(0xffffffff80100000ull, 0x08, false));

    assert(RingSlot(0) == 0 && RingSlot(RingSize) == 0 && RingSlot(RingSize + 5) == 5);

    uint32_t v = 0;
    assert(ParseThresholdMs("100", &v) && v == 100);
    assert(ParseThresholdMs("1", &v) && v == 1);
    assert(ParseThresholdMs("60000", &v) && v == 60000);
    assert(!ParseThresholdMs("0", &v));
    assert(!ParseThresholdMs("60001", &v));
    assert(!ParseThresholdMs("", &v));
    assert(!ParseThresholdMs(nullptr, &v));
    assert(!ParseThresholdMs("10ms", &v));
    assert(!ParseThresholdMs("-5", &v));
    assert(!ParseThresholdMs("99999999999999999999999", &v));
    std::puts("test_sched_watchdog_model: ok");
    return 0;
}
