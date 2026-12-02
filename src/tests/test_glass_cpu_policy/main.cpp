// One compositor path when a GPU is present (DECISIONS 2 Dec 2026): the kernel CPU presenter
// may write scanout only at boot before Glass attaches, on the lock screen, during shutdown
// after Glass stopped, and in a bounded recovery window after Glass detaches. Never while
// Glass is attached and alive (lease lapses, EAGAIN backoff, present failures, CE refusals,
// app launches next to PRESENT_BACKPRESSURE included).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "glass_cpu_policy.h"
#include "glass_material_hold.h"
#include "compositor_present_lease.h"
using namespace brook;
using V = CpuScanoutVerdict;
static void CheckMaterialHysteresis() {
    const uint64_t owner = 42, display = 3, start = 5000;
    GlassMaterialHold material;
    CompositorPresentLease lease;
    CpuScanoutState scanout{true, true, true, 2000, 0, start};

    assert(!material.Covers(owner, display, start)); // no frame yet
    material.Presented(owner, display, start);
    assert(lease.Acquire(owner, start, COMPOSITOR_PRESENT_LEASE_MS));
    assert(lease.Expire(start + COMPOSITOR_PRESENT_LEASE_MS));
    // Measured int30p lapsed ages (502–572 ms) and the following refresh.
    for (uint64_t age : {502, 514, 572, 687}) {
        assert(material.Covers(owner, display, start + age));
        assert(!lease.Active(start + age));
        assert(CpuScanoutPolicy(scanout, start + age) == V::Refuse);
    }
    assert(material.Covers(owner, display, start + GlassMaterialHold::DurationMs - 1));
    assert(!material.Covers(owner, display, start + GlassMaterialHold::DurationMs));
    assert(CpuScanoutPolicy(scanout, start + GlassMaterialHold::DurationMs) == V::Refuse);
    assert(!material.Covers(owner, display + 1, start + 580)); // new display layout
    assert(!material.Covers(owner + 1, display, start + 580)); // replacement renderer
    assert(!material.Covers(0, display, start + 580)); // detach before cleanup
    assert(!material.Release(owner + 1));
    assert(material.Release(owner) && !material.Covers(owner, display, start + 581));
    scanout.attached = false;
    scanout.detachedTick = start + 580;
    assert(CpuScanoutPolicy(scanout, start + 581) == V::Recovery);
    material.Presented(owner + 1, display, start + 650);
    assert(material.Covers(owner + 1, display, start + 651));
    assert(!material.Covers(owner, display, start + 651));

    MaterialFlipRate rate;
    rate.Note(500);
    for (unsigned i = 0; i < 22; ++i) rate.Note(1123); // more than the old 16-event ring
    rate.Note(59999);
    assert(rate.PerMinute(59999) == 24);
    rate.Note(60000);
    assert(rate.PerMinute(60001) == 24);
    assert(rate.PerMinute(61000) == 2);
    assert(rate.PerMinute(120000) == 0);
}

int main() {
    CheckMaterialHysteresis();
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
