// nv-drm GPU statistics (nv_gpu_stats.h): interval sums, the per-channel union of in-flight
// intervals, global any/contended time, histogram buckets, reset and the off state, with a
// hand-moved clock.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nv_gpu_stats.h"

using namespace brook::nvgpustats;

static uint64_t g_now = 0;
static uint32_t g_locks = 0, g_depth = 0;
static const Hooks kHooks{
    [] { return g_now; },
    [] { assert(g_depth == 0); ++g_depth; ++g_locks; return uint64_t(0x5a); },
    [](uint64_t flags) { assert(flags == 0x5a && g_depth == 1); --g_depth; }};

struct Job { uint32_t chan; uint64_t queued, submitted; };
static Stats S;
static Job Queue(uint32_t chan) { return Job{chan, S.Enabled() ? S.Queued() : 0, 0}; }
static void Submit(Job& j) { j.submitted = S.Submit(j.chan, j.queued); }
static void Complete(const Job& j) { S.Complete(j.chan, j.queued, j.submitted); }
static Snapshot Sample() { static Snapshot s; S.Sample(&s); return s; }

static void TestBuckets() {
    assert(HistBucket(0) == 0 && HistBucket(249) == 0 && HistBucket(250) == 1 && HistBucket(499) == 1);
    assert(HistBucket(500) == 2 && HistBucket(999) == 2 && HistBucket(1000) == 3 && HistBucket(1999) == 3);
    assert(HistBucket(2000) == 4 && HistBucket(4000) == 5 && HistBucket(8000) == 6 && HistBucket(16000) == 7);
    assert(HistBucket(32000) == 8 && HistBucket(63999) == 8 && HistBucket(64000) == 9 && HistBucket(~0ull) == 9);
    assert(HistUpperUs(0) == 250 && HistUpperUs(8) == 64000);
    assert(Permille(0, 0) == 0 && Permille(1, 4) == 250 && Permille(5, 4) == 1000 && Permille(4, 4) == 1000);
}

// Off: nothing is stamped, nothing is counted and the lock is never taken by the job path.
static void TestOff() {
    g_now = 1000;
    assert(!S.Enabled());
    const uint32_t locks = g_locks;
    Job j = Queue(1); assert(j.queued == 0);
    g_now += 100; Submit(j); assert(j.submitted == 0);
    g_now += 100; Complete(j);
    assert(g_locks == locks);
    const Snapshot s = Sample();
    assert(!s.enabled && s.window_us == 0 && s.any_active_us == 0 && s.contended_us == 0 && s.active_chans == 0);
    for (const auto& c : s.chan) assert(!c.jobs && !c.in_flight && !c.peak && !c.active_us && !c.queue.sum);
}

static void TestSequential() {
    g_now = 10000; S.SetEnabled(true);
    // job 1: queue 300, gpu 700; job 2: queue 0, gpu 3000; idle gaps between
    Job a = Queue(1); g_now += 300; Submit(a); g_now += 700; Complete(a);
    g_now += 1000;
    Job b = Queue(1); Submit(b); g_now += 3000; Complete(b);
    g_now += 5000;
    const Snapshot s = Sample();
    const ChanStats& c = s.chan[1];
    assert(s.enabled && s.window_us == 10000);
    assert(c.jobs == 2 && c.in_flight == 0 && c.peak == 1);
    assert(c.queue.sum == 300 && c.queue.max == 300 && c.queue.Avg(c.jobs) == 150);
    assert(c.gpu.sum == 3700 && c.gpu.max == 3000 && c.gpu.Avg(c.jobs) == 1850);
    assert(c.total.sum == 4000 && c.total.max == 3000);
    assert(c.hist[HistBucket(700)] == 1 && c.hist[HistBucket(3000)] == 1);
    uint64_t n = 0; for (uint64_t h : c.hist) n += h;
    assert(n == 2);
    assert(c.active_us == 3700 && Permille(c.active_us, s.window_us) == 370);
    assert(s.any_active_us == 3700 && s.contended_us == 0 && s.active_chans == 0);
    assert(s.chan[0].jobs == 0 && s.chan[2].jobs == 0);
}

