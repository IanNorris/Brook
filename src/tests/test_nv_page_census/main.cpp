// Live page-size census (nv_gsp/nv_page_census.h, nv_drm_page_census.h) against the real
// VmPages builder: per-binding predictions, sparse overlaps, the history cases it cannot see,
// a file driven through VM_BIND with the builder behind it, and the walk time at 50,000 maps.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <vector>
#include "nv_drm_core.h"
#include "nv_drm_page_census.h"
#include "nv_vram_heap.h"
#include "nv_gsp/nv_vm_pages.h"

extern "C" void* kmalloc(uint64_t n) { return std::malloc(n); }
extern "C" void kfree(void* p) { std::free(p); }
namespace brook {
void KMutexInit(KMutex* m) { *m = {}; }
void KMutexLock(KMutex* m) { uint32_t e = 0; while (!__atomic_compare_exchange_n(&m->locked, &e, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { e = 0; std::this_thread::yield(); } }
void KMutexUnlock(KMutex* m) { __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE); }
}

using namespace brook;
using namespace brook::nvgsp;
constexpr uint64_t S = 4096, B = 64 << 10, H = 2 << 20;

// Sparse table pages in two apertures (as test_nv_gsp_gmmu).
struct Mem {
    std::map<uint64_t, std::vector<uint8_t>> vid, sys;
    uint64_t next_vid = 0x1000000, next_sys = 0x80000000;
    std::map<uint64_t, std::vector<uint8_t>>& M(Aperture a) { return a == Aperture::Video ? vid : sys; }
    bool alloc(uint64_t* a, Aperture* ap) { *ap = Aperture::Video; *a = (next_vid += 0x1000); M(*ap)[*a].assign(0x1000, 0); return true; }
    uint64_t rd64(Aperture a, uint64_t addr) {
        auto& m = M(a); auto it = m.find(addr & ~0xfffull);
        if (it == m.end()) return 0;
        uint64_t v; std::memcpy(&v, it->second.data() + (addr & 0xfff), 8); return v;
    }
    void wr64(Aperture a, uint64_t addr, uint64_t v) {
        auto& pg = M(a)[addr & ~0xfffull]; if (pg.empty()) pg.assign(0x1000, 0);
        std::memcpy(pg.data() + (addr & 0xfff), &v, 8);
    }
};
struct Tables {
    Mem m; GmmuBuilder<Mem> b{m, kGmmuV2};
    Tables() { assert(b.Init()); }
    // Live leaves under [va, va+bytes): bytes per leaf size, from the software walker.
    void Leaves(uint64_t va, uint64_t bytes, uint64_t out[3]) {
        for (uint64_t a = va; a < va + bytes; a += S) {
            const Translation t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, a);
            assert(t.ok);
            out[t.page_shift == 21 ? 2 : t.page_shift == 16 ? 1 : 0] += S;
        }
    }
};

static void Check(const PageCensus& c, const VmPageWrites& w, uint64_t bytes) {
    assert(c.b4k == w.small * S && c.b64k == w.big * B && c.b2m == w.huge * H);
    assert(c.b4k + c.b64k + c.b2m == bytes);
    uint64_t s4 = 0, s64 = 0;
    for (auto x : c.c4k) s4 += x;
    for (auto x : c.c64k) s64 += x;
    assert(s4 == c.b4k && s64 == c.b64k);
}
static void One(uint64_t va, uint64_t pa, uint64_t bytes, uint8_t limit, bool gart) {
    Tables t; VmPageWrites w;
    assert(VmPages(t.b).Map(va, pa, bytes, gart ? 12 : limit, gart ? Aperture::SysCoh : Aperture::Video, 0, w));
    Check(PredictPages(va, pa, bytes, gart, limit), w, bytes);
}

