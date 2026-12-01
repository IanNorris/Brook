#pragma once
// nv-gsp perf hold (on by default in display mode since 29 Nov; /etc/nv-perf-hold-off disables
// it): keep GSP-RM's P-state up with the public NV2080_CTRL_CMD_PERF_BOOST (BOOST_TO_MAX). RM
// does not know Brook's heads are in use, so with two monitors every P-state TRANSITION it makes
// by itself costs a one-frame display underflow (a visible band); holding one P-state removes
// it. On hardware (29 Nov) a boost lasted 45-70 s whatever duration was asked for and
// re-issuing was accepted: so the hold asks for the same 60 s as `perf boost public` and renews
// every 20 s, well before the shortest observed expiry. Not renewing releases it: RM drops the
// boost by itself when it expires (within about a minute).
//
//   display  (default) hold while a monitor is awake (the display code's awake mask: a live,
//            presented head, link up, not put to sleep by dp-idle), and for kAsleepReleaseMs after
//            the last head went to sleep (a DP reconnect or KVM switch-back does not flap it);
//            also while a non-Glass client submitted in the last 2 s, whatever the displays do
//   busy     hold while "active": a non-Glass client submitted in the last 2 s, Glass submitted
//            at 30 jobs/s or more, or a Glass job took over 12 ms (submit -> completion seen),
//            the last two over the interval since the previous tick
//   bench    (`perf hold bench [minutes]`, either mode) hold for that long whatever the displays
//            and clients do, then back to the mode's rules; `off` cancels it
// The temperature guard (80 C / 75 C) applies to every reason, bench included. The optional cap
// (0 = unlimited, the default) stops the mode's rules after that much continuous hold; a bench
// is not stopped by it.
//
// No kernel dependencies (host test: src/tests/test_nv_perf_hold). Policy is driven by one
// thread (and the status verb, serialised with it by the caller); Feed is written lock-free
// by the submit and completion paths and drained once per tick.
#include <stdint.h>