// Two jobs of one channel in flight together: active time is the union, the gpu sum is not.
static void TestOverlapOneChannel() {
    g_now = 50000; S.Reset();
    Job a = Queue(3), b = Queue(3);
    Submit(a);                    // 50000
    g_now += 1000; Submit(b);     // 51000 (queued 1000)
    g_now += 2000; Complete(a);   // 53000: a gpu 3000
    g_now += 4000; Complete(b);   // 57000: b gpu 6000
    g_now += 3000;                // window 10000
    const Snapshot s = Sample();
    const ChanStats& c = s.chan[3];
    assert(c.jobs == 2 && c.peak == 2 && c.in_flight == 0);
    assert(c.gpu.sum == 9000 && c.gpu.max == 6000 && c.queue.sum == 1000 && c.total.sum == 10000 && c.total.max == 7000);
    assert(c.active_us == 7000);  // [50000, 57000), not 9000
    assert(s.any_active_us == 7000 && s.contended_us == 0 && s.window_us == 10000);
    assert(s.chan[1].jobs == 0);  // the earlier window is gone
}

// Two channels: any = union over both, contended = both active.
static void TestTwoChannels() {
    g_now = 100000; S.Reset();
    Job a = Queue(4), b = Queue(5);
    Submit(a);                    // ch4 active from 100000
    g_now += 2000; Submit(b);     // ch5 from 102000: contended starts
    g_now += 3000; Complete(a);   // 105000: contended 3000, ch4 active 5000
    g_now += 4000; Complete(b);   // 109000: ch5 active 7000
    g_now += 1000;
    Job c = Queue(4); Submit(c); g_now += 500; Complete(c);   // alone again: +500 any, no contention
    g_now += 9500;                // window 20000
    const Snapshot s = Sample();
    assert(s.window_us == 20000);
    assert(s.chan[4].active_us == 5500 && s.chan[4].jobs == 2 && s.chan[5].active_us == 7000 && s.chan[5].jobs == 1);
    assert(s.any_active_us == 9500 && s.contended_us == 3000);
    assert(Permille(s.any_active_us, s.window_us) == 475 && Permille(s.contended_us, s.window_us) == 150);
    assert(Permille(s.chan[5].active_us, s.window_us) == 350);
}

// A sample taken with work in flight includes the open intervals without closing them.
static void TestInFlightAndReset() {
    g_now = 200000; S.Reset();
    Job a = Queue(6); g_now += 100; Submit(a);   // 200100
    Job b = Queue(7); g_now += 900; Submit(b);   // 201000
    g_now += 4000;                               // 205000
    Snapshot s = Sample();
    assert(s.window_us == 5000 && s.active_chans == 2);
    assert(s.chan[6].in_flight == 1 && s.chan[6].jobs == 0 && s.chan[6].active_us == 4900);
    assert(s.chan[7].in_flight == 1 && s.chan[7].active_us == 4000);
    assert(s.any_active_us == 4900 && s.contended_us == 4000);
    g_now += 1000; s = Sample();                 // sampling twice does not double count
    assert(s.chan[6].active_us == 5900 && s.any_active_us == 5900 && s.contended_us == 5000);

    // reset while on: counters start again, the jobs stay in flight and active from the reset
    S.Reset();                                   // 206000
    g_now += 2000; s = Sample();
    assert(s.enabled && s.window_us == 2000 && s.active_chans == 2);
    assert(s.chan[6].jobs == 0 && s.chan[6].in_flight == 1 && s.chan[6].peak == 1 && s.chan[6].active_us == 2000);
    assert(s.any_active_us == 2000 && s.contended_us == 2000);
    Complete(a);                                 // 208000: gpu spans the reset (7900), active does not
    g_now += 1000; Complete(b);                  // 209000
    g_now += 1000; s = Sample();                 // window 4000
    assert(s.chan[6].jobs == 1 && s.chan[6].gpu.sum == 7900 && s.chan[6].queue.sum == 100 && s.chan[6].active_us == 2000);
    assert(s.chan[7].jobs == 1 && s.chan[7].gpu.sum == 8000 && s.chan[7].active_us == 3000);
    assert(s.any_active_us == 3000 && s.contended_us == 2000 && s.active_chans == 0 && s.window_us == 4000);
}