static void TestPredictions() {
    const uint64_t va0 = 0x40000000, pa0 = 0x200000000ull;
    struct E { uint64_t dva, dpa, bytes; };
    const E edges[] = {{0, 0, S}, {0, 0, B - S}, {0, 0, B}, {0, 0, B + S}, {S, S, B}, {S, S, 2 * B}, {S, 0, 4 * B},
                       {0, 0, H}, {0, 0, H - S}, {0, 0, H + S}, {B, B, H}, {B, B, 2 * H}, {B, 0, 3 * H}, {0, B, 3 * H},
                       {S, S, 3 * H + 5 * S}, {H - S, H - S, H + 2 * S}, {H - B, H - B, H + B}, {3 * S, 3 * S, 2 * B - 3 * S},
                       {0, H, 5 * H}, {0, 0, 64ull << 20}, {4 * S, 4 * S, 64ull << 20}};
    for (const auto& e : edges)
        for (uint8_t limit : {12, 16, 21})
            for (bool gart : {false, true}) One(va0 + e.dva, pa0 + e.dpa, e.bytes, limit, gart);
    {   // named causes
        auto c = PredictPages(va0 + S, pa0 + S, 3 * H + 5 * S, false, 21);
        assert(c.c4k[kC4Edges] == B - S + 6 * S && c.b2m == 2 * H && c.c64k[kC64Edges2m] == H - B);
        assert(PredictPages(va0 + S, pa0, 4 * B, false, 21).c4k[kC4VaMisaligned] == 4 * B);
        assert(PredictPages(va0, pa0, B - S, false, 21).c4k[kC4Small] == B - S);
        assert(PredictPages(va0, pa0, H, false, 16).c64k[kC64MaxShift] == H);
        assert(PredictPages(va0, pa0, H, false, 12).c4k[kC4MaxShift] == H);
        assert(PredictPages(va0, pa0 + B, 3 * H, false, 21).c64k[kC64Misaligned2m] == 3 * H);
        assert(PredictPages(va0, pa0, H - B, false, 21).c64k[kC64Lt2m] == H - B);
        assert(PredictPages(va0, pa0, H, true, 21).c4k[kC4Gart] == H);
    }
    std::mt19937_64 rng(2080);
    auto pick = [&](uint64_t span) {   // biased towards 2 MiB / 64 KiB alignment and near misses
        switch (rng() % 5) {
            case 0: return (rng() % (span / H)) * H;
            case 1: return (rng() % (span / B)) * B;
            case 2: return (rng() % (span / H)) * H + (rng() % 3 ? B : S) * (1 + rng() % 3);
            case 3: return (rng() % (span / H)) * H + H - S * (1 + rng() % 20);
            default: return (rng() % (span / S)) * S;
        }
    };
    for (int i = 0; i < 4000; ++i) {
        const uint64_t va = va0 + pick(1ull << 32), pa = pa0 + (rng() % 2 ? va % (16 * H) : pick(1ull << 32));
        uint64_t bytes = 0;
        switch (rng() % 4) {
            case 0: bytes = S * (1 + rng() % 40); break;
            case 1: bytes = B * (1 + rng() % 40) + S * (rng() % 3); break;
            case 2: bytes = H * (1 + rng() % 6) + B * (rng() % 4) + S * (rng() % 4); break;
            default: bytes = S * (1 + rng() % 4096); break;
        }
        One(va, pa, bytes, uint8_t(std::vector<int>{12, 16, 21}[rng() % 3]), rng() % 8 == 0);
    }
    std::printf("census predictions: %zu edge cases x6, 4000 random ranges match VmPages\n", sizeof(edges) / sizeof(edges[0]));
}

// Sparse reservations under a binding: their bytes stay 4 KiB, the rest maps as if split.
static void TestSparse() {
    std::mt19937_64 rng(11);
    for (int i = 0; i < 1500; ++i) {
        Tables t; VmPageWrites w;
        const uint64_t va = 0x80000000ull + (rng() % 4) * H + (rng() % 2 ? 0 : B * (rng() % 32)), pa = 0x300000000ull + (va & (4 * H - 1));
        const uint64_t bytes = H * (1 + rng() % 4) + B * (rng() % 8) + S * (rng() % 3);
        std::vector<VaRange> holes;
        for (uint64_t at = va - 3 * B; holes.size() < 3;) {   // up to three disjoint holes, maybe straddling an end
            at += (rng() % 3 ? B : S) * (1 + rng() % 40);
            const uint64_t len = (rng() % 2 ? B : S) * (1 + rng() % 24);
            if (at + len > va + bytes + 3 * B) break;
            holes.push_back({at, len});
            at += len;
        }
        for (const auto& h : holes) assert(VmPages(t.b).Unmap(h.va, h.bytes, true, w));
        w = {};
        assert(VmPages(t.b).Map(va, pa, bytes, 21, Aperture::Video, 0, w));
        std::vector<VaRange> over;
        for (const auto& h : holes) if (h.va < va + bytes && h.va + h.bytes > va) over.push_back(h);
        Check(PredictPagesAround(va, pa, bytes, false, 21, over.data(), uint32_t(over.size())), w, bytes);
    }
    {   // wholly inside one reservation: all 4 KiB, cause in_sparse (NVK sparse residency)
        Tables t; VmPageWrites w;
        assert(VmPages(t.b).Unmap(0x80000000ull, 8 * H, true, w)); w = {};
        assert(VmPages(t.b).Map(0x80000000ull + H, 0x300000000ull, 2 * H, 21, Aperture::Video, 0, w));
        const VaRange r{0x80000000ull, 8 * H};
        const auto c = PredictPagesAround(0x80000000ull + H, 0x300000000ull, 2 * H, false, 21, &r, 1);
        Check(c, w, 2 * H);
        assert(c.c4k[kC4InSparse] == 2 * H);
    }
    std::printf("census sparse overlaps: 1500 random bindings match VmPages\n");
}

