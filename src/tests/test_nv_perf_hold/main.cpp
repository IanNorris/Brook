// nv-gsp perf hold (nv_perf_hold.h): the busy and display rules, the 20 s renewal of a 60 s
// boost, failures, held time, the continuous-hold cap (both modes, re-arm), the temperature
// guard with hysteresis, and the submit/completion feed.
#include <cassert>
#include <cstdio>
#include "nv_perf_hold.h"

using namespace brook::nvperfhold;

static Tick At(uint64_t ms) { Tick t; t.now_ms = ms; return t; }
// One tick: returns whether a request was issued (and reports it as ok/failed).
static bool Run(Policy& p, const Tick& t, bool ok = true) {
    if (!p.Step(t)) return false;
    p.Done(ok, t.now_ms);
    return true;
}

static void TestOff() {
    Policy p;
    Tick t = At(1000); t.display_live = true; t.client_jobs = 5; t.glass_jobs = 100; t.glass_worst_us = 50000;
    assert(!Run(p, t) && p.state() == State::Off && !p.active() && p.requests() == 0);
}

static void TestBusy() {
    Policy p; p.SetMode(Mode::Busy, 0);
    assert(!Run(p, At(1000)) && p.state() == State::Idle && p.reason() == Reason::None);
    Tick t = At(2000); t.display_live = true;               // display does not matter in busy mode
    assert(!Run(p, t) && !p.active());
    t = At(3000); t.client_jobs = 1;
    assert(Run(p, t) && p.reason() == Reason::Client && p.state() == State::Holding && p.requests() == 1);
    assert(!Run(p, At(4000)) && p.reason() == Reason::Client);   // within 2 s of the submit, no renewal yet
    assert(!Run(p, At(5000)) && !p.active() && p.state() == State::Idle);   // 2 s later: inactive
    // Glass rate: 30 jobs/s over the interval since the previous tick
    t = At(6000); t.glass_jobs = 29; assert(!Run(p, t) && !p.active());
    t = At(8000); t.glass_jobs = 60; assert(!Run(p, t) && p.reason() == Reason::GlassRate);   // active, renew not due
    t = At(23000); t.glass_jobs = 449; assert(!Run(p, t) && !p.active());   // 15 s interval: 29.9/s
    t = At(24000); t.glass_jobs = 30; assert(Run(p, t) && p.reason() == Reason::GlassRate && p.requests() == 2);   // 21 s since
    // Glass slow: a job over 12 ms
    t = At(30000); t.glass_worst_us = 12000; assert(!Run(p, t) && !p.active());
    t = At(44000); t.glass_worst_us = 12001; assert(Run(p, t) && p.reason() == Reason::GlassSlow);   // 20 s since: renew
    uint64_t age = 0; assert(p.LastRequestAge(45000, &age) && age == 1000);
    // client takes precedence
    t = At(45000); t.client_jobs = 1; t.glass_jobs = 100; t.glass_worst_us = 99999; assert(!Run(p, t) && p.reason() == Reason::Client);
    // held: [3000, 24000) + [24000, 44000) + [44000, now) capped at 60 s each
    assert(p.HeldMs(44000) == 41000 && p.HeldMs(50000) == 47000 && p.HeldMs(200000) == 41000 + 60000);
    // failures count as requests, add no held time, and still wait for the renewal period
    Policy f; f.SetMode(Mode::Busy, 0);
    t = At(1000); t.client_jobs = 1; assert(Run(f, t, false) && f.failures() == 1 && f.requests() == 1 && f.HeldMs(5000) == 0);
    t = At(2000); t.client_jobs = 1; assert(!Run(f, t));
    t = At(21000); t.client_jobs = 1; assert(Run(f, t) && f.failures() == 1 && f.requests() == 2 && f.HeldMs(22000) == 1000);
    // off stops renewing, counters stay
    f.SetMode(Mode::Off, 22000); t = At(50000); t.client_jobs = 1; assert(!Run(f, t) && f.state() == State::Off && f.requests() == 2);
    uint64_t none = 0; Policy g; assert(!g.LastRequestAge(1, &none));
}

