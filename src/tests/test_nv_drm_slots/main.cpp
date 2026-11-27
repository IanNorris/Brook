// renderD130 backend slots (nv_drm_slots.h): concurrent VAS creates from several "processes"
// against a fake RM that, like GSP-RM, refuses a client handle that already exists
// (NV_ERR_INSERT_DUPLICATE_NAME), and recovery of a slot whose client outlived it.
#include <cassert>
#include <cstdio>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include "nv_drm_slots.h"

using namespace brook::nvdrm;

namespace {
constexpr uint32_t kSlots = 16, kBase = 0xc1d20000;

struct FakeRm {
    std::mutex m;
    std::set<uint32_t> clients;
    uint32_t status = 0;   // last failure (per call in this fake: callers hold their own copy)
    bool AllocClient(uint32_t h, uint32_t* st) {
        std::lock_guard<std::mutex> g(m);
        if (!clients.insert(h).second) { *st = kRmErrInsertDuplicateName; return false; }
        *st = 0; return true;
    }
    bool FreeClient(uint32_t h) { std::lock_guard<std::mutex> g(m); return clients.erase(h) == 1; }
    size_t Count() { std::lock_guard<std::mutex> g(m); return clients.size(); }
};

struct Vas { bool used = false; uint32_t base = 0, nlive = 0; };

struct Backend {
    FakeRm rm;
    SlotTable<kSlots> slots;
    Vas vas[kSlots];
    std::atomic<uint32_t> recovered{0}, failed{0};
    // nv_gsp_live.cpp NvdVasCreate, with the RM calls replaced by the fake
    bool Create(uint32_t* out) {
        uint32_t i = 0;
        if (!slots.Reserve(&i)) return false;
        Vas& v = vas[i];
        assert(!v.used);   // a free slot is never live
        v = Vas{}; v.base = kBase + i * 0x400;
        uint32_t st = 0; bool rec = false;
        const bool ok = OpenRecoveringStaleClient(
            [&] { if (!rm.AllocClient(v.base, &st)) return false; v.nlive = 1; std::this_thread::yield(); return true; },
            [&] { return v.nlive == 0 && st == kRmErrInsertDuplicateName; },
            [&] { if (v.nlive) { rm.FreeClient(v.base); v.nlive = 0; } },
            [&] { return rm.FreeClient(v.base); }, &rec);
        if (rec) ++recovered;
        if (!ok) { ++failed; slots.Release(i); return false; }
        v.used = true; slots.Publish(i); *out = i;
        return true;
    }
    void Destroy(uint32_t i) {
        assert(slots.Live(i) && vas[i].used);
        assert(vas[i].nlive == 1);   // the creator's objects were not wiped by another create
        assert(rm.FreeClient(vas[i].base));
        vas[i].used = false; vas[i].nlive = 0;
        slots.Release(i);
    }
};

void TestConcurrentCreates() {
    Backend b;
    constexpr int kThreads = 8, kRounds = 4000;
    std::vector<std::thread> t;
    for (int k = 0; k < kThreads; ++k)
        t.emplace_back([&] {
            for (int r = 0; r < kRounds; ++r) {
                uint32_t a = 0, c = 0;
                const bool ga = b.Create(&a);   // two VAS at once per "process" (NVK device + probe)
                const bool gc = b.Create(&c);
                assert(ga && gc && a != c);
                b.Destroy(c); b.Destroy(a);
            }
        });
    for (auto& x : t) x.join();
    assert(b.failed == 0);
    assert(b.recovered == 0);   // no duplicate client ever reached RM
    assert(b.rm.Count() == 0);  // every client freed
    for (uint32_t i = 0; i < kSlots; ++i) assert(!b.slots.Live(i) && b.slots.state[i] == SlotTable<kSlots>::kFree);
    std::printf("concurrent creates: %d x %d x 2, no duplicates, no leaks\n", kThreads, kRounds);
}

void TestExhaustion() {
    Backend b;
    uint32_t ids[kSlots];
    for (uint32_t i = 0; i < kSlots; ++i) assert(b.Create(&ids[i]));
    uint32_t extra = 0;
    assert(!b.Create(&extra));   // full: refused, nothing reset
    for (uint32_t i = 0; i < kSlots; ++i) assert(b.vas[ids[i]].nlive == 1);
    b.Destroy(ids[3]);
    assert(b.Create(&extra) && extra == ids[3]);
    for (uint32_t i = 0; i < kSlots; ++i) b.Destroy(ids[i]);
    assert(b.rm.Count() == 0);
}

void TestStaleClientRecovery() {
    Backend b;
    // A previous boot-lifetime leak: slot 0's and slot 1's client handles still exist in RM.
    uint32_t st = 0;
    assert(b.rm.AllocClient(kBase, &st) && b.rm.AllocClient(kBase + 0x400, &st));
    uint32_t a = 0, c = 0;
    assert(b.Create(&a) && a == 0 && b.recovered == 1);
    assert(b.Create(&c) && c == 1 && b.recovered == 2);
    assert(b.rm.Count() == 2);
    b.Destroy(a); b.Destroy(c);
    assert(b.rm.Count() == 0);

    // A non-duplicate failure is not retried and releases the slot.
    bool opened = false, freed = false; int opens = 0;
    const bool ok = OpenRecoveringStaleClient([&] { ++opens; return false; }, [&] { return false; }, [&] {},
                                              [&] { freed = true; return true; });
    assert(!ok && opens == 1 && !freed && !opened);
    // A stale client that can't be freed is not retried.
    opens = 0;
    assert(!OpenRecoveringStaleClient([&] { ++opens; return false; }, [&] { return true; }, [&] {},
                                      [&] { return false; }));
    assert(opens == 1);
    std::printf("stale client recovery: ok\n");
}
}  // namespace

int main() {
    TestExhaustion();
    TestStaleClientRecovery();
    TestConcurrentCreates();
    std::printf("test_nv_drm_slots: all passed\n");
    return 0;
}
