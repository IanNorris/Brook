#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <thread>
#include "nv_drm_core.h"

extern "C" void* kmalloc(uint64_t bytes) { return std::malloc(bytes); }
extern "C" void kfree(void* p) { std::free(p); }
namespace brook {
void KMutexInit(KMutex* m) { *m = {}; }
void KMutexLock(KMutex* m) {
    uint32_t expected = 0;
    while (!__atomic_compare_exchange_n(&m->locked, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        expected = 0;
        std::this_thread::yield();
    }
}
void KMutexUnlock(KMutex* m) { __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE); }
}
using namespace brook;
using namespace brook::nvdrm;

struct Fake {
    std::map<uint64_t, uint64_t> vram, gart;
    uint64_t next = 0x200000, used = 0, gart_used = 0;
    uint32_t vas = 0;
    bool full = false, sys_full = false, fail_destroy = false, unknown = false;
};
static bool fail_write = false;
static const UserAccess access{nullptr,
    [](void*, void* to, uint64_t from, uint64_t n) { memcpy(to, reinterpret_cast<void*>(from), n); return true; },
    [](void*, uint64_t to, const void* from, uint64_t n) { if (fail_write) return false; memcpy(reinterpret_cast<void*>(to), from, n); return true; },
    [](void*) -> uint64_t { return 1; }, [](void*) { return true; }};
