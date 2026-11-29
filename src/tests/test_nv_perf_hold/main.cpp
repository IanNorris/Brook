// nv-gsp perf hold (nv_perf_hold.h): the boot configuration (default-on display mode, the
// disable marker), the busy and display rules (awake heads, the 10 s release, client activity
// with displays asleep), the bench override, the 20 s renewal of a 60 s boost, failures, held
// time, the continuous-hold cap (0 = unlimited, a set cap in both modes, re-arm), the
// temperature guard with hysteresis against each, the state-change log rate limit, and the
// submit/completion feed.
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
    Tick t = At(1000); t.awake = true; t.client_jobs = 5; t.glass_jobs = 100; t.glass_worst_us = 50000;
    assert(!Run(p, t) && p.state() == State::Off && !p.active() && p.requests() == 0);
}

static void TestBusy() {
    Policy p; p.SetMode(Mode::Busy, 0);
    assert(!Run(p, At(1000)) && p.state() == State::Idle && p.reason() == Reason::None);
    Tick t = At(2000); t.awake = true;               // display does not matter in busy mode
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
    Tick t = At(1000); t.glass_jobs = 200; t.glass_worst_us = 50000;   // Glass activity does not matter in display mode
    assert(!Run(p, t) && !p.active() && p.state() == State::Idle);
    t = At(2000); t.awake = true; assert(Run(p, t) && p.reason() == Reason::Display);
    for (uint64_t ms = 3000; ms < 22000; ms += 1000) { t = At(ms); t.awake = true; assert(!Run(p, t)); }
    t = At(22000); t.awake = true; assert(Run(p, t) && p.requests() == 2);
    // no head awake: held 10 s more (from the first asleep tick), then released
    for (uint64_t ms = 23000; ms < 33000; ms += 1000) { assert(!Run(p, At(ms)) && p.state() == State::Holding && p.reason() == Reason::Display); }
    assert(!Run(p, At(33000)) && p.state() == State::Idle && p.reason() == Reason::None);
    for (uint64_t ms = 34000; ms < 200000; ms += 1000) assert(!Run(p, At(ms)) && p.state() == State::Idle);   // released: no renewals
    const uint64_t req = p.requests();
    // a head wakes: held again at once, and the renewal is overdue, so requested now
    t = At(200000); t.awake = true; assert(Run(p, t) && p.state() == State::Holding && p.requests() == req + 1);
    // a reconnect / KVM bounce shorter than 10 s never releases, and the timer restarts each time
    for (int round = 0; round < 5; ++round) {
        const uint64_t base = 201000 + uint64_t(round) * 10000;
        for (uint64_t ms = base; ms < base + 9000; ms += 1000) { Run(p, At(ms)); assert(p.state() == State::Holding); }
        t = At(base + 9000); t.awake = true; Run(p, t); assert(p.state() == State::Holding);
    }
    // never awake since armed: nothing to release, nothing held
    Policy q; q.SetMode(Mode::Display, 0);
    for (uint64_t ms = 1000; ms < 30000; ms += 1000) assert(!Run(q, At(ms)) && q.state() == State::Idle);
    // re-arming forgets the asleep history
    Policy r; r.SetMode(Mode::Display, 0);
    t = At(1000); t.awake = true; assert(Run(r, t));
    r.SetMode(Mode::Display, 2000); assert(!Run(r, At(2000)) && r.state() == State::Idle);
}

// Display mode, displays asleep: a non-Glass client (a benchmark or game) holds for 2 s after
// each submit; Glass alone does not.
static void TestClientAsleep() {
    Policy p; p.SetMode(Mode::Display, 0);
    Tick t = At(1000); t.glass_jobs = 100; assert(!Run(p, t) && p.state() == State::Idle);
    t = At(2000); t.client_jobs = 3; assert(Run(p, t) && p.reason() == Reason::Client && p.state() == State::Holding);
    for (uint64_t ms = 3000; ms < 60000; ms += 1000) { t = At(ms); t.client_jobs = 1; Run(p, t); assert(p.reason() == Reason::Client); }
    assert(p.requests() == 3);                                // 2 s, 22 s, 42 s
    assert(!Run(p, At(60000)) && p.state() == State::Holding);   // within 2 s of the last submit
    assert(!Run(p, At(61000)) && p.state() == State::Idle);
    // awake takes precedence as the reported reason
    t = At(63000); t.client_jobs = 1; t.awake = true; assert(Run(p, t) && p.reason() == Reason::Display);
    // after the displays go to sleep the client keeps it, then the 10 s window, whichever is longer
    t = At(64000); t.client_jobs = 1; Run(p, t); assert(p.reason() == Reason::Display);
    assert(!Run(p, At(73000)) && p.reason() == Reason::Display);
    assert(!Run(p, At(74000)) && p.state() == State::Idle);
    t = At(75000); t.client_jobs = 1; Run(p, t); assert(p.reason() == Reason::Client);
}

