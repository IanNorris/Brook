#include "../../kernel/src/nv_bar1_pool.h"
// M5.1: the nouveau uAPI core (nv_drm_core.h) driven through the sequence Mesa NVK 26.0.6 runs
// when it creates a physical device (winsys/nouveau_device.c, nouveau_context.c,
// vulkan/runtime/vk_drm_syncobj.c), with user pointers as host addresses.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nv_drm_core.h"
#include "nv_vram_heap.h"
#include "nv_gsp/nv_vm_pages.h"
#include <vector>
#include <new>
#include <map>

#include <cstdlib>
#include <thread>
#include <atomic>
#include <mutex>
#include <array>
#include <chrono>
#include <memory>

// Host stubs for the kernel heap and mutex (as test_intel_bdw_buffer).
extern "C" void* kmalloc(uint64_t n) { return std::malloc(n); }
extern "C" void kfree(void* p) { std::free(p); }
namespace brook {
void KMutexInit(KMutex* m) { *m = {}; }
void KMutexLock(KMutex* m) { uint32_t e = 0; while (!__atomic_compare_exchange_n(&m->locked, &e, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { e = 0; std::this_thread::yield(); } }
void KMutexUnlock(KMutex* m) { __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE); }
}

using namespace brook;
using namespace brook::nvdrm;

static uint64_t g_now = 1000;
static const UserAccess U{nullptr,
    [](void*, void* d, uint64_t s, uint64_t n) { if (!s) return false; memcpy(d, reinterpret_cast<void*>(s), n); return true; },
    [](void*, uint64_t d, const void* s, uint64_t n) { if (!d) return false; memcpy(reinterpret_cast<void*>(d), s, n); return true; },
    [](void*) { return g_now; },
    [](void*) { g_now += 1000000; return true; }};
static uint64_t Cmd(uint32_t nr, uint32_t size) { return (3ull << 30) | (uint64_t(size) << 16) | ('d' << 8) | nr; }
template <class T> static int64_t Io(File& f, uint32_t nr, T& t) { return Ioctl(f, U, Cmd(nr, sizeof(T)), uint64_t(&t)); }
static int64_t NvIo(File& f, uint32_t nr, void* p, uint32_t n) { return Ioctl(f, U, Cmd(kDrmCommandBase + nr, n), uint64_t(p)); }


static void TestVramHeap() {
    static VramHeap h;
    const uint64_t G = VramHeap::kGranule, lo = 0x140000000ull, hi = 0x140000000ull + 4096 * G;   // 256 MiB
    h.Init(lo + 1, hi + 5);   // rounds inwards
    assert(h.Lo() == lo + G && h.Hi() == hi && h.Free() == 4095 * G && h.Extents() == 1);
    uint64_t a, b, c, big;
    assert(h.Alloc(1, 0, &a) && a == lo + G && h.Used() == G);                 // rounds to a granule
    assert(h.Alloc(2 * G, 0, &b) && b == lo + 2 * G);
    assert(h.Alloc(1 << 20, 2 << 20, &big) && (big & ((2 << 20) - 1)) == 0);  // 2 MiB aligned: splits a hole
    assert(h.Extents() == 2);
    assert(h.Alloc(G, 0, &c) && c == lo + 4 * G);                             // first fit takes the hole first
    assert(h.Release(b, 2 * G) && !h.Release(b, 2 * G));                       // double free refused
    assert(h.Release(a, G) && h.Release(c, G) && h.Release(big, 1 << 20));
    assert(h.Used() == 0 && h.Extents() == 1 && h.Free() == 4095 * G);        // fully coalesced
    assert(!h.Alloc(4096 * G, 0, &a) && h.Alloc(4095 * G, 0, &a) && h.Free() == 0 && !h.Alloc(G, 0, &b));
    assert(h.Release(a, 4095 * G));
    // randomised against a granule bitmap
    std::vector<uint8_t> used(4096, 0);
    struct A { uint64_t base, bytes; };
    std::vector<A> live;
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1103515245u + 12345u; return seed >> 8; };
    for (int it = 0; it < 20000; ++it) {
        if (live.empty() || rnd() % 3) {
            const uint64_t bytes = (1 + rnd() % 64) * G, align = (rnd() % 4 == 0) ? (2 << 20) : G;
            uint64_t base;
            if (!h.Alloc(bytes, align, &base)) continue;
            assert((base & (align - 1)) == 0 && base >= h.Lo() && base + bytes <= h.Hi());
            for (uint64_t g = (base - lo) / G; g < (base + bytes - lo) / G; ++g) { assert(!used[g]); used[g] = 1; }
            live.push_back({base, bytes});
        } else {
            const size_t k = rnd() % live.size();
            const A x = live[k]; live[k] = live.back(); live.pop_back();
            assert(h.Release(x.base, x.bytes));
            for (uint64_t g = (x.base - lo) / G; g < (x.base + x.bytes - lo) / G; ++g) used[g] = 0;
        }
        uint64_t sum = 0; for (auto& x : live) sum += x.bytes;
        assert(h.Used() == sum);
    }
    for (auto& x : live) assert(h.Release(x.base, x.bytes));
    assert(h.Used() == 0 && h.Extents() == 1);
}

// ---- M5.2 against a fake backend that records PTEs --------------------------------------
struct Pte { Aper aper; uint64_t pa; uint8_t kind; bool sparse; };
struct Fake {
    VramHeap vram, visible;
    std::map<uint64_t, uint64_t> sys;   // cookie -> bytes
    uint64_t next_cookie = 0x1000;
    std::map<uint32_t, std::map<uint64_t, Pte>> vas;   // vas -> page va -> pte
    uint32_t next_vas = 1, flushes = 0, destroyed = 0;
    uint64_t vram_at_flush = 0, vram_at_destroy = 0;
    bool fail_flush = false, fail_map_prefix = false, fail_destroy = false;
    struct Chan { uint32_t vas, engine; std::vector<std::pair<uint32_t, std::vector<uint64_t>>> subs; uint32_t completed = 0; bool error = false; bool full = false; int64_t zcull_status = 0; };
    std::map<uint32_t, Chan> chans; uint32_t next_chan = 100, chans_destroyed = 0;
    uint32_t zcull_queries = 0;
    uint64_t vram_used() const { return vram.Used() + visible.Used(); }
};
static Fake g_fake;
static const Backend kFakeBe{&g_fake,
    [](void* c, uint64_t bytes, uint64_t align, uint64_t* pa) { return static_cast<Fake*>(c)->vram.Alloc(bytes, align, pa); },
    [](void* c, uint64_t pa, uint64_t bytes) {
        auto* f = static_cast<Fake*>(c);
        auto& heap = brook::nvbar1::Contains(pa) ? f->visible : f->vram;
        assert(heap.Release(pa, bytes));
    },
    [](void* c, uint64_t bytes, uint64_t* cookie) { auto* f = static_cast<Fake*>(c); *cookie = f->next_cookie; f->next_cookie += 0x1000; f->sys[*cookie] = bytes; return true; },
    [](void* c, uint64_t cookie) { assert(static_cast<Fake*>(c)->sys.erase(cookie) == 1); },
    [](void* c, uint64_t, uint64_t, uint32_t* v) { auto* f = static_cast<Fake*>(c); *v = f->next_vas++; f->vas[*v]; return true; },
    [](void* c, uint32_t v) {
        auto* f = static_cast<Fake*>(c);
        f->vram_at_destroy = f->vram_used();
        if (f->fail_destroy) return false;
        f->vas.erase(v); ++f->destroyed; return true;
    },
    [](void* c, uint32_t v, uint64_t va, Aper a, uint64_t backing, uint64_t off, uint64_t bytes, uint8_t kind, bool) {
        auto* f = static_cast<Fake*>(c);
        auto& t = f->vas[v];
        for (uint64_t o = 0; o < bytes; o += kPage) {
            t[va + o] = Pte{a, a == Aper::Vram ? backing + off + o : (backing << 20) + off + o, kind, false};
            if (f->fail_map_prefix) return false;
        }
        return true; },
    [](void* c, uint32_t v, uint64_t va, uint64_t bytes, bool sparse) {
        auto& t = static_cast<Fake*>(c)->vas[v];
        for (uint64_t o = 0; o < bytes; o += kPage) { if (sparse) t[va + o] = Pte{Aper::Vram, 0, 0, true}; else t.erase(va + o); }
        return true; },
    [](void* c, uint32_t) {
        auto* f = static_cast<Fake*>(c);
        ++f->flushes;
        f->vram_at_flush = f->vram_used();
        return !f->fail_flush;
    },
    [](void* c, uint32_t vas, uint32_t engine, uint32_t* ch) { auto* f = static_cast<Fake*>(c); *ch = f->next_chan++; f->chans[*ch] = {vas, engine, {}}; return true; },
    [](void* c, uint32_t ch) { auto* f = static_cast<Fake*>(c); assert(f->chans.erase(ch) == 1); ++f->chans_destroyed; return true; },
    [](void* c, uint32_t ch, const uint64_t* va, const uint32_t* dw, const uint8_t*, uint32_t n, uint32_t seq) {
        auto& x = static_cast<Fake*>(c)->chans.at(ch); if (x.full) return false;
        std::vector<uint64_t> v; for (uint32_t i = 0; i < n; ++i) { v.push_back(va[i]); v.push_back(dw[i]); }
        x.subs.push_back({seq, v}); return true; },
    [](void* c, uint32_t ch) { return static_cast<Fake*>(c)->chans.at(ch).completed; },
    [](void* c, uint32_t ch) { return static_cast<Fake*>(c)->chans.at(ch).error; },
    [](void* c, uint64_t bytes, uint64_t align, uint64_t* pa) {
        return static_cast<Fake*>(c)->visible.Alloc(bytes, align, pa);
    }};

static uint32_t NewBo(File& f, uint64_t size, uint32_t domain, uint8_t kind = 0, GemNew* out = nullptr) {
    GemNew n{}; n.info.size = size; n.info.domain = domain; n.info.tile_flags = uint32_t(kind) << 8;
    const int64_t r = NvIo(f, NV_GEM_NEW, &n, sizeof(n));
    if (out) *out = n;
    return r == 0 ? n.info.handle : 0;
}
static int64_t Bind(File& f, std::vector<BindOp> ops, uint32_t flags = 0, std::vector<SyncDesc> waits = {}, std::vector<SyncDesc> sigs = {}) {
    VmBind v{}; v.op_count = uint32_t(ops.size()); v.flags = flags; v.op_ptr = uint64_t(ops.data());
    v.wait_count = uint32_t(waits.size()); v.wait_ptr = uint64_t(waits.data()); v.sig_count = uint32_t(sigs.size()); v.sig_ptr = uint64_t(sigs.data());
    return NvIo(f, NV_VM_BIND, &v, sizeof(v));
}
static BindOp Map(uint32_t h, uint64_t va, uint64_t range, uint64_t off = 0) { return BindOp{VM_BIND_OP_MAP, 0, h, 0, va, off, range}; }
static BindOp Unmap(uint64_t va, uint64_t range, bool sparse = false) { return BindOp{VM_BIND_OP_UNMAP, sparse ? VM_BIND_SPARSE : 0u, 0, 0, va, 0, range}; }
static BindOp Sparse(uint64_t va, uint64_t range) { return BindOp{VM_BIND_OP_MAP, VM_BIND_SPARSE, 0, 0, va, 0, range}; }

static void TestInvalidateRetirement(DeviceInfo dev) {
    dev.tu102_page_experiment = true;
    for (uint32_t test = 0; test != 4; ++test) {
        static File f[4];
        File& file = f[test];
        g_fake.vram.Init(0x140010000ull, 0x141000000ull);
        file.Init(&dev, &kFakeBe);
        NvVmInit init{kKernelVaBase, kVasLimit - kKernelVaBase};
        assert(NvIo(file, NV_VM_INIT, &init, sizeof(init)) == 0);
        const uint32_t handle = NewBo(file, 2 << 20, GEM_DOMAIN_VRAM, 6);
        assert(handle && (FindBo(file, handle)->backing & ((2 << 20) - 1)) == 0);
        constexpr uint64_t va = 0x200000ull;
        if (test == 2) {
            g_fake.fail_map_prefix = true;
            assert(Bind(file, {Map(handle, va, 2 * kPage)}) == kENOMEM);
            assert(file.nmaps == 0 && g_fake.vas[file.vas].size() == 1);
            g_fake.fail_map_prefix = false;
        } else {
            BindOp bad = Map(handle, va, kPage);
            bad.flags = 8;
            assert(Bind(file, {bad}) == kEINVAL && !file.vm_poisoned);
            assert(Bind(file, {Map(handle, va, kPage)}) == 0);
            assert(g_fake.vas[file.vas][va].kind == 0);  // explicit pitch; the BO kind is six
        }
        GemClose close{handle, 0};
        assert(Io(file, NR_GEM_CLOSE, close) == 0);
        if (test != 2 && test != 3) {
            g_fake.fail_flush = test == 1;
            assert(Bind(file, {Unmap(va, kPage)}) == (test ? -5 : 0));
            assert(g_fake.vram_at_flush == (2 << 20)); // prior binding must still pin backing during invalidate
            g_fake.fail_flush = false;
        }
        if (test == 1 || test == 2) {
            assert(file.vm_poisoned && g_fake.vram.Used() == (2 << 20));
            assert(Bind(file, {Unmap(va, kPage)}) == -5);
            Exec exec{};
            assert(NvIo(file, NV_EXEC, &exec, sizeof(exec)) == -5);
        }
        g_fake.fail_destroy = test == 3;
        assert(file.Close() == (test != 3));
        assert(g_fake.vram_at_destroy == (test ? 2 << 20 : 0));
        assert(g_fake.vram.Used() == (test == 3 ? 2 << 20 : 0));
        g_fake.fail_destroy = false;
        g_fake.vas.erase(file.vas);
    }
    g_fake.vram.Init(0x140000000ull, 0x140800000ull);
}

// Real VmPages behind a shared host backend. Each File has its own writer,
// tables and flush state, while BO allocation/free share one locked heap.
// This exercises the core-to-page-table seam without modelling live MMIO.
struct ConcurrentVmMem {
    std::map<uint64_t, std::array<uint64_t, 512>> pages;
    uint64_t next = 0;
    bool alloc(uint64_t* pa, nvgsp::Aperture* aperture) {
        *pa = next += kPage;
        *aperture = nvgsp::Aperture::Video;
        assert(pages.emplace(*pa, std::array<uint64_t, 512>{}).second);
        return true;
    }
    uint64_t rd64(nvgsp::Aperture aperture, uint64_t address) {
        assert(aperture == nvgsp::Aperture::Video && !(address & 7));
        return pages.at(address & ~(kPage - 1))[(address & (kPage - 1)) / 8];
    }
    void wr64(nvgsp::Aperture aperture, uint64_t address, uint64_t value) {
        assert(aperture == nvgsp::Aperture::Video && !(address & 7));
        pages.at(address & ~(kPage - 1))[(address & (kPage - 1)) / 8] = value;
    }
};
struct ConcurrentVmState {
    ConcurrentVmMem memory;
    nvgsp::GmmuBuilder<ConcurrentVmMem> tables{memory, nvgsp::kGmmuV2};
    nvgsp::VmPages<ConcurrentVmMem> pages{tables};
    nvgsp::VmPageWrites writes;
    uint32_t flushes = 0;
    bool alive = true, fail_next_flush = false;
    explicit ConcurrentVmState(uint32_t id) {
        memory.next = uint64_t(id) << 28;
        assert(tables.Init());
    }
    nvgsp::Translation Walk(uint64_t va) {
        return nvgsp::GmmuWalk(memory, nvgsp::kGmmuV2, tables.root, tables.root_aper, va);
    }
};
template<class Predicate> static void ConcurrentVmWait(Predicate ready) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < end);
        std::this_thread::yield();
    }
}
struct ConcurrentVmBackend {
    std::mutex heap_lock;
    VramHeap heap;
    std::map<uint64_t, uint64_t> allocations;
    std::array<std::unique_ptr<ConcurrentVmState>, 4> spaces;
    uint32_t next_vas = 1, destroys = 0;
    std::atomic<uint32_t> first_flushes{0}, healthy_after_injection{0};
    std::atomic<bool> injection_entered{false}, failure_observed{false};
    uint64_t retained_backing = 0;
    bool retained_until_destroy = false;
    ConcurrentVmState& State(uint32_t id) {
        assert(id < spaces.size() && spaces[id] && spaces[id]->alive);
        return *spaces[id];
    }
};