static uint64_t Command(uint32_t nr, uint32_t size) { return (3ull << 30) | (uint64_t(size) << 16) | ('d' << 8) | nr; }
template<class T> static int64_t Io(File& f, uint32_t nr, T& value) {
    return Ioctl(f, access, Command(nr, sizeof(value)), uint64_t(&value));
}
static int64_t Query(File& f, uint64_t key, uint64_t* value) {
    NvGetparam query{key, 0xabcdef};
    const int64_t result = Io(f, kDrmCommandBase + NV_GETPARAM, query);
    *value = query.value;
    return result;
}
static int64_t New(File& f, GemNew& n, uint32_t domain, uint64_t bytes = 4096) {
    n = {}; n.info.size = bytes; n.info.domain = domain;
    return Io(f, kDrmCommandBase + NV_GEM_NEW, n);
}
static int64_t BindOne(File& f, uint32_t handle, bool unmap) {
    BindOp op{unmap ? VM_BIND_OP_UNMAP : VM_BIND_OP_MAP, 0, handle, 0, 0x200000, 0, 4096};
    VmBind bind{}; bind.op_count = 1; bind.op_ptr = uint64_t(&op);
    return Io(f, kDrmCommandBase + NV_VM_BIND, bind);
}
int main() {
    Fake fake;
    Backend be{}; be.ctx = &fake;
    be.vram_alloc = [](void* ctx, uint64_t bytes, uint64_t, uint64_t* pa) {
        auto& f = *static_cast<Fake*>(ctx); if (f.full) return false;
        const uint64_t resident = (bytes + 65535) & ~65535ull;
        *pa = f.next; f.next += resident; f.vram[*pa] = resident; f.used += resident; return true;
    };
    be.vram_free = [](void* ctx, uint64_t pa, uint64_t) {
        auto& f = *static_cast<Fake*>(ctx); f.used -= f.vram.at(pa); f.vram.erase(pa);
    };
    be.sys_alloc = [](void* ctx, uint64_t bytes, uint64_t* cookie) {
        auto& f = *static_cast<Fake*>(ctx); if (f.sys_full) return false;
        *cookie = f.next; f.next += bytes; f.gart[*cookie] = bytes; f.gart_used += bytes; return true;
    };
    be.sys_free = [](void* ctx, uint64_t cookie) {
        auto& f = *static_cast<Fake*>(ctx); f.gart_used -= f.gart.at(cookie); f.gart.erase(cookie);
    };
    be.vas_create = [](void* ctx, uint64_t, uint64_t, uint32_t* vas) { *vas = ++static_cast<Fake*>(ctx)->vas; return true; };
    be.vas_destroy = [](void* ctx, uint32_t) { return !static_cast<Fake*>(ctx)->fail_destroy; };
    be.vas_map = [](void*, uint32_t, uint64_t, Aper, uint64_t, uint64_t, uint64_t, uint8_t) { return true; };
    be.vas_unmap = [](void*, uint32_t, uint64_t, uint64_t, bool) { return true; };
    be.vas_flush = [](void*, uint32_t) { return true; };
    be.memory_stats = [](void* ctx, MemoryStats* out) {
        auto& f = *static_cast<Fake*>(ctx); if (f.unknown) return false;
        *out = {}; out->physical_bytes = 8ull << 30; out->user_bytes = out->allocatable_bytes = 8 << 20;
        out->used_bytes = f.used; out->free_bytes = out->allocatable_bytes - f.used;
        out->visible_bytes = 1 << 20; out->visible_free_bytes = 32768; out->gart_bytes = f.gart_used;
        return true;
    };
    DeviceInfo dev{}; dev.valid = true; dev.vram_bytes = 8ull << 30; dev.vram_user = 8 << 20;
    auto make_file = [&](uint32_t pid) {
        auto f = std::make_unique<File>(); f->Init(&dev, &be); f->memory_owner = MemoryOwnerCreate(pid); assert(f->memory_owner);
        NvVmInit vm{0xff00000000ull, (1ull << 40) - 0xff00000000ull};
        assert(Io(*f, kDrmCommandBase + NV_VM_INIT, vm) == 0); return f;
    };
    auto first = make_file(41);
    MemoryOwner* owner = first->memory_owner; MemoryOwnerRef(owner); // observer, survives File::Close
    uint64_t value = 0;
    assert(Query(*first, GP_VRAM_USED, &value) == 0 && value == 0); // truthful empty heap
    assert(Query(*first, GP_BROOK_VISIBLE_FREE, &value) == 0 && value == 32768);
    assert(Query(*first, GP_FB_SIZE, &value) == 0 && value == dev.vram_bytes);
    fake.unknown = true;
    assert(Query(*first, GP_VRAM_USED, &value) == kENOTTY && value == 0xabcdef);
    fake.unknown = false;
    const auto callback = be.memory_stats; be.memory_stats = nullptr;
    assert(Query(*first, GP_BROOK_VISIBLE_FREE, &value) == kENOTTY); be.memory_stats = callback;
    GemNew n{};
    assert(New(*first, n, GEM_DOMAIN_VRAM) == 0);
    assert(Query(*first, GP_VRAM_USED, &value) == 0 && value == 65536);
    assert(ReadMemoryOwner(owner).vram_bytes == 4096); // BO charge vs allocator granule
    assert(BindOne(*first, n.info.handle, false) == 0);
    GemClose close{n.info.handle, 0}; assert(Io(*first, NR_GEM_CLOSE, close) == 0);
    assert(ReadMemoryOwner(owner).vram_bytes == 4096 && fake.used == 65536);
    assert(BindOne(*first, 0, true) == 0);
    assert(ReadMemoryOwner(owner).vram_bytes == 0 && fake.used == 0);

    fake.full = true;
    assert(New(*first, n, GEM_DOMAIN_VRAM, 8192) == kENOMEM);
    auto counters = ReadMemoryOwner(owner);
    assert(counters.allocation_failures == 1 && counters.failed_bytes == 8192 && counters.last_failed_domain == GEM_DOMAIN_VRAM);
    assert(New(*first, n, GEM_DOMAIN_VRAM | GEM_DOMAIN_GART) == 0 && n.info.domain == GEM_DOMAIN_GART);
    assert(ReadMemoryOwner(owner).vram_fallbacks == 1 && ReadMemoryOwner(owner).gart_bytes == 4096);
    close = {n.info.handle, 0}; assert(Io(*first, NR_GEM_CLOSE, close) == 0);
    fake.full = false;
    fail_write = true;
    assert(New(*first, n, GEM_DOMAIN_VRAM) == kEFAULT);
    fail_write = false;
    assert(fake.used == 0 && ReadMemoryOwner(owner).vram_bytes == 0);

    // Export transfers one original charge. Repeat import aliases do not add charges.
    assert(New(*first, n, GEM_DOMAIN_VRAM) == 0);
    Shared* shared = nullptr; assert(PrimeExport(*first, n.info.handle, &shared) == 0);
    auto second = make_file(42);
    uint32_t imported = 0, again = 0;
    assert(PrimeImport(*second, shared, &imported) == 0 && PrimeImport(*second, shared, &again) == 0 && again == imported);
    assert(ReadMemoryOwner(second->memory_owner).vram_bytes == 0);
    first->Close();
    counters = ReadMemoryOwner(owner);
    assert(counters.closed && counters.vram_bytes == 4096 && fake.used == 65536);
    second->Close();
    assert(ReadMemoryOwner(owner).vram_bytes == 4096 && fake.used == 65536);
    SharedUnref(shared);
    assert(ReadMemoryOwner(owner).vram_bytes == 0 && fake.used == 0);
    MemoryOwnerUnref(owner);

    // Failed checked teardown must retain the accounting owner and all bytes.
    auto failed = make_file(43);
    owner = failed->memory_owner; MemoryOwnerRef(owner);
    assert(New(*failed, n, GEM_DOMAIN_VRAM) == 0);
    const Bo held = *FindBo(*failed, n.info.handle);
    fake.fail_destroy = true; failed->Close(); fake.fail_destroy = false;
    counters = ReadMemoryOwner(owner);
    assert(counters.closed && counters.vram_bytes == 4096 && counters.quarantined_bytes == 4096 && fake.used == 65536);
    // Host teardown only. Production deliberately keeps this uncertain charge.
    be.vram_free(be.ctx, held.backing, held.size); MemoryOwnerRelease(owner, true, held.size); MemoryOwnerUnref(owner);

    // A failed importing VAS pins the original owner, not the importing PID.
    auto exporter = make_file(44), importer = make_file(45);
    owner = exporter->memory_owner; MemoryOwnerRef(owner);
    assert(New(*exporter, n, GEM_DOMAIN_VRAM) == 0);
    assert(PrimeExport(*exporter, n.info.handle, &shared) == 0);
    assert(PrimeImport(*importer, shared, &imported) == 0);
    fake.fail_destroy = true; importer->Close(); fake.fail_destroy = false;
    SharedMarkQuarantined(shared); // multiple aliases must not double count
    exporter->Close();
    assert(ReadMemoryOwner(owner).quarantined_bytes == 4096 && ReadMemoryOwner(owner).vram_bytes == 4096);
    SharedUnref(shared); // fd
    assert(fake.used == 65536);
    SharedUnref(shared); // host-only disposal of quarantined importer reference
    MemoryOwnerUnref(owner);
    assert(fake.used == 0 && fake.gart_used == 0 && fake.vram.empty() && fake.gart.empty());
    assert(__atomic_load_n(&g_memory_allocation_failures, __ATOMIC_RELAXED) == 1); // owner already gone
    owner = MemoryOwnerCreate(46); assert(owner);
    auto race = [&](bool vram) {
        for (unsigned i = 0; i != 2000; ++i) {
            MemoryOwnerCharge(owner, vram, 4096);
            const auto snapshot = ReadMemoryOwner(owner);
            assert(snapshot.vram_bytes <= 4096 && snapshot.gart_bytes <= 4096);
            assert(snapshot.peak_bytes >= 4096);
            MemoryOwnerRelease(owner, vram, 4096);
        }
    };
    std::thread vram_thread(race, true), gart_thread(race, false);
    vram_thread.join(); gart_thread.join();
    assert(ReadMemoryOwner(owner).vram_bytes == 0 && ReadMemoryOwner(owner).gart_bytes == 0);
    assert(__atomic_load_n(&owner->refs, __ATOMIC_RELAXED) == 1);
    MemoryOwnerClose(owner);
    puts("NV_MEMORY_ACCOUNTING_PASS zero_budget private_bar granules mapped_lifetime prime_owner orphan quarantine rollback failure spill");
}
