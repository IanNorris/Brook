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
#include "nv_gsp/nv_zcull_context.h"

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
void TestZcullBoundChannelLiveness() {
    namespace z = brook::nvgsp::zcull;
    const z::ChannelLiveness healthy{
        .gr_up = true,
        .rm_running = true,
        .not_finalized = true,
        .transport_certain = true,
        .vas_live = true,
        .vas_used = true,
        .vas_not_retained = true,
        .gart_retirement_certain = true,
        .channel_live = true,
        .channel_used = true,
        .owner_matches = true,
        .channel_not_dead = true,
        .stage = z::Stage::Bound,
    };
    RcChannelLifetimes<1> channel;
    assert(channel.Begin(0));
    uint32_t snapshots = 0, failures = 0;
    auto submit = [&](z::Stage prior_stage, const z::ChannelLiveness& state) {
        return z::AdmitSubmission(prior_stage, [&] {
            ++snapshots;
            return state;
        }, [&] {
            ++failures;
            channel.MarkLocalFailure(0);
        });
    };
    assert(healthy.Status() == z::BindingStatus::Bound);
    assert(submit(z::Stage::Bound, healthy));
    assert(snapshots == 1 && failures == 0 && !channel.Dead(0));
    // Every live/owner condition is necessary to report a bound channel.
    // A previously bound submission must fail and mark the channel dead
    // when the condition is lost, including terminal GR stop and retention
    // from a failed sibling creation in its VAS.
    constexpr bool z::ChannelLiveness::*conditions[] = {
        &z::ChannelLiveness::gr_up, &z::ChannelLiveness::rm_running,
        &z::ChannelLiveness::not_finalized, &z::ChannelLiveness::transport_certain,
        &z::ChannelLiveness::vas_live, &z::ChannelLiveness::vas_used,
        &z::ChannelLiveness::vas_not_retained, &z::ChannelLiveness::gart_retirement_certain,
        &z::ChannelLiveness::channel_live, &z::ChannelLiveness::channel_used,
        &z::ChannelLiveness::owner_matches, &z::ChannelLiveness::channel_not_dead,
    };
    for (auto condition : conditions) {
        auto unavailable = healthy;
        unavailable.*condition = false;
        assert(unavailable.Status() == z::BindingStatus::Unavailable);
        assert(channel.Begin(0));
        const uint32_t before = failures;
        assert(!submit(z::Stage::Bound, unavailable));
        assert(channel.Dead(0) && failures == before + 1);
        // The additional gate must never inspect or veto a stock submit.
        assert(channel.Begin(0));
        const uint32_t before_snapshots = snapshots;
        unavailable.stage = z::Stage::Disabled;
        assert(submit(z::Stage::Disabled, unavailable));
        assert(!channel.Dead(0) && failures == before + 1 && snapshots == before_snapshots);
    }
    auto stock = healthy;
    stock.stage = z::Stage::Disabled;
    assert(stock.Status() == z::BindingStatus::Stock);
    assert(channel.Begin(0));
    assert(submit(z::Stage::Disabled, stock) && !channel.Dead(0));
    // If the snapshot of a formerly bound channel ever loses Stage::Bound,
    // it cannot become a successful stock submission under this gate.
    assert(!submit(z::Stage::Bound, stock) && channel.Dead(0));
    // Retention belongs to the VAS, even if the retained context was a
    // different unpublished channel. The remaining bound channel fails
    // closed; the stock path retains its existing admission behavior.
    z::VasLifetime vas;
    vas.Retain();
    auto retained = healthy;
    retained.vas_not_retained = vas.MayCreate();
    assert(channel.Begin(0));
    assert(retained.Status() == z::BindingStatus::Unavailable);
    assert(!submit(z::Stage::Bound, retained) && channel.Dead(0));
    std::printf("test_nv_drm_slots: bound capability and submit liveness passed\n");
}

