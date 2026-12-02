// GMMU v2 encodings, builder and software walker (nv_gsp/nv_gmmu.h), and the
// static-info parser (nv_gsp/nv_gsp_static.h) on a hand-built reply.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <vector>
#include "nv_gsp/nv_gmmu.h"
#include "nv_gsp/nv_gsp_static.h"
#include "nv_bar1_aperture.h"
#include "nv_gsp/nv_vm_pages.h"
#include "nv_gsp/nv_gsp_m2.h"
#include "nv_gsp/nv_render_cache.h"
#include "nv_vram_recycle.h"
#include "nv_gsp/nv_compression.h"

using namespace brook::nvgsp;

// Two apertures, sparse pages; allocations come from VRAM or sysmem.
struct Mem {
    std::map<uint64_t, std::vector<uint8_t>> vid, sys;
    uint64_t next_vid = 0x1000000, next_sys = 0x80000000;
    bool use_sys = false;
    uint32_t allocs = 0;
    uint32_t allocation_limit = UINT32_MAX;
    std::map<uint64_t, std::vector<uint8_t>>& M(Aperture a) { return a == Aperture::Video ? vid : sys; }
    bool alloc(uint64_t* a, Aperture* ap) {
        if (allocs == allocation_limit) return false;
        ++allocs;
        *ap = use_sys ? Aperture::SysCoh : Aperture::Video;
        *a = use_sys ? (next_sys += 0x1000) : (next_vid += 0x1000);
        M(*ap)[*a].assign(0x1000, 0);
        return true;
    }
    uint64_t rd64(Aperture a, uint64_t addr) {
        auto& m = M(a); auto it = m.find(addr & ~0xfffull);
        if (it == m.end()) return 0;
        uint64_t v; std::memcpy(&v, it->second.data() + (addr & 0xfff), 8); return v;
    }
    void wr64(Aperture a, uint64_t addr, uint64_t v) {
        auto& m = M(a); auto& pg = m[addr & ~0xfffull]; if (pg.empty()) pg.assign(0x1000, 0);
        std::memcpy(pg.data() + (addr & 0xfff), &v, 8);
    }
};

static void TestApertureEviction() {
    using namespace brook::nvbar1;
    constexpr size_t mapped = 256;
    constexpr size_t resident = 4 * mapped;
    ApertureSlots<mapped> pool;
    assert(!pool.Initialize(mapped + 1));
    assert(pool.Initialize(mapped));
    assert(!pool.Initialize(1));

    // Model two allocations with independent lifetime keys and stable GPU
    // addresses. The host model touches one word in each 64 KiB slot.
    std::vector<uint32_t> vram(resident), expected(resident);
    int backing[2]{};
    std::mt19937 random(0x2080);
    size_t evictions = 0;
    for (size_t access = 0; access < 50000; ++access) {
        const size_t page = random() % resident;
        uint64_t address = page * kSlotBytes;
        const void* owner = &backing[page / (resident / 2)];
        size_t slot = pool.Find(owner, address);
        if (slot == pool.Invalid) {
            slot = pool.Candidate();
            assert(slot != pool.Invalid);
            evictions += pool.Get(slot).backing != nullptr;
            assert(pool.Install(slot, owner, address));
        }
        size_t gpuPage = pool.Get(slot).vram / kSlotBytes;
        assert(vram[gpuPage] == expected[page]);
        if (random() & 1)
            vram[gpuPage] = expected[page] = random();
    }
    assert(evictions > 30000 && vram == expected);

    // A failed revoke preserves the original identity and cannot be reused.
    const size_t victim = pool.Candidate();
    const auto previous = pool.Get(victim);
    pool.Quarantine(victim);
    assert(pool.Candidate() != victim);
    assert(pool.Find(previous.backing, previous.vram) == pool.Invalid);
    assert(!pool.Install(victim, &backing[0], 0));
    assert(pool.Get(victim).backing == previous.backing);
    assert(pool.Get(victim).vram == previous.vram);
}

static void TestCachedRenderMemory() {
    Mem m;
    GmmuBuilder<Mem> b{m, kGmmuV2};
    assert(b.Init());
    VmPages pages(b);
    VmPageWrites writes;
    constexpr uint64_t va = 0x100000, pa = 0x80000000;
    assert(pages.Map(va, pa, 4096, 12, Aperture::SysCoh, 3, writes));
    assert(pages.Map(va + 4096, pa, 4096, 12, Aperture::SysCoh, 3, writes, true));
    const auto legacy = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va);
    const auto cached = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va + 4096);
    assert(legacy.ok && cached.ok && legacy.pa == pa && cached.pa == pa);
    assert(legacy.pte == ((3ull << 56) | (pa >> 4) | 0xd));
    assert(cached.pte == ((3ull << 56) | (pa >> 4) | 0x5));
    assert(writes.small == 2);

    uint32_t push[kCachedPushSlotBytes / 4]{};
    auto* prologue = EmitHostMemOp(push, kSysmemL2Invalidate);
    assert(prologue == push + 5);
    auto* retire = EmitCachedRetire(prologue);
    auto* end = EmitRenderFence(retire, 0x123456780ull, 123, true);
    uint32_t withIrq[kUncachedPushSlotBytes / 4]{};
    assert(EmitRenderFence(withIrq, 0x123456780ull, 123, true, true) == withIrq + 13);
    for (unsigned i = 0; i < 6; ++i) assert(withIrq[i] == retire[i]);
    const uint32_t irqTail[] = {0x2004000a, 0, 0, 0, 0x28000000,
        rm570::host::IncHeader(0, rm570::host::NON_STALL_INTERRUPT, 1), 0};
    assert(!memcmp(withIrq + 6, irqTail, sizeof(irqTail)));

    const uint32_t expected[] = {
        0x2004000a, 0, 0, 0, 0x70000000, // clean sysmem invalidate
        0x2001001e, 1,                    // wait for work before writeback
        0x2004000a, 0, 0, 0, 0x80000000, // dirty writeback
        0x2004000a, 0, 0, 0, 0x28000000, // system membar
        0x20030017, 0x23456780, 1, 123, 0x2001001b, 0x02100001,
    };
    assert(end - push == int(sizeof(expected) / sizeof(*expected)));
    assert(!memcmp(push, expected, sizeof(expected)));

    CachedSubmitFence fence;
    assert(fence.Retired(0));
    fence.Submit(1);
    assert(!fence.Retired(0));
    assert(fence.Retired(1));
    fence.Submit(0);
    assert(!fence.Retired(UINT32_MAX) && fence.Retired(0));
}