// What a mapping list cannot tell: survivors of a split leaf stay 4 KiB, and a 2 MiB block
// that ever held smaller leaves keeps its tables, so a later 2 MiB binding gets 64 KiB leaves.
static void TestHistory() {
    Tables t; VmPageWrites w;
    const uint64_t va = 0x40000000, pa = 0x200000000ull;
    assert(VmPages(t.b).Map(va, pa, 2 * H, 21, Aperture::Video, 0, w) && w.huge == 2);
    assert(VmPages(t.b).Unmap(va, B, false, w) && w.split_huge == 1);
    uint64_t real[3] = {};
    t.Leaves(va + B, 2 * H - B, real);
    const auto c = PredictPages(va + B, pa + B, 2 * H - B, false, 21);
    assert(c.b64k == H - B && c.b2m == H);                  // the census for the remnant
    assert(real[0] == H - B && real[1] == 0 && real[2] == H);   // the tables: the split block is 4 KiB
    assert(VmPages(t.b).Unmap(va + B, 2 * H - B, false, w));
    w = {};
    assert(VmPages(t.b).Map(va, pa, H, 21, Aperture::Video, 0, w) && w.huge == 0 && w.big == H / B);
    // A 64 KiB leaf split by a 4 KiB unmap: its 15 survivors are 4 KiB until unmapped.
    Tables u; w = {};
    assert(VmPages(u.b).Map(va, pa, 4 * B, 16, Aperture::Video, 0, w) && w.big == 4);
    assert(VmPages(u.b).Unmap(va + B, S, false, w) && w.split_big == 1);
    uint64_t r2[3] = {};
    u.Leaves(va, B, r2); u.Leaves(va + B + S, 3 * B - S, r2);
    assert(r2[0] == B - S && r2[1] == 3 * B);
    // ...while an unmap of whole leaves leaves no trace for 64 KiB rebinding.
    assert(VmPages(u.b).Unmap(va, 4 * B, false, w)); w = {};
    assert(VmPages(u.b).Map(va, pa, 4 * B, 16, Aperture::Video, 0, w) && w.big == 4);
    std::printf("census history: split survivors and kept tables differ as documented\n");
}

// ---- a file through VM_BIND, the real builder behind its backend -------------------------
struct Rig {
    nvdrm::VramHeap vram; Tables tables; uint64_t cookie = 0x1000;
};
static Rig* g_rig;
static nvdrm::Backend RigBackend() {
    nvdrm::Backend be{};
    be.ctx = nullptr;
    be.vram_alloc = [](void*, uint64_t bytes, uint64_t align, uint64_t* pa) { return g_rig->vram.Alloc(bytes, align, pa); };
    be.vram_free = [](void*, uint64_t pa, uint64_t bytes) { assert(g_rig->vram.Release(pa, bytes)); };
    be.sys_alloc = [](void*, uint64_t, uint64_t* c) { *c = g_rig->cookie++; return true; };
    be.sys_free = [](void*, uint64_t) {};
    be.vas_create = [](void*, uint64_t, uint64_t, uint32_t* v) { *v = 1; return true; };
    be.vas_destroy = [](void*, uint32_t) { return true; };
    be.vas_map = [](void*, uint32_t, uint64_t va, nvdrm::Aper a, uint64_t backing, uint64_t off, uint64_t bytes, uint8_t kind, bool) {
        VmPageWrites w; const bool sys = a == nvdrm::Aper::Sys;
        return VmPages(g_rig->tables.b).Map(va, sys ? (backing << 20) + off : backing + off, bytes, sys ? 12 : 21,
                                            sys ? Aperture::SysCoh : Aperture::Video, kind, w); };
    be.vas_unmap = [](void*, uint32_t, uint64_t va, uint64_t bytes, bool sparse) { VmPageWrites w; return VmPages(g_rig->tables.b).Unmap(va, bytes, sparse, w); };
    be.vas_flush = [](void*, uint32_t) { return true; };
    return be;
}
static const nvdrm::UserAccess U{nullptr,
    [](void*, void* d, uint64_t s, uint64_t n) { if (!s) return false; memcpy(d, reinterpret_cast<void*>(s), n); return true; },
    [](void*, uint64_t d, const void* s, uint64_t n) { if (!d) return false; memcpy(reinterpret_cast<void*>(d), s, n); return true; },
    [](void*) { return uint64_t(1000); },
    [](void*) { return true; }};