// Zcull geometry, pre-schedule admission, and checked retirement.  The
// fake only verifies the public control/ownership order; it never uses a GPU.
void TestZcullContextLifetime() {
    namespace z = brook::nvgsp::zcull;
    namespace g = brook::nvgsp::rm570::gr;
    constexpr uint64_t start = 0x8000000123ull, end = 0x8100000000ull;
    constexpr uint32_t bytes = 986112, align = 4096;
    z::Layout layout;
    assert(z::Plan(bytes, align, start, end, layout));
    assert(layout.va == 0x8000001000ull && layout.bytes == 987136 && layout.align == 4096);
    assert(!z::Plan(0, align, start, end, layout));
    assert(!z::Plan(bytes, 3, start, end, layout));
    assert(!z::Plan(bytes, align, start, start + 4096, layout));
    assert(!z::Plan(bytes, align, ~uint64_t{0} - 2, ~uint64_t{0}, layout));

    // Real arena pages are owned by the channel slot and may only be
    // recycled after RM close and the mapping retirement/invalidation.
    for (auto fail : {z::Stage::Disabled, z::Stage::Geometry, z::Stage::ReadMode,
                      z::Stage::Mode, z::Stage::Allocation, z::Stage::Clear, z::Stage::Map,
                      z::Stage::Invalidate, z::Stage::Bind, z::Stage::Readback, z::Stage::Bound}) {
        z::Context context;
        std::vector<char> trace;
        bool bound = false;
        auto query = [&](g::GET_CTXSW_MODES_PARAMS& modes) {
            trace.push_back(bound ? 'r' : 'q');
            modes.zcullMode = bound ? g::ZCULL_MODE_SEPARATE_BUFFER :
                (fail == z::Stage::Mode ? 0 : g::ZCULL_MODE_NO_CTXSW);
            modes.gfxpPreemptMode = bound && fail == z::Stage::Readback ? 2 : 1;
            return fail == z::Stage::ReadMode ? z::QueryResult::Uncertain : z::QueryResult::Ok;
        };
        auto result = z::Prepare(context, fail != z::Stage::Disabled,
            fail == z::Stage::Geometry ? 0 : bytes, align, start, end, query,
            [&](uint64_t size, uint64_t alignment, uint64_t* pa) {
                trace.push_back('a'); assert(size == 987136 && alignment == 4096);
                if (fail == z::Stage::Allocation) return false;
                *pa = 0x1000000;
                return true;
            });
        if (result == z::Admission::Prepared) {
            uint64_t offset = 0;
            unsigned chunks = 0;
            bool lock_held = false;
            const auto clear = z::Clear(context, [&](uint64_t pa, uint64_t count) {
                assert(!lock_held && !context.map_attempted);
                lock_held = true;
                assert(pa == context.pa + offset && count <= z::kClearChunk);
                offset += count; ++chunks;
                lock_held = false;
                return !(fail == z::Stage::Clear && chunks == 2);
            });
            assert(!lock_held);
            if (!clear) {
                assert(fail == z::Stage::Clear && chunks == 2 && context.cleared == z::kClearChunk);
                assert(z::Finish(context, query,
                    [](uint64_t, uint64_t, uint64_t) { assert(false); return false; },
                    [] { assert(false); return false; },
                    [](uint64_t) { assert(false); return z::QueryResult::Uncertain; }) == z::Admission::Failed);
                result = z::Admission::Failed;
            } else {
                assert(offset == layout.bytes && context.cleared == layout.bytes && chunks == 61);
                trace.push_back('z');
                result = z::Finish(context, query,
                    [&](uint64_t va, uint64_t pa, uint64_t size) {
                        trace.push_back('m'); assert(va == 0x8000001000ull && pa == 0x1000000 && size == 987136);
                        return fail != z::Stage::Map;
                    },
                    [&] { trace.push_back('i'); return fail != z::Stage::Invalidate; },
                    [&](uint64_t va) {
                        trace.push_back('b'); assert(va == 0x8000001000ull); bound = true;
                        return fail == z::Stage::Bind ? z::QueryResult::Refused : z::QueryResult::Ok;
                    });
            }
        }
        assert(context.stage == fail);
        if (fail == z::Stage::Bound) {
            assert(result == z::Admission::Bound);
            assert((trace == std::vector<char>{'q','a','z','m','i','b','r'}));
        } else if (fail == z::Stage::Clear) {
            assert(result == z::Admission::Failed && !context.map_attempted && context.bytes);
        } else if (fail == z::Stage::ReadMode) {
            assert(result == z::Admission::Uncertain && !context.map_attempted && !context.bytes);
        } else if (fail >= z::Stage::Map) {
            assert(result == z::Admission::RetryStock && context.map_attempted);
        } else {
            assert(result == z::Admission::Stock && !context.map_attempted);
        }
        if (!context.map_attempted) continue;
        // Every close/retire failure must preserve the context and owner.
        for (unsigned step = 0; step != 3; ++step) {
            auto attempt = context;
            std::vector<char> retirement;
            bool released = false;
            assert(!z::Retire(attempt,
                [&] { retirement.push_back('c'); return step != 0; },
                [&](uint64_t, uint64_t) { retirement.push_back('u'); return step != 1; },
                [&] { retirement.push_back('i'); return step != 2; },
                [&] { released = true; }));
            assert(!released && attempt.map_attempted && attempt.pa == context.pa);
            assert(retirement.size() == step + 1);
        }
        std::vector<char> retirement;
        assert(z::Retire(context,
            [&] { retirement.push_back('c'); return true; },
            [&](uint64_t va, uint64_t count) { retirement.push_back('u'); assert(va == 0x8000001000ull && count == 987136); return true; },
            [&] { retirement.push_back('i'); return true; },
            [&] { retirement.push_back('f'); }));
        assert((retirement == std::vector<char>{'c','u','i','f'}));
        assert(!context.map_attempted && !context.pa && context.stage == z::Stage::Disabled);
    }
}
void TestZcullUncertainAdmission() {
    namespace z = brook::nvgsp::zcull;
    namespace g = brook::nvgsp::rm570::gr;
    using brook::nvgsp::QStatus;
    assert(z::ControlResult(true, QStatus::Ok, 0, 0) == z::QueryResult::Ok);
    assert(z::ControlResult(false, QStatus::Ok, 1, 0) == z::QueryResult::Refused);
    assert(z::ControlResult(false, QStatus::RpcError, 0, 1) == z::QueryResult::Refused);
    for (auto q : {QStatus::Timeout, QStatus::BadElement, QStatus::BadChecksum, QStatus::TooBig})
        assert(z::ControlResult(false, q, 1, 1) == z::QueryResult::Uncertain);
    z::TransportGate transport;
    assert(transport.MayIssue());
    transport.MarkUncertain();
    assert(!transport.MayIssue());
    transport.MarkUncertain();
    assert(!transport.MayIssue());
    z::VasLifetime vas;
    bool closed = false;
    assert(vas.MayCreate() && vas.CloseChecked([&] { closed = true; return true; }) && closed);
    vas.Retain(); closed = false;
    assert(!vas.MayCreate() && !vas.CloseChecked([&] { closed = true; return true; }) && !closed);
    for (auto query : {z::QueryResult::Refused, z::QueryResult::Uncertain}) {
        z::Context context;
        const auto result = z::Prepare(context, true, 986112, 4096, 0, 1ull << 32,
            [&](g::GET_CTXSW_MODES_PARAMS&) { return query; },
            [](uint64_t, uint64_t, uint64_t*) { assert(false); return false; });
        assert(result == (query == z::QueryResult::Refused ? z::Admission::Stock : z::Admission::Uncertain));
        assert(!context.bytes && !context.map_attempted && context.stage == z::Stage::ReadMode);
    }
    for (bool bind_uncertain : {true, false}) {
        z::Context context;
        assert(z::Prepare(context, true, 986112, 4096, 0, 1ull << 32,
            [](g::GET_CTXSW_MODES_PARAMS& modes) {
                modes.zcullMode = g::ZCULL_MODE_NO_CTXSW;
                return z::QueryResult::Ok;
            },
            [](uint64_t, uint64_t, uint64_t* pa) { *pa = 4096; return true; }) == z::Admission::Prepared);
        assert(z::Clear(context, [](uint64_t, uint64_t) { return true; }));
        assert(z::Finish(context,
            [&](g::GET_CTXSW_MODES_PARAMS&) {
                assert(!bind_uncertain);
                return z::QueryResult::Uncertain;
            },
            [](uint64_t, uint64_t, uint64_t) { return true; },
            [] { return true; },
            [&](uint64_t) { return bind_uncertain ? z::QueryResult::Uncertain : z::QueryResult::Ok; })
            == z::Admission::Uncertain);
        assert(context.map_attempted && context.bytes && context.cleared == context.bytes);
    }
}