static void TestRuntimeLeaves() {
    constexpr uint64_t S = 4096, B = 65536, H = 2 << 20;
    Mem m;
    GmmuBuilder<Mem> b{m, kGmmuV2};
    assert(b.Init());
    VmPages pages(b);
    VmPageWrites writes;
    auto translate = [&](uint64_t va) { return GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va); };
    auto pd = [&](uint64_t va) {
        uint64_t t[3]; Aperture a[3];
        assert(b.Path(va, 3, t, a));
        return gmmu::FieldAddr(m.rd64(a[2], t[2] + ((va >> 29) & 511) * 8)) + ((va >> 21) & 255) * 16;
    };
    // BO-aligned 2 MiB leaf and a pair of LPT and SPT inside the next PD0.
    assert(pages.Map(H, 0x90000000, H, 21, Aperture::Video, 6, writes));
    assert(writes.huge == 1 && m.rd64(Aperture::Video, pd(H) + 8) == 0);
    assert(m.rd64(Aperture::Video, pd(H)) == (0x90000000ull >> 4) + 1 + (6ull << 56));
    assert(pages.Map(2 * H, 0xc0000000, B, 21, Aperture::Video, 5, writes));
    assert(pages.Map(2 * H + B + S, 0x101000, S, 12, Aperture::SysCoh, 0, writes));
    const uint64_t mixed = pd(2 * H);
    const uint64_t lpt = gmmu::FieldAddrBig(m.rd64(Aperture::Video, mixed));
    const uint64_t spt = gmmu::FieldAddr(m.rd64(Aperture::Video, mixed + 8));
    assert(lpt && spt && writes.big == 1 && writes.small == 1);
    assert(m.rd64(Aperture::Video, lpt) == (0xc0000000ull >> 4) + 1 + (5ull << 56));
    assert(m.rd64(Aperture::Video, lpt + 8) == 0); // PRIV or VOL would shadow valid SPTE
    assert(translate(2 * H + 1).page_shift == 16 && translate(2 * H + B + S + 3).pa == 0x101003);

    // Partial 64 KiB unmap demotes all surviving neighbors, and a sparse
    // hole can be rebound with 4 KiB granularity without hiding the SPT.
    assert(pages.Unmap(2 * H + S, S, true, writes) && writes.split_big == 1);
    assert(m.rd64(Aperture::Video, lpt) == 0 && m.rd64(Aperture::Video, spt + 8) == gmmu::kVol);
    assert(translate(2 * H + S).ok == false);
    auto neighbor = translate(2 * H + 2 * S + 7);
    assert(neighbor.page_shift == 12 && neighbor.pa == 0xc0002007 && (neighbor.pte >> 56) == 5);
    assert(pages.Map(2 * H + S, 0xd0001000, S, 21, Aperture::Video, 6, writes));
    assert(translate(2 * H + S).pa == 0xd0001000);

    // An OOM reserving the demotion SPT leaves the huge leaf byte-for-byte
    // unchanged; retry can split it, preserving both sides of the hole.
    m.allocation_limit = m.allocs;
    assert(!pages.Unmap(H + 12 * S, S, false, writes) && translate(H + 12 * S).page_shift == 21);
    m.allocation_limit = UINT32_MAX;
    assert(pages.Unmap(H + 12 * S, S, false, writes) && writes.split_huge == 1);
    assert(!translate(H + 12 * S).ok && translate(H + 11 * S).pa == 0x9000b000);
    neighbor = translate(H + 13 * S + 17);
    assert(neighbor.page_shift == 12 && neighbor.pa == 0x9000d011 && (neighbor.pte >> 56) == 6);

    // Sparse SPTEs are deliberately not promoted over; a whole unused
    // neighboring PD0 can still receive and remove a huge leaf.
    assert(pages.Unmap(3 * H, B, true, writes));
    const uint64_t before = writes.small;
    assert(pages.Map(3 * H, 0x130000000ull, B, 21, Aperture::Video, 0, writes));
    assert(writes.small == before + 16 && translate(3 * H + S).page_shift == 12);
    assert(pages.Map(4 * H, 0x140000000ull, H, 21, Aperture::Video, 0, writes));
    assert(pages.Unmap(4 * H, H, false, writes) && !translate(4 * H).ok);
    assert(pages.Map(4 * H, 0x150000000ull, H, 21, Aperture::Video, 0, writes));
    assert(translate(4 * H).page_shift == 21);

    // Mounting a PTE spanning two PD0s must publish neither leaf if its
    // second SPT cannot be reserved. The first, empty SPT can be reused.
    m.allocation_limit = m.allocs + 1;
    assert(!pages.Map(7 * H - S, 0x1001000, 2 * S, 12, Aperture::Video, 0, writes));
    assert(!translate(7 * H - S).ok && !translate(7 * H).ok);
    m.allocation_limit = UINT32_MAX;
    assert(pages.Map(7 * H - S, 0x1001000, 2 * S, 12, Aperture::Video, 0, writes));
    assert(translate(7 * H - S).pa == 0x1001000 && translate(7 * H).pa == 0x1002000);
}