static void TestConcurrentVmIsolation(DeviceInfo dev) {
    constexpr uint64_t Big = 65536, Huge = 2 << 20;
    ConcurrentVmBackend backend;
    backend.heap.Init(0x140000000ull, 0x144000000ull);
    Backend be{};
    be.ctx = &backend;
    be.vram_alloc = [](void* context, uint64_t bytes, uint64_t align, uint64_t* pa) {
        auto& b = *static_cast<ConcurrentVmBackend*>(context);
        std::lock_guard<std::mutex> lock(b.heap_lock);
        if (!b.heap.Alloc(bytes, align, pa)) return false;
        assert(b.allocations.emplace(*pa, bytes).second);
        return true;
    };
    be.vram_free = [](void* context, uint64_t pa, uint64_t bytes) {
        auto& b = *static_cast<ConcurrentVmBackend*>(context);
        std::lock_guard<std::mutex> lock(b.heap_lock);
        if (pa == b.retained_backing) assert(b.retained_until_destroy);
        assert(b.allocations.at(pa) == bytes && b.heap.Release(pa, bytes));
        b.allocations.erase(pa);
    };
    be.vas_create = [](void* context, uint64_t, uint64_t, uint32_t* id) {
        auto& b = *static_cast<ConcurrentVmBackend*>(context);
        *id = b.next_vas++;
        assert(*id < b.spaces.size());
        b.spaces[*id] = std::make_unique<ConcurrentVmState>(*id);
        return true;
    };
    be.vas_destroy = [](void* context, uint32_t id) {
        auto& b = *static_cast<ConcurrentVmBackend*>(context);
        auto& s = b.State(id);
        if (id == 1) {
            std::lock_guard<std::mutex> lock(b.heap_lock);
            assert(b.allocations.count(b.retained_backing) == 1);
            b.retained_until_destroy = true;
        }
        s.memory.pages.clear();
        s.alive = false;
        ++b.destroys;
        return true;  // checked quiescence in this host backend
    };
    be.vas_map = [](void* context, uint32_t id, uint64_t va, Aper aperture,
                    uint64_t backing, uint64_t offset, uint64_t bytes, uint8_t kind, bool) {
        assert(aperture == Aper::Vram);
        auto& s = static_cast<ConcurrentVmBackend*>(context)->State(id);
        return s.pages.Map(va, backing + offset, bytes, 21, nvgsp::Aperture::Video, kind, s.writes);
    };
    be.vas_unmap = [](void* context, uint32_t id, uint64_t va, uint64_t bytes, bool sparse) {
        auto& s = static_cast<ConcurrentVmBackend*>(context)->State(id);
        return s.pages.Unmap(va, bytes, sparse, s.writes);
    };
    be.vas_flush = [](void* context, uint32_t id) {
        auto& b = *static_cast<ConcurrentVmBackend*>(context);
        auto& s = b.State(id);
        if (++s.flushes == 1 && id <= 2) {
            ++b.first_flushes;
            ConcurrentVmWait([&] { return b.first_flushes == 2; });
        }
        if (!s.fail_next_flush) return true;
        assert(id == 1);
        s.fail_next_flush = false;
        b.injection_entered = true;
        // A healthy VAS must complete map/unmap/remap while this invalidate
        // is still pending. A device-wide core lock would time out here.
        ConcurrentVmWait([&] { return b.healthy_after_injection != 0; });
        std::lock_guard<std::mutex> lock(b.heap_lock);
        assert(b.allocations.count(b.retained_backing) == 1);
        return false;
    };
    dev.tu102_page_experiment = true;
    dev.vm_max_page_shift = 21;
    auto first = std::make_unique<File>();
    auto second = std::make_unique<File>();
    File* files[2]{first.get(), second.get()};
    uint32_t handles[2]{};
    uint64_t backing[2]{};
    const auto open = [&](File& f) {
        f.Init(&dev, &be);
        NvVmInit init{kKernelVaBase, kVasLimit - kKernelVaBase};
        assert(NvIo(f, NV_VM_INIT, &init, sizeof(init)) == 0);
        const uint32_t handle = NewBo(f, 2 * Huge, GEM_DOMAIN_VRAM);
        assert(handle && !(FindBo(f, handle)->backing & (Huge - 1)));
        return handle;
    };
    for (unsigned i = 0; i != 2; ++i) {
        handles[i] = open(*files[i]);
        backing[i] = FindBo(*files[i], handles[i])->backing;
    }
    assert(first->vas != second->vas && backing[0] != backing[1]);
    backend.retained_backing = backing[0];
    const auto cycle = [&](File& f, uint32_t handle, uint64_t pa, uint32_t round) {
        auto& s = backend.State(f.vas);
        const uint64_t va = Huge + uint64_t(round) * 4 * Huge;
        assert(Bind(f, {Map(handle, va, Huge), Map(handle, va + 2 * Huge, Big, Huge)}) == 0);
        assert(s.Walk(va).page_shift == 21 && s.Walk(va + 2 * Huge).page_shift == 16);
        assert(Bind(f, {Unmap(va + kPage, kPage), Unmap(va + 2 * Huge + kPage, kPage)}) == 0);
        // Walk every page with an independent software decoder. Both VASs
        // deliberately use the same virtual addresses and distinct backing.
        for (uint64_t region : {uint64_t(0), 2 * Huge}) {
            const uint64_t bytes = region ? Big : Huge, offset = region ? Huge : 0;
            for (uint64_t o = 0; o < bytes; o += kPage) {
                const auto t = s.Walk(va + region + o + 17);
                if (o == kPage) assert(!t.ok);
                else assert(t.ok && t.page_shift == 12 && t.pa == pa + offset + o + 17);
            }
        }
        assert(Bind(f, {Map(handle, va + kPage, kPage, 3 * Huge / 2),
                        Map(handle, va + 2 * Huge + kPage, kPage, 3 * Huge / 2 + kPage)}) == 0);
        assert(s.Walk(va + kPage + 9).pa == pa + 3 * Huge / 2 + 9);
        assert(s.Walk(va + 2 * Huge + kPage + 9).pa == pa + 3 * Huge / 2 + kPage + 9);
        assert(Bind(f, {Unmap(va, Huge), Unmap(va + 2 * Huge, Big)}) == 0);
        for (uint64_t o = 0; o < Huge; o += kPage) assert(!s.Walk(va + o).ok);
        for (uint64_t o = 0; o < Big; o += kPage) assert(!s.Walk(va + 2 * Huge + o).ok);
        assert(!f.vm_poisoned && f.nmaps == 0);
    };
    std::thread failing([&] {
        for (uint32_t i = 0; i != 32; ++i) cycle(*first, handles[0], backing[0], i);
        constexpr uint64_t va = 0x40000000;
        assert(Bind(*first, {Map(handles[0], va, Huge)}) == 0);
        GemClose close{handles[0], 0};
        assert(Io(*first, NR_GEM_CLOSE, close) == 0);
        backend.State(first->vas).fail_next_flush = true;
        assert(Bind(*first, {Unmap(va, Huge)}) == -5);
        assert(first->vm_poisoned);
        const uint32_t flushes = backend.State(first->vas).flushes;
        assert(Bind(*first, {Unmap(va, Huge)}) == -5);
        Exec exec{};
        assert(NvIo(*first, NV_EXEC, &exec, sizeof(exec)) == -5);
        assert(backend.State(first->vas).flushes == flushes);
        backend.failure_observed = true;
    });
    std::thread healthy([&] {
        for (uint32_t i = 0; i != 64; ++i) cycle(*second, handles[1], backing[1], i);
        ConcurrentVmWait([&] { return backend.injection_entered.load(); });
        for (uint32_t i = 64; i != 96; ++i) {
            cycle(*second, handles[1], backing[1], i);
            ++backend.healthy_after_injection;
        }
        ConcurrentVmWait([&] { return backend.failure_observed.load(); });
        cycle(*second, handles[1], backing[1], 96);
    });
    failing.join();
    healthy.join();
    assert(backend.spaces[1]->writes.split_big == 32 && backend.spaces[1]->writes.split_huge == 32);
    assert(backend.spaces[2]->writes.split_big == 97 && backend.spaces[2]->writes.split_huge == 97);
    assert(!second->vm_poisoned && backend.healthy_after_injection == 32);
    first->Close();
    assert(backend.retained_until_destroy && !backend.allocations.count(backing[0]));
    assert(backend.allocations.count(backing[1]) == 1 && backend.spaces[2]->alive);
    second->Close();
    assert(backend.destroys == 2 && backend.heap.Used() == 0 && backend.allocations.empty());
    // A newly opened File gets a fresh VAS and can bind again after the
    // poisoned predecessor completed checked teardown and released backing.
    auto reopened = std::make_unique<File>();
    const uint32_t handle = open(*reopened);
    assert(reopened->vas == 3 && !reopened->vm_poisoned);
    cycle(*reopened, handle, FindBo(*reopened, handle)->backing, 0);
    reopened->Close();
    assert(backend.destroys == 3 && backend.allocations.empty() && backend.heap.Used() == 0);
    uint64_t huge = 0, big = 0, split_huge = 0, split_big = 0;
    for (uint32_t id = 1; id != 4; ++id) {
        const auto& writes = backend.spaces[id]->writes;
        huge += writes.huge;
        big += writes.big;
        split_huge += writes.split_huge;
        split_big += writes.split_big;
    }
    assert(huge == 131 && big == 130 && split_huge == 130 && split_big == 130);
    printf("NV_VM_CONCURRENT_ISOLATION_PASS huge=%llu big=%llu demotions=%llu/%llu failed_vas=1 healthy_since_injection=32 healthy_after_failure=1 reopen=checked\n",
           (unsigned long long)huge, (unsigned long long)big,
           (unsigned long long)split_huge, (unsigned long long)split_big);
}

static void TestFixedBarOverflow() {
    using namespace brook::nvbar1;
    DeviceInfo dev;
    dev.valid = true;
    dev.bar1_bytes = kBytes;
    dev.fixed_bar_gart_overflow = true;
    Backend backend = kFakeBe;
    backend.memory_stats = [](void* ctx, MemoryStats* out) {
        const auto& pool = static_cast<const Fake*>(ctx)->visible;
        out->visible_bytes = pool.Total();
        out->visible_free_bytes = pool.Free();
        return true;
    };
    g_fake.visible.Init(kPoolBegin, kPoolEnd);
    static File file;
    file.Init(&dev, &backend);
    file.memory_owner = MemoryOwnerCreate(43);
    auto read_param = [&](uint64_t param) {
        NvGetparam request{param, 0};
        assert(NvIo(file, NV_GETPARAM, &request, sizeof(request)) == 0);
        return request.value;
    };
    constexpr uint32_t strict = GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE;
    constexpr uint32_t eligible = strict | GEM_DOMAIN_GART;
    assert(read_param(GP_VRAM_BAR_SIZE) == kBytes && read_param(GP_BROOK_VISIBLE_FREE) == kBytes);
    GemNew full{};
    assert(NewBo(file, kBytes, eligible, 0, &full) && full.info.domain == strict);
    assert(read_param(GP_VRAM_BAR_SIZE) == kBytes && read_param(GP_BROOK_VISIBLE_FREE) == 0);
    assert(!NewBo(file, kPage, strict));
    GemNew overflow{};
    assert(NewBo(file, kPage, eligible, 0, &overflow));
    assert(overflow.info.domain == (GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE));
    const auto counters = ReadMemoryOwner(file.memory_owner);
    assert(counters.vram_bytes == kBytes && counters.gart_bytes == kPage && counters.vram_fallbacks == 1 && counters.bar_overflows == 1);
    assert(counters.bar_pool_bytes == kBytes && counters.bar_oversize == 0);
    assert(counters.bar_sizes[0].overflow.count == 1 && counters.bar_sizes[0].overflow.bytes == kPage);
    assert(counters.bar_sizes[kBarSizeClasses - 1].pool.count == 1);
    assert(!read_param(GP_BROOK_VISIBLE_FREE));
    GemClose close{full.info.handle, 0};
    assert(Io(file, NR_GEM_CLOSE, close) == 0 && read_param(GP_BROOK_VISIBLE_FREE) == kBytes);
    assert(NewBo(file, kPage, eligible, 0, &full) && full.info.domain == strict);
    assert(read_param(GP_BROOK_VISIBLE_FREE) == kBytes - VramHeap::kGranule);
    file.Close();
    assert(g_fake.visible.Free() == kBytes && g_fake.sys.empty());
    g_fake.visible.Init(0, 0);
}
static void TestBar1SizeCap() {
    using namespace brook::nvbar1;
    Bar1PoolPrograms parsed;
    auto set = [&](const char* text) { return parsed.Set(text, strlen(text)); };
    assert(set("max-bo-kib=2048\n") && parsed.Allows(nullptr));
    assert(set("bg3\r\nmax-bo-kib=2048\r\n") && parsed.Allows("/games/bg3"));
    assert(!parsed.Allows("/games/bg3-helper"));
    for (const char* bad : {"max-bo-kib=", "max-bo-kib=63", "max-bo-kib=49153", "max-bo-kib=-64",
                            "max-bo-kib=64foo", "max-bo-kib=64\nmax-bo-kib=65"}) {
        assert(!set(bad));
        assert(parsed.max_bo_kib == 2048 && parsed.Allows("bg3"));
    }
    assert(set("max-bo-kib=64") && parsed.max_bo_kib == 64);
    assert(set("max-bo-kib=49152") && !parsed.Oversize(kBytes));
    assert(set("bg3\n") && !parsed.Oversize(kBytes));
    assert(set("bg3\nmax-bo-kib=2048\n"));
    constexpr uint64_t limit = 2ull << 20;
    assert(!parsed.Oversize(limit) && parsed.Oversize(limit + 1));

    DeviceInfo dev;
    dev.valid = true;
    dev.bar1_bytes = kStaticBytes;
    dev.fixed_bar_gart_overflow = true;
    dev.bar1_pool_programs = parsed;
    Backend backend = kFakeBe;
    backend.vram_free = [](void* ctx, uint64_t pa, uint64_t bytes) {
        assert(static_cast<Fake*>(ctx)->visible.Release(pa, bytes));
    };
    backend.memory_stats = [](void* ctx, MemoryStats* out) {
        const auto& pool = static_cast<const Fake*>(ctx)->visible;
        out->visible_bytes = pool.Total();
        out->visible_free_bytes = pool.Free();
        return true;
    };
    constexpr uint64_t base = 6ull << 30;
    const uint64_t split = base + kStaticWindows[0].Size();
    g_fake.visible.Init(base, split);
    assert(g_fake.visible.AddRange(split, base + kStaticBytes));
    static File file;
    file.Init(&dev, &backend);
    file.memory_owner = MemoryOwnerCreate(44);
    assert(file.memory_owner);
    UserAccess caller = U;
    caller.executable = "/games/bg3";
    auto ioctl = [&](uint32_t nr, auto& request) {
        return Ioctl(file, caller, Cmd(kDrmCommandBase + nr, sizeof(request)), uint64_t(&request));
    };
    auto query = [&](uint64_t param) {
        NvGetparam query{param, 0};
        assert(ioctl(NV_GETPARAM, query) == 0);
        return query.value;
    };
    constexpr uint32_t strict = GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE, eligible = strict | GEM_DOMAIN_GART;
    auto alloc = [&](GemNew& request, uint32_t domain, uint64_t size) {
        request = {};
        request.info.domain = domain;
        request.info.size = size;
        return ioctl(NV_GEM_NEW, request);
    };
    GemNew local{}, sys{};
    assert(alloc(sys, strict, limit + 1) == kENOMEM);
    assert(alloc(sys, eligible, limit + 1) == 0 && sys.info.domain == (GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE));
    assert(query(GP_VRAM_BAR_SIZE) == kStaticBytes && query(GP_BROOK_VISIBLE_FREE) == kStaticBytes);
    assert(alloc(local, strict, limit) == 0 && local.info.domain == strict);
    assert(query(GP_BROOK_VISIBLE_FREE) == kStaticBytes - limit);
    Shared* shared = nullptr;
    assert(PrimeExport(file, local.info.handle, &shared) == 0);
    GemClose close{local.info.handle, 0};
    assert(Io(file, NR_GEM_CLOSE, close) == 0);
    assert(ReadMemoryOwner(file.memory_owner).bar_pool_bytes == limit);
    SharedUnref(shared);
    assert(query(GP_BROOK_VISIBLE_FREE) == kStaticBytes && ReadMemoryOwner(file.memory_owner).bar_pool_bytes == 0);

    const uint64_t sizes[] = {64ull << 10, 512ull << 10, limit, 8ull << 20, (8ull << 20) + kPage};
    for (uint64_t size : sizes)
        assert(alloc(local, eligible, size) == 0);
    const auto counts = ReadMemoryOwner(file.memory_owner);
    assert(counts.bar_oversize == 4 && counts.bar_overflows == 0);
    assert(counts.bar_pool_bytes == (64ull << 10) + (512ull << 10) + limit);
    assert(counts.bar_sizes[0].pool.count == 1 && counts.bar_sizes[0].pool.bytes == 64ull << 10);
    assert(counts.bar_sizes[1].pool.count == 1 && counts.bar_sizes[1].pool.bytes == 512ull << 10);
    assert(counts.bar_sizes[2].pool.count == 2 && counts.bar_sizes[2].pool.bytes == 2 * limit);
    assert(counts.bar_sizes[3].oversize.count == 3 && counts.bar_sizes[3].oversize.bytes == 2 * (limit + kPage) + (8ull << 20));
    assert(counts.bar_sizes[4].oversize.count == 1 && counts.bar_sizes[4].oversize.bytes == (8ull << 20) + kPage);
    for (unsigned i = 0; i < 38; ++i)
        assert(alloc(local, eligible, limit) == 0 && local.info.domain == strict);
    assert(query(GP_VRAM_BAR_SIZE) == kStaticBytes);
    assert(ReadMemoryOwner(file.memory_owner).bar_pool_bytes > 76 * kMiB);
    file.Close();
    assert(g_fake.visible.Free() == kStaticBytes && g_fake.sys.empty());
    g_fake.visible.Init(0, 0);
}
static void TestBar1ProgramFilter() {
    using namespace brook::nvbar1;
    constexpr char list[] = "bg3\r\nbg3_dx11.exe\n";
    Bar1PoolPrograms parsed;
    assert(parsed.Set("", 0) && parsed.Allows(nullptr));
    assert(parsed.Set("1\n", 2) && parsed.Allows("/boot/VKRENDER.ELF"));
    assert(!parsed.Set("dir/bg3", 7));
    assert(!parsed.Set(list, Bar1PoolPrograms::Capacity + 1));
    assert(parsed.Set(list, sizeof(list) - 1));
    assert(parsed.Allows("/games/bin/bg3") && parsed.Allows("bg3_dx11.exe"));
    assert(!parsed.Allows("/games/bin/bg3-helper") && !parsed.Allows(nullptr));

    DeviceInfo dev;
    dev.valid = true;
    dev.bar1_bytes = kBytes;
    dev.fixed_bar_gart_overflow = true;
    dev.bar1_pool_programs = parsed;
    Backend backend = kFakeBe;
    backend.memory_stats = [](void* ctx, MemoryStats* out) {
        const auto& pool = static_cast<const Fake*>(ctx)->visible;
        out->visible_bytes = pool.Total();
        out->visible_free_bytes = pool.Free();
        return true;
    };
    g_fake.visible.Init(kPoolBegin, kPoolEnd);
    static File file;
    file.Init(&dev, &backend);
    auto ioctl = [&](const char* path, uint32_t nr, auto& request) {
        UserAccess caller = U;
        caller.executable = path;
        return Ioctl(file, caller, Cmd(kDrmCommandBase + nr, sizeof(request)), uint64_t(&request));
    };
    constexpr uint32_t requested = GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE;
    // The same render file may be shared. Only the current allocating task's
    // executable controls admission and the BAR heap it sees.
    for (const char* path : {"/boot/VKRENDER.ELF", "/nix/bin/chromium", "/games/bg3-helper"}) {
        NvGetparam bar{GP_VRAM_BAR_SIZE, 0}, free{GP_BROOK_VISIBLE_FREE, 0};
        assert(ioctl(path, NV_GETPARAM, bar) == 0 && bar.value == 0);
        assert(ioctl(path, NV_GETPARAM, free) == 0 && free.value == 0);
        GemNew bo{};
        bo.info.domain = requested;
        bo.info.size = kPage;
        assert(ioctl(path, NV_GEM_NEW, bo) == 0);
        assert(bo.info.domain == (GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE));
    }
    assert(g_fake.visible.Free() == kBytes);
    const char* game = "/games/bin/bg3";
    NvGetparam bar{GP_VRAM_BAR_SIZE, 0}, free{GP_BROOK_VISIBLE_FREE, 0};
    assert(ioctl(game, NV_GETPARAM, bar) == 0 && bar.value == kBytes);
    GemNew bo{};
    bo.info.domain = requested;
    bo.info.size = kPage;
    assert(ioctl(game, NV_GEM_NEW, bo) == 0 && bo.info.domain == requested);
    assert(ioctl(game, NV_GETPARAM, free) == 0 && free.value == kBytes - VramHeap::kGranule);
    file.Close();
    assert(g_fake.visible.Free() == kBytes && g_fake.sys.empty());
    g_fake.visible.Init(0, 0);
}
// Frame stamps (int30o): GP_BROOK_GPU_TIME answers the backend's GPU PTIMER, not
// CLOCK_MONOTONIC (GP_PTIMER_TIME), and ENOTTY without the hook or before RM runs.
static void TestGpuTime() {
    DeviceInfo dev;
    dev.valid = true;
    Backend backend = kFakeBe;
    static File file;
    file.Init(&dev, &backend);
    NvGetparam t{GP_BROOK_GPU_TIME, 7};
    assert(Ioctl(file, U, Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(t)), uint64_t(&t)) == kENOTTY);
    backend.gpu_time_ns = [](void*) -> uint64_t { return 0; };
    assert(Ioctl(file, U, Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(t)), uint64_t(&t)) == kENOTTY);
    backend.gpu_time_ns = [](void*) -> uint64_t { return 0x1234567890ull; };
    assert(Ioctl(file, U, Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(t)), uint64_t(&t)) == 0 && t.value == 0x1234567890ull);
    NvGetparam cpu{GP_PTIMER_TIME, 0};
    assert(Ioctl(file, U, Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(cpu)), uint64_t(&cpu)) == 0 && cpu.value != 0x1234567890ull);
    file.Close();
}
// GET_ZCULL_INFO (DRM_IOR 0x13, Mesa 26.1 zcull): the RM-derived reply only when it is usable
// and the live switch is on; otherwise ENOTTY, which NVK treats as "no zcull".
static void TestZcullInfo() {
    DeviceInfo dev;
    dev.valid = true;
    static File file;
    file.Init(&dev);
    // Mesa nil's zcull.rs reference device (a 14-TPC Turing).
    const NvZcullInfo rm = {224, 32, 3584, 5120, 128, 224, 1344, 16, 224, 64, 657408, 4096};
    NvZcullInfo out{};
    auto query = [&](uint32_t size) {
        out = NvZcullInfo{};
        return Ioctl(file, U, (2ull << 30) | (uint64_t(size) << 16) | ('d' << 8) | (kDrmCommandBase + NV_GET_ZCULL_INFO),
                     uint64_t(&out));
    };
    assert(query(sizeof(out)) == kENOTTY);          // no RM info (nouveau before Linux 7.0)
    dev.zcull = rm;
    dev.has_zcull = ZcullInfoUsable(rm);
    assert(dev.has_zcull);
    assert(query(sizeof(out)) == 0 && !memcmp(&out, &rm, sizeof(rm)));
    assert(query(sizeof(out) - 8) == kEINVAL);      // the r535-era struct without the ctxsw pair
    bool enabled = false;
    dev.zcull_enabled = &enabled;                   // `nv-gsp drm zcull off`
    assert(query(sizeof(out)) == kENOTTY);
    enabled = true;
    assert(query(sizeof(out)) == 0 && out.aliquot_total == 5120);
    for (uint32_t field : {0u, 1u, 2u, 3u, 4u, 7u, 8u, 9u}) {   // any divisor or size of zero: not published
        NvZcullInfo bad = rm;
        reinterpret_cast<uint32_t*>(&bad)[field] = 0;
        assert(!ZcullInfoUsable(bad));
    }
    NvZcullInfo no_ctxsw = rm;                      // ctxsw pair is informational only
    no_ctxsw.ctxsw_size = no_ctxsw.ctxsw_align = 0;
    assert(ZcullInfoUsable(no_ctxsw));
    file.Close();
}
static void TestStaticBar1() {
    using namespace brook::nvbar1;
    constexpr uint64_t base = 6ull << 30, granule = VramHeap::kGranule;
    static_assert(kStaticBytes == 186 * kMiB);
    static_assert(StaticDisplayFits(16384, 2160, 0, 255 * kMiB, 256 * kMiB));
    static_assert(!StaticDisplayFits(7680, 1080, 0, 255 * kMiB, 256 * kMiB));
    const bool cpuSlot[] = {true, false, true, false, false, false};
    static bool poolPage[kApertureBytes / granule];
    for (uint64_t offset = 0; offset < kStaticBytes; offset += granule) {
        const uint64_t bar = StaticBarOffset(offset);
        assert(!poolPage[bar / granule] && !StaticDisplayAlias(bar, granule));
        poolPage[bar / granule] = true;
    }
    // Model both heads' CPU slots, per-word debug writes and bulk fills,
    // including fills spanning a boundary. The drain word/instmem stay out.
    for (unsigned slot = 0; slot < 6; ++slot) {
        const auto offset = slot * kScanoutSlot;
        assert(StaticDisplayAlias(offset, 16384ull * 2160) == cpuSlot[slot]);
        assert(StaticDisplayAlias(offset, 4) == cpuSlot[slot]);
        assert(poolPage[offset / granule] != cpuSlot[slot]);
    }
    assert(!StaticDisplayAlias(kScanoutSlot - 4, 8));
    assert(!StaticDisplayAlias(3 * kScanoutSlot - 4, 8));
    assert(StaticDisplayAlias(kPoolEnd, kApertureBytes - kPoolEnd));

    DeviceInfo dev;
    dev.valid = true;
    dev.bar1_bytes = kStaticBytes;
    dev.fixed_bar_gart_overflow = true;
    const auto split = base + kStaticWindows[0].Size();
    g_fake.visible.Init(base, split);
    assert(g_fake.visible.AddRange(split, base + kStaticBytes));
    Backend be = kFakeBe;
    be.vram_free = [](void* context, uint64_t pa, uint64_t bytes) {
        assert(static_cast<Fake*>(context)->visible.Release(pa, bytes));
    };
    static File file;
    file.Init(&dev, &be);
    file.memory_owner = MemoryOwnerCreate(44);
    auto* owner = file.memory_owner;
    MemoryOwnerRef(owner);
    constexpr uint32_t domain = GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE;
    GemNew impossible{};
    impossible.info.size = kStaticWindows[1].Size() + granule;
    impossible.info.domain = domain;
    assert(NvIo(file, NV_GEM_NEW, &impossible, sizeof(impossible)) == kENOMEM);
    GemNew request{};
    assert(NewBo(file, kStaticWindows[1].Size(), domain, 0, &request));
    auto* bo = FindBo(file, request.info.handle);
    assert(bo && bo->backing == split && StaticBarOffset(bo->backing - base) == kStaticWindows[1].begin);
    assert(NewBo(file, kStaticWindows[0].Size(), domain, 0));
    assert(!g_fake.visible.Free());
    assert(NewBo(file, granule, domain | GEM_DOMAIN_GART, 0, &request));
    assert(request.info.domain == (GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE));
    auto counters = ReadMemoryOwner(owner);
    assert(counters.bar_pool_bytes == kStaticBytes && counters.gart_bytes == granule && counters.bar_overflows == 1);
    file.Close();
    counters = ReadMemoryOwner(owner);
    assert(counters.bar_pool_bytes == 0 && counters.gart_bytes == 0 && counters.bar_overflows == 1);
    MemoryOwnerUnref(owner);
    assert(g_fake.visible.Free() == kStaticBytes && g_fake.sys.empty());
    g_fake.visible.Init(0, 0);
}