static int64_t NvIo(nvdrm::File& f, uint32_t nr, void* p, uint32_t n) {
    return nvdrm::Ioctl(f, U, (3ull << 30) | (uint64_t(n) << 16) | ('d' << 8) | (nvdrm::kDrmCommandBase + nr), uint64_t(p));
}
static uint32_t NewBo(nvdrm::File& f, uint64_t size, uint32_t domain) {
    nvdrm::GemNew n{}; n.info.size = size; n.info.domain = domain;
    return NvIo(f, nvdrm::NV_GEM_NEW, &n, sizeof(n)) == 0 ? n.info.handle : 0;
}
static int64_t Bind(nvdrm::File& f, nvdrm::BindOp op) {
    nvdrm::VmBind v{}; v.op_count = 1; v.op_ptr = uint64_t(&op);
    return NvIo(f, nvdrm::NV_VM_BIND, &v, sizeof(v));
}
static nvdrm::BindOp MapOp(uint32_t h, uint64_t va, uint64_t range, uint64_t off = 0, uint32_t kind = 0) { return {nvdrm::VM_BIND_OP_MAP, kind, h, 0, va, off, range}; }
static nvdrm::BindOp UnmapOp(uint64_t va, uint64_t range) { return {nvdrm::VM_BIND_OP_UNMAP, 0, 0, 0, va, 0, range}; }
static nvdrm::BindOp SparseOp(uint64_t va, uint64_t range) { return {nvdrm::VM_BIND_OP_MAP, nvdrm::VM_BIND_SPARSE, 0, 0, va, 0, range}; }
// Live leaves of every memory mapping, walked in the builder's tables.
static void Live(nvdrm::File& f, uint64_t out[3]) {
    for (uint32_t i = 0; i < f.nmaps; ++i) if (!f.maps[i].sparse) g_rig->tables.Leaves(f.maps[i].va, f.maps[i].range, out);
}

