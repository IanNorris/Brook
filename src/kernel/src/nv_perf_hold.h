#pragma once
// nv-gsp perf hold (off by default): keep GSP-RM's P-state up with the public
// NV2080_CTRL_CMD_PERF_BOOST (BOOST_TO_MAX), renewed while the GPU is in use. On hardware
// (29 Nov) a one-frame fault followed P-state TRANSITIONS, a boost lasted 45-70 s whatever
// duration was asked for, and re-issuing was accepted: so the hold asks for the same 60 s as
// `perf boost public` and renews every 20 s, well before the shortest observed expiry.
//
//   display  hold whenever the hold is on and a desktop presenter is live (no transitions at all)
//   busy     hold while "active": a non-Glass client submitted in the last 2 s, Glass submitted
//            at 30 jobs/s or more, or a Glass job took over 12 ms (submit -> completion seen),
//            the last two over the interval since the previous tick
// Not active (or off): nothing is requested; RM drops the boost by itself when it expires.
//
// No kernel dependencies (host test: src/tests/test_nv_perf_hold). Policy is driven by one
// thread (and the status verb, serialised with it by the caller); Feed is written lock-free
// by the submit and completion paths and drained once per tick.
#include <stdint.h>

namespace brook::nvperfhold {

constexpr uint32_t kBoostS = 60;              // requested BOOST_TO_MAX duration (as `perf boost public`)
constexpr uint64_t kRenewMs = 20000;          // renew while holding
constexpr uint64_t kClientWindowMs = 2000;    // busy: a non-Glass submit keeps the hold this long
constexpr uint32_t kGlassJobsPerS = 30;       // busy: Glass submit rate that counts as active
constexpr uint32_t kGlassSlowUs = 12000;      // busy: a Glass job slower than this counts as active
constexpr uint32_t kMaxChans = 32;            // backend channel slots (nvd::kMaxChans)

enum class Mode : uint8_t { Off, Busy, Display };
enum class Reason : uint8_t { None, Display, Client, GlassRate, GlassSlow };
inline const char* ModeName(Mode m) { return m == Mode::Busy ? "busy" : m == Mode::Display ? "display" : "off"; }
inline const char* ReasonName(Reason r) {
    switch (r) {
    case Reason::Display: return "display";
    case Reason::Client: return "client";
    case Reason::GlassRate: return "glass-rate";
    case Reason::GlassSlow: return "glass-slow";
    default: return "none";
    }
}

// One tick's inputs: counts since the previous tick.
struct Tick {
    uint64_t now_ms = 0;
    bool display_live = false;                // a desktop presenter is up (display mode)
    uint32_t client_jobs = 0, glass_jobs = 0; // submits: non-Glass, Glass
    uint32_t glass_worst_us = 0;              // slowest Glass job completed in the interval
    bool has_temp = false; int32_t temp_c = 0;   // GPU die temperature, when known
};

// Trial-use limits (owner's conditions, 29 Nov): a cap on continuous holding since the hold was
// armed (busy: time covered by successful requests; display: wall time spent holding), after
// which it stays stopped until re-armed; and a temperature guard with hysteresis (inactive
// while the temperature is unknown).
constexpr uint64_t kMaxHoldDefaultS = 3600;
constexpr uint32_t kMaxHoldMinMin = 1, kMaxHoldMaxMin = 240;   // `perf hold max <minutes>`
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

class Policy {
public:
    // Busy or Display arms the hold (and re-arms it: the cap timer and a capped stop reset).
    // Off stops renewing (no clear: the last boost runs out by itself). A new mode starts from
    // a fresh interval and client history; counters and the last request time are kept.
    void SetMode(Mode m, uint64_t now_ms) {
        mode_ = m; have_tick_ = have_client_ = false; active_ = false; reason_ = Reason::None;
        capped_ = false; holding_ = false; hold_ms_ = 0; held_at_arm_ms_ = HeldMs(now_ms);
    }
    Mode mode() const { return mode_; }
    void SetMaxHoldS(uint64_t s) { max_hold_ms_ = s * 1000; }
    uint64_t MaxHoldS() const { return max_hold_ms_ / 1000; }
    // Returns true when a boost should be requested now; the caller then reports Done().
    bool Step(const Tick& t) {
        const uint64_t interval = have_tick_ && t.now_ms > last_tick_ms_ ? t.now_ms - last_tick_ms_ : 1000;
        const bool first = !have_tick_;
        have_tick_ = true; last_tick_ms_ = t.now_ms;
        if (t.client_jobs) { have_client_ = true; last_client_ms_ = t.now_ms; }
        reason_ = Reason::None;
        if (mode_ == Mode::Display) { if (t.display_live) reason_ = Reason::Display; }
        else if (mode_ == Mode::Busy) {
            if (have_client_ && t.now_ms - last_client_ms_ < kClientWindowMs) reason_ = Reason::Client;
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
        // continuous-hold cap since armed
        if (mode_ == Mode::Display && holding_ && !first) hold_ms_ += interval;
        if (mode_ == Mode::Busy) hold_ms_ = HeldMs(t.now_ms) - held_at_arm_ms_;
        if (mode_ != Mode::Off && !capped_ && hold_ms_ >= max_hold_ms_) { capped_ = true; entered_cap_ = true; }
        holding_ = mode_ != Mode::Off && active_ && !hot_ && !capped_;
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
        if (capped_) return State::Capped;
        if (hot_) return State::Hot;
        return holding_ ? State::Holding : State::Idle;
    }
    // One-shot: true once after the cap / the temperature guard engaged (the caller logs a line).
    bool TakeEnteredCap() { const bool e = entered_cap_; entered_cap_ = false; return e; }
    bool TakeEnteredHot() { const bool e = entered_hot_; entered_hot_ = false; return e; }
    bool active() const { return active_; }
    Reason reason() const { return reason_; }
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
    uint64_t last_tick_ms_ = 0, last_client_ms_ = 0, last_request_ms_ = 0, last_ok_ms_ = 0, closed_ms_ = 0;
    uint64_t max_hold_ms_ = kMaxHoldDefaultS * 1000, hold_ms_ = 0, held_at_arm_ms_ = 0;
    uint64_t requests_ = 0, failures_ = 0;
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
