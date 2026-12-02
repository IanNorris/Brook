// One compositor path when a GPU is present (DECISIONS 2 Dec 2026): the kernel CPU presenter
// may write scanout only at boot before Glass attaches, on the lock screen, during shutdown
// after Glass stopped, and in a bounded recovery window after Glass detaches. Never while
// Glass is attached and alive (lease lapses, EAGAIN backoff, present failures, CE refusals,
// app launches next to PRESENT_BACKPRESSURE included).
#include <cassert>
#include <cstdio>
#include <cstring>
#include "glass_cpu_policy.h"
using namespace brook;
using V = CpuScanoutVerdict;
int main() {
    CpuScanoutState s{};
    // No GPU compositor (Dell without Glass, QEMU): the CPU compositor is the desktop.
    assert(CpuScanoutPolicy(s, 1000) == V::NoGpu && CpuScanoutAllowed(V::NoGpu));
    // GPU present, Glass not attached yet: boot frames.
    s.gpu = true;
    assert(CpuScanoutPolicy(s, 1000) == V::Boot);
    // Glass attached at t=2000: refused from the attach on, even before its first present.
    s.attached = s.everAttached = true; s.attachedTick = 2000;
    assert(CpuScanoutPolicy(s, 2001) == V::Refuse && !CpuScanoutAllowed(V::Refuse));
    // Presenting: a lease lapse (500 ms) or the 2 s stall limit never hands the head to the CPU.
    s.lastGlassTick = 5000;
    assert(CpuScanoutPolicy(s, 5000 + 500) == V::Refuse);
    assert(CpuScanoutPolicy(s, 5000 + 2000) == V::Refuse);
    assert(CpuScanoutPolicy(s, 5000 + kGlassStallMs - 1) == V::Refuse);
    // Attached but silent for kGlassStallMs: the CPU path draws, counted as a violation.
    assert(CpuScanoutPolicy(s, 5000 + kGlassStallMs) == V::Degraded && CpuScanoutAllowed(V::Degraded));
    assert(!std::strcmp(CpuScanoutVerdictName(V::Degraded), "violation"));
    // The lock screen is the kernel's, attached or not.
    s.locked = true; assert(CpuScanoutPolicy(s, 5001) == V::Locked); s.locked = false;
    // Glass crashed at t=9000: a bounded recovery window, then a violation.
    s.attached = false; s.detachedTick = 9000;
    assert(CpuScanoutPolicy(s, 9000) == V::Recovery);
    assert(CpuScanoutPolicy(s, 9000 + kGlassRecoveryMs - 1) == V::Recovery);
    assert(CpuScanoutPolicy(s, 9000 + kGlassRecoveryMs) == V::Degraded);
    // Shutdown after Glass stopped: the final screens are the CPU's.
    s.shutdown = true; assert(CpuScanoutPolicy(s, 9000 + kGlassRecoveryMs * 3) == V::Shutdown);
    s.shutdown = false;
    // Glass restarts: refused again (no interleaving with the new instance).
    s.attached = true; s.attachedTick = 12000;
    assert(CpuScanoutPolicy(s, 12001) == V::Refuse);
    // Tick wrap / clock skew never turns into a CPU write.
    assert(CpuScanoutPolicy(s, 100) == V::Refuse);
    std::puts("GLASS_CPU_POLICY PASS");
    return 0;
}