static void TestFile() {
    static Rig rig; g_rig = &rig;
    rig.vram.Init(0x100000000ull, 0x100000000ull + (1ull << 30));
    static const nvdrm::Backend be = RigBackend();
    static nvdrm::DeviceInfo dev; dev.valid = true; dev.vm_max_page_shift = 21; dev.tu102_page_experiment = true;
    static nvdrm::File f; f.Init(&dev, &be);
    nvdrm::NvVmInit vm{nvdrm::kKernelVaBase, nvdrm::kVasLimit - nvdrm::kKernelVaBase};   // NVK's private VA split (as the accounting test)
    assert(NvIo(f, nvdrm::NV_VM_INIT, &vm, sizeof(vm)) == 0);
    const uint32_t big = NewBo(f, 8 * H + 5 * S, nvdrm::GEM_DOMAIN_VRAM);   // 2 MiB placed, 4 KiB tail
    const uint32_t mid = NewBo(f, 5 * B, nvdrm::GEM_DOMAIN_VRAM);           // 64 KiB placed
    const uint32_t tiny = NewBo(f, 3 * S, nvdrm::GEM_DOMAIN_VRAM);
    const uint32_t gart = NewBo(f, 4 * B, nvdrm::GEM_DOMAIN_GART);
    const uint32_t res = NewBo(f, 4 * H, nvdrm::GEM_DOMAIN_VRAM);
    assert(big && mid && tiny && gart && res && !(nvdrm::FindBo(f, big)->backing & (H - 1)));
    const uint64_t base = 0x1000000000ull;
    assert(Bind(f, MapOp(big, base, 8 * H + 5 * S, 0, 6)) == 0);              // 2 MiB aligned VA (NVK_BROOK_LARGE_VA)
    assert(Bind(f, MapOp(big, base + 16 * H + S, 4 * H, H)) == 0);            // VA off by 4 KiB: va_misaligned
    assert(Bind(f, MapOp(mid, base + 24 * H, 5 * B)) == 0);
    assert(Bind(f, MapOp(tiny, base + 25 * H, 3 * S)) == 0);
    assert(Bind(f, MapOp(gart, base + 26 * H, 4 * B)) == 0);
    assert(Bind(f, SparseOp(base + 32 * H, 8 * H)) == 0);                     // a sparse resource...
    assert(Bind(f, MapOp(res, base + 33 * H, 2 * H, 2 * H)) == 0);            // ...with one tile bound
    nvdrm::CensusTotals t; nvdrm::CensusDetail d;
    nvdrm::CensusFile(f, t, &d);
    uint64_t real[3] = {};
    Live(f, real);
    assert(t.Vram4k() + t.gart == real[0] && t.pages.b64k == real[1] && t.pages.b2m == real[2]);
    assert(t.pages.b2m == 8 * H && t.pages.c4k[nvgsp::kC4Edges] == 5 * S &&
           t.pages.c4k[nvgsp::kC4VaMisaligned] == 4 * H && t.pages.c4k[nvgsp::kC4Small] == 3 * S &&
           t.pages.c4k[nvgsp::kC4InSparse] == 2 * H && t.gart == 4 * B && t.sparse == 8 * H && t.maps == 6 && !t.split);
    assert(t.pages.c64k[nvgsp::kC64Lt2m] == 5 * B);
    assert(d.cls[0].count == 1 && d.cls[1].count == 1 && d.cls[3].count == 2 && d.cls[4].count == 1 && d.cls[3].b4k == 6 * H);
    assert(d.ntop == 4 && d.top[0].bytes == 8 * H + 5 * S && d.top[0].kind == 6 && d.top[0].cause == nvgsp::kC4Edges);
    assert(d.top[1].bytes == 4 * H && d.top[1].cause == nvgsp::kC4VaMisaligned && d.top[1].bo_offset == H);
    assert(d.top[2].in_sparse && d.top[2].cause == nvgsp::kC4InSparse && d.top[3].cause == nvgsp::kC4Small);
    // A partial unmap inside a 2 MiB leaf: the list (and census) say 64 KiB + 2 MiB for the
    // remnant; the tables hold its demoted block on 4 KiB. split_bytes flags the difference.
    assert(Bind(f, UnmapOp(base, B)) == 0);
    nvdrm::CensusTotals t2; nvdrm::CensusFile(f, t2, nullptr);
    uint64_t real2[3] = {};
    Live(f, real2);
    assert(t2.split == 8 * H + 5 * S - B && t2.pages.b2m == 7 * H && real2[2] == 7 * H);
    assert(t2.Vram4k() + t2.gart + (H - B) == real2[0] && t2.pages.b64k == real2[1] + (H - B));
    // Whole-mapping unmaps leave no remnants.
    assert(Bind(f, UnmapOp(base + 24 * H, 5 * B)) == 0);
    nvdrm::CensusTotals t3; nvdrm::CensusFile(f, t3, nullptr);
    assert(t3.maps == 5 && t3.split == t2.split);
    f.Close();
    std::printf("census file: VM_BIND sequence matches the walked tables (split remnant flagged)\n");
}

