#pragma once
// nv-drm GPU statistics (debug, off by default): per-channel EXEC timing and a busy estimate.
//
// Every figure here is the driver's view, not a hardware counter. A job is "on the GPU" from
// the moment chan_submit returned (GPFIFO entries written, doorbell rung) until the driver
// noticed its semaphore release. That interval therefore includes waiting for a runlist
// timeslice behind other channels, and its end is only as fine as whoever retires the job:
// the nv_drm_poll thread (1 ms while work is in flight) or an ioctl on the same file.
//
//   queue   queued (EXEC accepted) -> submitted: waiting in the driver for wait fences,
//           earlier jobs, held topology (binds), ring room, the pump; includes chan_submit
//   gpu     submitted -> completion noticed
//   total   queued -> completion noticed
//   active  per channel, the union of its jobs' [submitted, completed) intervals; over a
//           window, active / window is the channel's occupancy. "any" is the union over all
//           channels, "contended" the time two or more channels were active together.
//
// No kernel dependencies (host test: src/tests/test_nv_gpu_stats). The clock and the lock are
// injected; timestamps that feed the interval sums are read under the lock, so they are
// ordered the same way as the state changes even with several files pumping at once.
#include <stdint.h>

namespace brook::nvgpustats {

constexpr uint32_t kMaxChans = 32;      // backend channel slots (nvd::kMaxChans)
constexpr uint32_t kHistBuckets = 10;   // gpu interval: <0.25 ms, <0.5, <1, <2, <4, <8, <16, <32, <64, >=64 ms
constexpr uint64_t kHistFirstUs = 250;
constexpr uint32_t HistBucket(uint64_t us) {
    uint32_t b = 0;
    for (uint64_t limit = kHistFirstUs; b + 1 < kHistBuckets && us >= limit; limit <<= 1) ++b;
    return b;
}
constexpr uint64_t HistUpperUs(uint32_t bucket) { return kHistFirstUs << bucket; }   // exclusive; the last bucket is open
constexpr uint64_t Permille(uint64_t part, uint64_t whole) {
    if (!whole) return 0;
    const uint64_t p = part * 1000 / whole;
    return p > 1000 ? 1000 : p;
}

struct Interval {
    uint64_t sum = 0, max = 0;
    void Add(uint64_t us) { sum += us; if (us > max) max = us; }
    uint64_t Avg(uint64_t count) const { return count ? sum / count : 0; }
};
// Hardware completion times, when the backend can supply them (live: the job's semaphore
// release also writes the GPU's timer, and the backend reads the same timer at submit and
// when it first sees the new seqno). Splits the driver's submitted->completed interval into
// gpu (submit -> the GPU released the semaphore) and notice (release -> the driver read
// it). Only the newest release is sampled: jobs that complete between two reads are skipped.
// The caller serialises access.
struct HwFence {
    static constexpr uint32_t kSlots = 128;
    uint64_t samples = 0, implausible = 0;
    Interval gpu, notice;                               // microseconds
    uint64_t last_submit_ns = 0, last_stamp_ns = 0, last_notice_ns = 0;   // raw, for checking the clocks agree
    uint32_t seq[kSlots] = {}; uint64_t submit_ns[kSlots] = {};
    uint32_t seen = 0; bool seen_valid = false;
    void Submitted(uint32_t seqno, uint64_t now_ns) { seq[seqno % kSlots] = seqno; submit_ns[seqno % kSlots] = now_ns ? now_ns : 1; }
    void Noticed(uint32_t done, uint64_t stamp_ns, uint64_t now_ns) {
        if (seen_valid && done == seen) return;
        seen = done; seen_valid = true;
        const uint32_t i = done % kSlots;
        if (seq[i] != done || !submit_ns[i]) return;    // submitted without a stamp, or overwritten
        const uint64_t sub = submit_ns[i]; submit_ns[i] = 0;
        last_submit_ns = sub; last_stamp_ns = stamp_ns; last_notice_ns = now_ns;
        if (stamp_ns < sub || now_ns < stamp_ns || now_ns - sub > 60000000000ull) { ++implausible; return; }
        ++samples; gpu.Add((stamp_ns - sub) / 1000); notice.Add((now_ns - stamp_ns) / 1000);
    }
    void Reset() { samples = implausible = 0; gpu = {}; notice = {}; last_submit_ns = last_stamp_ns = last_notice_ns = 0; }
};
// Engine state at fence signal (debug, with the statistics on): when the backend first sees a
// new completed seqno it reads every engine's FIFO engine status word (BAR0 0x2640 + 8 * the
// engine's FIFO tag) and hands them here. Was any engine still busy with this channel's context
// when the driver saw the release? Only the newest completion of a read is sampled.
// Word layout ASSUMED from nouveau gk104_engn_status (also what nouveau's non-GSP tu102 path
// uses); not in the open 570.144 headers and unverified on TU104 under GSP-RM:
//   31 busy, 30 faulted, 28 next id is a TSG, 27:16 next id, 15 ctx switch, 14 save, 13 load,
//   12 id is a TSG, 11:0 id. The current context is `id` when loaded (13 alone) or being saved
//   (15+14), `next` when being loaded (15+13); a switch (15+14+13) involves both.
// Ids are matched against the channel's chid (channel-type contexts only) and, when the backend
// knows it, its TSG id; `tsg` counts busy engines holding a TSG context we cannot attribute.
// `solo` counts samples where an engine was busy and no other counted channel had work in
// flight (so the busy context is this channel's unless it belongs to RM or the CE presenter).
constexpr uint32_t kFenceEngines = 16, kFenceEngCounted = 8, kNoTsg = ~0u;
struct EngStatus {
    static bool Bad(uint32_t v) { return v == ~0u || (v >> 16) == 0xbadf; }   // PRI error / unmapped
    static bool Busy(uint32_t v) { return !Bad(v) && (v >> 31); }
    static bool IdCurrent(uint32_t v) { const uint32_t s = (v >> 13) & 7; return s == 1 || s == 6 || s == 7; }
    static bool NextCurrent(uint32_t v) { const uint32_t s = (v >> 13) & 7; return s == 5 || s == 7; }
    static bool Is(uint32_t id, bool tsg, uint32_t chid, uint32_t tsgid) { return tsg ? tsgid != kNoTsg && id == tsgid : id == chid; }
    static bool Holds(uint32_t v, uint32_t chid, uint32_t tsgid) {
        return (IdCurrent(v) && Is(v & 0xfff, (v >> 12) & 1, chid, tsgid)) ||
               (NextCurrent(v) && Is((v >> 16) & 0xfff, (v >> 28) & 1, chid, tsgid));
    }
    static bool HoldsTsg(uint32_t v) { return (IdCurrent(v) && ((v >> 12) & 1)) || (NextCurrent(v) && ((v >> 28) & 1)); }
};
struct FenceBusy {
    uint64_t sampled = 0, busy = 0, any_busy = 0, tsg_busy = 0, solo_busy = 0, bad = 0;
    uint64_t eng[kFenceEngCounted] = {};    // by engine index: samples where that engine held this channel's context
    uint32_t last_raw = 0, last_eng = 0;    // the first busy engine (any context) of the newest sample that had one
    uint32_t seen = 0; bool seen_valid = true;   // a new channel's semaphore starts at 0; false: the next read is a baseline
    bool Fresh(uint32_t done) const { return !(__atomic_load_n(&seen_valid, __ATOMIC_RELAXED) && __atomic_load_n(&seen, __ATOMIC_RELAXED) == done); }
    void Sample(uint32_t done, uint32_t chid, uint32_t tsgid, const uint32_t* raw, uint32_t n, bool solo) {
        if (seen_valid && done == seen) return;
        const bool baseline = !seen_valid;
        seen = done; seen_valid = true;
        if (baseline) return;
        ++sampled;
        bool mine = false, any = false, tsg = false, unread = false;
        for (uint32_t i = 0; i < n && i < kFenceEngines; ++i) {
            const uint32_t v = raw[i];
            if (EngStatus::Bad(v)) { unread = true; continue; }
            if (!EngStatus::Busy(v)) continue;
            if (!any) { last_raw = v; last_eng = i; }
            any = true;
            if (EngStatus::Holds(v, chid, tsgid)) { mine = true; if (i < kFenceEngCounted) ++eng[i]; }
            else if (tsgid == kNoTsg && EngStatus::HoldsTsg(v)) tsg = true;
        }
        busy += mine; any_busy += any; tsg_busy += tsg; solo_busy += any && solo; bad += unread;
    }
    void Reset() { const uint32_t s = seen; const bool v = seen_valid; *this = FenceBusy{}; seen = s; seen_valid = v; }
    void Rebase() { Reset(); seen_valid = false; }   // the statistics were off: the next read is a baseline, not a completion
};
struct ChanStats {
    // identity, set by the backend at channel create (kept across resets)
    bool live = false, glass = false;
    uint32_t chid = 0, pid = 0;
    // counters since the last reset
    uint64_t jobs = 0;                  // completed (retired) jobs
    uint32_t in_flight = 0, peak = 0;   // submitted, not yet retired
    Interval queue, gpu, total;
    uint64_t hist[kHistBuckets] = {};
    uint64_t active_us = 0;
    uint64_t active_since = 0;          // valid while in_flight
};
// Syncobj waits (binary and timeline) by process: how long the caller was in the ioctl, how
// it ended, and how long its 1 ms sleeps really took. The waiter rechecks its fences after
// every sleep, so last_sleep bounds "the driver completed the fence -> the waiter saw it".
constexpr uint32_t kWaitRows = 8;
struct WaitRow {
    uint32_t pid = 0; bool used = false;
    uint64_t waits = 0, ok = 0, timeouts = 0, errors = 0;
    uint64_t immediate = 0;             // returned without sleeping
    uint64_t missing = 0;               // ended with a syncobj that had no fence (never submitted)
    uint64_t timeline = 0;              // of waits: SYNCOBJ_TIMELINE_WAIT (the rest are SYNCOBJ_WAIT)
    uint64_t slept = 0, sleeps = 0;     // waits that slept, and their sleeps in total
    Interval dur, longest_sleep, last_sleep;   // microseconds; the sleep intervals over `slept`
    uint64_t hist[kHistBuckets] = {};   // of dur
};
struct Snapshot {
    WaitRow wait[kWaitRows]; uint64_t wait_unlisted = 0;   // waits from processes beyond kWaitRows