static void TestMemory(const DeviceInfo& dev) {
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));   // 8 MiB of VRAM for the test
    g_fake.visible.Init(brook::nvbar1::kPoolBegin, brook::nvbar1::kPoolEnd);
    static File f; f.Init(&dev, &kFakeBe);
    GemNew none{}; none.info.size = 4096; none.info.domain = GEM_DOMAIN_VRAM;
    assert(NvIo(f, NV_GEM_NEW, &none, sizeof(none)) == 0);   // GEM works before VM_INIT
    { GemClose c{none.info.handle, 0}; assert(Io(f, NR_GEM_CLOSE, c) == 0 && g_fake.vram_used() == 0); }
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0 && f.vas == 1);
    // GEM: VRAM with a kind; GART; VRAM|GART falls back to GART when VRAM is full
    GemNew a{}; const uint32_t ha = NewBo(f, (1 << 20) + 5, GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE, 0x06, &a);
    assert(ha && a.info.domain == (GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE) && a.info.size == (1 << 20) + 4096 && a.info.map_handle);
    assert(FindBo(f, ha)->backing == brook::nvbar1::kPoolBegin && g_fake.vram.Used() == 0);
    GemInfo gi{}; gi.handle = ha; assert(NvIo(f, NV_GEM_INFO, &gi, sizeof(gi)) == 0 && gi.size == a.info.size && ((gi.tile_flags >> 8) & 0xff) == 0x06);
    assert(FindBoByToken(f, gi.map_handle) && FindBoByToken(f, gi.map_handle)->handle == ha && !FindBoByToken(f, gi.map_handle + 4096));
    const uint32_t hg = NewBo(f, 64 << 10, GEM_DOMAIN_GART | GEM_DOMAIN_COHERENT); assert(hg && g_fake.sys.size() == 1);
    const uint32_t hbig = NewBo(f, 16 << 20, GEM_DOMAIN_VRAM | GEM_DOMAIN_GART); GemInfo bi{}; bi.handle = hbig;
    assert(hbig && NvIo(f, NV_GEM_INFO, &bi, sizeof(bi)) == 0 && (bi.domain & GEM_DOMAIN_GART) && g_fake.sys.size() == 2);
    assert(!NewBo(f, 16 << 20, GEM_DOMAIN_VRAM));   // no fallback without GART
    assert(!NewBo(f, 4096, 0) && !NewBo(f, 4096, GEM_DOMAIN_VRAM | 0x100));
    {
        static Backend nomap = kFakeBe;
        nomap.vram_alloc_visible = nullptr;
        static File g;
        g.Init(&dev, &nomap);
        GemNew unavailable{};
        unavailable.info.size = 8192;
        unavailable.info.domain = GEM_DOMAIN_VRAM | GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE;
        assert(NvIo(g, NV_GEM_NEW, &unavailable, sizeof(unavailable)) == kENOMEM);
        assert(NewBo(g, 8192, GEM_DOMAIN_VRAM, 0));
        assert(NewBo(g, 8192, GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE, 0));
        g.Close();
    }
    {
        GemNew exhausted{};
        exhausted.info.size = brook::nvbar1::kBytes;
        exhausted.info.domain = GEM_DOMAIN_VRAM | GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE;
        assert(NvIo(f, NV_GEM_NEW, &exhausted, sizeof(exhausted)) == kENOMEM && g_fake.sys.size() == 2);

        DeviceInfo legacy = dev;
        legacy.legacy_mappable_gart = true;
        static File g;
        g.Init(&legacy, &kFakeBe);
        GemNew m{};
        assert(NewBo(g, 8192, GEM_DOMAIN_VRAM | GEM_DOMAIN_MAPPABLE, 0, &m));
        assert(m.info.domain == (GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE));
        g.Close();
    }
    auto& pt = g_fake.vas[f.vas];
    // sync MAP: PTEs with the BO's kind; flush once per batch
    const uint32_t fl0 = g_fake.flushes;
    assert(Bind(f, {Map(ha, 0x100000, 1 << 20)}) == 0 && g_fake.flushes == fl0 + 1 && pt.size() == 256);
    assert(pt[0x100000].aper == Aper::Vram && pt[0x100000].kind == 0x06 && pt[0x1ff000].pa == pt[0x100000].pa + 0xff000);
    assert(Bind(f, {Map(hg, 0x100000 + (512 << 10), 64 << 10)}) == kEINVAL);    // VA busy
    {   // NVK passes the PTE kind in op flags 7:0 (nouveau_bo_map / nouveau_uvmm); it wins over the BO's
        BindOp k = Map(hg, 0x3000000, 4096); k.flags = 0xfe;
        assert(Bind(f, {k}) == 0 && pt[0x3000000].kind == 0xfe);
        assert(Bind(f, {Unmap(0x3000000, 4096)}) == 0 && !pt.count(0x3000000));
        BindOp bad = Map(hg, 0x3000000, 4096); bad.flags = 0x200;
        assert(Bind(f, {bad}) == kEINVAL);
    }
    assert(Bind(f, {Map(ha, 0x400000, 4096, (1 << 20) + 4096)}) == kEINVAL);     // past the BO
    assert(Bind(f, {Map(ha, kKernelVaBase - 4096, 8192)}) == kEINVAL);         // into the kernel-managed range
    assert(Bind(f, {Map(ha, 0x400001, 4096)}) == kEINVAL);
    // GEM_CLOSE while mapped keeps the memory; unmapping frees it
    const uint64_t used = g_fake.vram_used();
    { GemClose c{ha, 0}; assert(Io(f, NR_GEM_CLOSE, c) == 0 && g_fake.vram_used() == used); }
    assert(Bind(f, {Map(ha, 0x800000, 4096)}) == kENOENT);                       // closed handle
    // split: unmap the middle, the edges stay (each with a reference), then the rest frees the BO
    assert(Bind(f, {Unmap(0x140000, 0x40000)}) == 0 && pt.size() == 192 && !pt.count(0x140000) && pt.count(0x13f000) && pt.count(0x180000));
    assert(pt[0x180000].pa - pt[0x100000].pa == 0x80000 && f.nmaps == 2);
    assert(Bind(f, {Unmap(0x100000, 0x40000)}) == 0 && g_fake.vram_used() == used);
    assert(Bind(f, {Unmap(0x180000, 0x80000)}) == 0 && pt.empty() && g_fake.vram_used() == used - (1 << 20) - VramHeap::kGranule);
    // sparse region: memory inside it, holes go back to sparse, removal needs the memory gone
    assert(Bind(f, {Sparse(0x10000000, 16 * kPage)}) == 0 && pt.size() == 16 && pt[0x10000000].sparse);
    assert(Bind(f, {Map(hg, 0x10002000, 2 * kPage)}) == 0 && !pt[0x10002000].sparse && pt[0x10002000].aper == Aper::Sys);
    assert(Bind(f, {Unmap(0x10000000, 16 * kPage, true)}) == kEBUSY);
    assert(Bind(f, {Unmap(0x10002000, 2 * kPage)}) == 0 && pt[0x10002000].sparse && pt.size() == 16);
    assert(Bind(f, {Sparse(0x10004000, kPage)}) == kEINVAL);                    // sparse over sparse
    assert(Bind(f, {Unmap(0x10000000, 16 * kPage, true)}) == 0 && pt.empty() && f.nmaps == 0);
    // one batch may unmap and remap the same range (state is checked per op)
    assert(Bind(f, {Map(hg, 0x20000000, kPage), Unmap(0x20000000, kPage), Map(hg, 0x20000000, kPage, kPage)}) == 0);
    assert(pt[0x20000000].pa == (g_fake.sys.begin()->first << 20) + kPage);
    // sync binds take no syncs; async binds wait for their fences, then signal
    DrmSyncobjCreate sa{0, 0}, sb{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, sa) == 0 && Io(f, NR_SYNCOBJ_CREATE, sb) == 0);
    assert(Bind(f, {Unmap(0x20000000, kPage)}, 0, {}, {{SYNC_SYNCOBJ, sb.handle, 0}}) == kEINVAL);
    assert(Bind(f, {Unmap(0x20000000, kPage)}, VM_BIND_RUN_ASYNC, {{SYNC_SYNCOBJ, sa.handle, 0}}) == kEINVAL);   // nothing submitted on A
    GpuFence* gate = GpuFenceCreate(false);
    { GpuSync* s = f.syncs.Get(sa.handle); assert(GpuSyncReplace(s, gate)); GpuSyncUnref(s); }
    assert(Bind(f, {Unmap(0x20000000, kPage), Map(hbig, 0x30000000, 2 * kPage)}, VM_BIND_RUN_ASYNC,
                {{SYNC_SYNCOBJ, sa.handle, 0}}, {{SYNC_SYNCOBJ, sb.handle, 0}}) == 0);
    assert(f.job_count == 1 && pt.count(0x20000000) && !pt.count(0x30000000));
    uint32_t hb = sb.handle; DrmSyncobjWait w{uint64_t(&hb), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
    assert(Io(f, NR_SYNCOBJ_WAIT, w) == kETIME);                                  // B: the job's fence, still pending
    { GemClose c{hbig, 0}; assert(Io(f, NR_GEM_CLOSE, c) == 0); }                // the queued job keeps the BO alive
    assert(GpuFenceComplete(gate, true));
    NvGetparam g{GP_PCI_DEVICE, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0);   // any ioctl pumps the queue
    assert(f.job_count == 0 && !pt.count(0x20000000) && pt.count(0x30000000) && pt[0x30000000].aper == Aper::Sys);
    assert(Io(f, NR_SYNCOBJ_WAIT, w) == 0);
    GpuFenceUnref(gate);
    // CPU_PREP: nothing submitted -> idle; a pending EXEC fence -> NOWAIT busy
    CpuPrep cp{hg, 0}; assert(NvIo(f, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == 0);
    f.last_exec = GpuFenceCreate(false);
    cp.flags = CPU_PREP_NOWAIT; assert(NvIo(f, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == kEBUSY);
    GpuFenceComplete(f.last_exec, true); assert(NvIo(f, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == 0);
    // close frees VRAM, sysmem and the VAS
    f.Close();
    assert(g_fake.vram_used() == 0 && g_fake.sys.empty() && g_fake.destroyed == 1 && !g_fake.vas.count(1));
}

static int64_t Exe(File& f, int32_t ch, std::vector<ExecPush> p, std::vector<SyncDesc> waits = {}, std::vector<SyncDesc> sigs = {}) {
    Exec e{}; e.channel = uint32_t(ch); e.push_count = uint32_t(p.size()); e.push_ptr = uint64_t(p.data());
    e.wait_count = uint32_t(waits.size()); e.wait_ptr = uint64_t(waits.data()); e.sig_count = uint32_t(sigs.size()); e.sig_ptr = uint64_t(sigs.data());
    return NvIo(f, NV_EXEC, &e, sizeof(e));
}
static void TestTopologyDrain(DeviceInfo dev, bool gart_cached) {
    dev.vm_max_page_shift = gart_cached ? 12 : 21;
    dev.tu102_page_experiment = !gart_cached;
    dev.gart_l2_cache = gart_cached;
    static File variants[2];
    File& f = variants[gart_cached];
    f.Init(&dev, &kFakeBe);
    NvVmInit init{kKernelVaBase, kVasLimit - kKernelVaBase};
    assert(NvIo(f, NV_VM_INIT, &init, sizeof(init)) == 0);
    const uint32_t handle = NewBo(f, 3 * kPage, gart_cached ? GEM_DOMAIN_GART : GEM_DOMAIN_VRAM);
    constexpr uint64_t start = 0x200000ull;
    assert(handle && Bind(f, {Map(handle, start, 3 * kPage)}) == 0);
    NvChannelAlloc ca{};
    ca.tt_ctxdma_handle = 0x01;
    assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
    auto& hw = g_fake.chans[FindChannel(f, ca.channel)->hw];
    assert(Exe(f, ca.channel, {{start, 8, 0}}) == 0 && hw.subs.size() == 1);

    struct Reentry { File* file; int32_t id; Fake::Chan* hw; uint32_t count; } reentry{&f, ca.channel, &hw, 0};
    UserAccess sleeper = U;
    sleeper.ctx = &reentry;
    sleeper.sleep_tick = [](void* opaque) {
        auto& r = *static_cast<Reentry*>(opaque);
        assert(++r.count == 1 && r.file->vm_sync_drains == 1);
        assert(g_fake.vas[r.file->vas].count(start + kPage));
        // Another thread submits while the synchronous VM_BIND dropped the
        // file lock. It must queue behind the topology edit.
        assert(Exe(*r.file, r.id, {{start, 8, 0}}) == 0 && r.hw->subs.size() == 1);
        r.hw->completed = r.hw->subs.back().first;
        return true;
    };
    BindOp unmap = Unmap(start + kPage, kPage);
    VmBind batch{};
    batch.op_count = 1;
    batch.op_ptr = uint64_t(&unmap);
    assert(Ioctl(f, sleeper, Cmd(kDrmCommandBase + NV_VM_BIND, sizeof(batch)), uint64_t(&batch)) == 0);
    assert(reentry.count == 1 && !f.vm_sync_drains && !g_fake.vas[f.vas].count(start + kPage));
    PumpExec(f);
    assert(hw.subs.size() == 2);

    assert(Bind(f, {Unmap(start + 2 * kPage, kPage)}, VM_BIND_RUN_ASYNC) == 0);
    assert(Exe(f, ca.channel, {{start, 8, 0}}) == 0 && hw.subs.size() == 2);
    assert(f.job_count == 1 && g_fake.vas[f.vas].count(start + 2 * kPage));
    hw.completed = hw.subs.back().first;
    PumpExec(f);
    assert(hw.subs.size() == 2); // after completion, still wait for async UNMAP
    Pump(f);
    assert(!f.job_count && !g_fake.vas[f.vas].count(start + 2 * kPage));
    PumpExec(f);
    assert(hw.subs.size() == 3);
    hw.completed = hw.subs.back().first;
    f.Close();
    assert(g_fake.vram.Used() == 0);
}

static void TestExecDump(const DeviceInfo& dev) {
    namespace dump = brook::nvexec;
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    Backend backend = kFakeBe;
    static uint32_t reads;
    static bool descriptorProbe;
    descriptorProbe = false;
    static std::vector<std::vector<uint8_t>> no_prefetch;
    reads = 0;
    no_prefetch.clear();
    backend.chan_submit = [](void* ctx, uint32_t slot, const uint64_t* va, const uint32_t* dw,
                             const uint8_t* np, uint32_t n, uint32_t seq) {
        no_prefetch.emplace_back(np, np + n);
        return kFakeBe.chan_submit(ctx, slot, va, dw, np, n, seq);
    };
    backend.capture_read = [](void*, uint64_t cookie, uint64_t offset, uint64_t bytes, void* out) {
        ++reads;
        if (descriptorProbe) {
            constexpr uint32_t bind = (5u << 29) | (3u << 16) | (0x3808u / 4);
            const uint32_t command[] = {bind, 0x20, 0, 0x101000, bind, 0x20, 0, 0x102000};
            const uint64_t descriptor = (uint64_t{4} << 45) | (0x102000 >> 4);
            if (bytes == sizeof(command)) memcpy(out, command, bytes);
            else if (bytes == sizeof(descriptor)) memcpy(out, &descriptor, bytes);
            else return false;
            return true;
        }
        for (uint64_t i = 0; i < bytes; ++i)
            static_cast<uint8_t*>(out)[i] = uint8_t((cookie >> 12) + (offset + i) % 251);
        return true;
    };
    static File file;
    file.Init(&dev, &backend);
    file.capture_pid = 42; file.capture_file = 1; file.capture_incarnation = 7;
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase};
    assert(NvIo(file, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    NvChannelAlloc ca{}; ca.fb_ctxdma_handle = 0xffffffff; ca.tt_ctxdma_handle = 0x01;
    assert(NvIo(file, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
    auto* channel = FindChannel(file, ca.channel);
    auto& hardware = g_fake.chans.at(channel->hw);
    const auto left = NewBo(file, 4096, GEM_DOMAIN_GART);
    const auto right = NewBo(file, 4096, GEM_DOMAIN_GART);
    const auto vram = NewBo(file, 4096, GEM_DOMAIN_VRAM);
    assert(left && right && vram);
    assert(Bind(file, {Map(left, 0x100000, 4096), Map(right, 0x101000, 4096),
                       Map(vram, 0x102000, 4096)}) == 0);
    const auto pushes = std::vector<ExecPush>{{0x100ffc, 8, 0}, {0x102000, 4, EXEC_PUSH_NO_PREFETCH}};
    assert(Exe(file, ca.channel, pushes) == 0 && reads == 0);
    hardware.completed = 1;
    PumpExec(file);

    dump::Job job[2]{};
    dump::Push captured[4]{};
    dump::Map start[3]{}, end[3]{};
    dump::Object objects[2 * kMaxObjects]{};
    uint8_t bytes[10]{};
    auto& cap = g_execCapture;
    cap = {};
    cap.state = dump::State::Armed; cap.pid = 42; cap.incarnation = 7; cap.generation = 1;
    cap.target = 2; cap.capacity = sizeof(bytes);
    cap.jobs = job; cap.pushes = captured; cap.words = bytes;
    cap.start = start; cap.end = end; cap.objects = objects;
    g_execCaptureOps.now_us = [] { static uint64_t now = 10; return ++now; };
    __atomic_store_n(&g_execCapturePid, 42, __ATOMIC_RELEASE);
    assert(Exe(file, ca.channel, pushes) == 0 && reads == 2);
    hardware.completed = 2;
    PumpExec(file);
    assert(hardware.subs[0].second == hardware.subs[1].second);
    assert(no_prefetch[0] == no_prefetch[1] && no_prefetch[0] == (std::vector<uint8_t>{0, 1}));
    assert(cap.bytes == 8 && cap.nstart == 3 && job[0].sequence == 2);
    const uint64_t left_cookie = FindBo(file, left)->backing, right_cookie = FindBo(file, right)->backing;
    for (unsigned i = 0; i < 4; ++i) {
        assert(bytes[i] == uint8_t((left_cookie >> 12) + (4092 + i) % 251));
        assert(bytes[4 + i] == uint8_t((right_cookie >> 12) + i));
    }
    assert(captured[0].reason == dump::Captured && captured[1].reason == dump::Vram);
    assert(captured[1].flags == EXEC_PUSH_NO_PREFETCH);
    assert(job[0].queued_us < job[0].submitted_us && job[0].submitted_us < job[0].completed_us);
    assert(Exe(file, ca.channel, {{0x104000, 4, 0}, {0x101000, 4, 0}}) == 0 && reads == 2);
    assert(captured[2].reason == dump::Unmapped && captured[3].reason == dump::Budget);
    assert(cap.truncated && cap.nend == 3 && cap.state == dump::State::Draining && !g_execCapturePid);
    hardware.completed = 3;
    PumpExec(file);
    assert(!cap.pending && job[1].completed_us > job[1].submitted_us);

    struct { NvifIoctl io; NvifNew nw; } object{};
    object.io.type = NVIF_NEW; object.io.route = 0xff; object.io.token = uint64_t(ca.channel);
    object.nw.handle = 0x88; object.nw.object = 8; object.nw.oclass = 0xc597;
    assert(NvIo(file, NV_NVIF, &object, sizeof(object)) == 0);
    descriptorProbe = true;
    cap.state = dump::State::Done;
    assert(cap.Arm(42, 7, 1, 32));
    dump::Descriptor descriptors[2]{};
    uint8_t descriptorWords[32]{};
    cap.jobs = job; cap.pushes = captured; cap.words = descriptorWords;
    cap.start = start; cap.end = end; cap.objects = objects; cap.descriptors = descriptors;
    __atomic_store_n(&g_execCapturePid, 42, __ATOMIC_RELEASE);
    assert(Exe(file, ca.channel, {{0x100000, sizeof(descriptorWords), 0}}) == 0);
    assert(cap.ndescriptors == 2 && reads == 4);
    assert(descriptors[0].va == 0x101000 && descriptors[0].reason == dump::Captured &&
           descriptors[0].value == ((uint64_t{4} << 45) | (0x102000 >> 4)));
    assert(descriptors[1].va == 0x102000 && descriptors[1].reason == dump::Vram && !descriptors[1].value);
    file.Close();
    cap = {};
    g_execCaptureOps = {};
}

// NvDrmFileCreate builds the File from zeroed memory without its constructor. Tests that
// construct one see the member defaults and cannot catch a default the kernel never gets.
static void TestFileFromZeroedMemory(const DeviceInfo& dev) {
    static Fake fixture;
    Backend backend = kFakeBe;
    backend.ctx = &fixture;
    static File constructed;
    File* zeroed = static_cast<File*>(calloc(1, sizeof(File)));
    assert(zeroed);
    for (File* f : {&constructed, zeroed}) {
        f->Init(&dev, &backend);
        assert(f->next_channel == 1 && f->next_handle == 1 && f->why && !*f->why);
        NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase};
        assert(NvIo(*f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
        for (int32_t expected = 1; expected <= 2; ++expected) {
            NvChannelAlloc request{};
            request.tt_ctxdma_handle = 1;
            assert(NvIo(*f, NV_CHANNEL_ALLOC, &request, sizeof(request)) == 0);
            assert(request.channel == expected);
        }
        f->Close();
    }
    free(zeroed);
}

static void TestZcullChannelCapability(const DeviceInfo& dev) {
    static Fake fixture;
    Backend backend = kFakeBe;
    backend.ctx = &fixture;
    backend.chan_zcull_ctxsw_bound = [](void* ctx, uint32_t vas, uint32_t chan) -> int64_t {
        auto& fake = *static_cast<Fake*>(ctx);
        ++fake.zcull_queries;
        const auto it = fake.chans.find(chan);
        if (it == fake.chans.end() || it->second.vas != vas || it->second.error) return kENODEV;
        return it->second.zcull_status;
    };
    static File a, b;
    a.Init(&dev, &backend);
    b.Init(&dev, &backend);
    const uint64_t cmd = Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(NvGetparam));
    assert(IoctlLockClass(cmd) == IoctlLock::File);
    auto query = [&](File& f, uint64_t id, int64_t expected, uint64_t status = 0) {
        NvGetparam g{GP_BROOK_ZCULL_CTXSW_BOUND_V1, id};
        assert(Ioctl(f, U, cmd, uint64_t(&g)) == expected);
        assert(g.param == GP_BROOK_ZCULL_CTXSW_BOUND_V1);
        assert(g.value == (expected == 0 ? status : id));
    };
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase};
    assert(NvIo(a, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    assert(NvIo(b, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    auto alloc = [&](File& f, uint32_t engine) {
        NvChannelAlloc ca{};
        ca.tt_ctxdma_handle = engine;
        assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
        return ca.channel;
    };
    const int32_t bound = alloc(a, 1), stock = alloc(b, 1);
    const int32_t ce = alloc(a, 0x30);
    Channel* channel = FindChannel(a, bound);
    auto& hw = fixture.chans.at(channel->hw);
    hw.zcull_status = 1;
    assert(bound == stock);
    query(a, bound, 0, 1);
    query(b, stock, 0, 0);
    // An identical file-local number belongs only to the querying file.
    fixture.chans.at(FindChannel(a, ce)->hw).zcull_status = 1;
    query(a, ce, 0, 0);
    const uint32_t before = fixture.zcull_queries;
    query(b, ce, kENOENT);
    query(a, 0, kEINVAL);
    query(a, uint64_t(-1), kEINVAL);
    query(a, uint64_t(INT32_MAX) + 1, kEINVAL);
    assert(fixture.zcull_queries == before);
    NvGetparam request{GP_BROOK_ZCULL_CTXSW_BOUND_V1, uint64_t(bound)};
    assert(Ioctl(a, U, Cmd(kDrmCommandBase + NV_GETPARAM, sizeof(request) - 1), uint64_t(&request)) == kEINVAL);
    assert(Ioctl(a, U, cmd, 0) == kEFAULT);
    UserAccess no_write = U;
    no_write.write = [](void*, uint64_t, const void*, uint64_t) { return false; };
    assert(Ioctl(a, no_write, cmd, uint64_t(&request)) == kEFAULT);
    hw.zcull_status = 0;
    query(a, bound, 0, 0);   // confirmed stock/refusal
    hw.zcull_status = kENODEV;
    query(a, bound, kENODEV); // retained or uncertain backend
    hw.zcull_status = 2;
    query(a, bound, kENODEV); // unexpected backend status
    hw.zcull_status = 1;
    hw.error = true;
    query(a, bound, kENODEV);
    hw.error = false;
    channel->dead = true;
    query(a, bound, kENODEV);
    channel->dead = false;
    a.vm_poisoned = true;
    query(a, bound, kENODEV);
    a.vm_poisoned = false;
    a.abandoned = true;
    query(a, bound, kENODEV);
    a.abandoned = false;
    Backend unsupported = backend;
    unsupported.chan_zcull_ctxsw_bound = nullptr;
    a.be = &unsupported;
    query(a, bound, kENOTTY);
    a.be = &backend;

    // An ordinary queued job remains queued even when the ring becomes ready.
    hw.full = true;
    assert(Exe(a, bound, {{0x100000, 8, 0}}) == 0);
    assert(channel->job_count == 1 && hw.subs.empty());
    hw.full = false;
    query(a, bound, 0, 1);
    assert(channel->job_count == 1 && hw.subs.empty());
    NvGetparam legacy{GP_PCI_DEVICE, 0};
    assert(NvIo(a, NV_GETPARAM, &legacy, sizeof(legacy)) == 0);
    assert(channel->job_count == 0 && hw.subs.size() == 1);
    hw.completed = 1;
    NvChannelFree free{bound};
    assert(NvIo(a, NV_CHANNEL_FREE, &free, sizeof(free)) == 0);
    query(a, bound, kENOENT);
    const int32_t replacement = alloc(a, 1);
    assert(replacement != bound);
    query(a, replacement, 0, 0);
    query(a, bound, kENOENT);
    a.next_channel = INT32_MAX;
    NvChannelAlloc exhausted{};
    exhausted.tt_ctxdma_handle = 1;
    assert(NvIo(a, NV_CHANNEL_ALLOC, &exhausted, sizeof(exhausted)) == kENOSPC);
    a.Close();
    b.Close();
}

static void TestExec(const DeviceInfo& dev) {
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    static File f; f.Init(&dev, &kFakeBe);
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    NvChannelAlloc ca{}; ca.tt_ctxdma_handle = 0x01; assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
    Channel* c = FindChannel(f, ca.channel); assert(c && g_fake.chans.count(c->hw) && g_fake.chans[c->hw].vas == f.vas && g_fake.chans[c->hw].engine == 1);
    auto& hw = g_fake.chans[c->hw];
    DrmSyncobjCreate s1{0, 0}, s2{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, s1) == 0 && Io(f, NR_SYNCOBJ_CREATE, s2) == 0);
    auto wait = [&](uint32_t h) { DrmSyncobjWait w{uint64_t(&h), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0}; return Io(f, NR_SYNCOBJ_WAIT, w); };
    // submit: pushes in order, then the job's seqno; fence completes when the GPU passes it
    assert(Exe(f, ca.channel, {{0x100000, 64, 0}, {0x200000, 16, EXEC_PUSH_NO_PREFETCH}}, {}, {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0);
    assert(hw.subs.size() == 1 && hw.subs[0].first == 1 && hw.subs[0].second == (std::vector<uint64_t>{0x100000, 16, 0x200000, 4}));
    assert(wait(s1.handle) == kETIME);
    CpuPrep cp{0, CPU_PREP_NOWAIT}; { GemNew n{}; n.info.size = 4096; n.info.domain = GEM_DOMAIN_GART; assert(NvIo(f, NV_GEM_NEW, &n, sizeof(n)) == 0); cp.handle = n.info.handle; }
    assert(NvIo(f, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == kEBUSY);
    hw.completed = 1;
    {   // an unlocked (pump=false) ioctl must not touch the rings: the job stays in flight
        DrmSyncobjWait w{uint64_t(&s1.handle), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
        const uint64_t cmd = Cmd(NR_SYNCOBJ_WAIT, sizeof(w));
        assert(Ioctl(f, U, cmd, uint64_t(&w), false) == kETIME && c->in_count == 1);
    }
    assert(wait(s1.handle) == 0 && NvIo(f, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == 0 && c->in_count == 0);
    // a job waiting on a pending fence is held back; the ring-full case requeues
    GpuFence* gate = GpuFenceCreate(false);
    { GpuSync* s = f.syncs.Get(s2.handle); assert(GpuSyncReplace(s, gate)); GpuSyncUnref(s); }
    assert(Exe(f, ca.channel, {{0x300000, 8, 0}}, {{SYNC_SYNCOBJ, s2.handle, 0}}, {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0);
    assert(hw.subs.size() == 1 && c->job_count == 1 && wait(s1.handle) == kETIME);
    hw.full = true; assert(GpuFenceComplete(gate, true));
    NvGetparam g{GP_PCI_DEVICE, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && hw.subs.size() == 1 && c->job_count == 1);   // no room yet
    hw.full = false; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && hw.subs.size() == 2 && hw.subs[1].first == 2 && c->job_count == 0);
    hw.completed = 2; assert(wait(s1.handle) == 0);
    GpuFenceUnref(gate);
    // a failed wait fence fails the job without submitting it
    GpuFence* bad = GpuFenceCreate(false); assert(GpuFenceComplete(bad, false));
    { GpuSync* s = f.syncs.Get(s2.handle); assert(GpuSyncReplace(s, bad)); GpuSyncUnref(s); }
    assert(Exe(f, ca.channel, {{0x300000, 8, 0}}, {{SYNC_SYNCOBJ, s2.handle, 0}}, {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0);
    assert(hw.subs.size() == 2 && wait(s1.handle) == -5);
    GpuFenceUnref(bad);
    // validation
    assert(Exe(f, ca.channel, {{0x300000, 6, 0}}) == kEINVAL && Exe(f, ca.channel, {{0x300000, 0, 0}}) == kEINVAL);
    assert(Exe(f, ca.channel, {{0x300000, 8, 2}}) == kEINVAL && Exe(f, 99, {{0x300000, 8, 0}}) == kENOENT);
    // timeline syncobjs: EXEC signals point 5; waits, query, CPU signal and transfer by point
    {
        DrmSyncobjCreate tl{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, tl) == 0);
        const uint32_t before = uint32_t(hw.subs.size());
        assert(Exe(f, ca.channel, {{0x500000, 8, 0}}, {}, {{SYNC_TIMELINE_SYNCOBJ, tl.handle, 5}}) == 0 && hw.subs.size() == before + 1);
        uint32_t th = tl.handle; uint64_t p5 = 5, p3 = 3, p6 = 6;
        DrmTimelineWait w5{uint64_t(&th), uint64_t(&p5), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
        DrmTimelineWait w6{uint64_t(&th), uint64_t(&p6), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
        assert(Io(f, NR_SYNCOBJ_TIMELINE_WAIT, w5) == kETIME && Io(f, NR_SYNCOBJ_TIMELINE_WAIT, w6) == kEINVAL);   // 6 not submitted
        DrmTimelineWait wa{uint64_t(&th), uint64_t(&p5), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, 0, 0, 0};
        assert(Io(f, NR_SYNCOBJ_TIMELINE_WAIT, wa) == 0);                                                    // 5 is available
        uint64_t q = 99; DrmTimelineArray qa{uint64_t(&th), uint64_t(&q), 1, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED};
        assert(Io(f, NR_SYNCOBJ_QUERY, qa) == 0 && q == 5);
        qa.flags = 0; assert(Io(f, NR_SYNCOBJ_QUERY, qa) == 0 && q == 0);                                   // nothing signalled yet
        hw.completed = hw.subs.back().first;
        assert(Io(f, NR_SYNCOBJ_TIMELINE_WAIT, w5) == 0);
        DrmTimelineWait w3{uint64_t(&th), uint64_t(&p3), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
        assert(Io(f, NR_SYNCOBJ_TIMELINE_WAIT, w3) == 0);                                                    // earlier points are covered
        assert(Io(f, NR_SYNCOBJ_QUERY, qa) == 0 && q == 5);
        DrmTimelineArray sg{uint64_t(&th), uint64_t(&p6), 1, 0}; assert(Io(f, NR_SYNCOBJ_TIMELINE_SIGNAL, sg) == 0 && Io(f, NR_SYNCOBJ_TIMELINE_WAIT, w6) == 0);
        DrmSyncobjCreate b2{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, b2) == 0);
        DrmSyncobjTransfer tr{tl.handle, b2.handle, 6, 0, 0, 0}; assert(Io(f, NR_SYNCOBJ_TRANSFER, tr) == 0);
        assert(wait(b2.handle) == 0);
        DrmSyncobjTransfer bad{tl.handle, b2.handle, 9, 0, 0, 0}; assert(Io(f, NR_SYNCOBJ_TRANSFER, bad) == kEINVAL);
        assert(Exe(f, ca.channel, {{0x500000, 8, 0}}, {{SYNC_SYNCOBJ, tl.handle, 7}}) == kEINVAL);          // binary flag with a point
    }
    // Blocking CPU_PREP uses a referenced snapshot. Another ioctl can replace
    // the last EXEC while the caller sleeps; only the original EXEC is awaited.
    {
        CpuPrep prep{cp.handle, 0};
        CpuPrepFences fences;
        GpuFenceUnref(f.last_exec);
        f.last_exec = GpuFenceCreate(false);
        assert(SnapshotCpuPrep(f, prep, fences) == 0);
        GpuFenceUnref(f.last_exec);
        f.last_exec = GpuFenceCreate(false);
        UserAccess sleeper = U;
        sleeper.ctx = fences.exec;
        sleeper.sleep_tick = [](void* fence) {
            return GpuFenceComplete(static_cast<GpuFence*>(fence), true);
        };
        assert(WaitCpuPrep(sleeper, prep, fences) == 0);
        assert(GpuFenceState(f.last_exec) == 0);
    }
    // channel error: in-flight work fails, later EXECs are refused
    assert(Exe(f, ca.channel, {{0x400000, 8, 0}}, {}, {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0 && hw.subs.size() == 4);
    hw.error = true;
    assert(wait(s1.handle) == -5 && c->dead && Exe(f, ca.channel, {{0x400000, 8, 0}}) == -19);
    // A synchronous bind holds the file lock, so it must reap the same
    // file's EXEC that an earlier async bind is waiting on.
    {
        NvChannelAlloc second{};
        second.tt_ctxdma_handle = 0x01;
        assert(NvIo(f, NV_CHANNEL_ALLOC, &second, sizeof(second)) == 0);
        auto& secondHw = g_fake.chans[FindChannel(f, second.channel)->hw];
        assert(Exe(f, second.channel, {{0x400000, 8, 0}}, {}, {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0);
        assert(Bind(f, {Map(cp.handle, 0x700000, 4096)}, VM_BIND_RUN_ASYNC,
                    {{SYNC_SYNCOBJ, s1.handle, 0}}) == 0);
        assert(f.job_count == 1);
        BindOp op = Map(cp.handle, 0x800000, 4096);
        VmBind bind{};
        bind.op_count = 1;
        bind.op_ptr = uint64_t(&op);
        UserAccess sleeper = U;
        sleeper.ctx = &secondHw;
        sleeper.sleep_tick = [](void* ctx) {
            auto& channel = *static_cast<Fake::Chan*>(ctx);
            if (channel.completed) return false;
            channel.completed = channel.subs.back().first;
            return true;
        };
        assert(Ioctl(f, sleeper, Cmd(kDrmCommandBase + NV_VM_BIND, sizeof(bind)), uint64_t(&bind)) == 0);
        assert(f.job_count == 0 && g_fake.vas[f.vas].count(0x700000) && g_fake.vas[f.vas].count(0x800000));
        NvChannelFree freeSecond{second.channel};
        assert(NvIo(f, NV_CHANNEL_FREE, &freeSecond, sizeof(freeSecond)) == 0);
    }
    // CHANNEL_FREE and close destroy the backend channels
    NvChannelAlloc ce{}; ce.tt_ctxdma_handle = 0x30; assert(NvIo(f, NV_CHANNEL_ALLOC, &ce, sizeof(ce)) == 0 && g_fake.chans.size() == 2);
    NvChannelFree fr{ca.channel}; assert(NvIo(f, NV_CHANNEL_FREE, &fr, sizeof(fr)) == 0 && g_fake.chans.size() == 1);
    {   // first-submit schedule/bind failure (27 Nov panic): the submit fails with the channel in
        // error, so queued jobs fail at once, nothing stays half-queued, and later EXECs are refused
        Channel* e = FindChannel(f, ce.channel); assert(e);
        auto& eh = g_fake.chans[e->hw]; eh.full = true; eh.error = true;   // submit refused + channel error
        DrmSyncobjCreate s3{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, s3) == 0);
        assert(Exe(f, ce.channel, {{0x600000, 8, 0}}, {}, {{SYNC_SYNCOBJ, s3.handle, 0}}) == 0);
        assert(e->dead && e->job_count == 0 && e->in_count == 0 && wait(s3.handle) == -5);
        assert(Exe(f, ce.channel, {{0x600000, 8, 0}}) == -19);
    }
    f.Close();
    assert(g_fake.chans.empty() && g_fake.chans_destroyed == 3 && g_fake.vram_used() == 0 && g_fake.sys.empty());
}

// EXEC with an explicit caller (tgid for context death, sleep_tick for a full queue).
static int64_t ExeAs(File& f, const UserAccess& u, int32_t ch, std::vector<ExecPush> p, std::vector<SyncDesc> waits = {}, std::vector<SyncDesc> sigs = {}) {
    Exec e{}; e.channel = uint32_t(ch); e.push_count = uint32_t(p.size()); e.push_ptr = uint64_t(p.data());
    e.wait_count = uint32_t(waits.size()); e.wait_ptr = uint64_t(waits.data()); e.sig_count = uint32_t(sigs.size()); e.sig_ptr = uint64_t(sigs.data());
    return Ioctl(f, u, Cmd(kDrmCommandBase + NV_EXEC, sizeof(e)), uint64_t(&e));
}
static void InstallFence(File& f, uint32_t handle, GpuFence* fence) {
    GpuSync* s = f.syncs.Get(handle); assert(s && GpuSyncReplace(s, fence)); GpuSyncUnref(s);
}
// The syncobj fd round trip (SYNCOBJ_HANDLE_TO_FD / FD_TO_HANDLE) without the fd table.
static uint32_t ShareSync(File& from, uint32_t handle, File& to) {
    GpuSync* s = from.syncs.Get(handle); assert(s);
    const uint32_t h = to.syncs.Import(s); GpuSyncUnref(s); assert(h); return h;
}
static uint32_t NewSync(File& f) { DrmSyncobjCreate c{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, c) == 0); return c.handle; }
static int32_t OpenGr(File& f) {
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    NvChannelAlloc ca{}; ca.tt_ctxdma_handle = 0x01; assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
    return ca.channel;
}
static int64_t WaitOne(File& f, uint32_t h, uint64_t timeout = 0) {
    DrmSyncobjWait w{uint64_t(&h), int64_t(timeout), 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
    return Io(f, NR_SYNCOBJ_WAIT, w);
}

// int30j: Xwayland's 17th EXEC behind a stalled producer got -EBUSY (kMaxExecJobs) and NVK
// reported VK_ERROR_DEVICE_LOST. A full queue now blocks (interruptibly) instead.
static void TestExecQueueFull(const DeviceInfo& dev) {
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    static File f; f.Init(&dev, &kFakeBe);
    const int32_t ch = OpenGr(f);
    Channel* c = FindChannel(f, ch); auto& hw = g_fake.chans[c->hw];
    const uint32_t gateSync = NewSync(f), done = NewSync(f);
    GpuFence* gate = GpuFenceCreate(false); InstallFence(f, gateSync, gate);
    const size_t before = hw.subs.size();
    for (uint32_t i = 0; i < kMaxExecJobs; ++i)
        assert(Exe(f, ch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, gateSync, 0}}) == 0);
    assert(c->job_count == kMaxExecJobs && hw.subs.size() == before);
    const ExecHealth start = g_execHealth;
    {   // a signal while blocked: -EINTR (libdrm restarts), nothing queued, nothing lost
        UserAccess sig = U; sig.sleep_tick = [](void*) { return false; };
        assert(ExeAs(f, sig, ch, {{0x200000, 8, 0}}, {}, {{SYNC_SYNCOBJ, done, 0}}) == kEINTR);
        assert(c->job_count == kMaxExecJobs && g_execHealth.full_wait_interrupted == start.full_wait_interrupted + 1);
        assert(WaitOne(f, done) == kEINVAL);   // nothing was installed in the signal syncobj
    }
    {   // the producer finishes while the EXEC sleeps: it queues and every job is submitted
        struct Ctx { GpuFence* gate; unsigned ticks; } ctx{gate, 0};
        UserAccess wake = U; wake.ctx = &ctx; wake.now_ns = [](void*) { return g_now; };
        wake.sleep_tick = [](void* p) {
            auto& x = *static_cast<Ctx*>(p);
            if (++x.ticks == 3) assert(GpuFenceComplete(x.gate, true));
            g_now += 1000000; return true;
        };
        assert(ExeAs(f, wake, ch, {{0x200000, 8, 0}}, {}, {{SYNC_SYNCOBJ, done, 0}}) == 0);
        assert(ctx.ticks == 3 && c->job_count == 0 && hw.subs.size() == before + kMaxExecJobs + 1);
        assert(g_execHealth.full_waits == start.full_waits + 2 && g_execHealth.full_wait_max_us >= 3000);
        hw.completed = hw.subs.back().first; assert(WaitOne(f, done) == 0);
    }
    {   // int30k: a 10 s block was only counted. Over 1 s it is reported (pid, channel, time,
        // the head job's pending fence), again every 5 s, and when it ends.
        GpuFence* g3 = GpuFenceCreate(false); InstallFence(f, gateSync, g3);
        for (uint32_t i = 0; i < kMaxExecJobs; ++i) assert(Exe(f, ch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, gateSync, 0}}) == 0);
        static std::vector<ExecFullWaitReport> reports;
        reports.clear();
        g_execFullWaitLog = [](const ExecFullWaitReport& r) { reports.push_back(r); };
        struct Ctx { GpuFence* gate; unsigned ticks; } ctx{g3, 0};
        UserAccess slow = U; slow.ctx = &ctx; slow.tgid = 4242; slow.executable = "/bin/Xwayland";
        slow.now_ns = [](void*) { return g_now; };
        slow.sleep_tick = [](void* p) {   // 100 ms per tick; the producer finishes after 6.5 s
            auto& x = *static_cast<Ctx*>(p);
            g_now += 100000000ull;
            if (++x.ticks == 65) assert(GpuFenceComplete(x.gate, true));
            return true;
        };
        const ExecHealth h0 = g_execHealth;
        assert(ExeAs(f, slow, ch, {{0x200000, 8, 0}}) == 0);
        assert(reports.size() == 3);   // at 1 s, at 6 s, and the end
        assert(!reports[0].done && reports[0].tgid == 4242 && reports[0].channel == uint32_t(ch) && reports[0].hw == c->hw);
        assert(reports[0].waited_us >= 1000000 && reports[0].waited_us < 1200000);
        assert(!std::strcmp(reports[0].reason, "fence") && reports[0].fence == g3 && reports[0].head_waits == 1);
        assert(!std::strcmp(reports[0].executable, "/bin/Xwayland"));
        assert(!reports[1].done && reports[1].waited_us >= 6000000 && reports[1].waited_us < 6200000);
        assert(reports[2].done && reports[2].rc == 0 && reports[2].waited_us >= 6500000);
        assert(g_execHealth.full_wait_reports == h0.full_wait_reports + 3);
        // A short block is not reported.
        reports.clear();
        GpuFence* g4 = GpuFenceCreate(false); InstallFence(f, gateSync, g4);
        hw.completed = hw.subs.back().first; PumpExec(f);
        while (c->job_count < kMaxExecJobs) assert(Exe(f, ch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, gateSync, 0}}) == 0);
        ctx = {g4, 60};
        assert(ExeAs(f, slow, ch, {{0x200000, 8, 0}}) == 0 && reports.empty());
        g_execFullWaitLog = nullptr;
        hw.completed = hw.subs.back().first; PumpExec(f);
        GpuFenceUnref(g3); GpuFenceUnref(g4);
    }
    {   // the channel is freed while the EXEC sleeps (the sleep drops the file lock): -ENOENT
        GpuFence* g2 = GpuFenceCreate(false); InstallFence(f, gateSync, g2);
        for (uint32_t i = 0; i < kMaxExecJobs; ++i) assert(Exe(f, ch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, gateSync, 0}}) == 0);
        struct Ctx { File* f; int32_t ch; } ctx{&f, ch};
        UserAccess gone = U; gone.ctx = &ctx;
        gone.sleep_tick = [](void* p) {
            auto& x = *static_cast<Ctx*>(p);
            NvChannelFree fr{x.ch}; assert(NvIo(*x.f, NV_CHANNEL_FREE, &fr, sizeof(fr)) == 0); return true;
        };
        assert(ExeAs(f, gone, ch, {{0x200000, 8, 0}}) == kENOENT);
        GpuFenceUnref(g2);
    }
    assert(g_execHealth.ebusy == start.ebusy);
    GpuFenceUnref(gate);
    f.Close();
}

// int30j: BG3 crashed mid-frame while Glass and Xwayland waited on its fences. A dying
// context's fences are signalled with an error (upstream dma_fence_set_error semantics):
// importers' waits return 0 and their dependent jobs run; nothing waits for the descriptor
// to close, and a failed producer no longer fails Xwayland's own timeline.
static void TestDeadProducer(const DeviceInfo& dev) {
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    static File bg3, xwl, glass; bg3.Init(&dev, &kFakeBe); xwl.Init(&dev, &kFakeBe); glass.Init(&dev, &kFakeBe);
    UserAccess game = U; game.tgid = 273; game.group = 9001;
    const int32_t bch = OpenGr(bg3), xch = OpenGr(xwl);
    Channel* bc = FindChannel(bg3, bch); Channel* xc = FindChannel(xwl, xch);
    auto& xhw = g_fake.chans[xc->hw];
    // BG3: frame N in flight on the GPU (signals `drawn`), frame N+1 queued behind a fence
    // its crashed thread was going to signal (`present`), never submitted to the ring.
    const uint32_t drawn = NewSync(bg3), stuck = NewSync(bg3), present = NewSync(bg3);
    GpuFence* never = GpuFenceCreate(false); InstallFence(bg3, stuck, never);
    assert(ExeAs(bg3, game, bch, {{0x100000, 8, 0}}, {}, {{SYNC_SYNCOBJ, drawn, 0}}) == 0);
    assert(ExeAs(bg3, game, bch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, stuck, 0}}, {{SYNC_TIMELINE_SYNCOBJ, present, 7}}) == 0);
    assert(bc->in_count == 1 && bc->job_count == 1 && bg3.last_user_tgid == 273);
    // Xwayland (zink) composites both frames: its EXEC waits on them and signals its own point.
    const uint32_t xDrawn = ShareSync(bg3, drawn, xwl), xPresent = ShareSync(bg3, present, xwl), xTl = NewSync(xwl);
    const size_t xBefore = xhw.subs.size();
    assert(Exe(xwl, xch, {{0x300000, 8, 0}}, {{SYNC_SYNCOBJ, xDrawn, 0}, {SYNC_TIMELINE_SYNCOBJ, xPresent, 7}},
               {{SYNC_TIMELINE_SYNCOBJ, xTl, 1}}) == 0);
    assert(xc->job_count == 1 && xhw.subs.size() == xBefore);
    // Glass waits on the present point directly.
    const uint32_t gPresent = ShareSync(bg3, present, glass);
    uint64_t p7 = 7, p1 = 1;
    DrmTimelineWait gw{uint64_t(&gPresent), uint64_t(&p7), int64_t(g_now + 2000000), 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
    assert(Io(glass, NR_SYNCOBJ_TIMELINE_WAIT, gw) == kETIME);
    // A fork child that never submitted does not own the context.
    assert(!AbandonMatches(bg3, 274, 9001) && !AbandonMatches(bg3, 273, 9002) && AbandonMatches(bg3, 273, 9001));
    // SIGSEGV kills the group: queued work is cancelled at once, before any close.
    const ExecHealth start = g_execHealth;
    const uint64_t t0 = g_now;
    Abandon(bg3, t0, true);
    assert(bg3.abandoned && bc->job_count == 0 && g_execHealth.killed_queued == start.killed_queued + 1);
    GpuSync* ps = bg3.syncs.Get(present); GpuFence* pf = GpuSyncFindTimeline(ps, 7); GpuSyncUnref(ps);
    assert(GpuFenceState(pf) == 1 && GpuFenceError(pf) == int32_t(kESRCH)); GpuFenceUnref(pf);
    gw.timeout_nsec = int64_t(g_now + 2000000);
    assert(Io(glass, NR_SYNCOBJ_TIMELINE_WAIT, gw) == 0);   // Glass wakes: 0, not -EIO, not ETIME
    assert(ExeAs(bg3, game, bch, {{0x100000, 8, 0}}) == kENODEV);   // the dying process cannot submit
    // Frame N is still running on the GPU: it gets the grace, then -ENODEV.
    PumpAbandoned(bg3, t0 + kAbandonGraceNs / 2);
    assert(bc->in_count == 1 && AbandonPending(bg3));
    PumpAbandoned(bg3, t0 + kAbandonGraceNs);
    assert(bc->in_count == 0 && !AbandonPending(bg3) && g_execHealth.killed_inflight == start.killed_inflight + 1);
    assert(WaitOne(xwl, xDrawn) == 0);
    // Xwayland's job runs (it is not failed by the dead producer) and its own point completes.
    NvGetparam g{GP_PCI_DEVICE, 0}; assert(NvIo(xwl, NV_GETPARAM, &g, sizeof(g)) == 0);
    assert(xc->job_count == 0 && xhw.subs.size() == xBefore + 1);
    xhw.completed = xhw.subs.back().first;
    DrmTimelineWait xw{uint64_t(&xTl), uint64_t(&p1), int64_t(g_now + 2000000), 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
    assert(Io(xwl, NR_SYNCOBJ_TIMELINE_WAIT, xw) == 0);
    {   // Xwayland keeps submitting afterwards
        assert(Exe(xwl, xch, {{0x300000, 8, 0}}, {{SYNC_SYNCOBJ, xDrawn, 0}}) == 0 && xc->job_count == 0);
    }
    bg3.Close(); GpuFenceUnref(never);

    // An ordinary exit (exit_group, no signal) keeps queued work for the grace (drm_sched's
    // 1 s entity flush), then cancels it.
    static File quiet; quiet.Init(&dev, &kFakeBe);
    const int32_t qch = OpenGr(quiet); Channel* qc = FindChannel(quiet, qch);
    const uint32_t qGate = NewSync(quiet), qOut = NewSync(quiet);
    GpuFence* qg = GpuFenceCreate(false); InstallFence(quiet, qGate, qg);
    assert(ExeAs(quiet, game, qch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, qGate, 0}}, {{SYNC_SYNCOBJ, qOut, 0}}) == 0);
    const uint32_t gOut = ShareSync(quiet, qOut, glass);
    Abandon(quiet, g_now, false);
    assert(qc->job_count == 1 && WaitOne(glass, gOut) == kETIME);
    PumpAbandoned(quiet, g_now + kAbandonGraceNs);
    assert(qc->job_count == 0 && WaitOne(glass, gOut) == 0);
    quiet.Close(); GpuFenceUnref(qg);

    // Close without any exit notice (the old path): queued and in-flight work is signalled
    // with an error too, so an importer's dependent EXEC still runs and its waits return 0.
    static File late; late.Init(&dev, &kFakeBe);
    const int32_t lch = OpenGr(late);
    const uint32_t lDrawn = NewSync(late), lGate = NewSync(late), lQueued = NewSync(late);
    GpuFence* lg = GpuFenceCreate(false); InstallFence(late, lGate, lg);
    assert(Exe(late, lch, {{0x100000, 8, 0}}, {}, {{SYNC_SYNCOBJ, lDrawn, 0}}) == 0);
    assert(Exe(late, lch, {{0x100000, 8, 0}}, {{SYNC_SYNCOBJ, lGate, 0}}, {{SYNC_SYNCOBJ, lQueued, 0}}) == 0);
    const uint32_t x1 = ShareSync(late, lDrawn, xwl), x2 = ShareSync(late, lQueued, xwl), xOut = NewSync(xwl);
    const size_t xb2 = xhw.subs.size();
    assert(Exe(xwl, xch, {{0x300000, 8, 0}}, {{SYNC_SYNCOBJ, x1, 0}, {SYNC_SYNCOBJ, x2, 0}}, {{SYNC_SYNCOBJ, xOut, 0}}) == 0);
    assert(xc->job_count == 1);
    late.Close(); GpuFenceUnref(lg);
    assert(WaitOne(xwl, x1) == 0 && WaitOne(xwl, x2) == 0);
    assert(NvIo(xwl, NV_GETPARAM, &g, sizeof(g)) == 0 && xc->job_count == 0 && xhw.subs.size() == xb2 + 1);
    xhw.completed = xhw.subs.back().first; assert(WaitOne(xwl, xOut) == 0);

    // A GPU fault on the producer's own channel keeps the old contract for its owner: its
    // waits see -EIO and its next EXEC -ENODEV (TestExec covers it).
    xwl.Close(); glass.Close();
}

// A blocked VM_BIND output can be observed through another DRM file, even
// while the producer's fd is still held open. Fatal exit must release that
// dependency and the never-submitted map's BO reference without touching PTEs.
static void TestDeadProducerBinds(DeviceInfo dev) {
    dev.vm_max_page_shift = 21;
    constexpr uint64_t va = 0x400000;
    static File importer;
    importer.Init(&dev, &kFakeBe);
    for (const bool fatal : {true, false}) {
        File producer{};
        producer.Init(&dev, &kFakeBe);
        const int32_t channel = OpenGr(producer);
        const uint32_t hw = FindChannel(producer, channel)->hw;
        const uint32_t vas = producer.vas;
        const uint32_t mapped = NewBo(producer, kPage, GEM_DOMAIN_GART);
        const uint32_t queued = NewBo(producer, kPage, GEM_DOMAIN_GART);
        assert(mapped && queued && Bind(producer, {Map(mapped, va, kPage)}) == 0);
        assert(Exe(producer, channel, {{va, 8, 0}}) == 0);
        assert(FindChannel(producer, channel)->in_count == 1);
        const uint32_t blocked = NewSync(producer), output = NewSync(producer);
        GpuFence* gate = GpuFenceCreate(false);
        InstallFence(producer, blocked, gate);
        const auto op = Map(queued, va + kPage, kPage);
        assert(Bind(producer, {op}, VM_BIND_RUN_ASYNC, {{SYNC_SYNCOBJ, blocked, 0}},
                    {{SYNC_SYNCOBJ, output, 0}}) == 0);
        const auto imported = ShareSync(producer, output, importer);
        GemClose closedHandle{queued, 0};
        assert(Io(producer, NR_GEM_CLOSE, closedHandle) == 0);
        assert(producer.job_count == 1 && FindBo(producer, queued)->refs == 1);
        assert(WaitOne(importer, imported) == kETIME);
        const uint64_t start = g_now;
        const uint32_t flushed = g_fake.flushes;
        if (fatal) {
            UserAccess sleeping = U;
            sleeping.ctx = &producer;
            sleeping.sleep_tick = [](void* ctx) {
                Abandon(*static_cast<File*>(ctx), g_now, true);
                return true;
            };
            BindOp unmap = Unmap(va, kPage);
            VmBind request{};
            request.op_count = 1;
            request.op_ptr = uint64_t(&unmap);
            assert(Ioctl(producer, sleeping, Cmd(kDrmCommandBase + NV_VM_BIND, sizeof(request)),
                         uint64_t(&request)) == kENODEV);
        } else {
            Abandon(producer, start, false);
        }
        assert(Bind(producer, {Unmap(va, kPage)}) == kENODEV);
        assert(Bind(producer, {Unmap(va, kPage)}, VM_BIND_RUN_ASYNC) == kENODEV);
        if (!fatal) {
            PumpAbandoned(producer, start + kAbandonGraceNs - 1);
            assert(AbandonPending(producer) && producer.job_count == 1);
            assert(WaitOne(importer, imported) == kETIME);
            PumpAbandoned(producer, start + kAbandonGraceNs);
        }
        assert(!producer.job_count && !FindBo(producer, queued));
        assert(FindBo(producer, mapped) && g_fake.vas.at(vas).count(va) == 1);
        assert(g_fake.chans.count(hw) == 1 && g_fake.flushes == flushed);
        assert(WaitOne(importer, imported) == 0);
        GpuSync* shared = importer.syncs.Get(imported);
        GpuFence* completed = SyncPointFence(shared, 0);
        assert(GpuFenceState(completed) == 1 && GpuFenceError(completed) == int32_t(kESRCH));
        GpuFenceUnref(completed);
        GpuSyncUnref(shared);
        GpuFenceComplete(gate, true);
        Pump(producer);
        assert(g_fake.flushes == flushed && g_fake.vas.at(vas).count(va + kPage) == 0);
        assert(producer.Close());
        assert(!g_fake.vas.count(vas) && !g_fake.chans.count(hw));
        GpuFenceUnref(gate);
    }
    assert(importer.Close());
}

// ---- GPU statistics (nv_gpu_stats.h) through EXEC: where the three stamps are taken ---------
static uint64_t g_statsNow = 0;
static void TestGpuStats(const DeviceInfo& dev) {
    auto& stats = nvgpustats::g_stats;
    static const nvgpustats::Hooks hooks{[] { return g_statsNow; }, nullptr, nullptr};
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    static File f; f.Init(&dev, &kFakeBe);
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    const uint32_t next = g_fake.next_chan; g_fake.next_chan = 5; assert(!g_fake.chans.count(5));   // a slot the statistics track
    NvChannelAlloc ca{}; ca.tt_ctxdma_handle = 0x01; assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0);
    g_fake.next_chan = next;
    Channel* c = FindChannel(f, ca.channel); assert(c && c->hw == 5);
    auto& hw = g_fake.chans[c->hw];
    NvGetparam g{GP_PCI_DEVICE, 0};
    auto pump = [&] { assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0); };
    static nvgpustats::Snapshot s;
    // off: a job carries no stamps and nothing is counted
    stats.SetHooks(&hooks); g_statsNow = 500;
    assert(!stats.Enabled() && Exe(f, ca.channel, {{0x100000, 8, 0}}) == 0 && c->in_count == 1);
    assert(c->inflight[c->in_head].queued_us == 0 && c->inflight[c->in_head].submit_us == 0);
    // turned on with that job in flight: its completion is ignored
    g_statsNow = 1000; stats.SetEnabled(true);
    hw.completed = 1; pump(); assert(c->in_count == 0);
    stats.Sample(&s); assert(s.enabled && s.chan[5].jobs == 0 && s.chan[5].in_flight == 0);
    // queued at EXEC behind a pending wait fence, submitted by a later pump, retired by another
    DrmSyncobjCreate sy{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, sy) == 0);
    GpuFence* gate = GpuFenceCreate(false);
    { GpuSync* x = f.syncs.Get(sy.handle); assert(GpuSyncReplace(x, gate)); GpuSyncUnref(x); }
    assert(Exe(f, ca.channel, {{0x200000, 8, 0}}, {{SYNC_SYNCOBJ, sy.handle, 0}}) == 0 && c->job_count == 1 && c->jobs[c->job_head]->queued_us == 1000);
    g_statsNow = 1400; assert(GpuFenceComplete(gate, true)); GpuFenceUnref(gate);
    pump(); assert(c->job_count == 0 && c->in_count == 1 && c->inflight[c->in_head].submit_us == 1400);
    g_statsNow = 2400; stats.Sample(&s);   // in flight at the sample
    assert(s.chan[5].jobs == 0 && s.chan[5].in_flight == 1 && s.chan[5].active_us == 1000 && s.any_active_us == 1000);
    g_statsNow = 3400; pump(); assert(c->in_count == 1);   // the GPU has not released the seqno: still in flight
    g_statsNow = 3900; hw.completed = 2; pump(); assert(c->in_count == 0);
    // two more in flight together (submitted directly by EXEC), retired by one pump
    assert(Exe(f, ca.channel, {{0x300000, 8, 0}}) == 0);
    g_statsNow = 4100; assert(Exe(f, ca.channel, {{0x400000, 8, 0}}) == 0 && c->in_count == 2);
    g_statsNow = 4900; hw.completed = 4; pump(); assert(c->in_count == 0);
    g_statsNow = 6000; stats.Sample(&s);
    const auto& cs = s.chan[5];
    assert(s.window_us == 5000 && cs.jobs == 3 && cs.in_flight == 0 && cs.peak == 2);
    assert(cs.queue.sum == 400 && cs.queue.max == 400 && cs.gpu.sum == 2500 + 1000 + 800 && cs.gpu.max == 2500 && cs.total.max == 2900);
    assert(cs.hist[nvgpustats::HistBucket(2500)] == 1 && cs.hist[nvgpustats::HistBucket(1000)] == 1 && cs.hist[nvgpustats::HistBucket(800)] == 1);
    assert(cs.active_us == 2500 + 1000 && s.any_active_us == 3500 && s.contended_us == 0);
    // teardown retires what is in flight, so the channel does not stay active
    assert(Exe(f, ca.channel, {{0x500000, 8, 0}}) == 0 && c->in_count == 1);
    g_statsNow = 6200; f.Close();
    g_statsNow = 7000; stats.Sample(&s);
    assert(s.chan[5].jobs == 4 && s.chan[5].in_flight == 0 && s.chan[5].active_us == 3700 && s.active_chans == 0);
    stats.SetEnabled(false); stats.SetHooks(nullptr);
    assert(g_fake.chans.empty() && g_fake.vram_used() == 0);
}

// ---- PRIME (nv_drm_prime.h): export/import between files, ownership, implicit fences --------
static void TestPrime(const DeviceInfo& dev) {
    g_fake.vram.Init(0x140000000ull, 0x140000000ull + (8ull << 20));
    static File a, b; a.Init(&dev, &kFakeBe); b.Init(&dev, &kFakeBe);
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase};
    assert(NvIo(a, NV_VM_INIT, &vm, sizeof(vm)) == 0 && NvIo(b, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    {   DrmGetCap c{DRM_CAP_PRIME, 0}; assert(Io(a, NR_GET_CAP, c) == 0 && c.value == (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT)); }
    // a block-linear VRAM render target (kind 0x06, tile_mode = GOB height log2 5) and a linear GART buffer
    GemNew vn{}; vn.info.size = 1 << 20; vn.info.domain = GEM_DOMAIN_VRAM; vn.info.tile_flags = 0x06u << 8; vn.info.tile_mode = 5;
    assert(NvIo(a, NV_GEM_NEW, &vn, sizeof(vn)) == 0);
    const uint32_t hv = vn.info.handle, hg = NewBo(a, 64 << 10, GEM_DOMAIN_GART);
    const uint32_t hp = NewBo(a, 4096, GEM_DOMAIN_GART | GEM_DOMAIN_NO_SHARE);
    assert(hv && hg && hp);
    const uint64_t vram_used = g_fake.vram_used(); const size_t sys_used = g_fake.sys.size();
    Shared* sv = nullptr; Shared* sg = nullptr; Shared* sx = nullptr;
    assert(PrimeExport(a, hv, &sv) == 0 && sv && sv->refs == 2 && a.nshared == 1);   // the BO + the "fd"
    assert(sv->aper() == Aper::Vram && sv->size == (1u << 20) && sv->kind() == 0x06 && sv->tile_mode == 5);
    assert(PrimeExport(a, hv, &sx) == 0 && sx == sv && sv->refs == 3); SharedUnref(sx);   // second export: same object
    assert(PrimeExport(a, hg, &sg) == 0 && sg->aper() == Aper::Sys && a.nshared == 2);
    assert(PrimeExport(a, hp, &sx) == kEINVAL && !sx);                // NO_SHARE is VM-private
    assert(PrimeExport(a, 999, &sx) == kENOENT);
    // re-import into the exporter: the same handle (Linux GEM; Mesa's BO cache keys on it)
    uint32_t h = 0; assert(PrimeImport(a, sv, &h) == 0 && h == hv && sv->refs == 2);
    // import into another file: a new handle with the same placement, size and tiling
    uint32_t bv = 0, bg = 0; assert(PrimeImport(b, sv, &bv) == 0 && bv && sv->refs == 3);
    assert(PrimeImport(b, sv, &h) == 0 && h == bv && sv->refs == 3);   // again: same handle, no new reference
    assert(PrimeImport(b, sg, &bg) == 0 && bg != bv && b.nshared == 2);
    GemInfo gi{}; gi.handle = bv; assert(NvIo(b, NV_GEM_INFO, &gi, sizeof(gi)) == 0);
    assert(gi.domain == GEM_DOMAIN_VRAM && gi.size == (1u << 20) && ((gi.tile_flags >> 8) & 0xff) == 0x06 && gi.tile_mode == 5 && gi.map_handle);
    assert(FindBoByToken(b, gi.map_handle) && FindBoByToken(b, gi.map_handle)->backing == sv->backing);
    // the importer maps it in its own VAS: same backing, the BO's kind
    auto& pt = g_fake.vas[b.vas];
    assert(Bind(b, {Map(bv, 0x100000, 1 << 20)}) == 0 && pt[0x100000].aper == Aper::Vram && pt[0x100000].pa == sv->backing && pt[0x100000].kind == 0x06);
    // the exporter closes everything: the importer's handle, mapping and the fd keep the memory
    { GemClose c{hv, 0}; assert(Io(a, NR_GEM_CLOSE, c) == 0); }
    { GemClose c{hg, 0}; assert(Io(a, NR_GEM_CLOSE, c) == 0); }
    assert(g_fake.vram_used() == vram_used && g_fake.sys.size() == sys_used && a.nshared == 0);
    a.Close(); new (&a) File(); a.Init(&dev, &kFakeBe); assert(NvIo(a, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    assert(g_fake.vram_used() == vram_used && sv->refs == 2);
    // implicit sync: a pending write fence blocks CPU_PREP (both READ and WRITE access) on every file
    GpuFence* w1 = GpuFenceCreate(false); GpuFence* w2 = GpuFenceCreate(false);
    assert(SharedAddFence(sv, w1, DMA_BUF_SYNC_WRITE) && SharedAddFence(sv, w2, DMA_BUF_SYNC_WRITE));   // joined
    CpuPrep cp{bv, CPU_PREP_NOWAIT}; assert(NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == kEBUSY);
    GpuFence* got = nullptr; assert(SharedFence(sv, DMA_BUF_SYNC_READ, &got) && got && GpuFenceState(got) == 0);
    assert(GpuFenceComplete(w1, true) && GpuFenceState(got) == 0 && NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == kEBUSY);
    assert(GpuFenceComplete(w2, true) && GpuFenceState(got) == 1 && NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == 0);
    GpuFenceUnref(got);
    // readers: READ access ignores them, WRITE access waits for them
    GpuFence* r1 = GpuFenceCreate(false); assert(SharedAddFence(sv, r1, DMA_BUF_SYNC_READ));
    assert(NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == 0);
    CpuPrep cw{bv, CPU_PREP_NOWAIT | CPU_PREP_WRITE}; assert(NvIo(b, NV_GEM_CPU_PREP, &cw, sizeof(cw)) == kEBUSY);
    assert(GpuFenceComplete(r1, true) && NvIo(b, NV_GEM_CPU_PREP, &cw, sizeof(cw)) == 0);
    // a failed producer fence is reported (-EIO), and a later successful one replaces it only once complete
    GpuFence* bad = GpuFenceCreate(false); assert(SharedAddFence(sv, bad, DMA_BUF_SYNC_WRITE) && GpuFenceComplete(bad, false));
    assert(NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == -5);
    GpuFence* ok = GpuFenceCreate(true); assert(SharedAddFence(sv, ok, DMA_BUF_SYNC_WRITE) && NvIo(b, NV_GEM_CPU_PREP, &cp, sizeof(cp)) == -5);
    GpuFenceUnref(ok); GpuFenceUnref(bad); GpuFenceUnref(w1); GpuFenceUnref(w2); GpuFenceUnref(r1);
    // fallback: the GART buffer never had a write fence imported; an EXEC of a file that maps it
    // joins its bookkeep fence (and one that does not map it does not)
    {
        GpuFence* e1 = GpuFenceCreate(false);
        PrimeNoteExec(b, e1);   // b imported sg but has not mapped it
        GpuFence* f0 = nullptr; assert(SharedFence(sg, DMA_BUF_SYNC_READ, &f0) && !f0);
        assert(Bind(b, {Map(bg, 0x300000, 64 << 10)}) == 0);
        PrimeNoteExec(b, e1);
        CpuPrep cg{bg, CPU_PREP_NOWAIT}; assert(NvIo(b, NV_GEM_CPU_PREP, &cg, sizeof(cg)) == kEBUSY);
        assert(GpuFenceComplete(e1, true) && NvIo(b, NV_GEM_CPU_PREP, &cg, sizeof(cg)) == 0);
        // once a producer imports a write fence, EXECs stop feeding the fallback
        GpuFence* e2 = GpuFenceCreate(false); GpuFence* done = GpuFenceCreate(true);
        assert(SharedAddFence(sg, done, DMA_BUF_SYNC_WRITE));
        PrimeNoteExec(b, e2); assert(NvIo(b, NV_GEM_CPU_PREP, &cg, sizeof(cg)) == 0);
        assert(GpuFenceComplete(e2, true));
        GpuFenceUnref(e1); GpuFenceUnref(e2); GpuFenceUnref(done);
        assert(Bind(b, {Unmap(0x300000, 64 << 10)}) == 0);
    }
    // syncobj <-> sync-file fences: export the current fence, import into another syncobj
    {
        DrmSyncobjCreate s1{0, 0}, s2{0, 0}; assert(Io(b, NR_SYNCOBJ_CREATE, s1) == 0 && Io(b, NR_SYNCOBJ_CREATE, s2) == 0);
        int64_t rc = 0; assert(!SyncobjExportFence(b, s1.handle, 0, &rc) && rc == kEINVAL);   // nothing submitted
        assert(!SyncobjExportFence(b, 777, 0, &rc) && rc == kENOENT);
        GpuFence* pend = GpuFenceCreate(false);
        { GpuSync* s = b.syncs.Get(s1.handle); assert(GpuSyncReplace(s, pend)); GpuSyncUnref(s); }
        GpuFence* ex = SyncobjExportFence(b, s1.handle, 0, &rc); assert(ex == pend && rc == 0);
        assert(SyncobjImportFence(b, s2.handle, 0, ex) == 0);
        auto wait = [&](uint32_t hh) { DrmSyncobjWait w{uint64_t(&hh), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0}; return Io(b, NR_SYNCOBJ_WAIT, w); };
        assert(wait(s2.handle) == kETIME && GpuFenceComplete(pend, true) && wait(s2.handle) == 0);
        DrmSyncobjCreate s3{0, 0}; assert(Io(b, NR_SYNCOBJ_CREATE, s3) == 0);
        assert(SyncobjImportFence(b, s3.handle, 0, nullptr) == 0 && wait(s3.handle) == 0);   // a signalled sync file
        assert(SyncobjImportFence(b, 777, 0, nullptr) == kENOENT);
        GpuFenceUnref(ex); GpuFenceUnref(pend);
    }
    // teardown: the importer's file goes, then the last fd reference frees the backing
    b.Close();
    assert(sv->refs == 1 && sg->refs == 1 && g_fake.vram_used() == vram_used);
    SharedUnref(sv); SharedUnref(sg);
    a.Close();
    assert(g_fake.vram_used() == 0 && g_fake.sys.empty());
    // import of an fd from a file whose BO is gone still works (the fd owns the memory)
    new (&a) File(); new (&b) File(); a.Init(&dev, &kFakeBe); b.Init(&dev, &kFakeBe);
    const uint32_t h2 = NewBo(a, 8192, GEM_DOMAIN_GART); Shared* s2 = nullptr; assert(PrimeExport(a, h2, &s2) == 0);
    a.Close();
    uint32_t i2 = 0; assert(PrimeImport(b, s2, &i2) == 0 && g_fake.sys.size() == 1);
    SharedUnref(s2); assert(g_fake.sys.size() == 1);
    b.Close(); assert(g_fake.sys.empty());
}

// Past the old fixed tables (2048 BOs / 2048 mappings; Witcher 3 under vkd3d-proton hit them):
// BOs span several lazily added chunks, the mapping array grows, unmaps in any order keep it
// sorted, the BO cap fails cleanly with ENOSPC, and Close frees everything.
static void TestScale(const DeviceInfo& dev) {
    static File f; f.Init(&dev, &kFakeBe);
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    const size_t sys0 = g_fake.sys.size();
    constexpr uint32_t N = 5000;
    std::vector<uint32_t> h(N);
    for (uint32_t i = 0; i < N; ++i) { h[i] = NewBo(f, kPage, GEM_DOMAIN_GART); assert(h[i] == i + 1); }
    assert(f.bos.capacity() == 5 * kBoChunk && FindBo(f, 4097) && FindBo(f, 4097)->handle == 4097);
    for (uint32_t i = 0; i < N; ++i) assert(Bind(f, {Map(h[N - 1 - i], 0x100000000ull + uint64_t(N - 1 - i) * 0x10000, kPage)}) == 0);   // descending VA: inserts at the front
    assert(f.nmaps == N && f.cap_maps >= N);
    for (uint32_t i = 1; i < f.nmaps; ++i) assert(f.maps[i - 1].va < f.maps[i].va);
    auto& pt = g_fake.vas[f.vas];
    assert(pt.size() == N && pt[0x100000000ull + 4321 * 0x10000].pa == (FindBo(f, h[4321])->backing << 20));
    for (uint32_t i = 0; i < N; i += 2) assert(Bind(f, {Unmap(0x100000000ull + uint64_t(i) * 0x10000, kPage)}) == 0);
    assert(f.nmaps == N / 2);
    for (uint32_t i = 1; i < f.nmaps; ++i) assert(f.maps[i - 1].va < f.maps[i].va);
    for (uint32_t i = 0; i < N; ++i) { GemClose c{h[i], 0}; assert(Io(f, NR_GEM_CLOSE, c) == 0); }
    assert(g_fake.sys.size() == sys0 + N / 2);   // the still-mapped half keeps its memory
    // freed handles are reused before the table grows
    const uint32_t r = NewBo(f, kPage, GEM_DOMAIN_GART); assert(r && r <= f.bos.capacity() && f.bos.capacity() == 5 * kBoChunk);
    f.Close();
    assert(f.maps == nullptr && f.bos.capacity() == 0 && g_fake.sys.size() == sys0);

    static File g; g.Init(&dev, &kFakeBe);
    for (uint32_t i = 0; i < kMaxBos; ++i) assert(NewBo(g, kPage, GEM_DOMAIN_GART) == i + 1);
    GemNew n{}; n.info.size = kPage; n.info.domain = GEM_DOMAIN_GART;
    assert(NvIo(g, NV_GEM_NEW, &n, sizeof(n)) == kENOSPC && g_fake.sys.size() == sys0 + kMaxBos);
    g.Close();
    assert(g_fake.sys.size() == sys0);
    std::printf("scale: %u BOs / mappings, BO cap %u\n", N, kMaxBos);
}

// 28 Nov: ioctl lock classes for the live node, a synchronous VM_BIND revalidating after a sleep
// that dropped the file lock, and syncobj ioctls racing locked GEM traffic without the lock.
static File* g_relock_file; static uint32_t g_relock_bo; static GpuFence* g_relock_gate; static int g_relock_sleeps;
static void TestIoctlLocks(const DeviceInfo& dev) {
    assert(IoctlLockClass(Cmd(NR_SYNCOBJ_CREATE, sizeof(DrmSyncobjCreate))) == IoctlLock::None);
    assert(IoctlLockClass(Cmd(NR_SYNCOBJ_RESET, sizeof(DrmSyncobjArray))) == IoctlLock::None);
    assert(IoctlLockClass(Cmd(NR_SYNCOBJ_TIMELINE_SIGNAL, sizeof(DrmTimelineArray))) == IoctlLock::None);
    assert(IoctlLockClass(Cmd(NR_GET_CAP, sizeof(DrmGetCap))) == IoctlLock::None);
    assert(IoctlLockClass(Cmd(NR_SYNCOBJ_WAIT, sizeof(DrmSyncobjWait))) == IoctlLock::Wait);
    assert(IoctlLockClass(Cmd(NR_SYNCOBJ_TIMELINE_WAIT, sizeof(DrmTimelineWait))) == IoctlLock::Wait);
    assert(IoctlLockClass(Cmd(kDrmCommandBase + NV_VM_BIND, sizeof(VmBind))) == IoctlLock::File);
    assert(IoctlLockClass(Cmd(kDrmCommandBase + NV_GEM_NEW, sizeof(GemNew))) == IoctlLock::File);
    assert(IoctlLockClass(Cmd(kDrmCommandBase + NV_EXEC, sizeof(Exec))) == IoctlLock::File);
    assert(IoctlLockClass(Cmd(NR_GEM_CLOSE, sizeof(GemClose))) == IoctlLock::File);
    assert(IoctlLockClass(0x5401) == IoctlLock::File);   // not a DRM ioctl

    static File f; f.Init(&dev, &kFakeBe);
    NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase}; assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0);
    auto& pt = g_fake.vas[f.vas];
    {   // sync VM_BIND behind a queued async bind: the BO closes while the bind sleeps unlocked
        const uint32_t h = NewBo(f, 8192, GEM_DOMAIN_GART); assert(h);
        DrmSyncobjCreate sa{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, sa) == 0);
        GpuFence* gate = GpuFenceCreate(false);
        { GpuSync* s = f.syncs.Get(sa.handle); assert(GpuSyncReplace(s, gate)); GpuSyncUnref(s); }
        assert(Bind(f, {Sparse(0x50000000, kPage)}, VM_BIND_RUN_ASYNC, {{SYNC_SYNCOBJ, sa.handle, 0}}) == 0 && f.job_count == 1);
        g_relock_file = &f; g_relock_bo = h; g_relock_gate = gate; g_relock_sleeps = 0;
        const UserAccess other{nullptr, U.read, U.write, U.now_ns, [](void*) {
            if (g_relock_sleeps++ == 0) {   // another thread, while the file lock is released
                GemClose c{g_relock_bo, 0}; assert(Ioctl(*g_relock_file, U, Cmd(NR_GEM_CLOSE, sizeof(c)), uint64_t(&c)) == 0);
                assert(GpuFenceComplete(g_relock_gate, true));
            }
            g_now += 1000000; return true; }};
        std::vector<BindOp> ops{Map(h, 0x60000000, kPage)};
        VmBind v{}; v.op_count = 1; v.op_ptr = uint64_t(ops.data());
        assert(Ioctl(f, other, Cmd(kDrmCommandBase + NV_VM_BIND, sizeof(v)), uint64_t(&v)) == kENOENT);
        assert(g_relock_sleeps == 1 && f.job_count == 0 && !pt.count(0x60000000) && pt.count(0x50000000));
        assert(Bind(f, {Unmap(0x50000000, kPage, true)}) == 0);
        GpuFenceUnref(gate);
        DrmSyncobjDestroy d{sa.handle, 0}; assert(Io(f, NR_SYNCOBJ_DESTROY, d) == 0);
    }
    {   // unlocked syncobj ioctls (pump=false) race locked GEM_NEW/GEM_CLOSE on the same file
        std::atomic<bool> stop{false}; std::atomic<int> failures{0}, rounds{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) ts.emplace_back([&] {
            while (!stop) {
                auto io = [&](uint32_t nr, auto& x) { return Ioctl(f, U, Cmd(nr, sizeof(x)), uint64_t(&x), false); };
                DrmSyncobjCreate c{0, 0}; if (io(NR_SYNCOBJ_CREATE, c) || !c.handle) { ++failures; continue; }
                uint32_t h = c.handle; DrmSyncobjArray a{uint64_t(&h), 1, 0};
                if (io(NR_SYNCOBJ_SIGNAL, a)) ++failures;
                DrmSyncobjWait w{uint64_t(&h), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
                if (io(NR_SYNCOBJ_WAIT, w)) ++failures;
                uint64_t pt0 = 7; DrmTimelineArray q{uint64_t(&h), uint64_t(&pt0), 1, 0};
                if (io(NR_SYNCOBJ_QUERY, q)) ++failures;
                if (io(NR_SYNCOBJ_RESET, a)) ++failures;
                DrmSyncobjDestroy d{h, 0}; if (io(NR_SYNCOBJ_DESTROY, d)) ++failures;
                ++rounds;
            }
        });
        std::mutex fileLock;
        for (int i = 0; i < 3000; ++i) {
            std::lock_guard<std::mutex> g(fileLock);
            const uint32_t h = NewBo(f, 4096, GEM_DOMAIN_GART); assert(h);
            GemClose c{h, 0}; assert(Io(f, NR_GEM_CLOSE, c) == 0);
        }
        while (rounds < 2000) std::this_thread::yield();
        stop = true; for (auto& t : ts) t.join();
        assert(failures == 0);
        uint32_t live = 0; for (uint32_t id = 1; id < 1u << 20 && live == 0; id += 997) if (GpuSync* s = f.syncs.Get(id)) { GpuSyncUnref(s); ++live; }
        DrmSyncobjCreate c{0, 0}; assert(Io(f, NR_SYNCOBJ_CREATE, c) == 0 && c.handle);   // table still has room (no leaked slots)
    }
    f.Close();
    assert(g_fake.vram_used() == 0 && g_fake.sys.empty());
}

static void TestBar1Pool() {
    using namespace brook::nvbar1;
    static_assert(DisplayFits(16384, 2160, 0, 255 * kMiB, kApertureBytes));
    static_assert(!DisplayFits(16384, 2304, 0, 255 * kMiB, kApertureBytes));
    static_assert(!DisplayFits(16384, 2160, 4 * kMiB, 255 * kMiB, kApertureBytes));
    static_assert(!DisplayFits(16384, 2160, 0, 254 * kMiB, kApertureBytes));
    static_assert(!OverlapsWc(0, kPoolBegin));
    static_assert(OverlapsWc(kPoolBegin - 4, 8));
    static_assert(OverlapsWc(kPoolEnd, 4096));
    static_assert(!OverlapsWc(kWcEnd, 4096));

    VramHeap pool;
    pool.Init(kPoolBegin, kPoolEnd);
    uint64_t first = 0, rest = 0;
    assert(pool.Alloc(4096, 2 * kMiB, &first) && first == kPoolBegin);
    assert(pool.Alloc(kBytes - VramHeap::kGranule, 4096, &rest));
    uint64_t other = 0;
    assert(!pool.Alloc(4096, 4096, &other) && !pool.Release(kPoolEnd, 4096));
    assert(pool.Release(first, 4096) && pool.Release(rest, kBytes - VramHeap::kGranule));
    assert(pool.Alloc(kBytes, 4096, &other) && other == first);
}

int main() {
    {
        Bo bo{};
        bo.domain = GEM_DOMAIN_GART | GEM_DOMAIN_NO_SHARE | GEM_DOMAIN_MAPPABLE;
        bo.size = 64ull << 10;
        assert(!CacheGartBo(bo));
        bo.size *= 2;
        assert(CacheGartBo(bo));
        bo.domain |= GEM_DOMAIN_COHERENT;
        assert(!CacheGartBo(bo));
        bo.domain = GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE;
        assert(!CacheGartBo(bo));
    }
    TestBar1Pool();
    TestFixedBarOverflow();
    TestBar1ProgramFilter();
    TestBar1SizeCap();
    TestStaticBar1();
    TestGpuTime();
    TestZcullInfo();
    TestVramHeap();
    DeviceInfo dev;
    dev.valid = true; dev.chipset = 0x164; dev.revision = 0xa1; dev.pci_device = 0x1e87;
    dev.vram_bytes = 8ull << 30; dev.vram_user = 7ull << 30; dev.bar1_bytes = 256ull << 20; dev.gpc_count = 6; dev.tpc_count = 46;
    const uint32_t cls[] = {0xc597, 0xc5c0, 0xc5b5, 0x902d, 0xa140};
    for (uint32_t i = 0; i < 5; ++i) dev.classes[i] = cls[i];
    dev.nclasses = 5;
    strcpy(dev.chip, "TU104"); strcpy(dev.name, "NVIDIA GeForce RTX 2080");
    static File f; f.Init(&dev);

    {   // drmGetVersion: >= 1.3.1, name "nouveau"
        char name[16] = {}; DrmVersion v{}; v.name = uint64_t(name); v.name_len = sizeof(name);
        assert(Io(f, NR_VERSION, v) == 0 && v.major == 1 && v.minor == 4 && !strcmp(name, "nouveau") && v.name_len == 7);
        const uint32_t version = uint32_t(v.major) << 24 | uint32_t(v.minor) << 8 | uint32_t(v.patchlevel);
        assert(version >= 0x01000301 && version < 0x01000402);   // VM_BIND yes, compression no
    }
    {   // vk_drm_syncobj_get_type: create signalled, wait(0), destroy; timeline cap off
        DrmGetCap c{DRM_CAP_SYNCOBJ, 0}; assert(Io(f, NR_GET_CAP, c) == 0 && c.value == 1);
        DrmGetCap t{DRM_CAP_SYNCOBJ_TIMELINE, 9}; assert(Io(f, NR_GET_CAP, t) == 0 && t.value == 1);
        DrmSyncobjCreate s{0, DRM_SYNCOBJ_CREATE_SIGNALED}; assert(Io(f, NR_SYNCOBJ_CREATE, s) == 0 && s.handle);
        uint32_t h = s.handle; DrmSyncobjWait w{uint64_t(&h), 0, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0, 0, 0};
        assert(Io(f, NR_SYNCOBJ_WAIT, w) == 0 && w.first_signaled == 0);
        DrmSyncobjArray r{uint64_t(&h), 1, 0}; assert(Io(f, NR_SYNCOBJ_RESET, r) == 0);
        w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL; assert(Io(f, NR_SYNCOBJ_WAIT, w) == kEINVAL);   // no fence, no WAIT_FOR_SUBMIT
        w.flags |= DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT; w.timeout_nsec = int64_t(g_now + 3000000);
        assert(Io(f, NR_SYNCOBJ_WAIT, w) == kETIME);
        struct Arrival {
            GpuSync* sync;
            GpuFence* fence;
            uint64_t deadline;
            unsigned waits = 0;
        } event{f.syncs.Get(h), GpuFenceCreate(true), uint64_t(w.timeout_nsec)};
        assert(event.sync && event.fence);
        event.deadline = g_now + 3000000;
        w.timeout_nsec = int64_t(event.deadline);
        UserAccess notified = U;
        notified.ctx = &event;
        notified.now_ns = [](void* ctx) {
            auto& e = *static_cast<Arrival*>(ctx);
            // The fence is published after the ioctl checked for it and
            // before the thread registers to sleep.
            assert(!e.waits && GpuSyncReplace(e.sync, e.fence));
            return g_now;
        };
        notified.sleep_tick = [](void*) -> bool { assert(false); return false; };
        notified.sleep_retire = [](void* ctx, uint64_t generation, uint64_t deadline) {
            auto& e = *static_cast<Arrival*>(ctx);
            BdwGpuWaiter waiter{};
            assert(deadline == e.deadline && GpuRetireEventArm(generation, waiter) == BdwWaitArm::Stale);
            ++e.waits;
            return true;
        };
        assert(SyncobjWait(f, notified, uint64_t(&w)) == 0 && event.waits == 1);
        GpuFenceUnref(event.fence);
        GpuSyncUnref(event.sync);
        assert(Io(f, NR_SYNCOBJ_SIGNAL, r) == 0 && Io(f, NR_SYNCOBJ_WAIT, w) == 0);
        DrmSyncobjDestroy d{h, 0}; assert(Io(f, NR_SYNCOBJ_DESTROY, d) == 0 && Io(f, NR_SYNCOBJ_DESTROY, d) == kEINVAL);
    }
    {   // nouveau_ws_device_new order: VM_INIT, NVIF device NEW, GETPARAMs, DEVICE_INFO
        NvVmInit high{kKernelVaBase + 4096, kVasLimit - kKernelVaBase - 4096};
        assert(NvIo(f, NV_VM_INIT, &high, sizeof(high)) == kEINVAL && !f.vm_init);
        NvVmInit overflow{kKernelVaBase, uint64_t(0) - 4096};
        assert(NvIo(f, NV_VM_INIT, &overflow, sizeof(overflow)) == kEINVAL && !f.vm_init);
        assert(ClientVaRange(kKernelVaBase - 4096, 4096));
        assert(!ClientVaRange(kKernelVaBase - 4096, 8192));
        assert(!ClientVaRange(kKernelVaBase, 4096));
        NvVmInit vm{kKernelVaBase, kVasLimit - kKernelVaBase};
        assert(NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == 0 && NvIo(f, NV_VM_INIT, &vm, sizeof(vm)) == kEBUSY);
        struct { NvifIoctl io; NvifNew nw; uint8_t dev[16]; } an{};
        an.io.type = NVIF_NEW; an.io.owner = 0xff; an.nw.oclass = NV_DEVICE; an.nw.object = 0x1234; an.nw.token = 0x1234;
        assert(NvIo(f, NV_NVIF, &an, sizeof(an)) == 0 && f.device_obj);
        NvGetparam g{GP_PCI_DEVICE, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 0x1e87);
        g = {GP_GRAPH_UNITS, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && (g.value & 0xff) == 6 && ((g.value >> 8) & 0xffff) == 46);
        g = {GP_EXEC_PUSH_MAX, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 512);
        g = {GP_VRAM_BAR_SIZE, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == (256ull << 20));
        g = {GP_HAS_VMA_TILEMODE, 7}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 0);
        // opt-in: with tiled BOs reported NVK allocates images with their kind and exposes modifiers
        const_cast<DeviceInfo*>(f.dev)->tiled_bos = true;
        g = {GP_HAS_VMA_TILEMODE, 7}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 1);
        const_cast<DeviceInfo*>(f.dev)->tiled_bos = false;
        // nv-xwayland-dri3 without admission: linear (int30e arm d paid -3..5% for nothing)
        bool admitted = false;
        const_cast<DeviceInfo*>(f.dev)->tiled_bos_admitted = &admitted;
        g = {GP_HAS_VMA_TILEMODE, 7}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 0);
        admitted = true;   // the shell admitted the DRI3 profile
        g = {GP_HAS_VMA_TILEMODE, 7}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 1);
        const_cast<DeviceInfo*>(f.dev)->tiled_bos_admitted = nullptr;
        g = {GP_HAS_VMA_TILEMODE, 7}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == 0 && g.value == 0);
        g = {99, 0}; assert(NvIo(f, NV_GETPARAM, &g, sizeof(g)) == kEINVAL);
        struct { NvifIoctl io; NvifMthd m; NvDeviceInfo info; } mi{};
        mi.io.type = NVIF_MTHD; mi.io.owner = 0xff; mi.io.object = 0x1234; mi.m.method = NV_DEVICE_V0_INFO;
        assert(NvIo(f, NV_NVIF, &mi, sizeof(mi)) == 0);
        assert(mi.info.chipset == 0x164 && mi.info.platform == NV_DEVICE_INFO_V0_PCIE && mi.info.ram_user == (7ull << 30) &&
               !strcmp(mi.info.chip, "TU104"));
        mi.io.object = 0x999; assert(NvIo(f, NV_NVIF, &mi, sizeof(mi)) == kEINVAL);   // not the device object
    }
    {   // nouveau_ws_context_create(~0): CHANNEL_ALLOC (GR), SCLASS, NEW per engine class, DEL, FREE
        NvChannelAlloc ca{}; ca.fb_ctxdma_handle = 0xffffffff; ca.tt_ctxdma_handle = 0x01;
        assert(NvIo(f, NV_CHANNEL_ALLOC, &ca, sizeof(ca)) == 0 && ca.channel > 0);
        struct { NvifIoctl io; NvifSclass sc; NvifOclass list[16]; } sc{};
        sc.io.type = NVIF_SCLASS; sc.io.route = 0xff; sc.io.token = uint64_t(ca.channel); sc.sc.count = 16;
        assert(NvIo(f, NV_NVIF, &sc, sizeof(sc)) == 0 && sc.sc.count == 5);
        auto find = [&](uint8_t type) { uint32_t r = 0; for (auto& o : sc.list) if ((uint32_t(o.oclass) & 0xff) == type && uint32_t(o.oclass) > r) r = uint32_t(o.oclass); return r; };
        assert(find(0xb5) == 0xc5b5 && find(0x2d) == 0x902d && find(0x97) == 0xc597 && find(0x40) == 0xa140 && find(0xc0) == 0xc5c0);
        uint64_t objs[5] = {11, 12, 13, 14, 15}; const uint8_t types[5] = {0xb5, 0x2d, 0x97, 0x40, 0xc0};
        for (int i = 0; i < 5; ++i) {
            struct { NvifIoctl io; NvifNew nw; } nw{};
            nw.io.type = NVIF_NEW; nw.io.route = 0xff; nw.io.token = uint64_t(ca.channel);
            nw.nw.handle = 0xbeef0000u + uint32_t(i); nw.nw.object = objs[i]; nw.nw.oclass = int32_t(find(types[i]));
            assert(NvIo(f, NV_NVIF, &nw, sizeof(nw)) == 0);
            if (i == 2) { assert(NvIo(f, NV_NVIF, &nw, sizeof(nw)) == kEEXIST); }
        }
        { struct { NvifIoctl io; NvifNew nw; } bad{}; bad.io.type = NVIF_NEW; bad.io.route = 0xff; bad.io.token = uint64_t(ca.channel);
          bad.nw.oclass = 0xc397; assert(NvIo(f, NV_NVIF, &bad, sizeof(bad)) == kEINVAL); }   // not offered
        for (int i = 0; i < 5; ++i) { NvifIoctl d{}; d.type = NVIF_DEL; d.object = objs[i]; assert(NvIo(f, NV_NVIF, &d, sizeof(d)) == 0); }
        NvChannelFree fr{ca.channel}; assert(NvIo(f, NV_CHANNEL_FREE, &fr, sizeof(fr)) == 0 && NvIo(f, NV_CHANNEL_FREE, &fr, sizeof(fr)) == kENOENT);
        NvChannelAlloc ce{}; ce.tt_ctxdma_handle = 0x30; assert(NvIo(f, NV_CHANNEL_ALLOC, &ce, sizeof(ce)) == 0);
        NvChannelAlloc vp{}; vp.tt_ctxdma_handle = 0x02; assert(NvIo(f, NV_CHANNEL_ALLOC, &vp, sizeof(vp)) == kEINVAL);
    }
    {   // anything else (GEM, VM_BIND, EXEC) is not there yet; a wrong size is refused
        uint8_t junk[64] = {}; assert(NvIo(f, 0x41, junk, 48) == kENOTTY && NvIo(f, 0x40, junk, 48) == kENOTTY);   // legacy PUSHBUF; GEM_NEW without a backend
        NvGetparam g{GP_PCI_DEVICE, 0}; assert(Ioctl(f, U, Cmd(kDrmCommandBase + NV_GETPARAM, 8), uint64_t(&g)) == kEINVAL);
        static File off; DeviceInfo none; off.Init(&none); assert(Io(off, NR_GET_CAP, g) == kENOTTY);   // unpublished device
    }
    f.Close();
    TestMemory(dev);
    TestIoctlLocks(dev);
    TestScale(dev);
    TestFileFromZeroedMemory(dev);
    TestZcullChannelCapability(dev);
    TestExec(dev);
    TestExecQueueFull(dev);
    TestDeadProducer(dev);
    TestDeadProducerBinds(dev);
    TestExecDump(dev);
    TestPrime(dev);
    TestInvalidateRetirement(dev);
    TestConcurrentVmIsolation(dev);
    TestTopologyDrain(dev, false);
    TestTopologyDrain(dev, true);
    assert(ExecPushLimit(&dev) == 512);
    dev.gart_l2_cache = true;
    assert(ExecPushLimit(&dev) == 509);
    dev.gart_l2_cache = false;
    TestGpuStats(dev);
    std::printf("test_nv_drm_core: OK\n");
    return 0;
}