// ---- compression through GEM_NEW and VM_BIND (nv-drm-compression admitted) -------------------
static uint32_t g_l2_flushes = 0;
static nvdrm::Backend CompressedBackend() {
    nvdrm::Backend be = RigBackend();
    be.vas_map = [](void*, uint32_t, uint64_t va, nvdrm::Aper a, uint64_t backing, uint64_t off, uint64_t bytes, uint8_t kind, bool) {
        VmPageWrites w; const bool sys = a == nvdrm::Aper::Sys;
        return VmPages(g_rig->tables.b).Map(va, sys ? (backing << 20) + off : backing + off, bytes, sys ? 12 : 21,
                                            sys ? Aperture::SysCoh : Aperture::Video, kind, w, false, !sys); };
    be.l2_flush = [](void*) { ++g_l2_flushes; };
    return be;
}
static uint32_t NewTiled(nvdrm::File& f, uint64_t size, uint32_t domain, uint8_t kind, int64_t* rc = nullptr,
                         uint32_t* tile_flags = nullptr, uint32_t* out_domain = nullptr) {
    nvdrm::GemNew n{}; n.info.size = size; n.info.domain = domain; n.info.tile_flags = uint32_t(kind) << 8; n.align = 0x10000;
    const int64_t r = NvIo(f, nvdrm::NV_GEM_NEW, &n, sizeof(n));
    if (rc) *rc = r;
    if (tile_flags) *tile_flags = n.info.tile_flags;
    if (out_domain) *out_domain = n.info.domain;
    return r == 0 ? n.info.handle : 0;
}
static void TestCompressedFile() {
    static Rig rig; g_rig = &rig;
    rig.vram.Init(0x100000000ull, 0x100000000ull + (1ull << 30));
    static const nvdrm::Backend be = CompressedBackend();
    static nvdrm::DeviceInfo dev; dev.valid = true; dev.vm_max_page_shift = 21; dev.tu102_page_experiment = true;
    dev.compression = true; dev.legacy_mappable_gart = true;   // MAPPABLE VRAM is placed in GART
    static nvdrm::File f; f.Init(&dev, &be);
    nvdrm::NvVmInit vm{nvdrm::kKernelVaBase, nvdrm::kVasLimit - nvdrm::kKernelVaBase};
    assert(NvIo(f, nvdrm::NV_VM_INIT, &vm, sizeof(vm)) == 0);
    nvdrm::NvGetparam gp{nvdrm::GP_BROOK_COMPRESSION, 0};
    assert(NvIo(f, nvdrm::NV_GETPARAM, &gp, sizeof(gp)) == 0 && gp.value == 1);

    // GEM_NEW: compressible kinds force VRAM; MAPPABLE and GART-only are demoted; invalid kinds refused.
    uint32_t tf = 0, dom = 0; int64_t rc = 0;
    const uint32_t color = NewTiled(f, 4 * H, nvdrm::GEM_DOMAIN_VRAM | nvdrm::GEM_DOMAIN_GART | nvdrm::GEM_DOMAIN_NO_SHARE, 0x09, &rc, &tf, &dom);
    assert(color && tf == 0x900 && dom == (nvdrm::GEM_DOMAIN_VRAM | nvdrm::GEM_DOMAIN_NO_SHARE) && nvdrm::FindBo(f, color)->compressed);
    assert(g_l2_flushes == 1);   // before its first use
    const uint32_t depth = NewTiled(f, 5 * B, nvdrm::GEM_DOMAIN_VRAM | nvdrm::GEM_DOMAIN_NO_SHARE, 0x0b, &rc, &tf);
    assert(depth && tf == 0xb00 && nvdrm::FindBo(f, depth)->compressed && !(nvdrm::FindBo(f, depth)->backing & (B - 1)));
    const uint32_t mapped = NewTiled(f, 2 * B, nvdrm::GEM_DOMAIN_VRAM | nvdrm::GEM_DOMAIN_MAPPABLE, 0x09, &rc, &tf);
    assert(mapped && tf == 0x600 && !nvdrm::FindBo(f, mapped)->compressed);
    const uint32_t gart = NewTiled(f, 2 * B, nvdrm::GEM_DOMAIN_GART, 0x0e, &rc, &tf);
    assert(gart && tf == 0x500 && !nvdrm::FindBo(f, gart)->compressed);
    // Shareable (no NO_SHARE: NVK memory with export/import handle types, e.g. a WSI or DRI3
    // image): demoted, so it stays exportable and every importer sees an uncompressed kind.
    const uint32_t shareable = NewTiled(f, 2 * B, nvdrm::GEM_DOMAIN_VRAM, 0x09, &rc, &tf, &dom);
    assert(shareable && tf == 0x600 && dom == nvdrm::GEM_DOMAIN_VRAM && !nvdrm::FindBo(f, shareable)->compressed);
    const uint32_t shareable_z = NewTiled(f, 2 * B, nvdrm::GEM_DOMAIN_VRAM, 0x0b, &rc, &tf);
    assert(shareable_z && tf == uint32_t(nvgsp::gmmu::Tu102UncompressedKind(0x0b)) << 8 &&
           !nvdrm::FindBo(f, shareable_z)->compressed);
    {
        nvdrm::Shared* s = nullptr;
        assert(nvdrm::PrimeExport(f, shareable, &s) == 0 && s && s->tile_flags == 0x600);
        nvdrm::SharedUnref(s);   // the "fd" reference
    }
    assert(!NewTiled(f, B, nvdrm::GEM_DOMAIN_VRAM, 0x07, &rc) && rc == nvdrm::kEINVAL);
    assert(!NewTiled(f, B, nvdrm::GEM_DOMAIN_VRAM, 0x0f, &rc) && rc == nvdrm::kEINVAL);
    assert(!NewTiled(f, B, nvdrm::GEM_DOMAIN_VRAM, 0xdb, &rc) && rc == nvdrm::kEINVAL);
    // VRAM-only: no GART fallback when VRAM is exhausted.
    assert(!NewTiled(f, 2ull << 30, nvdrm::GEM_DOMAIN_VRAM | nvdrm::GEM_DOMAIN_GART | nvdrm::GEM_DOMAIN_NO_SHARE, 0x09, &rc) && rc == nvdrm::kENOMEM);
    assert(g_l2_flushes == 2);   // color and depth allocations
    // A compressed BO is never exported.
    nvdrm::Shared* shared = nullptr;
    assert(nvdrm::PrimeExport(f, color, &shared) == nvdrm::kEINVAL && !shared);

    const uint64_t base = 0x2000000000ull;
    assert(Bind(f, MapOp(color, base, 4 * H, 0, 0x09)) == 0);                // whole BO, 2 MiB aligned
    assert(Bind(f, MapOp(depth, base + 8 * H, 5 * B, 0, 0x0b)) == 0);         // 64 KiB leaves
    assert(Bind(f, MapOp(depth, base + 9 * H + S, 4 * B, 0, 0x0b)) == 0);     // VA off by 4 KiB: demoted
    assert(Bind(f, MapOp(mapped, base + 10 * H, 2 * B, 0, 0x09)) == 0);       // not a compressed BO: demoted
    assert(Bind(f, MapOp(gart, base + 11 * H, 2 * B, 0, 0x0e)) == 0);
    assert(Bind(f, SparseOp(base + 12 * H, 2 * H)) == 0);
    assert(Bind(f, MapOp(depth, base + 12 * H, 4 * B, 0, 0x0b)) == 0);       // in a sparse region: demoted
    assert(Bind(f, MapOp(color, base + 14 * H, B, 0, 0x07)) == nvdrm::kEINVAL);
    auto pte = [&](uint64_t va) {
        const Translation t = GmmuWalk(rig.tables.m, kGmmuV2, rig.tables.b.root, rig.tables.b.root_aper, va);
        assert(t.ok); return t;
    };
    const uint64_t cpa = nvdrm::FindBo(f, color)->backing, dpa = nvdrm::FindBo(f, depth)->backing;
    for (uint64_t o = 0; o < 4 * H; o += 37 * S) {
        const Translation t = pte(base + o);
        assert(t.page_shift == 21 && t.pa == cpa + o && gmmu::PteKind(t.pte) == 0x09 &&
               gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(cpa + (o & ~(H - 1))));
    }
    for (uint64_t o = 0; o < 5 * B; o += S) {
        const Translation t = pte(base + 8 * H + o);
        assert(t.page_shift == 16 && gmmu::PteKind(t.pte) == 0x0b && gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(dpa + o));
        const Translation u = pte(base + 9 * H + S + (o % (4 * B)));
        assert(gmmu::PteKind(u.pte) == 0x01 && !gmmu::PteComptag(u.pte));
    }
    assert(gmmu::PteKind(pte(base + 10 * H).pte) == 0x06 && gmmu::PteKind(pte(base + 11 * H).pte) == 0x05);
    assert(gmmu::PteKind(pte(base + 12 * H + B).pte) == 0x01 && !gmmu::PteComptag(pte(base + 12 * H + B).pte));

    // The census reports the kinds the MAP wrote.
    nvdrm::CensusTotals t; nvdrm::CensusFile(f, t, nullptr);
    assert(t.compressed == 4 * H + 5 * B && t.compressed_maps == 2);
    assert(t.kind_bytes[0x09] == 4 * H && t.kind_bytes[0x0b] == 5 * B && t.kind_bytes[0x01] == 8 * B &&
           !t.kind_bytes[0x06] && !t.kind_other);   // the demoted MAPPABLE and GART BOs are in GART

    // Partial unmap: the remnant keeps its compressed kind (flagged split), and the tables agree.
    assert(Bind(f, UnmapOp(base + 8 * H + B + S, S)) == 0);
    const Translation sp = pte(base + 8 * H + B + 2 * S);
    assert(sp.page_shift == 12 && gmmu::PteKind(sp.pte) == 0x0b && gmmu::PteComptag(sp.pte) == gmmu::Tu102Comptagline(dpa + B));
    nvdrm::CensusTotals t2; nvdrm::CensusFile(f, t2, nullptr);
    assert(t2.compressed == 4 * H + 5 * B - S && t2.split == 5 * B - S);

    // Freeing a compressed BO's VRAM flushes L2 first; other BOs do not.
    nvdrm::GemClose c{color, 0};
    assert(nvdrm::GemCloseIoctl(f, U, uint64_t(&c)) == 0 && g_l2_flushes == 2);   // still mapped
    assert(Bind(f, UnmapOp(base, 4 * H)) == 0);
    f.Close();
    assert(g_l2_flushes == 4);   // and their frees
    // Admission off: compressible kinds are refused at bind as before, and GETPARAM reports 0.
    static nvdrm::DeviceInfo off; off.valid = true; off.vm_max_page_shift = 21; off.tu102_page_experiment = true;
    static nvdrm::File g; g.Init(&off, &be);
    assert(NvIo(g, nvdrm::NV_VM_INIT, &vm, sizeof(vm)) == 0);
    gp = {nvdrm::GP_BROOK_COMPRESSION, 7};
    assert(NvIo(g, nvdrm::NV_GETPARAM, &gp, sizeof(gp)) == 0 && gp.value == 0);
    const uint32_t legacy = NewTiled(g, H, nvdrm::GEM_DOMAIN_VRAM, 0x09, &rc, &tf);
    assert(legacy && tf == 0x900 && !nvdrm::FindBo(g, legacy)->compressed);
    assert(Bind(g, MapOp(legacy, base, H, 0, 0x09)) == nvdrm::kEINVAL);
    g.Close();
    assert(g_l2_flushes == 4);
    std::printf("census compression: kinds 0x08-0x0e on 64 KiB/2 MiB leaves with comptag lines, demotions, L2 flush on free\n");
}