    bool enabled = false;
    uint64_t window_us = 0, any_active_us = 0, contended_us = 0;
    uint32_t active_chans = 0;
    ChanStats chan[kMaxChans];          // active_us includes the open interval up to the sample
};
struct Hooks {
    uint64_t (*now_us)();
    uint64_t (*lock)();                 // may be null (single-threaded host test)
    void (*unlock)(uint64_t);
};

class Stats {
public:
    void SetHooks(const Hooks* h) { __atomic_store_n(&hooks_, h, __ATOMIC_RELEASE); }
    // The only thing the submission path does while the statistics are off.
    bool Enabled() const { return __atomic_load_n(&on_, __ATOMIC_RELAXED); }

    // Off -> on starts a new window from nothing: jobs stamped earlier are ignored when they
    // submit or complete. On -> off freezes the window at this moment.
    void SetEnabled(bool enable) {
        Guard g(*this);
        const uint64_t t = Now(g.h);
        if (enable && !on_) { Clear(true); epoch_us_ = start_us_ = t; }
        if (!enable && on_) stop_us_ = t;
        __atomic_store_n(&on_, enable, __ATOMIC_RELAXED);
    }
    // New window. While on, jobs in flight stay in flight (their channels stay active from now).
    void Reset() {
        Guard g(*this);
        const uint64_t t = Now(g.h);
        Clear(!on_);
        for (auto& c : ch_) if (c.in_flight) { c.peak = c.in_flight; c.active_since = t; }
        any_since_ = contended_since_ = start_us_ = stop_us_ = t;
    }