// Off freezes the window; jobs that straddle off/on are dropped whole; on starts from nothing.
static void TestSwitch() {
    g_now = 300000; S.Reset();
    Job a = Queue(8); Submit(a);
    Job q = Queue(8);                            // queued while on, submitted while off
    g_now += 1000; S.SetEnabled(false);          // 301000
    assert(!S.Enabled());
    g_now += 5000; Complete(a); Submit(q); assert(q.submitted == 0);
    Snapshot s = Sample();
    assert(!s.enabled && s.window_us == 1000 && s.chan[8].jobs == 0 && s.chan[8].active_us == 1000 && s.any_active_us == 1000);
    g_now += 1000; assert(Sample().window_us == 1000);
    S.Reset(); s = Sample();                     // reset while off: empty, nothing in flight
    assert(s.window_us == 0 && s.chan[8].in_flight == 0 && s.active_chans == 0 && s.any_active_us == 0);

    g_now += 1000; S.SetEnabled(true);           // 308000
    Complete(a); Complete(q);                    // stamped in the earlier period: ignored
    Job old = Job{8, 300500, 0}; Submit(old); assert(old.submitted == 0);
    g_now += 500;
    s = Sample();
    assert(s.enabled && s.window_us == 500 && s.chan[8].jobs == 0 && s.chan[8].in_flight == 0 && s.any_active_us == 0);
    Job n = Queue(8); Submit(n); g_now += 250; Complete(n);
    s = Sample();
    assert(s.chan[8].jobs == 1 && s.chan[8].gpu.sum == 250 && s.chan[8].hist[1] == 1 && s.chan[8].active_us == 250);
    Complete(n);                                 // a repeated completion cannot underflow in_flight
    assert(Sample().chan[8].in_flight == 0 && Sample().active_chans == 0);
}

// Channel identity comes from the backend; a slot's counters do not survive its next owner.
static void TestIdentity() {
    g_now = 400000; S.Reset();
    S.ChanOpen(9, 17, 1234, true);
    Job a = Queue(9); Submit(a); g_now += 2000;
    Snapshot s = Sample();
    assert(s.chan[9].live && s.chan[9].glass && s.chan[9].chid == 17 && s.chan[9].pid == 1234 && s.chan[9].in_flight == 1);
    S.Reset(); s = Sample();
    assert(s.chan[9].live && s.chan[9].pid == 1234 && s.chan[9].in_flight == 1);   // identity kept
    g_now += 1000; S.ChanClose(9);               // closed with a job in flight: the interval ends
    g_now += 1000; s = Sample();
    assert(!s.chan[9].live && s.chan[9].in_flight == 0 && s.chan[9].active_us == 1000 && s.any_active_us == 1000 && s.active_chans == 0);
    S.ChanOpen(9, 18, 77, false); s = Sample();
    assert(s.chan[9].live && !s.chan[9].glass && s.chan[9].chid == 18 && s.chan[9].pid == 77 && s.chan[9].active_us == 0 && s.chan[9].jobs == 0);
    // out-of-range slots are ignored
    Job x = Queue(kMaxChans); Submit(x); assert(x.submitted == 0); Complete(x);
    S.ChanOpen(kMaxChans, 1, 1, false); S.ChanClose(kMaxChans);
    assert(g_depth == 0);
}

// Hardware stamps: one sample per newly seen seqno, split at the GPU's release time.
static void TestHwFence() {
    HwFence h;
    h.Noticed(0, 0, 1000);                              // nothing submitted yet
    assert(h.samples == 0 && h.implausible == 0);
    h.Submitted(5, 1000000); h.Noticed(5, 151000000, 151400000);
    assert(h.samples == 1 && h.gpu.sum == 150000 && h.notice.sum == 400 && h.gpu.max == 150000);
    h.Noticed(5, 151000000, 160000000);                 // the same seqno again: no second sample
    assert(h.samples == 1);
    h.Submitted(6, 200000000); h.Submitted(7, 201000000);
    h.Noticed(7, 203000000, 203900000);                 // 6 completed unseen: only 7 is sampled
    assert(h.samples == 2 && h.gpu.sum == 152000 && h.notice.max == 900);
    h.Noticed(9, 1, 2);                                 // never stamped at submit
    assert(h.samples == 2 && h.implausible == 0);
    h.Submitted(10, 500000000); h.Noticed(10, 400000000, 600000000);   // released before it was submitted
    assert(h.implausible == 1 && h.samples == 2 && h.last_stamp_ns == 400000000);
    h.Submitted(11, 500000000); h.Noticed(11, 700000000, 600000000);   // noticed before it was released
    assert(h.implausible == 2);
    h.Submitted(12 + HwFence::kSlots, 900000000); h.Noticed(12, 900000100, 900000200);   // slot reused by a later job
    assert(h.samples == 2 && h.implausible == 2);
    h.Reset(); assert(h.samples == 0 && h.implausible == 0 && h.gpu.max == 0);
    h.Noticed(12 + HwFence::kSlots, 900500000, 900600000);             // the table survives a reset
    assert(h.samples == 1 && h.gpu.sum == 500 && h.notice.sum == 100);
}