static void TestDisplay() {
    Policy p; p.SetMode(Mode::Display, 0);
    Tick t = At(1000); t.client_jobs = 9; t.glass_jobs = 200;   // activity does not matter in display mode
    assert(!Run(p, t) && !p.active() && p.state() == State::Idle);
    t = At(2000); t.display_live = true; assert(Run(p, t) && p.reason() == Reason::Display);
    for (uint64_t ms = 3000; ms < 22000; ms += 1000) { t = At(ms); t.display_live = true; assert(!Run(p, t)); }
    t = At(22000); t.display_live = true; assert(Run(p, t) && p.requests() == 2);
    t = At(23000); assert(!Run(p, t) && p.state() == State::Idle);   // presenter gone
}

// The cap: display counts wall time spent holding, busy counts held (covered) time; capped
// stays stopped until re-armed, which resets the timer. The cap is announced once.
static void TestCap() {
    Policy d; d.SetMode(Mode::Display, 0); d.SetMaxHoldS(60);
    uint64_t ms = 1000; Tick t;
    for (; ms <= 60000; ms += 1000) { t = At(ms); t.display_live = true; Run(d, t); assert(d.state() == State::Holding); }
    t = At(ms); t.display_live = true; assert(!Run(d, t));
    assert(d.state() == State::Capped && d.HoldSinceArmMs() == 60000 && d.TakeEnteredCap() && !d.TakeEnteredCap());
    const uint64_t req = d.requests();
    for (ms += 1000; ms < 200000; ms += 1000) { t = At(ms); t.display_live = true; assert(!Run(d, t) && d.state() == State::Capped); }
    assert(d.requests() == req && !d.TakeEnteredCap());
    d.SetMode(Mode::Display, ms);                             // re-arm: timer reset
    t = At(ms); t.display_live = true; assert(Run(d, t) && d.state() == State::Holding && d.HoldSinceArmMs() == 0);
    // display: time not holding (no presenter) does not count
    Policy e; e.SetMode(Mode::Display, 0); e.SetMaxHoldS(60);
    for (ms = 1000; ms <= 100000; ms += 1000) { t = At(ms); t.display_live = (ms / 1000) % 2; Run(e, t); }
    assert(e.state() != State::Capped && e.HoldSinceArmMs() == 50000);
    // busy: only covered time counts; idle gaps beyond the boost do not
    Policy b; b.SetMode(Mode::Busy, 0); b.SetMaxHoldS(120);
    t = At(1000); t.client_jobs = 1; assert(Run(b, t));      // covers [1 s, 61 s)
    t = At(100000); assert(!Run(b, t) && b.HoldSinceArmMs() == 60000 && b.state() == State::Idle);
    t = At(101000); t.client_jobs = 1; assert(Run(b, t));    // covers [101 s, ...)
    t = At(160000); t.client_jobs = 1; assert(Run(b, t) && b.HoldSinceArmMs() == 119000);    // renewal overdue
    t = At(161000); t.client_jobs = 1; assert(!Run(b, t) && b.state() == State::Capped && b.TakeEnteredCap());
    t = At(400000); t.client_jobs = 1; assert(!Run(b, t) && b.state() == State::Capped);
    const uint64_t held = b.HeldMs(400000);
    b.SetMode(Mode::Busy, 400000); assert(b.state() == State::Idle && b.HoldSinceArmMs() == 0);
    t = At(401000); t.client_jobs = 1; assert(Run(b, t) && b.HoldSinceArmMs() == 0 && b.HeldMs(401000) == held);
    t = At(402000); t.client_jobs = 1; assert(!Run(b, t) && b.HoldSinceArmMs() == 1000);
    assert(Policy().MaxHoldS() == kMaxHoldDefaultS);
}