    // Backend, channel create/destroy (not the hot path; called whether or not stats are on).
    void ChanOpen(uint32_t slot, uint32_t chid, uint32_t pid, bool glass) {
        if (slot >= kMaxChans) return;
        Guard g(*this);
        Retire(ch_[slot], Now(g.h));
        ch_[slot] = ChanStats{};
        ch_[slot].live = true; ch_[slot].glass = glass; ch_[slot].chid = chid; ch_[slot].pid = pid;
    }
    void ChanClose(uint32_t slot) {
        if (slot >= kMaxChans) return;
        Guard g(*this);
        Retire(ch_[slot], Now(g.h));
        ch_[slot].live = false;
    }

    // EXEC accepted. Call only when Enabled(); the result goes with the job (never 0).
    uint64_t Queued() const { return Now(__atomic_load_n(&hooks_, __ATOMIC_ACQUIRE)); }
    // chan_submit succeeded. Returns the submit stamp to keep with the in-flight entry, or 0
    // when the job is not counted (stats off, or queued before they were turned on).
    uint64_t Submit(uint32_t slot, uint64_t queued_us) {
        if (slot >= kMaxChans || !queued_us) return 0;
        Guard g(*this);
        if (!on_ || queued_us < epoch_us_) return 0;
        const uint64_t t = Now(g.h);
        ChanStats& c = ch_[slot];
        if (!c.in_flight++) {
            c.active_since = t;
            if (!active_++) any_since_ = t;
            else if (active_ == 2) contended_since_ = t;
        }
        if (c.in_flight > c.peak) c.peak = c.in_flight;
        return t;
    }
    // The job's fence was completed (success or failure) by whoever pumped the channel.
    void Complete(uint32_t slot, uint64_t queued_us, uint64_t submit_us) {
        if (slot >= kMaxChans || !submit_us) return;
        Guard g(*this);
        if (!on_ || submit_us < epoch_us_) return;
        const uint64_t t = Now(g.h);
        ChanStats& c = ch_[slot];
        const uint64_t gpu = Span(submit_us, t);
        ++c.jobs;
        c.queue.Add(Span(queued_us, submit_us)); c.gpu.Add(gpu); c.total.Add(Span(queued_us, t));
        ++c.hist[HistBucket(gpu)];
        if (c.in_flight && !--c.in_flight) EndActive(c, t);
    }

