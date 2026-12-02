#pragma once
// `nv-gsp vm census`: live page sizes of one nv-drm file, from its mapping list (not the page
// tables), predicted with nv_gsp/nv_page_census.h. The caller holds the file lock (the one
// VM_BIND runs under). Read-only. Where the real tables can differ (history the list does not
// keep): a partial unmap demotes the surviving neighbours of a split 64 KiB or 2 MiB leaf to
// 4 KiB for good (VmPages never promotes); the remnants are counted in `split`. A 2 MiB block
// keeps its LPT/SPT once any 4/64 KiB leaf or sparse hole was written in it, so a later 2 MiB
// binding there gets 64 KiB leaves; the census still predicts 2 MiB.
#include "nv_drm_core.h"
#include "nv_gsp/nv_page_census.h"

namespace brook::nvdrm {

constexpr uint32_t kCensusClasses = 6, kCensusTop = 12, kCensusHoles = 8;
inline constexpr uint64_t kCensusClassBelow[kCensusClasses - 1] = {64ull << 10, 1ull << 20, 2ull << 20, 16ull << 20, 128ull << 20};
inline constexpr const char* kCensusClassName[kCensusClasses] = {"lt_64k", "64k_1m", "1m_2m", "2m_16m", "16m_128m", "ge_128m"};
struct CensusTotals {
    nvgsp::PageCensus pages;          // every memory-backed byte (GART counts as 4 KiB, cause gart)
    uint64_t gart = 0, sparse = 0;    // GART bytes; unbacked sparse reservations (not mapped memory)
    uint64_t split = 0;               // remnants of partial unmaps (their real leaves may be 4 KiB)
    uint32_t maps = 0, sparse_maps = 0, approx = 0;   // approx: more sparse overlaps than kCensusHoles
    // VRAM bytes by the PTE kind the MAP wrote (TU102 kinds 0x00-0x0f; others in kind_other), and
    // the compressed share: kinds 0x08-0x0e, which BindApply keeps only on comptag-backed leaves.
    static constexpr uint32_t kKinds = 16;
    uint64_t kind_bytes[kKinds] = {}, kind_other = 0, compressed = 0;
    uint32_t compressed_maps = 0;
    void Add(const CensusTotals& o) {
        pages.Add(o.pages); gart += o.gart; sparse += o.sparse; split += o.split;
        maps += o.maps; sparse_maps += o.sparse_maps; approx += o.approx;
        for (uint32_t k = 0; k < kKinds; ++k) kind_bytes[k] += o.kind_bytes[k];
        kind_other += o.kind_other; compressed += o.compressed; compressed_maps += o.compressed_maps;
    }
    uint64_t Vram4k() const { return pages.b4k - pages.c4k[nvgsp::kC4Gart]; }
};
struct CensusClass { uint64_t bytes = 0, b4k = 0; uint32_t count = 0; };
struct CensusRow { uint64_t va = 0, bytes = 0, bo_size = 0, bo_offset = 0, b4k = 0; uint8_t kind = 0, cause = 0; bool in_sparse = false, split = false; };
struct CensusDetail {   // VRAM mappings only
    CensusClass cls[kCensusClasses];
    CensusRow top[kCensusTop];        // the largest mappings with 4 KiB bytes, largest first
    uint32_t ntop = 0;
    void Offer(const CensusRow& r) {
        if (ntop == kCensusTop && top[ntop - 1].bytes >= r.bytes) return;
        uint32_t i = ntop < kCensusTop ? ntop++ : ntop - 1;
        for (; i && top[i - 1].bytes < r.bytes; --i) top[i] = top[i - 1];
        top[i] = r;
    }
};

// Accumulates into t (and d): call once per file of a process to merge them.
inline void CensusFile(File& f, CensusTotals& t, CensusDetail* d) {
    const uint8_t limit = f.dev ? f.dev->vm_max_page_shift : 12;
    const Mapping* below = nullptr;   // latest sparse region before the cursor (regions are disjoint)
    for (uint32_t i = 0; i < f.nmaps; ++i) {
        const Mapping& m = f.maps[i];
        if (m.sparse) { t.sparse += m.range; ++t.sparse_maps; below = &m; continue; }
        const Bo* b = FindBo(f, m.bo);
        if (!b) continue;
        const uint64_t end = m.va + m.range;
        nvgsp::VaRange holes[kCensusHoles];
        uint32_t nh = 0;
        if (below && below->va + below->range > m.va) holes[nh++] = {below->va, below->range};
        // Later entries below `end` can only be sparse regions (memory maps never overlap).
        for (uint32_t j = i + 1; j < f.nmaps && f.maps[j].va < end; ++j)
            if (f.maps[j].sparse) { if (nh < kCensusHoles) holes[nh++] = {f.maps[j].va, f.maps[j].range}; else ++t.approx; }
        const bool gart = b->aper() == Aper::Sys;
        const nvgsp::PageCensus c = nvgsp::PredictPagesAround(m.va, b->backing + m.bo_offset, m.range, gart, limit, holes, nh);
        t.pages.Add(c); ++t.maps;
        if (gart) t.gart += m.range;
        if (m.split) t.split += m.range;
        if (!gart) {
            if (m.kind < CensusTotals::kKinds) t.kind_bytes[m.kind] += m.range; else t.kind_other += m.range;
            if (nvgsp::gmmu::Tu102Compressible(m.kind)) { t.compressed += m.range; ++t.compressed_maps; }
        }
        if (!d || gart) continue;
        uint32_t k = 0;
        while (k + 1 < kCensusClasses && m.range >= kCensusClassBelow[k]) ++k;
        d->cls[k].bytes += m.range; d->cls[k].b4k += c.b4k; ++d->cls[k].count;
        if (c.b4k) d->Offer({m.va, m.range, b->size, m.bo_offset, c.b4k, m.kind, c.Cause4k(), nh != 0, m.split});
    }
}

}  // namespace brook::nvdrm