// Temperature guard: >= 80 C stops renewing until <= 75 C; unknown disables it.
static void TestTemp() {
    Policy p; p.SetMode(Mode::Display, 0);
    auto tick = [&](uint64_t ms, bool has, int32_t c) { Tick t = At(ms); t.display_live = true; t.has_temp = has; t.temp_c = c; return Run(p, t); };
    assert(tick(1000, true, 79) && p.state() == State::Holding);
    assert(!tick(2000, true, 80) && p.state() == State::Hot && p.TakeEnteredHot() && !p.TakeEnteredHot());
    assert(!tick(30000, true, 78) && p.state() == State::Hot);     // hysteresis: still hot above 75
    assert(!tick(31000, true, 76) && p.state() == State::Hot && !p.TakeEnteredHot());
    assert(tick(32000, true, 75) && p.state() == State::Holding);  // cooled: renewal is overdue, so request now
    assert(!tick(33000, true, 90) && p.state() == State::Hot && p.TakeEnteredHot());
    assert(!tick(34000, false, 0) && p.state() == State::Holding); // unknown: guard inactive (renewal not due)
    assert(tick(52000, false, 0));
    // hot time is not holding time in display mode
    Policy q; q.SetMode(Mode::Display, 0); q.SetMaxHoldS(5);
    for (uint64_t ms = 1000; ms < 100000; ms += 1000) { Tick t = At(ms); t.display_live = true; t.has_temp = true; t.temp_c = 85; Run(q, t); }
    assert(q.state() == State::Hot && q.HoldSinceArmMs() == 0 && q.requests() == 0);
}

static void TestFeed() {
    static Feed f;
    assert(!f.On() && !f.GlassLive());
    f.SetOn(true);
    f.Open(1, false); f.Open(2, true); assert(f.GlassLive());
    f.Submitted(1, 1, 100); f.Submitted(1, 2, 200); f.Submitted(2, 1, 1000); f.Submitted(2, 2, 2000); f.Submitted(kMaxChans, 1, 1);
    assert(!f.Fresh(1, 5));                                  // non-Glass channels are never timed
    assert(!f.Fresh(2, 0) && f.Fresh(2, 1));                 // a new channel's semaphore reads 0
    f.Completed(2, 1, 5000);                                 // 4 ms
    f.Completed(2, 1, 99000);                                // same seqno: ignored
    f.Completed(2, 2, 20000);                                // 18 ms
    Tick t = f.Take();
    assert(t.client_jobs == 2 && t.glass_jobs == 2 && t.glass_worst_us == 18000);
    t = f.Take(); assert(t.client_jobs == 0 && t.glass_jobs == 0 && t.glass_worst_us == 0);
    f.Completed(2, 3, 30000); assert(f.Take().glass_worst_us == 0);   // never submitted with a stamp
    f.Submitted(2, 3 + Feed::kSlots, 40000); f.Completed(2, 3, 50000); assert(f.Take().glass_worst_us == 0);   // slot reused
    f.SetOn(false); f.SetOn(true);                           // re-enable: counters drained, next read is a baseline
    assert(f.Fresh(2, 3 + Feed::kSlots));
    f.Completed(2, 3 + Feed::kSlots, 60000); assert(f.Take().glass_worst_us == 0 && !f.Fresh(2, 3 + Feed::kSlots));
    f.Close(2); assert(!f.GlassLive());
    f.Open(2, false); assert(!f.GlassLive());
}

int main() {
    TestOff();
    TestBusy();
    TestDisplay();
    TestCap();
    TestTemp();
    TestFeed();
    assert(ReasonName(Reason::GlassSlow)[6] == 's' && StateName(State::Capped)[0] == 'c' && ModeName(Mode::Busy)[0] == 'b');
    std::printf("test_nv_perf_hold: ok\n");
    return 0;
}