    // Statistics on, this channel has a counted job in flight and no other channel has (FenceBusy::solo).
    bool Solo(uint32_t slot) {
        if (slot >= kMaxChans) return false;
        Guard g(*this);
        return on_ && ch_[slot].in_flight && active_ == 1;
    }

    // A syncobj wait ioctl returned. rc: 0 signalled, kETIME (-62) timed out, anything else an error.
    void WaitDone(uint32_t pid, bool timeline, uint64_t start_us, uint32_t sleeps, uint64_t longest_us,
                  uint64_t last_us, int64_t rc, bool missing) {
        if (!start_us) return;
        Guard g(*this);
        if (!on_ || start_us < epoch_us_) return;
        WaitRow* row = nullptr;
        for (auto& r : waits_) if (r.used && r.pid == pid) { row = &r; break; }
        if (!row) for (auto& r : waits_) if (!r.used) { row = &r; r = WaitRow{}; r.used = true; r.pid = pid; break; }
        if (!row) { ++wait_unlisted_; return; }
        const uint64_t d = Span(start_us, Now(g.h));
        ++row->waits; row->dur.Add(d); ++row->hist[HistBucket(d)];
        if (rc == 0) ++row->ok; else if (rc == -62) ++row->timeouts; else ++row->errors;
        if (timeline) ++row->timeline;
        if (missing) ++row->missing;
        if (!sleeps) ++row->immediate;
        else { ++row->slept; row->sleeps += sleeps; row->longest_sleep.Add(longest_us); row->last_sleep.Add(last_us); }
    }

