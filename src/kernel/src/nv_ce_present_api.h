#pragma once
// nv-disp <-> nv-gsp seam for the copy-engine present path (head 0). nv-disp kicks a
// copy from its head-0 shadow (the RAM image of what head 0 shows) in FlipPendingLocked
// and flips once it lands (poll hook, or before the next shadow update), so the copy
// overlaps the compositor's next compose. All calls are made with the nv-aux lock held;
// nv-gsp registers it with `nv-gsp ce-present on` and clears it (under the same
// lock) before any RM teardown. Off unless that verb ran this boot.
#include <stdint.h>

namespace brook {
// C57E uses the effective GOB height log2 directly. The copy engine
// job reserves zero for pitch, even when a tiled block is one GOB high.
constexpr uint8_t NvCeVideoBlockHeight(bool tiled, uint32_t heightLog2) {
    return tiled ? uint8_t(heightLog2 + 1) : 0;
}

struct NvCeRect { int32_t x0, y0, x1, y1; };
struct NvCeJob {
    const uint32_t* src;           // the head-0 shadow (or any kernel-mapped source)
    uint32_t src_stride_px, width, height;
    uint64_t dst_vram;             // VRAM offset of the target buffer (== its BAR1 offset)
    uint32_t dst_pitch;            // bytes
    const NvCeRect* rects;         // output-local, already clipped by the caller or clipped here
    uint32_t n;
    // Zero-copy step 2: one more copy after the rectangles, from a physically contiguous
    // sysmem buffer (a client's GART BO) to `layer_dst` (output-local), alpha forced to 255.
    // layer_phys 0 = none. The copy is the last one, so it wins over any rect overlapping it.
    uint64_t layer_phys = 0;       // the pixel at layer_dst's top-left
    uint32_t layer_stride = 0;     // bytes
    NvCeRect layer_dst{};
    // Full-frame Glass output. A nonzero address selects a
    // video-memory source instead of the system-memory shadow and layer.
    uint8_t video_block_height = 0; // GOB height log2 + 1 for a tiled source, 0 for pitch
    uint64_t video_src = 0;        // byte address in the NVK VRAM heap
    uint32_t video_pitch = 0;      // bytes
    // Readback targets a kernel-owned packed system buffer. A video_src
    // identifies a pinned client source. Otherwise dst_vram and dst_pitch
    // describe a fixed scanout slot, including VRAM offset zero.
    uint64_t readback_phys = 0;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    // Set only by the kernel-owned private raster reservation. This permits
    // the existing opaque layer command after a full linear Glass copy.
    bool pairing_opaque = false;
#endif
};
// kick: 1 = kicked (*ticket; the copy runs while the caller continues), 0 = not available
//       (CPU copies), -1 = failed (CPU copies; CE now off).
// wait: 1 = done, 0 = not yet (budget_us spent; 0 = just check), -1 = failed (CE now off).
struct NvCeOps {
    int (*kick)(const NvCeJob& job, uint64_t* bytes, uint32_t* ticket);
    int (*wait)(uint32_t ticket, uint32_t budget_us);
};
// nv-aux held. Callers must drain the current ticket before clearing the hook.
void NvDispSetCePresent(const NvCeOps* ops);
bool NvDispDrainCePresentLocked();
void NvDispSetCeStopPendingLocked(bool pending);

// The destination's pixel history can become stale while AUX is released,
// even when the underlying VRAM address and slot number stay the same.
struct NvCeFrameDestination {
    uint64_t vram, route, linkEpoch;

    bool Matches(uint64_t currentVram, uint64_t currentRoute, uint64_t currentLinkEpoch) const
    {
        return vram == currentVram && route == currentRoute && linkEpoch == currentLinkEpoch;
    }
};

// The probe and its final result are serialized with kick and teardown.
// Between incomplete probes, other users can take the shared AUX lock.
template<class Probe, class Unlock, class Lock, class Backoff>
int NvCeWaitBetweenProbes(Probe probe, Unlock unlock, Lock lock, Backoff backoff)
{
    for (;;) {
        const int result = probe();
        if (result != 0) return result;
        unlock();
        backoff();
        lock();
    }
}


// Capture is read-only with respect to scanout. If a wait consumes its CPU
// budget, keep the old staging buffer pinned and discard that capture. A
// later request may try again only after the old semaphore completes.
struct NvCeReadback {
    const NvCeOps* ops = nullptr;
    uint32_t pending = 0;
    bool failed = false;

    void SetOps(const NvCeOps* next) {
        if (next != ops && pending) { failed = true; pending = 0; }
        ops = next;
    }
    bool Available() const { return ops && !failed; }
    int RetirePending() {
        if (!pending) return failed ? -1 : 1;
        const int result = ops ? ops->wait(pending, 0) : -1;
        if (result < 0) failed = true;
        if (result != 0) pending = 0;
        return result;
    }
    template<class Wait>
    int CopyWithWait(const NvCeJob& job, uint64_t* bytes, Wait wait) {
        if (!Available()) return 0;
        const int retired = RetirePending();
        if (retired <= 0) return retired;
        const int kicked = ops->kick(job, bytes, &pending);
        if (kicked < 0) failed = true;
        if (kicked <= 0) return kicked;
        const int copied = wait(ops, pending);
        if (copied < 0) failed = true;
        if (copied != 0) pending = 0;
        return copied;
    }

    int Copy(const NvCeJob& job, uint64_t* bytes, uint32_t budget_us) {
        return CopyWithWait(job, bytes, [budget_us](const NvCeOps* active, uint32_t ticket) {
            return active->wait(ticket, budget_us);
        });
    }
};
// Independent channel; uses the same nv-aux lock as the presenter.
void NvDispSetCeReadback(const NvCeOps* ops);
}
