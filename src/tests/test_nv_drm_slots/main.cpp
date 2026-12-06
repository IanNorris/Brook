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
#include "nv_vram_recycle.h"
#include "nv_gsp/nv_gsp_m2.h"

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

void TestDeferredRcRetirement() {
    SlotTable<2> slots;
    RcChannelLifetimes<2> retirement;
    constexpr uint32_t firstChid = 8, gr = 1, grCopy = 10, otherCopy = 11;
    uint32_t victim, peer;
    assert(slots.Reserve(&victim) && victim == 0 && retirement.Begin(victim));
    assert(slots.Reserve(&peer) && peer == 1 && retirement.Begin(peer));
    slots.Publish(victim);
    slots.Publish(peer);

    // Same wire shape passed by RuntimeEvent and copied by the drainer.
    uint32_t rc[12]{};
    const auto capture = [&](uint32_t engine, uint32_t chid, uint32_t gfid = 0,
                             uint32_t len = 48, uint32_t grCe = 10) {
        rc[0] = engine;
        rc[1] = chid;
        rc[2] = gfid;
        return retirement.CaptureRmRc(reinterpret_cast<const uint8_t*>(rc), len, firstChid, grCe);
    };
    assert(!retirement.Apply(capture(gr, firstChid)));     // live, but not scheduled
    retirement.ArmForSchedule(victim);
    retirement.ArmForSchedule(peer);
    assert(!retirement.Apply(capture(gr, firstChid, 1)));  // wrong GFID
    assert(!retirement.Apply(capture(gr, firstChid, 0, 47))); // truncated
    assert(!retirement.Apply(capture(otherCopy, firstChid))); // same numeric CHID, foreign engine
    assert(!retirement.Apply(capture(grCopy, firstChid, 0, sizeof(rc), 0))); // no GRCE proof
    assert(!retirement.Apply(capture(gr, firstChid - 1)));
    assert(!retirement.Apply(capture(gr, firstChid + 2)));
    assert(!retirement.Dead(victim) && !retirement.Dead(peer));

    auto pending = capture(gr, firstChid);
    assert(retirement.Apply(pending) && retirement.Apply(pending));
    assert(retirement.Dead(victim) && !retirement.Dead(peer));
    retirement.End(victim);
    assert(!retirement.Apply(pending));   // closing invalidates the old ticket
    slots.Release(victim);
    uint32_t replacement;
    assert(slots.Reserve(&replacement) && replacement == victim && retirement.Begin(replacement));
    slots.Publish(replacement);
    retirement.ArmForSchedule(replacement);
    assert(!retirement.Apply(pending));   // event drained under the old owner
    assert(!retirement.Dead(replacement) && !retirement.Dead(peer));
    assert(retirement.Apply(capture(grCopy, firstChid))); // copy engine on verified GR runlist
    assert(retirement.Dead(replacement) && !retirement.Dead(peer));

    const auto reopen = [&] {
        retirement.End(replacement);
        slots.Release(replacement);
        assert(slots.Reserve(&replacement) && replacement == victim && retirement.Begin(replacement));
        slots.Publish(replacement);
    };
    reopen();
    retirement.ArmForSchedule(replacement);
    auto delayed = capture(gr, firstChid); // not a duplicate of an already applied fault
    std::atomic<bool> reused{false};
    std::thread drainer([&] {
        while (!reused.load(std::memory_order_acquire)) std::this_thread::yield();
        assert(!retirement.Apply(delayed));
    });
    reopen();
    retirement.ArmForSchedule(replacement);
    reused.store(true, std::memory_order_release);
    drainer.join();
    assert(!retirement.Dead(replacement) && !retirement.Dead(peer));

    reopen();
    retirement.MarkLocalFailure(replacement);  // scheduling RPC can fail before arm
    assert(retirement.Dead(replacement) && !retirement.Apply(capture(gr, firstChid)));
    assert(!retirement.Dead(peer));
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

// GR arena reuse: tables/objects of a released owner are handed out again before the bump
// pointer moves, with alignment, and other owners' pages are never taken.
void TestPageOwners() {
    static PageOwners<256> o;   // 1 MiB arena
    const uint64_t lo = 0x110000000ull, P = 0x1000;
    o.Init(lo);
    uint64_t a = 0;
    assert(!o.Take(P, P, &a));                       // nothing free yet
    o.Note(1, lo, 8 * P);                            // VAS 1: 8 table pages
    o.Note(33, lo + 8 * P, 0x130000);                // channel: a 1.2 MiB context buffer (304 pages)... clipped to the arena
    o.Note(0, lo + 100 * P, P);                      // untracked (golden)
    assert(o.Count(1) == 8 && o.Release(2) == 0 && o.free_pages == 0);
    assert(o.Release(1) == 8 && o.free_pages == 8);
    assert(o.Take(P, P, &a) && a == lo && o.free_pages == 7);
    o.Note(2, a, P);
    assert(!o.Take(8 * P, P, &a));                   // only 7 left
    assert(o.Take(2 * P, 2 * P, &a) && a == lo + 2 * P);   // aligned run skips page 1
    assert(o.Take(P, P, &a) && a == lo + P);         // the skipped page is still usable
    assert(o.Count(2) == 1 && o.Release(2) == 1);
    assert(o.Take(P, 0x10000, &a) && a == lo);      // 64 KiB alignment: lo (free again) qualifies
    o.Release(33);
    uint64_t b = 0;
    assert(o.Take(0x10000, 0x10000, &b) && b == lo + 0x10000);   // first aligned run of 16 free pages
}

// VramArena with the hooks: reuse first, then bump; notes carry the pt flag.
void TestArenaHooks() {
    static PageOwners<64> o;
    o.Init(0x1000000);
    static uint8_t pt_owner = 1, obj_owner = 40;
    static PageOwners<64>* po = &o;
    const brook::nvgsp::VramArenaHooks hooks{nullptr,
        [](void*, uint64_t bytes, uint64_t align, uint64_t* out) { return po->Take(bytes, align, out); },
        [](void*, bool pt, uint64_t a, uint64_t bytes) { po->Note(pt ? pt_owner : obj_owner, a, bytes); }};
    brook::nvgsp::VramArena ar; ar.lo = ar.next = 0x1000000; ar.hi = 0x1000000 + 64 * 0x1000; ar.hooks = &hooks;
    uint64_t a, b, c;
    assert(ar.alloc(0x1000, 0x1000, &a, true) && a == 0x1000000 && o.Count(1) == 1);
    assert(ar.alloc(0x2000, 0x1000, &b) && b == 0x1001000 && o.Count(40) == 2);
    assert(o.Release(40) == 2);
    assert(ar.alloc(0x1000, 0x1000, &c, true) && c == 0x1001000 && ar.next == 0x1003000);   // reused, no bump
    pt_owner = 2;
    for (int i = 0; i < 62; ++i) assert(ar.alloc(0x1000, 0x1000, &c, true));   // the one free page, then 61 bumped
    assert(!ar.alloc(0x1000, 0x1000, &c, true));   // full
    assert(o.Release(2) == 62 && ar.alloc(0x1000, 0x1000, &c, true));
}
}  // namespace

int main() {
    TestExhaustion();
    TestPageOwners();
    TestArenaHooks();
    TestStaleClientRecovery();
    TestConcurrentCreates();
    TestDeferredRcRetirement();
    std::printf("test_nv_drm_slots: all passed\n");
    return 0;
}
