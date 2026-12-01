#pragma once
// Page-size census (`nv-gsp vm census`): the leaves VmPages::Map (nv_vm_pages.h) writes for one
// binding into empty tables, and why bytes sit on smaller leaves than the maximum. Pure; the
// host test drives the real VmPages with the same ranges so the two cannot drift.
// VmPages::Choose walks from va: a 2 MiB leaf when limit >= 21, >= 2 MiB remain and va and pa
// are both 2 MiB aligned; else a 64 KiB leaf when limit >= 16, >= 64 KiB remain and both are
// 64 KiB aligned; else 4 KiB. va and pa advance together, so a large leaf needs va == pa modulo
// its size; the result is 4 KiB head, 64 KiB head, 2 MiB core, 64 KiB tail, 4 KiB tail.
#include <stdint.h>

namespace brook::nvgsp {

enum PageCause4k : uint8_t { kC4Gart, kC4Small, kC4VaMisaligned, kC4Edges, kC4MaxShift, kC4InSparse, kC4Count };
enum PageCause64k : uint8_t { kC64Lt2m, kC64Misaligned2m, kC64Edges2m, kC64MaxShift, kC64Count };
inline constexpr const char* kPageCause4k[kC4Count] = {"gart", "small", "va_misaligned", "edges", "max_shift", "in_sparse"};
inline constexpr const char* kPageCause64k[kC64Count] = {"lt_2m", "misaligned_2m", "edges_2m", "max_shift"};

struct PageCensus {
    uint64_t b4k = 0, b64k = 0, b2m = 0;
    uint64_t c4k[kC4Count] = {}, c64k[kC64Count] = {};   // b4k and b64k split by cause
    void Add(const PageCensus& o) {
        b4k += o.b4k; b64k += o.b64k; b2m += o.b2m;
        for (uint32_t i = 0; i < kC4Count; ++i) c4k[i] += o.c4k[i];
        for (uint32_t i = 0; i < kC64Count; ++i) c64k[i] += o.c64k[i];
    }
    uint8_t Cause4k() const { uint8_t w = 0; for (uint8_t i = 1; i < kC4Count; ++i) if (c4k[i] > c4k[w]) w = i; return w; }
};
struct VaRange { uint64_t va, bytes; };

// One binding of `bytes` (4 KiB multiple) at va onto pa, into VA with no existing tables.
inline PageCensus PredictPages(uint64_t va, uint64_t pa, uint64_t bytes, bool gart, uint8_t limit) {
    constexpr uint64_t B = 1ull << 16, H = 1ull << 21;
    PageCensus c;
    auto small = [&](uint64_t n, PageCause4k why) { c.b4k += n; c.c4k[why] += n; };
    auto big = [&](uint64_t n, PageCause64k why) { c.b64k += n; c.c64k[why] += n; };
    if (gart) { small(bytes, kC4Gart); return c; }   // NvdVasMap passes limit 12 for system memory
    if (limit < 16) { small(bytes, kC4MaxShift); return c; }
    if (bytes < B) { small(bytes, kC4Small); return c; }
    if ((va ^ pa) & (B - 1)) { small(bytes, kC4VaMisaligned); return c; }
    const uint64_t head = (B - (va & (B - 1))) & (B - 1);
    if (bytes - head < B) { small(bytes, kC4Edges); return c; }   // no aligned 64 KiB inside
    const uint64_t core = (bytes - head) & ~(B - 1);
    small(bytes - core, kC4Edges);
    if (limit < 21) { big(core, kC64MaxShift); return c; }
    if (bytes < H) { big(core, kC64Lt2m); return c; }
    if ((va ^ pa) & (H - 1)) { big(core, kC64Misaligned2m); return c; }
    const uint64_t at = va + head, head2 = (H - (at & (H - 1))) & (H - 1);
    const uint64_t huge = core >= head2 + H ? (core - head2) & ~(H - 1) : 0;
    c.b2m = huge;
    big(core - huge, kC64Edges2m);
    return c;
}
// The same binding overlapping sparse reservations `holes` (sorted, disjoint). A sparse unmap
// fills the SPT with volatile holes, Choose never promotes over a non-zero SPTE, and the SPT it
// adds to every touched PD0 rules out 2 MiB there: overlapped bytes stay 4 KiB and the rest
// behaves as separate bindings either side.
inline PageCensus PredictPagesAround(uint64_t va, uint64_t pa, uint64_t bytes, bool gart, uint8_t limit,
                                     const VaRange* holes, uint32_t n) {
    PageCensus c;
    uint64_t at = va;
    const uint64_t end = va + bytes;
    for (uint32_t i = 0; i <= n && at < end; ++i) {
        const uint64_t h0 = i < n ? (holes[i].va > at ? holes[i].va : at) : end;
        const uint64_t lo = h0 < end ? h0 : end;
        if (lo > at) c.Add(PredictPages(at, pa + (at - va), lo - at, gart, limit));
        if (i == n) break;
        const uint64_t h1 = holes[i].va + holes[i].bytes < end ? holes[i].va + holes[i].bytes : end;
        if (h1 > lo) {
            const PageCause4k why = gart ? kC4Gart : kC4InSparse;
            c.b4k += h1 - lo; c.c4k[why] += h1 - lo;
        }
        if (h1 > at) at = h1;
    }
    return c;
}

}  // namespace brook::nvgsp