void TestZcullPartialClearRetirement() {
    namespace z = brook::nvgsp::zcull;
    namespace g = brook::nvgsp::rm570::gr;
    z::Context context;
    z::Owners owners;
    SlotTable<1> slots;
    uint32_t slot = 0;
    assert(slots.Reserve(&slot));
    assert(z::Prepare(context, true, 986112, 4096, 0, 1ull << 32,
        [](g::GET_CTXSW_MODES_PARAMS& modes) {
            modes.zcullMode = g::ZCULL_MODE_NO_CTXSW;
            return z::QueryResult::Ok;
        },
        [&](uint64_t, uint64_t, uint64_t* pa) { *pa = 4096; owners.Acquire(); return true; })
        == z::Admission::Prepared);
    unsigned chunks = 0;
    assert(!z::Clear(context, [&](uint64_t, uint64_t) {
        assert(owners.Count() == 1 && slots.Reserved(slot) && !context.map_attempted);
        return ++chunks < 3;
    }));
    assert(context.cleared == 2 * z::kClearChunk);
    assert(!z::Retire(context, [] { return false; },
        [](uint64_t, uint64_t) { assert(false); return false; },
        [] { assert(false); return false; }, [&] { assert(false); }));
    assert(owners.Count() == 1 && slots.Reserved(slot) && !owners.MayReset(false));
    assert(z::Retire(context, [] { return true; },
        [](uint64_t, uint64_t) { assert(false); return false; },
        [] { assert(false); return false; }, [&] { owners.Retired(); }));
    slots.Release(slot);
    assert(owners.MayReset(false) && slots.Reserve(&slot));
}
void TestZcullOwnedPages() {
    namespace z = brook::nvgsp::zcull;
    namespace g = brook::nvgsp::rm570::gr;
    using brook::nvgsp::VramArena;
    using brook::nvgsp::VramArenaHooks;
    constexpr uint64_t base = 0x2000000, page = 4096, limit = base + 1024 * page;
    z::Owners lifetime;
    assert(lifetime.MayReset(false) && lifetime.MayReset(true));
    PageOwners<1024> owners;
    owners.Init(base);
    struct State { PageOwners<1024>* owners; uint8_t owner; } state{&owners, 70};
    const VramArenaHooks hooks{&state,
        [](void* c, uint64_t bytes, uint64_t align, uint64_t* out) {
            return static_cast<State*>(c)->owners->Take(bytes, align, out);
        },
        [](void* c, bool, uint64_t address, uint64_t bytes) {
            auto& s = *static_cast<State*>(c);
            s.owners->Note(s.owner, address, bytes);
        }};
    VramArena arena; arena.lo = arena.next = base; arena.hi = limit; arena.hooks = &hooks;
    SlotTable<2> slots;
    uint32_t slot = 0;
    assert(slots.Reserve(&slot) && slot == 0);
    auto admit = [&](z::Context& context) {
        bool bound = false;
        auto query = [&](g::GET_CTXSW_MODES_PARAMS& modes) {
            modes.zcullMode = bound ? g::ZCULL_MODE_SEPARATE_BUFFER : g::ZCULL_MODE_NO_CTXSW;
            return z::QueryResult::Ok;
        };
        assert(z::Prepare(context, true, 986112, 4096, 0x8000000000ull, 0x8100000000ull, query,
            [&](uint64_t bytes, uint64_t align, uint64_t* a) {
                if (!arena.alloc(bytes, align, a)) return false;
                lifetime.Acquire(); return true;
            }) == z::Admission::Prepared);
        assert(z::Clear(context, [&](uint64_t pa, uint64_t bytes) {
            assert(!lifetime.MayReset(false) && slots.Reserved(uint32_t(state.owner - 70)) && !context.map_attempted);
            for (uint64_t off = 0; off < bytes; off += z::kPage) {
                uint32_t index = 0;
                assert(owners.Index(pa + off, &index) && owners.own[index] == state.owner);
            }
            return true;
        }));
        return z::Finish(context, query,
            [](uint64_t, uint64_t, uint64_t) { return true; },
            [] { return true; },
            [&](uint64_t) { bound = true; return z::QueryResult::Ok; });
    };
    z::Context first;
    assert(admit(first) == z::Admission::Bound);
    slots.Publish(slot);
    const uint64_t first_pa = first.pa;
    assert(owners.Count(70) == 241 && lifetime.Count() == 1);
    assert(!lifetime.MayReset(false) && lifetime.MayReset(true));
    // Idle or fault has no release authority. A failed checked close or
    // failed invalidate may not recycle either the slot or its owner.
    assert(!z::Retire(first, [] { return false; },
        [](uint64_t, uint64_t) { assert(false); return true; },
        [] { assert(false); return true; },
        [&] { assert(false); }));
    assert(slots.Live(0) && owners.Count(70) == 241 && lifetime.Count() == 1);
    assert(!lifetime.MayReset(false));
    uint32_t second_slot = 0;
    assert(slots.Reserve(&second_slot) && second_slot == 1);
    state.owner = 71;
    z::Context second;
    assert(admit(second) == z::Admission::Bound && second.pa != first_pa);
    slots.Publish(second_slot);
    const uint64_t released_pa = second.pa;
    assert(z::Retire(second, [] { return true; }, [](uint64_t, uint64_t) { return true; },
        [] { return true; }, [&] { assert(owners.Release(71) == 241); lifetime.Retired(); }));
    assert(lifetime.Count() == 1 && !lifetime.MayReset(false));
    slots.Release(second_slot);
    // Only the checked-retired slot/backing is reusable. The first owner's
    // pages have never received an acknowledged retirement.
    assert(slots.Reserve(&second_slot) && second_slot == 1);
    z::Context third;
    assert(admit(third) == z::Admission::Bound && third.pa == released_pa && third.pa != first_pa);
    assert(owners.Count(70) == 241 && owners.Count(71) == 241 && lifetime.Count() == 2);
    assert(!lifetime.MayReset(false) && lifetime.MayReset(true));
    z::Owners cleared;
    cleared.Acquire();
    assert(!cleared.MayReset(false));
    cleared.Retired();
    assert(cleared.MayReset(false));
}
}  // namespace

int main() {
    TestExhaustion();
    TestPageOwners();
    TestArenaHooks();
    TestStaleClientRecovery();
    TestConcurrentCreates();
    TestDeferredRcRetirement();
    TestZcullBoundChannelLiveness();
    TestZcullContextLifetime();
    TestZcullUncertainAdmission();
    TestZcullPartialClearRetirement();
    TestZcullOwnedPages();
    std::printf("test_nv_drm_slots: all passed\n");
    return 0;
}
