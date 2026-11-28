#pragma once

#include "nv_gsp_static.h"
#include "../nv_vram_heap.h"

namespace brook::nvgsp {

struct VramRange {
    uint64_t lo, hi;
};

// Keep the entire display/identity-BAR aperture out of the regular heap.
// A separately qualified BAR-visible pool may admit its dedicated subset.
constexpr uint64_t kDisplayVramEnd = 256ull << 20;
constexpr VramRange kP5Arena{0x100000000ull, 0x100100000ull};
constexpr uint64_t kM3SurfaceBytes = 32ull << 20;
constexpr VramRange kBar1Tables{0x10ff00000ull, 0x110000000ull};
constexpr uint64_t kCeArenaBytes = 8ull << 20;
constexpr uint64_t kGrArenaBytes = 512ull << 20;
constexpr uint64_t kArenaAlignment = 2ull << 20;

inline bool GlassVramMappingIsClient(const StaticInfo& si, uint64_t pa, uint64_t bytes,
                                     uint64_t limit) {
    constexpr uint64_t mask = kArenaAlignment - 1;
    if (pa < kDisplayVramEnd || pa >= limit || !bytes || bytes > limit - pa ||
        pa + bytes > ~uint64_t{0} - mask) return false;
    return VramRangeIsClient(si, pa & ~mask, (pa + bytes + mask) & ~mask);
}

struct VramLayout {
    VramRange ce{}, gr{};
    uint64_t rm_client_bytes = 0;
    uint64_t fixed_client_bytes = 0;
};

inline bool BuildVramLayout(const StaticInfo& si, nvdrm::VramHeap& heap, VramLayout& out) {
    constexpr VramRange fixed[] = {{0, kDisplayVramEnd}, kP5Arena, kBar1Tables};
    heap.Init(0, 0);
    out = {};
    if (!si.ok || !si.fb_regions || si.fb_regions > rm570::static_info::kFbRegionCount || !si.fb_length)
        return false;
    auto admit = [&](uint64_t lo, uint64_t hi) {
        constexpr uint64_t mask = nvdrm::VramHeap::kGranule - 1;
        const uint64_t padding = (0 - lo) & mask;
        return padding >= hi - lo || lo + padding >= (hi & ~mask) ||
               heap.AddRange(lo, hi);
    };
    for (uint32_t i = 0; i < si.fb_regions; ++i) {
        const auto& region = si.fb[i];
        if (region.limit < region.base || region.limit >= si.fb_length) return false;
        for (uint32_t j = 0; j < i; ++j)
            if (si.fb[j].base <= region.limit && region.base <= si.fb[j].limit) return false;
        if (!region.usable()) continue;
        const uint64_t end = region.limit + 1;
        out.rm_client_bytes += end - region.base;
        uint64_t at = region.base;
        for (const auto& hole : fixed) {
            if (hole.hi <= at || hole.lo >= end) continue;
            if (at < hole.lo && !admit(at, hole.lo)) return false;
            at = hole.hi < end ? hole.hi : end;
        }
        if (at < end && !admit(at, end)) return false;
    }
    out.fixed_client_bytes = out.rm_client_bytes - heap.Total();
    // Claim both engines' backing from the same admitted VRAM before
    // publishing a stable user budget. Keep the large free run below them.
    uint64_t arena;
    if (!heap.AllocHigh(kGrArenaBytes + kCeArenaBytes, kArenaAlignment, &arena)) return false;
    out.gr = {arena, arena + kGrArenaBytes};
    out.ce = {out.gr.hi, out.gr.hi + kCeArenaBytes};
    return true;
}

} // namespace brook::nvgsp