// Engine status at fence signal: decode of the (assumed gk104) status word, per-completion
// counting once per newly seen seqno, chid vs TSG matching, the baseline after a rebase.
static void TestFenceBusy() {
    // busy | ctx valid (load) | id 17, channel-type
    const uint32_t ch17 = 0x80000000u | (1u << 13) | 17;
    // busy | switch (chsw+save+load) | id 5 (TSG) -> next 17 (channel)
    const uint32_t sw = 0x80000000u | (7u << 13) | (1u << 12) | 5 | (17u << 16);
    // busy | loading next: next 9 (TSG); `id` field 17 is stale (not current)
    const uint32_t load = 0x80000000u | (5u << 13) | 17 | (1u << 28) | (9u << 16);
    const uint32_t idle = (1u << 13) | 17;                 // context valid, engine idle
    assert(EngStatus::Busy(ch17) && !EngStatus::Busy(idle) && EngStatus::Bad(0xbadf1100u) && !EngStatus::Busy(0xbadf1100u) && EngStatus::Bad(~0u));
    assert(EngStatus::Holds(ch17, 17, kNoTsg) && !EngStatus::Holds(ch17, 18, kNoTsg));
    assert(EngStatus::Holds(sw, 17, kNoTsg) && EngStatus::Holds(sw, 99, 5) && !EngStatus::Holds(sw, 5, kNoTsg));
    assert(!EngStatus::Holds(load, 17, kNoTsg) && EngStatus::Holds(load, 1, 9) && EngStatus::HoldsTsg(load) && !EngStatus::HoldsTsg(ch17));

    FenceBusy f;
    uint32_t raw[3] = {idle, idle, idle};
    assert(!f.Fresh(0));                                   // a new channel's semaphore reads 0: nothing completed
    f.Sample(0, 17, kNoTsg, raw, 3, false); assert(f.sampled == 0);
    assert(f.Fresh(1));
    f.Sample(1, 17, kNoTsg, raw, 3, false);
    assert(f.sampled == 1 && f.busy == 0 && f.any_busy == 0 && !f.Fresh(1));
    f.Sample(1, 17, kNoTsg, raw, 3, true); assert(f.sampled == 1);   // same seqno again: not a new completion
    raw[1] = ch17; f.Sample(2, 17, kNoTsg, raw, 3, true);
    assert(f.sampled == 2 && f.busy == 1 && f.any_busy == 1 && f.solo_busy == 1 && f.eng[1] == 1 && f.eng[0] == 0);
    assert(f.last_raw == ch17 && f.last_eng == 1);
    raw[0] = load; raw[1] = idle; raw[2] = 0xbadf1100u; f.Sample(3, 17, kNoTsg, raw, 3, false);   // someone's TSG, one unreadable
    assert(f.sampled == 3 && f.busy == 1 && f.any_busy == 2 && f.tsg_busy == 1 && f.bad == 1 && f.solo_busy == 1);
    assert(f.last_raw == load && f.last_eng == 0);
    f.Sample(4, 17, 9, raw, 3, false);                     // TSG id known: the same word is ours
    assert(f.busy == 2 && f.eng[0] == 1 && f.tsg_busy == 1);
    uint32_t many[kFenceEngines]; for (auto& v : many) v = ch17;
    f.Sample(5, 17, kNoTsg, many, kFenceEngines + 4, false);   // n is capped; counted engines are the first 8
    assert(f.busy == 3 && f.eng[0] == 2 && f.eng[kFenceEngCounted - 1] == 1);
    f.Reset(); assert(f.sampled == 0 && f.busy == 0 && f.eng[0] == 0 && !f.Fresh(5));   // reset keeps the last seqno
    f.Rebase(); assert(f.Fresh(5));
    f.Sample(9, 17, kNoTsg, many, 1, false); assert(f.sampled == 0 && !f.Fresh(9));   // baseline: not a completion
    f.Sample(10, 17, kNoTsg, many, 1, false); assert(f.sampled == 1 && f.busy == 1);

    // Solo: only this channel has a counted job in flight.
    g_now = 950000; S.SetEnabled(false); S.SetEnabled(true);
    S.ChanOpen(3, 20, 1, false); S.ChanOpen(4, 21, 1, false);
    assert(!S.Solo(3));
    Job a = Queue(3); Submit(a); assert(S.Solo(3) && !S.Solo(4));
    Job b = Queue(4); Submit(b); assert(!S.Solo(3) && !S.Solo(4));
    g_now += 10; Complete(b); assert(S.Solo(3));
    S.SetEnabled(false); assert(!S.Solo(3)); assert(!S.Solo(kMaxChans));
    S.SetEnabled(true); Complete(a);
    assert(g_depth == 0);
}