// Bench: holds whatever the displays and clients do, for the minutes asked, then the mode's
// rules again; off cancels it and refuses it until re-armed; the cap does not stop it.
static void TestBench() {
    Policy p;
    assert(!p.StartBench(30, 0));                             // off: refused
    p.SetMode(Mode::Display, 0);
    assert(!p.StartBench(0, 0) && !p.StartBench(241, 0) && p.BenchLeftMs(0) == 0);
    assert(p.StartBench(kBenchDefaultMin, 1000) && p.BenchLeftMs(1000) == 30 * 60000ull);
    assert(Run(p, At(1000)) && p.reason() == Reason::Bench && p.state() == State::Holding);
    uint64_t ms = 2000; uint32_t req = 1;
    for (; ms < 1000 + 30 * 60000ull; ms += 1000) { if (Run(p, At(ms))) ++req; assert(p.reason() == Reason::Bench); }
    assert(req == 90 && p.requests() == 90);                  // every 20 s for 30 min
    assert(!Run(p, At(ms)) && p.reason() == Reason::None && p.state() == State::Idle && p.BenchLeftMs(ms) == 0);
    // busy mode too; a restart extends; off cancels and stays off until on
    Policy b; b.SetMode(Mode::Busy, 0);
    assert(b.StartBench(1, 0) && Run(b, At(0)) && b.reason() == Reason::Bench);
    assert(b.StartBench(2, 30000) && b.BenchLeftMs(30000) == 120000);
    b.SetMode(Mode::Off, 31000); assert(b.BenchLeftMs(31000) == 0 && !Run(b, At(41000)) && b.state() == State::Off);
    assert(!b.StartBench(5, 42000));
    b.SetMode(Mode::Display, 43000); assert(b.BenchLeftMs(43000) == 0 && !Run(b, At(44000)) && b.state() == State::Idle);
    // on/busy re-arm keeps a running bench
    Policy k; k.SetMode(Mode::Display, 0); assert(k.StartBench(5, 0)); k.SetMode(Mode::Busy, 1000);
    assert(Run(k, At(2000)) && k.reason() == Reason::Bench);
    // a capped display hold still benches, and returns to capped after
    Policy c; c.SetMode(Mode::Display, 0); c.SetMaxHoldS(60);
    for (ms = 1000; ms <= 62000; ms += 1000) { Tick t = At(ms); t.awake = true; Run(c, t); }
    assert(c.state() == State::Capped && c.StartBench(1, ms));
    Tick t = At(ms); t.awake = true; assert(Run(c, t) && c.state() == State::Holding && c.reason() == Reason::Bench);
    t = At(ms + 60000); t.awake = true; assert(!Run(c, t) && c.state() == State::Capped);
}