static void TestNvkWholeBoBind() {
    // NVK binds the entire allocation with BO offset zero before the
    // application binds VkDeviceMemory to its buffer. Its stock VA can be
    // aligned only to bind_align_B, despite larger physical BO alignment.
    constexpr uint64_t size = 64ull << 20, pa = 0x90000000, base = 0x40000000;
    for (unsigned mode : {16u, 21u}) {
        for (uint64_t offset : {4096ull, 16384ull, 0ull}) {
            Mem m;
            GmmuBuilder<Mem> b{m, kGmmuV2};
            assert(b.Init());
            VmPages pages(b);
            VmPageWrites writes;
            const uint64_t va = base + offset;
            assert(pages.Map(va, pa, size, mode, Aperture::Video, 0, writes));
            assert(writes.small == (offset ? size / 4096 : 0));
            assert(writes.big == (!offset && mode == 16 ? size / 65536 : 0));
            assert(writes.huge == (!offset && mode == 21 ? size / (2 << 20) : 0));
            const auto end = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va + size - 1);
            assert(end.ok && end.pa == pa + size - 1);
        }
    }
}

// ---- page-table shadow (nv_gsp/nv_pt_shadow.h) behind M2PtMem ------------------------------
// A VRAM model that counts device accesses, as PRAMIN would see them.
struct CountingVram {
    std::map<uint64_t, uint32_t> words;
    uint64_t reads = 0, writes = 0;
    uint32_t rd32(uint64_t a) { ++reads; auto it = words.find(a); return it == words.end() ? 0 : it->second; }
    void wr32(uint64_t a, uint32_t v) { ++writes; words[a] = v; }
};
struct ShadowHost {
    uint32_t live = 0, limit = UINT32_MAX;
    static void* Page(void* ctx) {
        auto* h = static_cast<ShadowHost*>(ctx);
        if (h->live >= h->limit) return nullptr;
        ++h->live;
        auto* p = static_cast<uint8_t*>(std::malloc(0x1000));
        std::memset(p, 0xa5, 0x1000);   // Zeroed must not rely on a clean page
        return p;
    }
    static void Free(void* ctx, void* p) { --static_cast<ShadowHost*>(ctx)->live; std::free(p); }
};
constexpr uint64_t kShadowLo = 0x40000000;
constexpr uint32_t kShadowPages = 4096;
struct ShadowRig {
    CountingVram vram;
    VramArena arena;
    ShadowHost host;
    PtShadowHooks hooks{&host, ShadowHost::Page, ShadowHost::Free};
    std::vector<uint64_t*> slots = std::vector<uint64_t*>(kShadowPages, nullptr);
    PtShadow shadow;
    brook::nvdrm::PageOwners<kShadowPages> owners;
    VramArenaHooks arena_hooks{this,
        [](void* c, uint64_t bytes, uint64_t align, uint64_t* out) {
            return static_cast<ShadowRig*>(c)->owners.Take(bytes, align, out); },
        [](void* c, bool, uint64_t a, uint64_t bytes) {
            auto* r = static_cast<ShadowRig*>(c);
            r->shadow.Forget(a, bytes); r->owners.Note(r->owner, a, bytes); }};
    uint8_t owner = 1;
    uint64_t root = 0;
    explicit ShadowRig(bool with_shadow) {
        arena.lo = arena.next = kShadowLo; arena.hi = kShadowLo + uint64_t(kShadowPages) * 0x1000;
        owners.Init(kShadowLo); arena.hooks = &arena_hooks;
        if (with_shadow) shadow.Init(kShadowLo, slots.data(), kShadowPages, &hooks);
    }
    ~ShadowRig() { shadow.Clear(); assert(host.live == 0); }
    template <class F> bool With(F f) {
        M2PtMem<CountingVram> ptm{vram, arena, 0, shadow.ready() ? &shadow : nullptr};
        GmmuBuilder<M2PtMem<CountingVram>> b{ptm, kGmmuV2};
        if (root) b.Adopt(root, Aperture::Video); else if (!b.Init()) return false;
        root = b.root;
        return f(b);
    }
    uint32_t VerifyAll() {
        uint32_t cursor = 0, checked = 0; uint64_t a, s, d;
        M2PtMem<CountingVram> device{vram, arena};
        return shadow.Verify([&](uint64_t at) { return device.device_rd64(at); }, &cursor, UINT32_MAX, &checked, &a, &s, &d);
    }
};