// Syncobj waits are kept by process: outcome, duration and the real length of the 1 ms sleeps.
static Snapshot WaitSample() { static Snapshot s; g_stats.Sample(&s); return s; }
static void TestWaits() {
    g_stats.SetHooks(&kHooks);
    g_now = 900000; g_stats.SetEnabled(false); g_stats.SetEnabled(true);
    {   WaitProbe p; g_now += 150000; p.BeforeSleep(); g_now += 1000; p.AfterSleep();
        p.BeforeSleep(); g_now += 40000; p.AfterSleep(); p.BeforeSleep(); g_now += 1200; p.AfterSleep();
        p.Done(42, false, 0, false); }
    {   WaitProbe p; p.Done(42, true, 0, false); }                    // already signalled
    {   WaitProbe p; g_now += 5000; p.BeforeSleep(); g_now += 1000; p.AfterSleep(); p.Done(42, false, -62, true); }
    {   WaitProbe p; p.Done(7, false, -22, true); }
    Snapshot s = WaitSample();
    const WaitRow* a = nullptr; const WaitRow* b = nullptr;
    for (const auto& r : s.wait) { if (r.used && r.pid == 42) a = &r; if (r.used && r.pid == 7) b = &r; }
    assert(a && b);
    assert(a->waits == 3 && a->ok == 2 && a->timeouts == 1 && a->errors == 0 && a->immediate == 1 && a->missing == 1 && a->timeline == 1);
    assert(a->slept == 2 && a->sleeps == 4 && a->longest_sleep.max == 40000 && a->last_sleep.sum == 1200 + 1000);
    assert(a->dur.max == 192200 && a->hist[kHistBuckets - 1] == 1 && a->hist[0] == 1);
    assert(b->waits == 1 && b->errors == 1 && b->missing == 1);
    for (uint32_t pid = 100; pid < 100 + kWaitRows; ++pid) { WaitProbe p; p.Done(pid, false, 0, false); }
    assert(WaitSample().wait_unlisted == 2);                              // two rows were already taken
    g_stats.Reset(); s = WaitSample();
    for (const auto& r : s.wait) assert(!r.used);
    assert(s.wait_unlisted == 0);
    g_stats.SetEnabled(false);
    {   WaitProbe p; assert(p.start == 0); p.BeforeSleep(); p.AfterSleep(); p.Done(1, false, 0, false); }
    for (const auto& r : WaitSample().wait) assert(!r.used);
}

int main() {
    TestBuckets();
    S.SetHooks(&kHooks);
    TestOff();
    TestSequential();
    TestOverlapOneChannel();
    TestTwoChannels();
    TestInFlightAndReset();
    TestSwitch();
    TestIdentity();
    TestHwFence();
    TestFenceBusy();
    TestWaits();
    std::printf("test_nv_gpu_stats: ok\n");
    return 0;
}
