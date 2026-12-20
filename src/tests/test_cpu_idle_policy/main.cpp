// Boot idle-state default from the lapic-timer-lost-deep-cstate quirk
// (cpu_idle_policy.h).
#include "cpu_idle_policy.h"
#include <cassert>
#include <cstdio>

using namespace brook;

int main() {
    // CPU 0's first idle entry waits for the quirk table, then starts the
    // governor only where the quirk is inactive.
    static_assert(!CpuIdleFirstIdleStartsGovernor(false, false));
    static_assert(!CpuIdleFirstIdleStartsGovernor(false, true));
    static_assert(CpuIdleFirstIdleStartsGovernor(true, false));
    static_assert(!CpuIdleFirstIdleStartsGovernor(true, true));

    // RTX / QEMU: no match, no override -> no explicit step (governor at first idle).
    constexpr auto rtx = CpuIdleBootPolicyFor(false, false);
    static_assert(!rtx.explicitPolicy && rtx.governor);
    // Dell: matched and active -> explicit HLT default.
    constexpr auto dell = CpuIdleBootPolicyFor(true, true);
    static_assert(dell.explicitPolicy && !dell.governor);
    // Dell with /etc/cpu-idle-deep (alias for -lapic-timer-lost-deep-cstate)
    // or Settings off: matched, inactive -> explicit opt-in to the governor.
    constexpr auto optIn = CpuIdleBootPolicyFor(true, false);
    static_assert(optIn.explicitPolicy && optIn.governor);
    // Forced on where it does not match (+lapic-timer-lost-deep-cstate): HLT.
    constexpr auto forced = CpuIdleBootPolicyFor(false, true);
    static_assert(forced.explicitPolicy && !forced.governor);
    // The first-idle path never overrides an active quirk, matched or forced.
    static_assert(!CpuIdleFirstIdleStartsGovernor(true, dell.explicitPolicy && !dell.governor));
    // Timer keep-alive: only CPU 0, only when allowed, only before the deadline.
    static_assert(CpuIdleTimerPollWanted(0, true, 10, 11));
    static_assert(!CpuIdleTimerPollWanted(0, true, 11, 11));
    static_assert(!CpuIdleTimerPollWanted(1, true, 10, 11));
    static_assert(!CpuIdleTimerPollWanted(0, false, 10, 11));
    static_assert(!CpuIdleTimerPollWanted(0, true, 0, 0)); // never requested
    // Extend never shortens, and saturates instead of wrapping.
    static_assert(CpuIdleTimerPollExtend(0, 1000, 2000, 2400000) == 1000 + 2000ull * 2400000);
    static_assert(CpuIdleTimerPollExtend(1ull << 60, 1000, 2000, 2400000) == 1ull << 60);
    static_assert(CpuIdleTimerPollExtend(0, ~0ull - 5, 2000, 2400000) == ~0ull);
    static_assert(CpuIdleTimerPollSliceUs < 1000); // shorter than one LAPIC tick
    puts("test_cpu_idle_policy: ok");
}