static void TestPtShadow() {
    constexpr uint64_t S = 4096;
    // The same random bind/unbind sequence with and without the shadow must leave the same
    // device words, with far fewer device reads.
    ShadowRig plain(false), fast(true);
    std::mt19937_64 rng(2080);
    struct Live { uint64_t va, bytes; uint8_t limit; };
    std::vector<Live> live;
    for (int step = 0; step < 600; ++step) {
        const bool unmap = !live.empty() && rng() % 3 == 0;
        uint64_t va, bytes, pa = 0; uint8_t limit = 12; bool sparse = false;
        if (unmap) {
            const size_t i = rng() % live.size();
            // a sparse unmap splits every 2 MiB leaf it covers, and VmPages reserves two splits per call
            va = live[i].va; bytes = live[i].bytes; sparse = live[i].limit != 21 && (rng() & 1);
            live.erase(live.begin() + long(i));
        } else {
            static const uint8_t shifts[] = {12, 12, 16, 21};
            limit = shifts[rng() % 4];
            const uint64_t unit = 1ull << limit;
            bytes = unit * (1 + rng() % (limit == 21 ? 3 : 24));
            va = (1ull << 32) * (rng() % 3) + (64ull << 20) * (rng() % 64) + unit * (rng() % 8);
            pa = 0x200000000ull + unit * (rng() % 4096);
            bool overlap = false;
            for (auto& l : live) overlap |= l.va < va + bytes + (4ull << 20) && va < l.va + l.bytes + (4ull << 20);
            if (overlap) continue;
            live.push_back({va, bytes, limit});
        }
        bool results[2];
        int k = 0;
        for (ShadowRig* r : {&plain, &fast}) {
            VmPageWrites w;
            results[k++] = r->With([&](auto& b) {
                return unmap ? VmPages(b).Unmap(va, bytes, sparse, w)
                             : VmPages(b).Map(va, pa, bytes, limit, Aperture::Video, 0, w); });
        }
        assert(results[0] == results[1]);
        assert(results[0]);
    }
    assert(plain.vram.words == fast.vram.words);
    assert(plain.vram.writes == fast.vram.writes);
    const uint64_t fast_reads = fast.vram.reads;   // before the comparison below reads the device
    assert(fast.VerifyAll() == 0);
    assert(fast.shadow.stats.misses == 0 && fast.shadow.stats.hits > 0);
    std::printf("pt shadow: device reads %llu -> %llu, writes %llu, pages %u\n",
                (unsigned long long)plain.vram.reads, (unsigned long long)fast_reads,
                (unsigned long long)fast.vram.writes, fast.shadow.stats.pages);
    assert(fast_reads == 0 && plain.vram.reads > 10000);

    // A foreign writer (RM's reserved PDEs): stale until Reload, then exact.
    {
        ShadowRig r(true);
        uint64_t t[3]; Aperture ap[3];
        assert(r.With([&](auto& b) { return b.Path(0x100000000ull, 3, t, ap); }));
        const uint64_t slot = t[2] + 8 * 8, pde = gmmu::Pde(0x7654000, Aperture::Video);
        r.vram.words[slot] = uint32_t(pde); r.vram.words[slot + 4] = uint32_t(pde >> 32);
        assert(r.VerifyAll() == 1);
        M2PtMem<CountingVram> device{r.vram, r.arena};
        for (uint64_t page : t) r.shadow.Reload(page, [&](uint64_t a) { return device.device_rd64(a); });
        assert(r.VerifyAll() == 0 && r.shadow.stats.reloads == 3);
        M2PtMem<CountingVram> ptm{r.vram, r.arena, 0, &r.shadow};
        assert(ptm.rd64(Aperture::Video, slot) == pde);
    }
    // A released table page reused as an object page, then as a table again, never reads stale.
    {
        ShadowRig r(true);
        VmPageWrites w;
        assert(r.With([&](auto& b) { return VmPages(b).Map(0x10000000, 0x200000000ull, 16 * S, 12, Aperture::Video, 0, w); }));
        const uint32_t pages = r.shadow.stats.pages;
        assert(pages >= 5 && r.owners.Count(1) == pages);
        // VAS destroyed: its pages return to the free list (the live glue also forgets them here)
        assert(r.owners.Release(1) == pages);
        r.root = 0; r.owner = 2;
        uint64_t object = 0;
        assert(r.arena.alloc(0x1000, 0x1000, &object));                  // an object takes the old root
        assert(r.shadow.stats.pages == pages - 1);
        for (uint32_t i = 0; i < 0x1000; i += 4) r.vram.wr32(object + i, 0xdeadbeef);
        M2PtMem<CountingVram> ptm{r.vram, r.arena, 0, &r.shadow};
        assert(ptm.rd64(Aperture::Video, object) == 0xdeadbeefdeadbeefull);   // from the device
        assert(r.With([&](auto& b) { return VmPages(b).Map(0x10000000, 0x300000000ull, 16 * S, 12, Aperture::Video, 0, w); }));
        assert(r.VerifyAll() == 0);
        const Translation tr = GmmuWalk(ptm, kGmmuV2, r.root, Aperture::Video, 0x10000000 + 5 * S);
        assert(tr.ok && tr.pa == 0x300000000ull + 5 * S);
    }
    // Host allocation failure and the off switch fall back to device reads and stay correct.
    {
        ShadowRig r(true);
        r.host.limit = 2;
        VmPageWrites w;
        assert(r.With([&](auto& b) { return VmPages(b).Map(0x20000000, 0x200000000ull, 600 * S, 12, Aperture::Video, 0, w); }));
        assert(r.shadow.stats.alloc_failures > 0 && r.shadow.stats.pages == 2 && r.shadow.stats.misses > 0);
        assert(r.VerifyAll() == 0);
        r.shadow.enabled = false;
        const uint64_t reads = r.vram.reads;
        assert(r.With([&](auto& b) { return VmPages(b).Unmap(0x20000000, 600 * S, false, w); }));
        assert(r.vram.reads > reads);
        r.shadow.Clear();
        assert(r.shadow.stats.pages == 0);
        r.shadow.enabled = true; r.host.limit = UINT32_MAX;
        assert(r.With([&](auto& b) { return VmPages(b).Map(0x20000000, 0x400000000ull, 600 * S, 12, Aperture::Video, 0, w); }));
        assert(r.VerifyAll() == 0);   // pages adopted without a copy stay device-read; new ones are exact
        M2PtMem<CountingVram> ptm{r.vram, r.arena, 0, &r.shadow};
        const Translation tr = GmmuWalk(ptm, kGmmuV2, r.root, Aperture::Video, 0x20000000 + 599 * S);
        assert(tr.ok && tr.pa == 0x400000000ull + 599 * S);
    }
}

