#pragma once
// Copy-engine present path (head 0): a TURING_DMA_COPY_A channel kept alive after
// RunM2, the nv-disp VRAM [0, 256 MiB) mapped once with 2 MiB pages (before the VA
// space is bound), and the compositor back buffer mapped page by page (4 KiB, its
// pages are scattered) at a fresh VA range whenever it moves or its first/last
// pages change, followed by an MMU invalidate. Each present: one pitch copy per
// damage rectangle, a host semaphore release after WFI, wait, then nv-disp flips.
#include <stdint.h>
#include "nv_gsp_m3.h"
#include "nv_gsp_bar1.h"
#include "nv_vram_layout.h"
#include "../nv_ce_present_api.h"

namespace brook::nvgsp {

constexpr uint64_t kCeVaVram = 0x0000005000000000ull, kCeVramBytes = 256ull << 20;
// `nv-glass-extra-scanout` puts a third Glass slot per head in ordinary VRAM above BAR1
// (nvbar1::kGlassExtraLimit). The VRAM window then extends to that limit (still one PD0
// table at kCeVaVram), but a destination there is accepted only inside the window the
// display adopted (CeAllowExtraDestination). Without it, every Glass copy into that slot
// was refused and nv_present returned EOPNOTSUPP (int30e arms b/c/c').
constexpr uint64_t kCeVramMaxBytes = 512ull << 20;
constexpr uint64_t kCeVaBb = 0x0000006000000000ull, kCeVaBbSlot = 1ull << 32;
constexpr uint32_t kCeVaBbSlots = 64;
// Zero-copy step 2: client GART BOs (physically contiguous) are mapped at kCeVaLayer + pa,
// 2 MiB at a time and never unmapped or changed, so a mapping made for one BO serves any
// later BO in the same 2 MiB chunks and needs no invalidate (sysmem below kCeLayerMaxPa).
constexpr uint64_t kCeVaLayer = 0x0000008000000000ull, kCeLayerMaxPa = 64ull << 30;   // < 1 TiB: CE VAs are 40-bit
constexpr uint32_t kCeLayerChunks = uint32_t(kCeLayerMaxPa >> 21);
// A disjoint identity range in the private CE VA space for linear NVK BOs.
// The Glass aperture maps GPU-local VRAM offsets, independent of system RAM.
constexpr uint64_t kCeVaGlass = 0x0000009800000000ull, kCeGlassMaxPa = 16ull << 30;
// A separate alias preserves the Turing generic colour kind for block-linear
// copies even when adjacent pitch BOs share a physical 2 MiB chunk.
constexpr uint64_t kCeVaGlassBlock = kCeVaGlass + kCeGlassMaxPa;
constexpr uint32_t kCeGlassChunks = uint32_t(kCeGlassMaxPa >> 21);
constexpr uint32_t kCeHandle = 0xce5b0001;
constexpr uint32_t kCeBudgetUs = 100000;

struct CeStats {
    uint64_t frames = 0, rects = 0, bytes = 0, us_sum = 0, submits = 0, wait_us_sum = 0, waits_blocked = 0;
    uint32_t us_max = 0, remaps = 0, remap_us_max = 0, map_pages = 0, refused = 0, timeouts = 0;
    uint64_t layer_copies = 0, layer_bytes = 0;
    uint32_t layer_maps = 0, layer_chunks = 0, layer_refused = 0;
};
// Snapshot of the last semaphore timeout. poll_gap_us = time since the previous poll of this
// ticket (or since the kick): a large gap means the CPU did not look (CPU-side stall); a small
// one with spin_us near the budget means the GPU did not finish.
struct CeTimeout {
    uint64_t at_us = 0, kick_age_us = 0, poll_gap_us = 0, spin_us = 0, job_bytes = 0;
    uint32_t sem = 0, want = 0, polls = 0;
};
struct CePresent {
    M2Keep k;
    M2Inputs in;                    // the kept channel's sysmem pages (gpfifo, push, sem)
    bool active = false, broken = false;
    uintptr_t bb_lo = 0, bb_hi = 0; // mapped back-buffer range (page aligned)
    uint64_t bb_va = 0, bb_pa_first = 0, bb_pa_last = 0;
    uint32_t slot = 0;
    bool big = false;              // the current source mapping uses 2 MiB PTEs
    uint32_t inflight = 0;         // payload of the kicked, not yet seen, submission (0 = none)
    uint64_t kick_us = 0, last_poll_us = 0, job_bytes = 0;
    uint32_t polls = 0;
    CeStats st;
    uint64_t layer_mapped[kCeLayerChunks / 64] = {};   // 2 MiB chunks mapped at kCeVaLayer + pa
    uint64_t glass_mapped[kCeGlassChunks / 64] = {};
    uint64_t glass_block_mapped[kCeGlassChunks / 64] = {};
    uint64_t vram_mapped = kCeVramBytes;   // [0, vram_mapped) is mapped at kCeVaVram
    uint64_t extra_lo = 0, extra_hi = 0;   // an adopted destination window above kCeVramBytes
    CeTimeout last_timeout;
    const char* last_error = "";
};

template <class B>
inline bool CePremapVram(B& b, uint64_t bytes = kCeVramBytes) {
    if (bytes < kCeVramBytes || bytes > kCeVramMaxBytes || (bytes & ((1ull << 21) - 1))) return false;
    return b.Map(kCeVaVram, 0, bytes, 21, Aperture::Video);
}
// Accept copies into [lo, hi) above the default window. It must lie inside the premapped
// VRAM window; one window per channel, set once (nv-aux lock held).
inline bool CeAllowExtraDestination(CePresent& cp, uint64_t lo, uint64_t hi) {
    if (cp.extra_hi || lo < kCeVramBytes || hi <= lo || hi > cp.vram_mapped) return false;
    cp.extra_lo = lo; cp.extra_hi = hi;
    return true;
}
inline bool CeDestinationAllowed(const CePresent& cp, uint64_t dst, uint64_t bytes) {
    if (dst <= kCeVramBytes && bytes <= kCeVramBytes - dst) return true;
    return cp.extra_hi && dst >= cp.extra_lo && dst < cp.extra_hi && bytes <= cp.extra_hi - dst;
}

// RunM2 extra for `ce-present on`: VRAM window before the bind; on the live channel,
// the copy object and its SET_OBJECT.
struct CeExtra {
    uint64_t vram_bytes = kCeVramBytes;
    template <class B> bool premap(B& b) { return CePremapVram(b, vram_bytes); }
    template <class Ctx> bool operator()(Ctx& ctx) {
        ce::NVC0B5_ALLOCATION_PARAMETERS a = {1, ctx.ce_engine()};
        if (!ctx.alloc(ctx.channel(), kCeHandle, ce::kClass, &a, sizeof(a))) return false;
        const uint32_t w[2] = {rm570::host::IncHeader(ce::kSubc, ce::SET_OBJECT, 1), ce::kClass};
        uint64_t us = 0;
        return ctx.submit(w, 2, 1000000, &us);
    }
};

// Map [lo, hi) of the kernel's back buffer (v2p: kernel VA -> physical, 0 = unmapped)
// at the next VA slot, then flush + invalidate.
template <class Bus, class VramIo, class V2P>
inline bool CeMapBackBuffer(Bus& bus, const ChipOps& c, VramIo& vram, CePresent& cp, uintptr_t lo, uintptr_t hi, V2P v2p) {
    if (cp.slot >= kCeVaBbSlots || hi <= lo || hi - lo > kCeVaBbSlot) { cp.last_error = "back buffer: no VA slot"; return false; }
    const uint64_t t0 = bus.now_us();
    M2PtMem<VramIo> ptm{vram, cp.k.arena};
    GmmuBuilder<M2PtMem<VramIo>> b{ptm, *c.gmmu};
    b.Adopt(cp.k.root, Aperture::Video);
    b.lpt_page = cp.k.lpt_page; b.lpt_off = cp.k.lpt_off; b.lpt_aper = cp.k.lpt_aper;
    const uint64_t va = kCeVaBb + uint64_t(cp.slot) * kCeVaBbSlot;
    bool ok = true;
    uint32_t pages = 0;
    // Fast path: [lo, hi rounded up to 2 MiB) physically contiguous from a 2 MiB-aligned
    // base (nv-disp allocates its shadow that way) -> 2 MiB PTEs, one per 512 pages.
    const uintptr_t hi2 = (hi + 0x1fffff) & ~uintptr_t(0x1fffff);
    const uint64_t pa0 = v2p(lo);
    bool contig = pa0 && !(lo & 0x1fffff) && !(pa0 & 0x1fffff) && hi2 - lo <= kCeVaBbSlot;
    for (uintptr_t a = lo; contig && a < hi2; a += 0x1000) contig = v2p(a) == pa0 + (a - lo);
    if (contig) {
        for (uintptr_t a = lo; a < hi2 && ok; a += 0x200000, ++pages) {
            ok = b.MapPage(va + (a - lo), pa0 + (a - lo), 21, Aperture::SysCoh, 0, true);
            if (!ok) cp.last_error = b.err ? b.err : "back buffer map (2M)";
        }
        cp.big = true;
    } else cp.big = false;
    for (uintptr_t a = lo; !contig && a < hi && ok; a += 0x1000, ++pages) {
        const uint64_t pa = v2p(a);
        if (!pa || (pa & 0xfff)) { cp.last_error = "back buffer page not mapped"; ok = false; break; }
        ok = b.MapPage(va + (a - lo), pa, 12, Aperture::SysCoh, 0, true);
        if (!ok) cp.last_error = b.err ? b.err : "back buffer map";
    }
    cp.k.lpt_page = b.lpt_page; cp.k.lpt_off = b.lpt_off; cp.k.lpt_aper = b.lpt_aper;
    cp.k.pt_pages += ptm.pages; cp.k.ptes += b.ptes;
    ++cp.slot;   // never reuse a VA range: a half-written slot is simply abandoned
    if (!ok) return false;
    if (!Bar1FlushInvalidate(bus, c, cp.k.root)) { cp.last_error = "MMU invalidate did not complete"; return false; }
    cp.bb_lo = lo; cp.bb_hi = hi; cp.bb_va = va; cp.bb_pa_first = v2p(lo); cp.bb_pa_last = v2p(hi - 0x1000);
    ++cp.st.remaps; cp.st.map_pages += pages;
    const uint32_t us = uint32_t(bus.now_us() - t0);
    if (us > cp.st.remap_us_max) cp.st.remap_us_max = us;
    return true;
}

// Make [pa, pa + bytes) readable at kCeVaLayer + pa (2 MiB SysCoh PTEs for the chunks not
// mapped yet, then one flush + invalidate). False: not mappable (the caller copies with the CPU).
template <class Bus, class VramIo>
inline bool CeMapLayer(Bus& bus, const ChipOps& c, VramIo& vram, CePresent& cp, uint64_t pa, uint64_t bytes) {
    if (!pa || !bytes || pa + bytes > kCeLayerMaxPa || pa + bytes < pa) return false;
    const uint32_t first = uint32_t(pa >> 21), last = uint32_t((pa + bytes - 1) >> 21);
    bool missing = false;
    for (uint32_t i = first; i <= last; ++i) missing |= !(cp.layer_mapped[i / 64] >> (i % 64) & 1);
    if (!missing) return true;
    const uint64_t t0 = bus.now_us();
    M2PtMem<VramIo> ptm{vram, cp.k.arena};
    GmmuBuilder<M2PtMem<VramIo>> b{ptm, *c.gmmu};
    b.Adopt(cp.k.root, Aperture::Video);
    b.lpt_page = cp.k.lpt_page; b.lpt_off = cp.k.lpt_off; b.lpt_aper = cp.k.lpt_aper;
    bool ok = true;
    for (uint32_t i = first; i <= last && ok; ++i) {
        if (cp.layer_mapped[i / 64] >> (i % 64) & 1) continue;
        const uint64_t cpa = uint64_t(i) << 21;
        ok = b.MapPage(kCeVaLayer + cpa, cpa, 21, Aperture::SysCoh, 0, true);
        if (ok) { cp.layer_mapped[i / 64] |= 1ull << (i % 64); ++cp.st.layer_chunks; }
        else cp.last_error = b.err ? b.err : "layer map (2M)";
    }
    cp.k.lpt_page = b.lpt_page; cp.k.lpt_off = b.lpt_off; cp.k.lpt_aper = b.lpt_aper;
    cp.k.pt_pages += ptm.pages; cp.k.ptes += b.ptes;
    if (!ok) return false;
    if (!Bar1FlushInvalidate(bus, c, cp.k.root)) { cp.last_error = "MMU invalidate did not complete"; return false; }
    ++cp.st.layer_maps;
    const uint32_t us = uint32_t(bus.now_us() - t0);
    if (us > cp.st.remap_us_max) cp.st.remap_us_max = us;
    return true;
}

// These PTEs are written via PRAMIN on the live hook. Read each write
// back before GPU use, including any child directory initialized by MapPage.
template<class VramIo> struct GlassPtIo {
    VramIo& vram;
    uint32_t rd32(uint64_t address) { return vram.rd32(address); }
    void wr32(uint64_t address, uint32_t value) {
        vram.wr32(address, value);
        (void)vram.rd32(address);
    }
};

template<class Bus, class VramIo>
bool CeMapGlass(Bus& bus, const ChipOps& c, VramIo& vram, CePresent& cp, uint64_t pa, uint64_t extent, bool block) {
    // NvGlassPresent pins the exact BO. Validate the whole rounded
    // CE mapping independently, including any padding outside the BO.
    if (!GlassVramMappingIsClient(cp.in.si, pa, extent, kCeGlassMaxPa)) return false;
    const uint32_t first = uint32_t(pa >> 21), last = uint32_t((pa + extent - 1) >> 21);
    auto& mapped = block ? cp.glass_block_mapped : cp.glass_mapped;
    const uint64_t base = block ? kCeVaGlassBlock : kCeVaGlass;
    bool missing = false;
    for (uint32_t i = first; i <= last; ++i) missing |= !(mapped[i / 64] >> (i % 64) & 1);
    if (!missing) return true;

    GlassPtIo<VramIo> io{vram};
    M2PtMem<GlassPtIo<VramIo>> ptm{io, cp.k.arena};
    GmmuBuilder<M2PtMem<GlassPtIo<VramIo>>> b{ptm, *c.gmmu};
    b.Adopt(cp.k.root, Aperture::Video);
    b.lpt_page = cp.k.lpt_page; b.lpt_off = cp.k.lpt_off; b.lpt_aper = cp.k.lpt_aper;
    bool ok = true;
    for (uint32_t i = first; i <= last && ok; ++i) {
        if (mapped[i / 64] >> (i % 64) & 1) continue;
        const uint64_t chunk = uint64_t(i) << 21;
        ok = b.MapPage(base + chunk, chunk, 21, Aperture::Video, block ? 0x06 : 0, true);
        if (ok) mapped[i / 64] |= 1ull << (i % 64);
        else cp.last_error = b.err ? b.err : "Glass VRAM map";
    }
    cp.k.lpt_page = b.lpt_page; cp.k.lpt_off = b.lpt_off; cp.k.lpt_aper = b.lpt_aper;
    cp.k.pt_pages += ptm.pages; cp.k.ptes += b.ptes;
    if (ok && Bar1FlushInvalidate(bus, c, cp.k.root)) return true;
    cp.broken = true; // refuse the partial mapping and all subsequent kicks
    if (ok) cp.last_error = "Glass MMU invalidate did not complete";
    return false;
}

// Kick: build one submission (<= 100 rectangles) and ring the doorbell without
// waiting. 1 kicked (*ticket), 0 not available (CPU copies), -1 failed (CE broken).
template <class Bus, class VramIo, class V2P, class Sync>
inline int CePresentKick(Bus& bus, const ChipOps& c, VramIo& vram, CePresent& cp, const NvCeJob& job, V2P v2p, Sync& sync,
                         uint64_t* bytes_out, uint32_t* ticket) {
    *bytes_out = 0; *ticket = 0;
    if (!cp.active || cp.broken || !cp.k.kept || cp.inflight) return 0;
    const bool layer = job.layer_phys != 0;
    const bool glass = job.video_src != 0;
    const uint8_t blockHeight = job.video_block_height;
    if (!job.width || !job.height || blockHeight > 6 || (blockHeight && !glass)) return 0;
    const bool readback = job.readback_phys != 0;
    if (readback) {
        if (job.src || job.n || layer || job.width > 4096 || job.height > 2160) return 0;
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    const bool privateLayer = job.pairing_opaque;
    if (privateLayer && (!glass || !layer || readback || blockHeight ||
                         (job.layer_phys & 3) || (job.layer_stride & 3))) return 0;
#else
    constexpr bool privateLayer = false;
#endif
    if (glass) {
        if (job.src || job.n || (layer && !privateLayer) || job.width > 8192 || job.height > 8192 || job.video_pitch < job.width * 4 ||
            (job.video_pitch & 3) || job.video_pitch > 8192 * 4) return 0;
    } else if (!readback && (!job.src || job.src_stride_px < job.width || (!job.n && !layer) || job.n > 100)) return 0;
    if (layer && job.n > 99) { ++cp.st.layer_refused; return 0; }   // the push page: 99 * 10 + 15 + 8 words
    const uint64_t dstBytes=uint64_t(job.dst_pitch)*(job.height-1)+uint64_t(job.width)*4;
    if (!(readback && glass) && (!CeDestinationAllowed(cp, job.dst_vram, dstBytes) ||
        uint64_t(job.dst_pitch) < uint64_t(job.width)*4)) {
        ++cp.st.refused; return 0;
    }
    const uintptr_t s = reinterpret_cast<uintptr_t>(job.src);
    const uintptr_t end = s + (uint64_t(job.height - 1) * job.src_stride_px + job.width) * 4;
    const uintptr_t lo = s & ~uintptr_t(0xfff), hi = (end + 0xfff) & ~uintptr_t(0xfff);
    const bool inside = cp.bb_hi && lo >= cp.bb_lo && hi <= cp.bb_hi;
    if (!glass && !readback && (!inside || v2p(cp.bb_lo) != cp.bb_pa_first || v2p(cp.bb_hi - 0x1000) != cp.bb_pa_last)) {
        if (!CeMapBackBuffer(bus, c, vram, cp, lo, hi, v2p)) { cp.broken = true; return -1; }
    }
    static uint32_t w[1024];   // one presenter, called under the nv-aux lock
    uint32_t n = 0;
    uint64_t bytes = 0;
    if (readback && !glass) {
        const uint32_t row = job.width * 4;
        bytes = uint64_t(row) * job.height;
        if (!CeMapLayer(bus, c, vram, cp, job.readback_phys, bytes)) return 0;
        const CeRect rect{kCeVaVram + job.dst_vram, kCeVaLayer + job.readback_phys,
                          job.dst_pitch, row, row, job.height};
        n += CeCopyWords(w + n, rect, false);
        ++cp.st.rects;
    } else if (glass) {
        const uint32_t row = job.width * 4;
        uint64_t extent = uint64_t(job.video_pitch) * (job.height - 1) + row;
        if (blockHeight) {
            if (job.video_pitch != ((row + 63u) & ~63u)) return 0;
            const uint32_t rowsPerBlock = 8u << (blockHeight - 1);
            extent = uint64_t(job.video_pitch) * ((job.height + rowsPerBlock - 1) & ~(rowsPerBlock - 1));
        }
        if (!CeMapGlass(bus, c, vram, cp, job.video_src, extent, blockHeight != 0)) {
            ++cp.st.refused;
            return cp.broken ? -1 : 0;
        }
        const uint64_t sourceBase = blockHeight ? kCeVaGlassBlock : kCeVaGlass;
        bytes = uint64_t(row) * job.height;
        if (readback && !CeMapLayer(bus, c, vram, cp, job.readback_phys, bytes)) return 0;
        const CeRect cr{sourceBase + job.video_src,
                        readback ? kCeVaLayer + job.readback_phys : kCeVaVram + job.dst_vram,
                        job.video_pitch, readback ? row : job.dst_pitch, row, job.height};
        n += CeOpaqueCopyWords(w + n, cr, blockHeight);
        ++cp.st.rects;
    }
    for (uint32_t i = 0; i < job.n; ++i) {
        NvCeRect r = job.rects[i];
        if (r.x0 < 0) r.x0 = 0;
        if (r.y0 < 0) r.y0 = 0;
        if (r.x1 > int32_t(job.width)) r.x1 = int32_t(job.width);
        if (r.y1 > int32_t(job.height)) r.y1 = int32_t(job.height);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        const uintptr_t sp = s + (uint64_t(r.y0) * job.src_stride_px + uint32_t(r.x0)) * 4;
        CeRect cr;
        cr.src = cp.bb_va + (sp - cp.bb_lo);
        cr.dst = kCeVaVram + job.dst_vram + uint64_t(r.y0) * job.dst_pitch + uint32_t(r.x0) * 4;
        cr.src_pitch = job.src_stride_px * 4; cr.dst_pitch = job.dst_pitch;
        cr.line_bytes = uint32_t(r.x1 - r.x0) * 4; cr.lines = uint32_t(r.y1 - r.y0);
        n += CeCopyWords(w + n, cr, false);
        bytes += uint64_t(cr.line_bytes) * cr.lines;
        ++cp.st.rects;
    }
    if (layer) {
        NvCeRect d = job.layer_dst;
        const bool fits = d.x0 >= 0 && d.y0 >= 0 && d.x1 <= int32_t(job.width) && d.y1 <= int32_t(job.height) &&
                          d.x1 > d.x0 && d.y1 > d.y0 && job.layer_stride >= uint32_t(d.x1 - d.x0) * 4;
        const uint64_t lbytes = fits ? uint64_t(job.layer_stride) * uint32_t(d.y1 - d.y0 - 1) + uint32_t(d.x1 - d.x0) * 4 : 0;
        // A failed layer map refuses the whole job (the caller copies it all with the CPU); the
        // existing mappings stay valid, so the CE path itself stays on.
        if (!fits || !CeMapLayer(bus, c, vram, cp, job.layer_phys, lbytes)) { ++cp.st.layer_refused; return 0; }
        CeRect cr;
        cr.src = kCeVaLayer + job.layer_phys;
        cr.dst = kCeVaVram + job.dst_vram + uint64_t(d.y0) * job.dst_pitch + uint32_t(d.x0) * 4;
        cr.src_pitch = job.layer_stride; cr.dst_pitch = job.dst_pitch;
        cr.line_bytes = uint32_t(d.x1 - d.x0) * 4; cr.lines = uint32_t(d.y1 - d.y0);
        n += CeOpaqueCopyWords(w + n, cr);
        bytes += uint64_t(cr.line_bytes) * cr.lines;
        ++cp.st.layer_copies; cp.st.layer_bytes += uint64_t(cr.line_bytes) * cr.lines;
    }
    if (!n) { *bytes_out = 0; return 0; }
    const uint32_t want = M2KeptKick(bus, c, vram, cp.k, cp.in, w, n, sync);
    if (!want) { cp.broken = true; cp.last_error = "kick"; return -1; }
    cp.inflight = want; cp.kick_us = bus.now_us(); cp.last_poll_us = cp.kick_us; cp.polls = 0; cp.job_bytes = bytes; ++cp.st.submits;
    cp.st.bytes += bytes; *bytes_out = bytes; *ticket = want;
    return 1;
}

// Wait for the kicked submission: 1 done, 0 not yet (budget spent, < kCeBudgetUs since the
// kick), -1 timed out (CE broken). budget_us 0 = just check.
template <class Bus, class Poll>
inline int CePresentWait(Bus& bus, CePresent& cp, uint32_t ticket, uint32_t budget_us, Poll poll) {
    if (!cp.inflight || cp.inflight != ticket) return cp.broken ? -1 : 1;
    const uint64_t t0 = bus.now_us();
    bool blocked = false;
    for (;;) {
        if (M2KeptDone(cp.k, cp.in, ticket)) {
            const uint32_t us = uint32_t(bus.now_us() - cp.kick_us);
            cp.st.us_sum += us; if (us > cp.st.us_max) cp.st.us_max = us;
            cp.st.wait_us_sum += bus.now_us() - t0; if (blocked) ++cp.st.waits_blocked;
            cp.inflight = 0; ++cp.st.frames;
            return 1;
        }
        const uint64_t now = bus.now_us();
        const uint64_t gap = now - cp.last_poll_us;
        cp.last_poll_us = now; ++cp.polls;
        if (now - cp.kick_us > kCeBudgetUs) {
            CeTimeout& t = cp.last_timeout;
            t.at_us = now; t.kick_age_us = now - cp.kick_us; t.poll_gap_us = gap; t.spin_us = now - t0;
            t.job_bytes = cp.job_bytes; t.want = ticket; t.polls = cp.polls;
            t.sem = __atomic_load_n(reinterpret_cast<const uint32_t*>(cp.in.sem.cpu), __ATOMIC_ACQUIRE);
            cp.last_error = "semaphore timeout"; ++cp.st.timeouts; cp.broken = true; cp.inflight = 0; return -1;
        }
        if (now - t0 >= budget_us) { cp.st.wait_us_sum += now - t0; return 0; }
        blocked = true;
        poll();
    }
}

// Kick + wait (synchronous form; the host tests and simple callers).
template <class Bus, class VramIo, class V2P, class Sync, class Poll>
inline int CePresentRun(Bus& bus, const ChipOps& c, VramIo& vram, CePresent& cp, const NvCeJob& job, V2P v2p, Sync& sync,
                        Poll poll, uint64_t* bytes_out) {
    uint32_t t = 0;
    const int k = CePresentKick(bus, c, vram, cp, job, v2p, sync, bytes_out, &t);
    if (k != 1) return k;
    return CePresentWait(bus, cp, t, kCeBudgetUs + 1000, poll);
}

} // namespace brook::nvgsp