    void Sample(Snapshot* out) {
        Guard g(*this);
        for (uint32_t i = 0; i < kWaitRows; ++i) out->wait[i] = waits_[i];
        out->wait_unlisted = wait_unlisted_;
        const uint64_t t = on_ ? Now(g.h) : stop_us_;
        out->enabled = on_;
        out->window_us = Span(start_us_, t);
        out->active_chans = active_;
        out->any_active_us = any_us_ + (active_ ? Span(any_since_, t) : 0);
        out->contended_us = contended_us_ + (active_ >= 2 ? Span(contended_since_, t) : 0);
        for (uint32_t i = 0; i < kMaxChans; ++i) {
            out->chan[i] = ch_[i];
            if (ch_[i].in_flight) out->chan[i].active_us += Span(ch_[i].active_since, t);
        }
    }

private:
    struct Guard {
        Stats& s; const Hooks* h; uint64_t flags = 0;
        explicit Guard(Stats& stats) : s(stats), h(__atomic_load_n(&stats.hooks_, __ATOMIC_ACQUIRE)) { if (h && h->lock) flags = h->lock(); }
        ~Guard() { if (h && h->lock) h->unlock(flags); }
    };
    static uint64_t Now(const Hooks* h) { const uint64_t t = h ? h->now_us() : 0; return t ? t : 1; }
    static uint64_t Span(uint64_t from, uint64_t to) { return to > from ? to - from : 0; }
    void EndActive(ChanStats& c, uint64_t t) {
        c.active_us += Span(c.active_since, t);
        if (active_ == 2) contended_us_ += Span(contended_since_, t);
        if (active_ && !--active_) any_us_ += Span(any_since_, t);
    }
    void Retire(ChanStats& c, uint64_t t) { if (c.in_flight) { c.in_flight = 0; EndActive(c, t); } }
    // Zero the counters and keep each channel's identity; `flight` also forgets jobs in flight.
    void Clear(bool flight) {
        for (auto& c : ch_) {
            ChanStats n;
            n.live = c.live; n.glass = c.glass; n.chid = c.chid; n.pid = c.pid;
            if (!flight) { n.in_flight = c.in_flight; n.active_since = c.active_since; }
            c = n;
        }
        for (auto& r : waits_) r = WaitRow{};
        wait_unlisted_ = 0;
        if (flight) active_ = 0;
        any_us_ = contended_us_ = 0;
    }

    const Hooks* hooks_ = nullptr;
    bool on_ = false;
    uint32_t active_ = 0;               // channels with a job in flight
    uint64_t epoch_us_ = 0;             // last off -> on
    uint64_t start_us_ = 0, stop_us_ = 0;
    uint64_t any_us_ = 0, any_since_ = 0, contended_us_ = 0, contended_since_ = 0;
    ChanStats ch_[kMaxChans];
    WaitRow waits_[kWaitRows]; uint64_t wait_unlisted_ = 0;
};

inline Stats g_stats;   // one GPU

// On the waiter's stack, around a syncobj wait loop. Does nothing while the statistics are off.
struct WaitProbe {
    uint64_t start = 0, sleep_begin = 0, longest = 0, last = 0; uint32_t sleeps = 0;
    WaitProbe() { if (g_stats.Enabled()) start = g_stats.Queued(); }
    void BeforeSleep() { if (start) sleep_begin = g_stats.Queued(); }
    void AfterSleep() {
        if (!start) return;
        const uint64_t now = g_stats.Queued();
        last = now > sleep_begin ? now - sleep_begin : 0;
        if (last > longest) longest = last;
        ++sleeps;
    }
    void Done(uint32_t pid, bool timeline, int64_t rc, bool missing) {
        if (start) g_stats.WaitDone(pid, timeline, start, sleeps, longest, last, rc, missing);
    }
};

}  // namespace brook::nvgpustats