namespace brook::nvperfhold {

constexpr uint32_t kBoostS = 60;              // requested BOOST_TO_MAX duration (as `perf boost public`)
constexpr uint64_t kRenewMs = 20000;          // renew while holding
constexpr uint64_t kClientWindowMs = 2000;    // a non-Glass submit keeps the hold this long
constexpr uint32_t kGlassJobsPerS = 30;       // busy: Glass submit rate that counts as active
constexpr uint32_t kGlassSlowUs = 12000;      // busy: a Glass job slower than this counts as active
constexpr uint32_t kMaxChans = 32;            // backend channel slots (nvd::kMaxChans)
constexpr uint64_t kAsleepReleaseMs = 10000;  // display: no head awake this long releases the hold
constexpr uint32_t kBenchDefaultMin = 30, kBenchMinMin = 1, kBenchMaxMin = 240;   // `perf hold bench [minutes]`
constexpr uint64_t kLogGapMs = 10000;         // state-change log lines at most this often

enum class Mode : uint8_t { Off, Busy, Display };
enum class Reason : uint8_t { None, Display, Client, GlassRate, GlassSlow, Bench };
inline const char* ModeName(Mode m) { return m == Mode::Busy ? "busy" : m == Mode::Display ? "display" : "off"; }
inline const char* ReasonName(Reason r) {
    switch (r) {
    case Reason::Display: return "display";
    case Reason::Client: return "client";
    case Reason::GlassRate: return "glass-rate";
    case Reason::GlassSlow: return "glass-slow";
    case Reason::Bench: return "bench";
    default: return "none";
    }
}

// One tick's inputs: counts since the previous tick.
struct Tick {
    uint64_t now_ms = 0;
    bool awake = false;                       // display: at least one head awake (NvDispAnyHeadAwake)
    uint32_t client_jobs = 0, glass_jobs = 0; // submits: non-Glass, Glass
    uint32_t glass_worst_us = 0;              // slowest Glass job completed in the interval
    bool has_temp = false; int32_t temp_c = 0;   // GPU die temperature, when known
};

// Limits: an optional cap on continuous holding since the hold was armed (busy: time covered
// by successful requests; display: wall time spent holding), after which the mode's rules stay
// stopped until re-armed (0 = unlimited, the default since 29 Nov: displays awake are held all
// day); and a temperature guard with hysteresis (inactive while the temperature is unknown).
constexpr uint64_t kMaxHoldDefaultS = 0;
constexpr uint32_t kMaxHoldMaxMin = 240;      // `perf hold max <minutes>`: 0 = unlimited, else 1..240
constexpr int32_t kHotC = 80, kCoolC = 75;
enum class State : uint8_t { Off, Idle, Holding, Capped, Hot };
inline const char* StateName(State s) {
    switch (s) {
    case State::Idle: return "idle";
    case State::Holding: return "holding";
    case State::Capped: return "capped";
    case State::Hot: return "hot";
    default: return "off";
    }
}

// Boot configuration: /etc/nv-perf-hold-off disables the hold; otherwise display mode, unless
// the optional /etc/nv-perf-hold says `busy` on its first line. Its optional second line is
// the cap in minutes (0 = unlimited, 1..240; anything else keeps the default).
struct BootConfig { Mode mode = Mode::Display; bool cap_set = false; uint32_t cap_min = 0; };
inline BootConfig ParseBootConfig(bool off_marker, const char* config /* null: no file */) {
    BootConfig c;
    if (off_marker) { c.mode = Mode::Off; return c; }
    if (!config) return c;
    const char* t = config;
    if (t[0] == 'b' && t[1] == 'u' && t[2] == 's' && t[3] == 'y' && (t[4] == '\n' || t[4] == 0 || t[4] == '\r')) c.mode = Mode::Busy;
    while (*t && *t != '\n') ++t;
    if (!*t) return c;
    ++t;
    uint32_t min = 0; bool digits = false;
    for (; *t >= '0' && *t <= '9' && min < 100000; ++t) { min = min * 10 + uint32_t(*t - '0'); digits = true; }
    if (digits && (*t == 0 || *t == '\n' || *t == '\r') && min <= kMaxHoldMaxMin) { c.cap_set = true; c.cap_min = min; }
    return c;
}

class Policy {
public:
    // Busy or Display arms the hold (and re-arms it: the cap timer and a capped stop reset).
    // Off stops renewing (no clear: the last boost runs out by itself) and cancels a bench. A
    // new mode starts from a fresh interval, client and display history; counters and the last
    // request time are kept.
    void SetMode(Mode m, uint64_t now_ms) {
        mode_ = m; have_tick_ = have_client_ = false; active_ = false; reason_ = Reason::None;
        capped_ = false; holding_ = false; hold_ms_ = 0; held_at_arm_ms_ = HeldMs(now_ms);
        awake_ = false; have_asleep_ = false;
        if (m == Mode::Off) bench_until_ms_ = 0;
    }
    Mode mode() const { return mode_; }
    void SetMaxHoldS(uint64_t s) { max_hold_ms_ = s * 1000; }
    uint64_t MaxHoldS() const { return max_hold_ms_ / 1000; }
    // Hold for `minutes` from now whatever the displays and clients do (refused while off).
    bool StartBench(uint32_t minutes, uint64_t now_ms) {
        if (mode_ == Mode::Off || minutes < kBenchMinMin || minutes > kBenchMaxMin) return false;
        bench_until_ms_ = now_ms + uint64_t(minutes) * 60000;
        return true;
    }
    uint64_t BenchLeftMs(uint64_t now_ms) const { return bench_until_ms_ > now_ms ? bench_until_ms_ - now_ms : 0; }
    // Returns true when a boost should be requested now; the caller then reports Done().
    bool Step(const Tick& t) {
        const uint64_t interval = have_tick_ && t.now_ms > last_tick_ms_ ? t.now_ms - last_tick_ms_ : 1000;
        const bool first = !have_tick_;
        have_tick_ = true; last_tick_ms_ = t.now_ms;
        if (t.client_jobs) { have_client_ = true; last_client_ms_ = t.now_ms; }
        const bool client = have_client_ && t.now_ms - last_client_ms_ < kClientWindowMs;
        // display: awake now, or asleep for less than kAsleepReleaseMs since it was last awake
        if (t.awake) { awake_ = true; have_asleep_ = false; }
        else if (awake_) { awake_ = false; have_asleep_ = true; asleep_since_ms_ = t.now_ms; }
        const bool display = t.awake || (have_asleep_ && t.now_ms - asleep_since_ms_ < kAsleepReleaseMs);
        if (bench_until_ms_ && t.now_ms >= bench_until_ms_) bench_until_ms_ = 0;
        reason_ = Reason::None;
        if (mode_ != Mode::Off && bench_until_ms_) reason_ = Reason::Bench;
        else if (mode_ == Mode::Display) { if (display) reason_ = Reason::Display; else if (client) reason_ = Reason::Client; }
        else if (mode_ == Mode::Busy) {
            if (client) reason_ = Reason::Client;
            else if (uint64_t(t.glass_jobs) * 1000 >= uint64_t(kGlassJobsPerS) * interval) reason_ = Reason::GlassRate;
            else if (t.glass_worst_us > kGlassSlowUs) reason_ = Reason::GlassSlow;
        }
        active_ = reason_ != Reason::None;
        // temperature guard: >= kHotC stops renewing until <= kCoolC; unknown disables it
        const bool was_hot = hot_;
        if (!t.has_temp) hot_ = false;
        else if (t.temp_c >= kHotC) hot_ = true;
        else if (t.temp_c <= kCoolC) hot_ = false;
        if (hot_ && !was_hot) entered_hot_ = true;
        // continuous-hold cap since armed (0 = none); a bench is not stopped by it
        if (mode_ == Mode::Display && holding_ && !first) hold_ms_ += interval;
        if (mode_ == Mode::Busy) hold_ms_ = HeldMs(t.now_ms) - held_at_arm_ms_;
        if (mode_ != Mode::Off && max_hold_ms_ && !capped_ && hold_ms_ >= max_hold_ms_) { capped_ = true; entered_cap_ = true; }
        holding_ = mode_ != Mode::Off && active_ && !hot_ && (!capped_ || reason_ == Reason::Bench);
        return holding_ && (!have_request_ || t.now_ms - last_request_ms_ >= kRenewMs);
    }
    void Done(bool ok, uint64_t now_ms) {
        ++requests_; have_request_ = true; last_request_ms_ = now_ms;
        if (!ok) { ++failures_; return; }
        if (have_ok_) closed_ms_ += Covered(now_ms);
        have_ok_ = true; last_ok_ms_ = now_ms;
    }
    State state() const {
        if (mode_ == Mode::Off) return State::Off;
        if (holding_) return State::Holding;   // (a bench holds through the cap, never through the guard)
        if (capped_) return State::Capped;
        return hot_ ? State::Hot : State::Idle;
    }
    // One-shot: true once after the cap / the temperature guard engaged.
    bool TakeEnteredCap() { const bool e = entered_cap_; entered_cap_ = false; return e; }
    bool TakeEnteredHot() { const bool e = entered_hot_; entered_hot_ = false; return e; }
    bool active() const { return active_; }
    Reason reason() const { return reason_; }
    bool capped() const { return capped_; }
    uint64_t requests() const { return requests_; }
    uint64_t failures() const { return failures_; }
    uint64_t HoldSinceArmMs() const { return hold_ms_; }
    // Covered by successful requests (the union of [request, request + kBoostS)): what was
    // asked for, not what RM delivered.
    uint64_t HeldMs(uint64_t now_ms) const { return closed_ms_ + (have_ok_ ? Covered(now_ms) : 0); }
    bool LastRequestAge(uint64_t now_ms, uint64_t* age_ms) const {
        if (!have_request_) return false;
        *age_ms = now_ms > last_request_ms_ ? now_ms - last_request_ms_ : 0;
        return true;
    }

private:
    uint64_t Covered(uint64_t now_ms) const {
        const uint64_t d = now_ms > last_ok_ms_ ? now_ms - last_ok_ms_ : 0, cap = uint64_t(kBoostS) * 1000;
        return d < cap ? d : cap;
    }
    Mode mode_ = Mode::Off;
    Reason reason_ = Reason::None;
    bool active_ = false, have_tick_ = false, have_client_ = false, have_request_ = false, have_ok_ = false;
    bool hot_ = false, capped_ = false, holding_ = false, entered_cap_ = false, entered_hot_ = false;
    bool awake_ = false, have_asleep_ = false;
    uint64_t last_tick_ms_ = 0, last_client_ms_ = 0, last_request_ms_ = 0, last_ok_ms_ = 0, closed_ms_ = 0;
    uint64_t max_hold_ms_ = kMaxHoldDefaultS * 1000, hold_ms_ = 0, held_at_arm_ms_ = 0;
    uint64_t asleep_since_ms_ = 0, bench_until_ms_ = 0;
    uint64_t requests_ = 0, failures_ = 0;
};

// One log line per state change, at most one per kLogGapMs unless forced (an operator verb): a
// change inside the gap is held back and reported once the gap has passed, if the state then
// still differs from the last one logged, with the number of changes folded into that line.
// Poll every tick. Starts at Idle (an armed hold before its first tick).
class StateLog {
public:
    bool Take(State s, uint64_t now_ms, bool force, State* from, uint32_t* folded) {
        if (s != last_) { ++changes_; last_ = s; }
        if (s == logged_) return false;
        if (!force && have_line_ && now_ms - at_ms_ < kLogGapMs) return false;
        *from = logged_; *folded = changes_ ? changes_ - 1 : 0;
        logged_ = s; changes_ = 0; at_ms_ = now_ms; have_line_ = true;
        return true;
    }

private:
    bool have_line_ = false;
    State logged_ = State::Idle, last_ = State::Idle;
    uint32_t changes_ = 0;
    uint64_t at_ms_ = 0;
};

// Submit/completion side. While off, the submit and completion paths only test On(). A
// channel's submits and completions are serialised by its owner (the nv-drm file lock); the
// shared counters are atomics, drained by Take().
class Feed {
public:
    static constexpr uint32_t kSlots = 32;    // submit times by seqno % kSlots (per channel)
    bool On() const { return __atomic_load_n(&on_, __ATOMIC_RELAXED); }
    void SetOn(bool on) {
        if (on && !On()) { Take(); for (auto& c : ch_) { c.seen = 0; c.seen_valid = false; } }
        __atomic_store_n(&on_, on, __ATOMIC_RELAXED);
    }
    // Channel create/destroy (any time, on or off).
    void Open(uint32_t slot, bool glass) {
        if (slot >= kMaxChans) return;
        Chan& c = ch_[slot]; c = Chan{}; c.glass = glass;
        __atomic_store_n(&c.live, true, __ATOMIC_RELEASE);
    }
    void Close(uint32_t slot) { if (slot < kMaxChans) __atomic_store_n(&ch_[slot].live, false, __ATOMIC_RELEASE); }
    bool GlassLive() const {
        for (const auto& c : ch_) if (c.glass && __atomic_load_n(&c.live, __ATOMIC_ACQUIRE)) return true;
        return false;
    }
    void Submitted(uint32_t slot, uint32_t seq, uint64_t now_us) {
        if (slot >= kMaxChans) return;
        Chan& c = ch_[slot];
        if (!c.glass) { __atomic_fetch_add(&client_jobs_, 1u, __ATOMIC_RELAXED); return; }
        __atomic_fetch_add(&glass_jobs_, 1u, __ATOMIC_RELAXED);
        c.seq[seq % kSlots] = seq; c.at_us[seq % kSlots] = now_us ? now_us : 1;
    }
    // Glass channels only, and only a newly seen seqno costs more than the test.
    bool Fresh(uint32_t slot, uint32_t done) const {
        return slot < kMaxChans && ch_[slot].glass && !(ch_[slot].seen_valid && ch_[slot].seen == done);
    }
    // The newest completed seqno, first seen at now_us (only it is timed: like nvgpustats::HwFence).
    void Completed(uint32_t slot, uint32_t done, uint64_t now_us) {
        if (!Fresh(slot, done)) return;
        Chan& c = ch_[slot];
        const bool baseline = !c.seen_valid;   // first read after SetOn: not timed (stamps may be stale)
        c.seen = done; c.seen_valid = true;
        if (baseline) return;
        const uint32_t i = done % kSlots;
        if (c.seq[i] != done || !c.at_us[i]) return;
        const uint64_t d = now_us > c.at_us[i] ? now_us - c.at_us[i] : 0; c.at_us[i] = 0;
        const uint32_t us = d > 0xffffffffull ? 0xffffffffu : uint32_t(d);
        uint32_t cur = __atomic_load_n(&glass_worst_us_, __ATOMIC_RELAXED);
        while (us > cur && !__atomic_compare_exchange_n(&glass_worst_us_, &cur, us, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    // Drain the counters into a tick (display_live and now_ms are the caller's).
    Tick Take() {
        Tick t;
        t.client_jobs = __atomic_exchange_n(&client_jobs_, 0u, __ATOMIC_RELAXED);
        t.glass_jobs = __atomic_exchange_n(&glass_jobs_, 0u, __ATOMIC_RELAXED);
        t.glass_worst_us = __atomic_exchange_n(&glass_worst_us_, 0u, __ATOMIC_RELAXED);
        return t;
    }

private:
    struct Chan {
        bool live = false, glass = false, seen_valid = true;   // a new channel's semaphore starts at 0
        uint32_t seen = 0;
        uint32_t seq[kSlots] = {}; uint64_t at_us[kSlots] = {};
    };
    bool on_ = false;
    uint32_t client_jobs_ = 0, glass_jobs_ = 0, glass_worst_us_ = 0;
    Chan ch_[kMaxChans];
};

}  // namespace brook::nvperfhold