// The cap: display counts wall time spent holding, busy counts held (covered) time; capped
// stays stopped until re-armed, which resets the timer. The cap is announced once.
static void TestCap() {
    Policy d; d.SetMode(Mode::Display, 0); d.SetMaxHoldS(60);
    uint64_t ms = 1000; Tick t;
    for (; ms <= 60000; ms += 1000) { t = At(ms); t.awake = true; Run(d, t); assert(d.state() == State::Holding); }
    t = At(ms); t.awake = true; assert(!Run(d, t));
    assert(d.state() == State::Capped && d.HoldSinceArmMs() == 60000 && d.TakeEnteredCap() && !d.TakeEnteredCap());
    const uint64_t req = d.requests();
    for (ms += 1000; ms < 200000; ms += 1000) { t = At(ms); t.awake = true; assert(!Run(d, t) && d.state() == State::Capped); }
    assert(d.requests() == req && !d.TakeEnteredCap());
    d.SetMode(Mode::Display, ms);                             // re-arm: timer reset
    t = At(ms); t.awake = true; assert(Run(d, t) && d.state() == State::Holding && d.HoldSinceArmMs() == 0);
    // display: time not holding (released 10 s after the heads slept) does not count
    Policy e; e.SetMode(Mode::Display, 0); e.SetMaxHoldS(60);
    for (ms = 1000; ms <= 100000; ms += 1000) { t = At(ms); t.awake = ms <= 20000 || (ms > 60000 && ms <= 70000); Run(e, t); }
    assert(e.state() == State::Idle && e.HoldSinceArmMs() == 50000);   // held [1 s, 31 s) + [61 s, 81 s)
    for (ms = 101000; ms < 111000; ms += 1000) { t = At(ms); t.awake = true; Run(e, t); assert(e.state() == State::Holding); }
    t = At(111000); t.awake = true; Run(e, t); assert(e.state() == State::Capped && e.HoldSinceArmMs() == 60000);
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
    assert(Policy().MaxHoldS() == kMaxHoldDefaultS && kMaxHoldDefaultS == 0);
    // cap 0 = unlimited: a day of awake displays (and a day of client work in busy mode) never caps
    Policy u; u.SetMode(Mode::Display, 0);
    uint64_t reqs = 0;
    for (ms = 1000; ms <= 86400000ull; ms += 1000) { t = At(ms); t.awake = true; if (Run(u, t)) ++reqs; }
    assert(u.state() == State::Holding && !u.TakeEnteredCap() && reqs == 86400000ull / kRenewMs && u.HoldSinceArmMs() == 86399000);
    Policy v; v.SetMode(Mode::Busy, 0);
    for (ms = 1000; ms <= 86400000ull; ms += 1000) { t = At(ms); t.client_jobs = 1; Run(v, t); }
    assert(v.state() == State::Holding && !v.TakeEnteredCap());
    // a cap set and cleared (0) again: unlimited from then on
    Policy w; w.SetMode(Mode::Display, 0); w.SetMaxHoldS(60); w.SetMaxHoldS(0);
    for (ms = 1000; ms <= 200000; ms += 1000) { t = At(ms); t.awake = true; Run(w, t); }
    assert(w.state() == State::Holding);
}

// Temperature guard: >= 80 C stops renewing until <= 75 C; unknown disables it.
static void TestTemp() {
    Policy p; p.SetMode(Mode::Display, 0);
    auto tick = [&](uint64_t ms, bool has, int32_t c) { Tick t = At(ms); t.awake = true; t.has_temp = has; t.temp_c = c; return Run(p, t); };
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
    for (uint64_t ms = 1000; ms < 100000; ms += 1000) { Tick t = At(ms); t.awake = true; t.has_temp = true; t.temp_c = 85; Run(q, t); }
    assert(q.state() == State::Hot && q.HoldSinceArmMs() == 0 && q.requests() == 0);
    // against each reason: client (displays asleep), bench, and a capped hold (stays capped)
    Policy c; c.SetMode(Mode::Display, 0);
    Tick t = At(1000); t.client_jobs = 1; t.has_temp = true; t.temp_c = 82; assert(!Run(c, t) && c.state() == State::Hot && c.reason() == Reason::Client);
    t = At(2000); t.client_jobs = 1; t.has_temp = true; t.temp_c = 74; assert(Run(c, t) && c.state() == State::Holding);
    Policy b; b.SetMode(Mode::Display, 0); assert(b.StartBench(10, 0));
    t = At(1000); t.has_temp = true; t.temp_c = 80; assert(!Run(b, t) && b.state() == State::Hot && b.reason() == Reason::Bench);
    t = At(60000); t.has_temp = true; t.temp_c = 75; assert(Run(b, t) && b.state() == State::Holding && b.reason() == Reason::Bench);
    Policy a; a.SetMode(Mode::Display, 0);   // asleep: hot with nothing to hold reports hot, then idle once cool
    t = At(1000); t.has_temp = true; t.temp_c = 85; assert(!Run(a, t) && a.state() == State::Hot);
    t = At(2000); t.has_temp = true; t.temp_c = 70; assert(!Run(a, t) && a.state() == State::Idle);
    Policy k; k.SetMode(Mode::Display, 0); k.SetMaxHoldS(60);   // capped wins over hot in the reported state
    for (uint64_t ms = 1000; ms <= 62000; ms += 1000) { t = At(ms); t.awake = true; Run(k, t); }
    t = At(63000); t.awake = true; t.has_temp = true; t.temp_c = 90; assert(!Run(k, t) && k.state() == State::Capped);
}