// ---- compression: PTE address vs comptag fields, comptag leaves, splits, shadow, admission --------
static void TestCompressedFields() {
    // A video PTE: ADDRESS_VID 35:8 and COMPTAGLINE 55:36 are separate fields.
    const uint64_t pa = 0x1f3f60000ull;   // near the top of an 8 GiB card
    const uint32_t line = gmmu::Tu102Comptagline(pa);
    assert(line == 1 + (pa >> 16));
    const uint64_t e = gmmu::Pte(pa, Aperture::Video, 0x09, false, false, false, line);
    assert(gmmu::FieldAddr(e) == pa && gmmu::PteComptag(e) == line && gmmu::PteKind(e) == 0x09);
    assert(((e >> 36) & 0xfffff) == line && (e & gmmu::kComptagMask) && gmmu::PteValid(e));
    // The 55:8 mask this replaced read the comptag as address bits 59:40.
    assert(((e & 0x00ffffffffffff00ull) << 4) != pa);
    // System memory keeps ADDRESS_SYS 53:8 (no comptag field there), as do PDEs.
    const uint64_t sys = gmmu::Pte(0x3fff12345000ull, Aperture::SysCoh, 0x06, true);
    assert(gmmu::FieldAddr(sys) == 0x3fff12345000ull && gmmu::PteComptag(sys) == 0);
    assert(gmmu::FieldAddr(gmmu::Pde(0x3fff12345000ull, Aperture::SysNcoh)) == 0x3fff12345000ull);
    assert(gmmu::FieldAddr(gmmu::Pde(0x1f76c3000ull, Aperture::Video)) == 0x1f76c3000ull);
    // Relocation keeps every attribute and advances the comptag per 64 KiB.
    const uint64_t r = gmmu::PteRelocate(e, 3 * 0x10000 + 0x5000);
    assert(gmmu::FieldAddr(r) == pa + 0x35000 && gmmu::PteComptag(r) == line + 3 && gmmu::PteKind(r) == 0x09);
    assert((r & 0xff) == (e & 0xff));
    const uint64_t plain = gmmu::Pte(0x90000000, Aperture::Video, 0x06);
    assert(gmmu::PteRelocate(plain, 0x21000) == gmmu::Pte(0x90021000, Aperture::Video, 0x06));
    assert(gmmu::PteRelocate(sys, 0x1000) == gmmu::Pte(0x3fff12346000ull, Aperture::SysCoh, 0x06, true));
    // Kind table (nouveau tu102_mmu_kind).
    const uint8_t demoted[] = {0x06, 0x06, 0x02, 0x01, 0x03, 0x04, 0x05};
    for (uint8_t k = 0; k < 16; ++k) {
        assert(gmmu::Tu102Compressible(k) == (k >= 8 && k <= 14));
        if (k >= 8 && k <= 14) assert(gmmu::Tu102UncompressedKind(k) == demoted[k - 8]);
        else if (k <= 6) assert(gmmu::Tu102UncompressedKind(k) == k);
    }
    assert(gmmu::Tu102UncompressedKind(0x0f) == 0x07 && gmmu::Tu102UncompressedKind(0x40) == 0x07);
}

