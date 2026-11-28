// GMMU v2 encodings, builder and software walker (nv_gsp/nv_gmmu.h), and the
// static-info parser (nv_gsp/nv_gsp_static.h) on a hand-built reply.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <vector>
#include "nv_gsp/nv_gmmu.h"
#include "nv_gsp/nv_gsp_static.h"
#include "nv_bar1_aperture.h"
#include "nv_gsp/nv_vm_pages.h"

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

int main() {
    TestNvkWholeBoBind();
    TestApertureEviction();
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