// Boot: on in display mode with no file; the disable marker wins over any configuration; the
// optional configuration sets busy and the cap (0 = unlimited, 1..240; else the default).
static void TestBoot() {
    BootConfig c = ParseBootConfig(false, nullptr);
    assert(c.mode == Mode::Display && !c.cap_set);
    c = ParseBootConfig(true, nullptr); assert(c.mode == Mode::Off);
    c = ParseBootConfig(true, "busy\n30\n"); assert(c.mode == Mode::Off && !c.cap_set);
    c = ParseBootConfig(false, "busy\n"); assert(c.mode == Mode::Busy && !c.cap_set);
    c = ParseBootConfig(false, "busy"); assert(c.mode == Mode::Busy);
    c = ParseBootConfig(false, "display\n45\n"); assert(c.mode == Mode::Display && c.cap_set && c.cap_min == 45);
    c = ParseBootConfig(false, "display\n0\n"); assert(c.cap_set && c.cap_min == 0);
    c = ParseBootConfig(false, "busybody\n240"); assert(c.mode == Mode::Display && c.cap_set && c.cap_min == 240);
    c = ParseBootConfig(false, "display\n241\n"); assert(!c.cap_set);
    c = ParseBootConfig(false, "display\n12x\n"); assert(!c.cap_set);
    c = ParseBootConfig(false, "display\n\n"); assert(!c.cap_set);
    c = ParseBootConfig(false, ""); assert(c.mode == Mode::Display && !c.cap_set);
    // default-on: a booted display-mode policy holds as soon as a head is awake, with no cap
    Policy p; p.SetMode(ParseBootConfig(false, nullptr).mode, 0);
    Tick t = At(1000); t.awake = true; assert(Run(p, t) && p.state() == State::Holding && p.MaxHoldS() == 0);
}

// The state-change log: every change once, at most one line per 10 s; changes inside the gap
// are folded into the next line, flapping back to the logged state prints nothing, a forced
// line ignores the gap.
static void TestLog() {
    StateLog l; State from = State::Off; uint32_t folded = 99;
    assert(!l.Take(State::Idle, 0, false, &from, &folded));
    assert(l.Take(State::Holding, 1000, false, &from, &folded) && from == State::Idle && folded == 0);
    assert(!l.Take(State::Holding, 2000, false, &from, &folded));
    assert(!l.Take(State::Idle, 3000, false, &from, &folded));          // inside the gap: held back
    assert(!l.Take(State::Holding, 4000, false, &from, &folded));       // back to the logged state
    for (uint64_t ms = 5000; ms < 60000; ms += 1000)                     // a flapping link: 1 line per 10 s at most
        if (l.Take((ms / 1000) % 2 ? State::Idle : State::Holding, ms, false, &from, &folded)) assert(ms >= 11000);
    uint32_t lines = 0;
    StateLog f;
    for (uint64_t ms = 1000; ms <= 100000; ms += 1000) if (f.Take((ms / 1000) % 2 ? State::Holding : State::Idle, ms, false, &from, &folded)) ++lines;
    assert(lines <= 10 && lines >= 5);
    StateLog g; assert(g.Take(State::Hot, 1000, false, &from, &folded));
    assert(!g.Take(State::Holding, 2000, false, &from, &folded));
    assert(g.Take(State::Holding, 11000, false, &from, &folded) && from == State::Hot && folded == 0);
    assert(g.Take(State::Off, 12000, true, &from, &folded) && from == State::Holding);   // forced
    assert(!g.Take(State::Off, 30000, false, &from, &folded));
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
    TestClientAsleep();
    TestBench();
    TestCap();
    TestTemp();
    TestBoot();
    TestLog();
    TestFeed();
    assert(ReasonName(Reason::GlassSlow)[6] == 's' && ReasonName(Reason::Bench)[0] == 'b' && StateName(State::Capped)[0] == 'c' && ModeName(Mode::Busy)[0] == 'b');
    std::printf("test_nv_perf_hold: ok\n");
    return 0;
}