static void TestCompressedLeaves() {
    constexpr uint64_t S = 4096, B = 65536, H = 2 << 20;
    Mem m;
    GmmuBuilder<Mem> b{m, kGmmuV2};
    assert(b.Init());
    VmPages pages(b);
    auto walk = [&](uint64_t va) { return GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va); };
    // 2 MiB + 64 KiB leaves with comptag lines from their physical address.
    const uint64_t va = 0x40000000, pa = 0x180000000ull;
    VmPageWrites w;
    assert(pages.Map(va, pa, H + 2 * B, 21, Aperture::Video, 0x09, w, false, true));
    assert(w.huge == 1 && w.big == 2 && w.compressed == 3 && !w.demoted);
    std::mt19937_64 rng(36);
    for (int i = 0; i < 4000; ++i) {
        const uint64_t o = rng() % (H + 2 * B);
        const Translation t = walk(va + o);
        assert(t.ok && t.pa == pa + o && gmmu::PteKind(t.pte) == 0x09);
        const uint64_t leaf = (pa + o) & ~((1ull << t.page_shift) - 1);
        assert(gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(leaf));
    }
    // A 4 KiB leaf anywhere in the binding demotes all of it; so do sysmem and comptags off.
    w = {};
    assert(pages.Map(0x50000000 + S, 0x190000000ull + S, 4 * B, 21, Aperture::Video, 0x0b, w, false, true));
    assert(w.demoted == 1 && !w.compressed && w.big == 3);
    for (uint64_t o = 0; o < 4 * B; o += S) {
        const Translation t = walk(0x50000000 + S + o);
        assert(t.ok && gmmu::PteKind(t.pte) == 0x01 && !gmmu::PteComptag(t.pte) && t.pa == 0x190000000ull + S + o);
    }
    w = {};
    assert(pages.Map(0x60000000, 0x1a0000000ull, B, 21, Aperture::Video, 0x0e, w, false, false));
    assert(w.demoted == 1 && gmmu::PteKind(walk(0x60000000).pte) == 0x05 && !gmmu::PteComptag(walk(0x60000000).pte));
    w = {};
    assert(pages.Map(0x61000000, 0x1234000, 2 * S, 12, Aperture::SysCoh, 0x09, w, false, true));
    assert(w.demoted == 1 && gmmu::PteKind(walk(0x61000000).pte) == 0x06 && walk(0x61001000).pa == 0x1235000);
    // Splits keep the kind and the comptag line of the 64 KiB unit each 4 KiB piece is in.
    w = {};
    assert(pages.Unmap(va + H + 3 * S, S, false, w) && w.split_big == 1 && w.split_compressed == 1);
    for (uint64_t o = 0; o < B; o += S) {
        const Translation t = walk(va + H + o);
        if (o == 3 * S) { assert(!t.ok); continue; }
        assert(t.ok && t.page_shift == 12 && t.pa == pa + H + o && gmmu::PteKind(t.pte) == 0x09 &&
               gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(pa + H));
    }
    assert(pages.Unmap(va + 5 * B, S, false, w) && w.split_huge == 1 && w.split_compressed == 2);
    for (uint64_t o = 0; o < H; o += S) {
        const Translation t = walk(va + o);
        if (o == 5 * B) { assert(!t.ok); continue; }
        assert(t.ok && t.page_shift == 12 && t.pa == pa + o && gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(pa + o));
    }
    // Unmapping everything and rebinding the range uncompressed leaves no comptag behind.
    assert(pages.Unmap(va, H + 2 * B, false, w));
    w = {};
    assert(pages.Map(va + H, pa + H, 2 * B, 21, Aperture::Video, 0x06, w));
    assert(!gmmu::PteComptag(walk(va + H).pte) && walk(va + H + B + 7).pa == pa + H + B + 7);
}

static void TestCompressedShadow() {
    // The PT shadow keeps comptag PTEs exact, and walks through it translate them correctly.
    constexpr uint64_t S = 4096, B = 65536, H = 2 << 20;
    ShadowRig plain(false), fast(true);
    for (ShadowRig* r : {&plain, &fast}) {
        VmPageWrites w;
        assert(r->With([&](auto& b) { return VmPages(b).Map(0x10000000, 0x200000000ull, 2 * H, 21, Aperture::Video, 0x0c, w, false, true); }));
        assert(r->With([&](auto& b) { return VmPages(b).Map(0x10400000, 0x210000000ull, 8 * B, 16, Aperture::Video, 0x09, w, false, true); }));
        assert(r->With([&](auto& b) { return VmPages(b).Unmap(0x10400000 + 2 * B + S, S, false, w); }));
        assert(r->With([&](auto& b) { return VmPages(b).Unmap(0x10000000 + 3 * S, S, false, w); }));
        assert(w.compressed == 2 + 8 && w.split_compressed == 2);
    }
    assert(plain.vram.words == fast.vram.words && fast.VerifyAll() == 0);
    M2PtMem<CountingVram> ptm{fast.vram, fast.arena, 0, &fast.shadow};
    for (uint64_t o = 0; o < 2 * H; o += 7 * S + 0x123) {
        const Translation t = GmmuWalk(ptm, kGmmuV2, fast.root, Aperture::Video, 0x10000000 + o);
        if (!t.ok) { assert(o >= 3 * S && o < 4 * S); continue; }
        assert(t.pa == 0x200000000ull + o && gmmu::PteKind(t.pte) == 0x0c &&
               gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline((0x200000000ull + o) & ~((1ull << t.page_shift) - 1)));
    }
    for (uint64_t o = 0; o < 8 * B; o += S) {
        const Translation t = GmmuWalk(ptm, kGmmuV2, fast.root, Aperture::Video, 0x10400000 + o);
        if (o == 2 * B + S) { assert(!t.ok); continue; }
        assert(t.ok && t.pa == 0x210000000ull + o && gmmu::PteComptag(t.pte) == gmmu::Tu102Comptagline(0x210000000ull + o));
    }
}

