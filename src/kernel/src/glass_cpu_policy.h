#pragma once
#include <stdint.h>
namespace brook {
// One compositor path when a GPU is present (DECISIONS 2 Dec 2026, Ian). On a machine whose
// desktop is composited by Glass (the NVIDIA GPU renderer), the kernel's software (CPU)
// compositor/presenter may write scanout only:
//   (1) during boot, before Glass first attaches;
//   (2) on the panic screen (DisplayPanicPresent: never reaches this policy);
//   (3) in a bounded recovery window while a crashed or exited Glass restarts;
// plus two explicit, counted cases the CPU path still owns: kernel-owned screens Glass does not
// present over (lock screen, kernel console, boot logo, manual power-off) and the final
// shutdown screens after Glass has stopped. While Glass is attached the CPU path never
// writes scanout (no interleaving: int30e's extra-scanout stutter, int30h/j's isolated
// "software-cpu" slot writes next to PRESENT_BACKPRESSURE). A lease lapse, a present failure
// or a CE refusal leaves the last Glass frame on screen; Glass retries and redraws.
// Machines without a GPU compositor keep the CPU compositor (NoGpu).
enum class CpuScanoutVerdict : uint8_t {
    NoGpu,      // no GPU compositor configured: CPU compositing is the desktop
    Boot,       // GPU configured, Glass never attached yet
    Locked,     // a kernel-owned screen Glass does not present over: session lock, kernel
                // console (TTY), boot logo, manual power-off
    Shutdown,   // shutdown past Closing, Glass gone
    Recovery,   // Glass detached less than kGlassRecoveryMs ago (supervisor restart)
    Refuse,     // Glass attached and alive: the CPU path must not write scanout
    Degraded,   // Glass attached but silent too long, or gone past the window: CPU writes,
                // counted and logged as a violation of the one-path rule
    Count
};
constexpr uint64_t kGlassRecoveryMs = 10000;   // supervisor retry is 1 s; renderer init a few s
constexpr uint64_t kGlassStallMs = 10000;      // attached but no present on any head this long
struct CpuScanoutState {
    bool gpu = false;            // the GPU compositor is configured on this machine
    bool attached = false;       // Glass holds the renderer attachment now
    bool everAttached = false;
    uint64_t attachedTick = 0;   // last attach
    uint64_t detachedTick = 0;   // last detach (valid when everAttached && !attached)
    uint64_t lastGlassTick = 0;  // last accepted Glass present on any head (0: none)
    bool locked = false;         // a kernel-owned screen (see Locked)
    bool shutdown = false;
};
inline CpuScanoutVerdict CpuScanoutPolicy(const CpuScanoutState& s, uint64_t now) {
    if (!s.gpu) return CpuScanoutVerdict::NoGpu;
    if (s.locked) return CpuScanoutVerdict::Locked;
    if (s.attached) {
        const uint64_t last = s.lastGlassTick > s.attachedTick ? s.lastGlassTick : s.attachedTick;
        return now < last || now - last < kGlassStallMs ? CpuScanoutVerdict::Refuse : CpuScanoutVerdict::Degraded;
    }
    if (!s.everAttached) return CpuScanoutVerdict::Boot;
    if (s.shutdown) return CpuScanoutVerdict::Shutdown;
    if (now >= s.detachedTick && now - s.detachedTick < kGlassRecoveryMs) return CpuScanoutVerdict::Recovery;
    return CpuScanoutVerdict::Degraded;
}
inline bool CpuScanoutAllowed(CpuScanoutVerdict v) { return v != CpuScanoutVerdict::Refuse; }
inline const char* CpuScanoutVerdictName(CpuScanoutVerdict v) {
    switch (v) {
    case CpuScanoutVerdict::NoGpu: return "no_gpu";
    case CpuScanoutVerdict::Boot: return "boot";
    case CpuScanoutVerdict::Locked: return "kernel_screen";
    case CpuScanoutVerdict::Shutdown: return "shutdown";
    case CpuScanoutVerdict::Recovery: return "recovery";
    case CpuScanoutVerdict::Refuse: return "refused";
    case CpuScanoutVerdict::Degraded: return "violation";
    default: return "?";
    }
}
// Per-verdict counters of CPU-path frames (Refuse: frames withheld; Degraded: CPU frames that
// reached scanout while a GPU is present outside the allowed cases; must stay 0).
struct CpuScanoutStats {
    uint64_t frames[uint32_t(CpuScanoutVerdict::Count)] = {};
    uint64_t lastViolationTick = 0, lastRefusedTick = 0;
    uint64_t presenterRefused = 0;   // NV presenter software flips refused (poll hook, deferred damage)
};
}