// The walk the verb does under the file lock, at 50,000 mappings.
static void TestWalkTime() {
    static Rig rig; g_rig = &rig;
    rig.vram.Init(0x100000000ull, 0x100000000ull + (4ull << 30));
    static const nvdrm::Backend be = RigBackend();
    static nvdrm::DeviceInfo dev; dev.valid = true; dev.vm_max_page_shift = 21; dev.tu102_page_experiment = true;
    static nvdrm::File f; f.Init(&dev, &be);
    constexpr uint32_t kBos = 64, kMaps = 50000;
    uint32_t h[kBos];
    for (auto& x : h) { x = NewBo(f, 32ull << 20, nvdrm::GEM_DOMAIN_VRAM); assert(x); }
    f.cap_maps = kMaps + 1000; f.maps = static_cast<nvdrm::Mapping*>(kmalloc(sizeof(nvdrm::Mapping) * f.cap_maps));
    std::mt19937_64 rng(7);
    uint64_t va = 0x1000000000ull;
    for (uint32_t i = 0; f.nmaps < kMaps; ++i) {
        if (i % 50 == 0) {   // a sparse region with a few binds inside
            const uint64_t len = 16 * H;
            f.maps[f.nmaps++] = {va, len, 0, 0, true};
            for (uint64_t k = 0; k < 3 && f.nmaps < kMaps; ++k) {
                nvdrm::Bo* b = nvdrm::FindBo(f, h[rng() % kBos]); ++b->refs;
                f.maps[f.nmaps++] = {va + k * 4 * H, B * (1 + rng() % 16), 0, b->handle, false};
            }
            va += len; continue;
        }
        const uint64_t bytes = std::vector<uint64_t>{S, 3 * S, B, 5 * B + S, H, 3 * H + B}[rng() % 6];
        nvdrm::Bo* b = nvdrm::FindBo(f, h[rng() % kBos]); ++b->refs;
        f.maps[f.nmaps++] = {va + (rng() % 4 ? 0 : S), bytes, (rng() % 8) * B, b->handle, false};
        va += 4 * H;
    }
    for (uint32_t i = 1; i < f.nmaps; ++i) assert(f.maps[i - 1].va <= f.maps[i].va);
    double best = 1e9;
    nvdrm::CensusTotals t;
    for (int r = 0; r < 7; ++r) {
        nvdrm::CensusTotals x; nvdrm::CensusDetail d;
        const auto t0 = std::chrono::steady_clock::now();
        nvdrm::CensusFile(f, x, &d);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        if (us < best) best = us;
        t = x;
        assert(d.ntop == nvdrm::kCensusTop);
    }
    assert(t.maps + t.sparse_maps == kMaps);
    std::printf("census walk: %u mappings (%u sparse) in %.0f us (best of 7)\n", kMaps, t.sparse_maps, best);
    assert(best < 20000);
    f.Close();
}

int main() {
    TestPredictions();
    TestSparse();
    TestHistory();
    TestFile();
    TestCompressedFile();
    TestWalkTime();
    std::printf("test_nv_page_census: ok\n");
    return 0;
}