static void TestCompressionAdmission() {
    CompressionInputs in;
    assert(!std::strcmp(CompressionRefusal(in), "not requested"));
    in.requested = true; in.chipset = 0x164; in.page_experiment = true; in.max_page_shift = 16; in.rm_ok = true;
    in.rm.bOneToOneComptagLineAllocation = 1; in.rm.comprPageSize = 0x10000; in.rm.comprPageShift = 16;
    assert(!CompressionRefusal(in));
    in.max_page_shift = 21; assert(!CompressionRefusal(in));
    auto refused = [&](auto edit) { CompressionInputs x = in; edit(x); return CompressionRefusal(x) != nullptr; };
    assert(refused([](CompressionInputs& x) { x.chipset = 0x174; }));              // GA10x
    assert(refused([](CompressionInputs& x) { x.max_page_shift = 12; }));          // nv-drm-pages 4k
    assert(refused([](CompressionInputs& x) { x.page_experiment = false; }));
    assert(refused([](CompressionInputs& x) { x.rm_ok = false; }));
    assert(refused([](CompressionInputs& x) { x.rm.bOneToOneComptagLineAllocation = 0; }));
    assert(refused([](CompressionInputs& x) { x.rm.bUseRawModeComptaglineAllocation = 1; }));
    assert(refused([](CompressionInputs& x) { x.rm.bDisableCompbitBacking = 1; }));
    assert(refused([](CompressionInputs& x) { x.rm.comprPageShift = 17; x.rm.comprPageSize = 0x20000; }));
    // r570.144 wire layout of NV2080_CTRL_INTERNAL_MEMSYS_GET_STATIC_CONFIG_PARAMS.
    uint8_t raw[40] = {};
    raw[0] = 1; raw[3] = 0; const uint64_t l2 = 4ull << 20; std::memcpy(raw + 8, &l2, 8);
    const uint32_t size = 0x10000, shift = 16, ltc = 8; std::memcpy(raw + 20, &size, 4); std::memcpy(raw + 24, &shift, 4);
    std::memcpy(raw + 32, &ltc, 4);
    rm570::MemsysStaticConfig c; std::memcpy(&c, raw, sizeof(c));
    assert(c.bOneToOneComptagLineAllocation && c.l2CacheSize == l2 && c.comprPageSize == size && c.comprPageShift == 16 && c.ltcCount == 8);
}

int main() {
    TestCompressedFields();
    TestCompressedLeaves();
    TestCompressedShadow();
    TestCompressionAdmission();
    TestPtShadow();
    TestNvkWholeBoBind();
    TestApertureEviction();
    TestCachedRenderMemory();
    TestRuntimeLeaves();
    // ---- encodings against nouveau's formulas (gp100_vmm_pde / gp100_vmm_valid)
    assert(gmmu::Pde(0x1f76c3000ull, Aperture::Video) == ((1ull << 1) | (0x1f76c3000ull >> 4)));
    assert(gmmu::Pde(0x12345000ull, Aperture::SysCoh) == ((2ull << 1) | (1ull << 3) | (0x12345000ull >> 4)));
    assert(gmmu::Pde(0x12345000ull, Aperture::SysNcoh) == ((3ull << 1) | (0x12345000ull >> 4)));
    assert(gmmu::Pte(0x200000, Aperture::Video) == (1ull | (0x200000ull >> 4)));
    assert(gmmu::Pte(0x5000, Aperture::SysCoh, 0x06, true) == (1ull | (2ull << 1) | (1ull << 3) | (0x5000ull >> 4) | (0x06ull << 56)));
    assert(gmmu::FieldAddr(gmmu::Pde(0x7ff123000ull, Aperture::Video)) == 0x7ff123000ull);
    assert(!gmmu::PdeValid(0) && gmmu::PdeValid(gmmu::Pde(0x1000, Aperture::Video)));

    for (int sys = 0; sys < 2; ++sys) {
        Mem m; m.use_sys = sys;
        GmmuBuilder<Mem> b{m, kGmmuV2};
        assert(b.Init());
        // 2 MiB, 64 KiB and 4 KiB mappings in different 2 MiB blocks
        assert(b.Map(0, 0, 8ull << 20, 21, Aperture::Video));
        assert(b.Map(0x10000000, 0x30000000, 2ull << 20, 16, Aperture::Video));
        assert(b.Map(0x2000000000ull, 0x5550000, 0x3000, 12, Aperture::SysCoh, 0, true));
        assert(b.Map(0x1fffffe000ull, 0x777000, 0x2000, 12, Aperture::SysCoh));   // crosses a PD1 boundary
        // conflicts are refused
        assert(!b.MapPage(0x100000, 0x100000, 12, Aperture::Video, 0, false));    // 4K inside a 2M page
        assert(!b.MapPage(0x10000000, 0, 21, Aperture::Video, 0, false));         // 2M over a big PT
        assert(!b.Map(0x1000, 0x1000, 0x1000, 16, Aperture::Video));              // alignment
        std::mt19937_64 rng(5);
        for (int i = 0; i < 2000; ++i) {
            const uint64_t o = rng() % (8ull << 20);
            Translation t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, o);
            assert(t.ok && t.pa == o && t.page_shift == 21 && t.aper == Aperture::Video);
            const uint64_t q = rng() % (2ull << 20);
            t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x10000000 + q);
            assert(t.ok && t.pa == 0x30000000 + q && t.page_shift == 16);
        }
        Translation t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x2000001234ull);
        assert(t.ok && t.pa == 0x5551234 && t.page_shift == 12 && t.aper == Aperture::SysCoh && (t.pte & gmmu::kVol));
        t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x2000000000ull + 0x3000);
        assert(!t.ok && t.fail_level == 4);
        t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x1ffffff010ull);   // second page, the next PD1 entry
        assert(t.ok && t.pa == 0x778010);
        t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x4000000000ull);
        assert(!t.ok && t.fail_level == 1);
        t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x8000000);   // PD0 slot never written
        assert(!t.ok && t.fail_level == 3);
        // 16 big-page PTs share a page: 4 + 1 (64K PT page) + small PTs
        std::printf("gmmu (%s tables): %u tables, %u ptes, %u pages\n", sys ? "sys" : "vid", b.tables, b.ptes, m.allocs);
        // M5 UnmapPage: invalid clears the leaf, sparse writes VOL-only, missing tables are
        // created only for sparse, 2 MiB pages are refused
        {
            const uint32_t before = m.allocs;
            assert(b.UnmapPage(0x2000001000ull, false));
            Translation u = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x2000001000ull);
            assert(!u.ok && GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x2000002000ull).ok);   // neighbours stay
            assert(b.UnmapPage(0x3000000000ull, false) && m.allocs == before);                  // nothing there, nothing allocated
            assert(b.UnmapPage(0x3000000000ull, true) && m.allocs > before);
            uint64_t t[4]; Aperture ap[4];
            assert(b.Path(0x3000000000ull, 3, t, ap));
            assert(!GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x3000000000ull).ok);            // sparse is not a valid PTE
            assert(!b.UnmapPage(0x100000, false));                                             // inside a 2 MiB page
            assert(b.Map(0x2000001000ull, 0x999000, 0x1000, 12, Aperture::Video) &&
                   GmmuWalk(m, kGmmuV2, b.root, b.root_aper, 0x2000001000ull).pa == 0x999000);  // remap after unmap
        }
    }
    // 256 MiB BAR1 identity with 64 KiB pages: PD3+PD2+PD1+PD0 + 8 LPT pages
    {
        Mem m; m.use_sys = true;
        GmmuBuilder<Mem> b{m, kGmmuV2};
        assert(b.Init() && b.Map(0, 0, 256ull << 20, 16, Aperture::Video));
        assert(m.allocs == 4 + 8 && b.ptes == 4096 && b.tables == 4 + 128);
        for (uint64_t va = 0; va < (256ull << 20); va += 0x10000 * 37 + 0x44) {
            const Translation t = GmmuWalk(m, kGmmuV2, b.root, b.root_aper, va);
            assert(t.ok && t.pa == va && t.page_shift == 16);
        }
    }

    // ---- static info
    {
        namespace si = rm570::static_info;
        std::vector<uint8_t> r(si::kBytes, 0);
        auto w32 = [&](uint32_t o, uint32_t v) { std::memcpy(r.data() + o, &v, 4); };
        auto w64 = [&](uint32_t o, uint64_t v) { std::memcpy(r.data() + o, &v, 8); };
        w32(si::kGidInfo + 4, 2); w32(si::kGidInfo + 8, 16);
        const uint8_t uuid[16] = {0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0,0x01,0x23,0x45,0x67,0x89,0xab,0xcd,0xef};
        std::memcpy(r.data() + si::kGidInfo + 12, uuid, 16);
        w32(si::kFbRegionInfo, 2);
        const uint32_t r0 = si::kFbRegionInfo + 8, r1 = r0 + 0x30;
        w64(r0, 0); w64(r0 + 8, 0x1f76fffff); r[r0 + 28] = 1; r[r0 + 29] = 1;
        w64(r1, 0x1f7700000); w64(r1 + 8, 0x1ffffffff); w64(r1 + 16, 0x8900000); r[r1 + 30] = 1;
        w64(si::kBar1PdeBase, 0x1f76c3000); w64(si::kBar2PdeBase, 0x1f76c4000);
        w32(si::kInternalClient, 0xc1e00004); w32(si::kInternalSubdevice, 0x5d1d0001);
        std::memcpy(r.data() + si::kGpuName, "NVIDIA GeForce RTX 2080", 23);
        StaticInfo s;
        assert(ParseStaticInfo(r.data(), uint32_t(r.size()), &s));
        assert(s.uuid_ok && s.gid_flags == 2 && s.fb_regions == 2 && s.fb[0].usable() && !s.fb[1].usable());
        assert(s.usable_lo == 0 && s.usable_hi == 0x1f7700000ull);
        assert(s.bar1_pde == 0x1f76c3000ull && s.bar2_pde == 0x1f76c4000ull && s.h_internal_client == 0xc1e00004);
        assert(!std::strcmp(s.name, "NVIDIA GeForce RTX 2080"));
        char u[42]; FormatUuid(s.uuid, u);
        assert(!std::strcmp(u, "GPU-12345678-9abc-def0-0123-456789abcdef"));
        assert(VramRangeIsClient(s, 0, 0x10000000) && !VramRangeIsClient(s, 0x1f7600000, 0x1f7800000));
        assert(!ParseStaticInfo(r.data(), 0x600, &s));
        w32(si::kFbRegionInfo, 17);
        assert(!ParseStaticInfo(r.data(), uint32_t(r.size()), &s));
    }
    std::printf("test_nv_gsp_gmmu: OK\n");
    return 0;
}
