#pragma once
// Glass (the desktop compositor) GPU scheduling: the live priority switch for
// its channel group and the always-on GPU timeline of its submissions.
//
// Why: BG3 shares the graphics engine with Glass. One ~1.9 ms excursion moves
// around inside most BG3 frames and coincides with Glass waiting on its own GPU
// work (T28 group gap, T29 phase). Proving or refuting that Glass execution
// causes it needs Glass begin/end times on the same clock as the game's
// breadcrumbs, and an A/B of the priority group inside one boot.
//
// Clock: host-class semaphore releases with RELEASE_TIMESTAMP write the GPU's
// PTIMER in nanoseconds 8 bytes after the payload. NVK's Brook breadcrumbs use
// the same releases (front-end stamps) and 3D report semaphores, which also
// report PTIMER, and calibrate it with the private GETPARAM that returns
// NvdPtimerNs(). Records here are therefore directly comparable with the
// T28/T29 BG3 command-buffer boundaries.
//
// Everything here is pure logic, so the host tests cover it; the kernel glue
// is in nv_gsp_live.cpp.
#include <stdint.h>
#include "nvrm_r570_obj.h"

namespace brook::nvgsp::glass {

// ---- Priority group ------------------------------------------------------
// RM gives every new channel group interleave MEDIUM and the Volta+ default
// timeslice (128 << scale 3 = 1024 us); an ordinary NVK channel (BG3's) runs
// with exactly these. "Off" restores them on the live Glass group, which
// schedules it like any other channel without recreating it.
inline constexpr uint32_t kInterleaveLow = 0, kInterleaveMedium = 1, kInterleaveHigh = 2;
inline constexpr uint32_t kRmDefaultInterleave = kInterleaveMedium;
inline constexpr uint64_t kRmDefaultTimesliceUs = 1024;
// The Glass setting since int30: interleave HIGH with a 2 ms slice, enough
// for one composite to finish inside a single slice.
inline constexpr uint64_t kPriorityTimesliceUs = 2000;

struct PriorityLevels {
    uint32_t interleave;
    uint64_t timesliceUs;
};
constexpr PriorityLevels LevelsFor(bool priority) {
    return priority ? PriorityLevels{kInterleaveHigh, kPriorityTimesliceUs}
                    : PriorityLevels{kRmDefaultInterleave, kRmDefaultTimesliceUs};
}
constexpr const char* InterleaveName(uint32_t level) {
    return level == kInterleaveLow ? "low" : level == kInterleaveMedium ? "medium" :
           level == kInterleaveHigh ? "high" : "unknown";
}

// What one live change achieved. A group that RM refused to change keeps its
// old levels; the policy still applies to the next Glass channel (a restart).
// The SET controls decide the result; the readback only confirms it. GSP-RM
// 570 on the 2080 answers NV_ERR_NOT_SUPPORTED to GET_INTERLEAVE_LEVEL while
// accepting SET_INTERLEAVE_LEVEL (T34: Glass p50 3.4 ms on vs 4.7 ms off, so
// the SET takes effect), hence AppliedUnverified rather than a refusal.
enum class LiveResult : uint8_t {
    Applied,            // both controls accepted and read back as requested
    AppliedUnverified,  // both controls accepted; RM cannot report one of them
    NoGroup,            // the live Glass channel has no group: next Glass start
    Refused,            // RM rejected a SET control: next Glass start
    Mismatch,           // RM accepted but reports other values
    NoChannel,          // Glass has no NV channel yet
    Unavailable,        // no RM this boot
};
constexpr const char* LiveResultName(LiveResult r) {
    switch (r) {
    case LiveResult::Applied: return "applied live";
    case LiveResult::AppliedUnverified: return "applied live (RM accepted both controls; this GSP-RM cannot read one back)";
    case LiveResult::NoGroup: return "pending: Glass channel has no priority group, applies at the next Glass start";
    case LiveResult::Refused: return "pending: RM refused the live change, applies at the next Glass start";
    case LiveResult::Mismatch: return "RM accepted the change but reports different levels";
    case LiveResult::NoChannel: return "no live Glass channel; applies when Glass starts";
    case LiveResult::Unavailable: return "GSP-RM is not running";
    }
    return "unknown";
}

// NV_ERR_NOT_SUPPORTED, the RM status for a control this firmware lacks.
inline constexpr uint32_t kRmStatusNotSupported = 0x56;

// One GET control's outcome. Unsupported is a property of the firmware, not
// a failure of the change.
enum class Readback : uint8_t { NotRead, Ok, Unsupported, Failed };
constexpr Readback ClassifyReadback(bool ok, uint32_t rmStatus) {
    return ok ? Readback::Ok : rmStatus == kRmStatusNotSupported ? Readback::Unsupported : Readback::Failed;
}
constexpr const char* ReadbackName(Readback r) {
    return r == Readback::Ok ? "ok" : r == Readback::Unsupported ? "unsupported by GSP-RM" :
           r == Readback::Failed ? "failed" : "not read";
}

// One Glass group's live outcome: the SET (when this was a change) and the
// two independent GETs.
struct GroupOutcome {
    bool setAttempted = false, setOk = true;
    Readback interleave = Readback::NotRead, timeslice = Readback::NotRead;
    PriorityLevels rm{};   // fields valid where the matching readback is Ok
};
// Per-group verdict against the wanted levels. A status query (no SET) of a
// group whose readback is unsupported reports AppliedUnverified when the
// last change was accepted, since nothing contradicts it.
constexpr LiveResult ClassifyGroup(const GroupOutcome& g, PriorityLevels want) {
    if (g.setAttempted && !g.setOk) return LiveResult::Refused;
    if ((g.interleave == Readback::Ok && g.rm.interleave != want.interleave) ||
        (g.timeslice == Readback::Ok && g.rm.timesliceUs != want.timesliceUs))
        return LiveResult::Mismatch;
    if (g.interleave == Readback::Ok && g.timeslice == Readback::Ok) return LiveResult::Applied;
    return LiveResult::AppliedUnverified;
}
// Combine groups: the worst verdict wins (Refused > Mismatch > unverified > applied).
constexpr LiveResult Worse(LiveResult a, LiveResult b) {
    auto rank = [](LiveResult r) {
        return r == LiveResult::Refused ? 3 : r == LiveResult::Mismatch ? 2 : r == LiveResult::AppliedUnverified ? 1 : 0;
    };
    return rank(b) > rank(a) ? b : a;
}

// The Glass channel is always created in its own group (with the RM default
// levels when the policy is off, which schedules exactly like a stock
// channel), so the switch stays live in both directions.

// ---- GPU timeline --------------------------------------------------------
// Per Glass channel, a 16 KiB sysmem region: push words for the begin/end
// releases, the releases themselves, and CPU submit times (not GPU-visible).
inline constexpr uint32_t kSlots = 128;                 // == kGpuPushSlots: seq % kSlots
inline constexpr uint32_t kPushSlotBytes = 64;          // begin push at +0, end push at +32
inline constexpr uint32_t kPushEndOffset = 32;
inline constexpr uint32_t kReleaseOffset = kSlots * kPushSlotBytes;        // 0x2000
inline constexpr uint32_t kEntryBytes = 32;
inline constexpr uint32_t kSubmitOffset = kReleaseOffset + kSlots * kEntryBytes;   // 0x3000
inline constexpr uint32_t kGpuVisibleBytes = kSubmitOffset;
inline constexpr uint32_t kRegionBytes = 0x4000;
inline constexpr uint64_t kRegionVaOffset = 0x8000;    // inside the channel's 64 KiB ring window
inline constexpr uint32_t kStampWords = 6;   // SEM_ADDR_LO..PAYLOAD_LO (1+3) + SEM_EXECUTE (1+1)
static_assert(kSubmitOffset + kSlots * sizeof(uint64_t) <= kRegionBytes);
static_assert(kStampWords * 4 <= kPushEndOffset && kPushEndOffset + kStampWords * 4 <= kPushSlotBytes);
// Two more GPFIFO entries per Glass job: the begin and the end stamp.
inline constexpr uint32_t kExtraGpEntries = 2;

struct Release { uint32_t payload, pad; uint64_t ns; };   // a 16-byte release with timestamp
struct Entry { Release begin, end; };
static_assert(sizeof(Release) == 16 && sizeof(Entry) == kEntryBytes);

// Begin: no WFI, so the stamp is taken as soon as the channel's host front
// end reaches the job, i.e. when the Glass group holds the runlist slot. End:
// WFI, so it lands after the graphics engine finished the job's methods.
inline uint32_t* EmitStamp(uint32_t* push, uint64_t address, uint32_t seq, bool waitIdle) {
    namespace h = rm570::host;
    *push++ = h::IncHeader(0, h::SEM_ADDR_LO, 3);
    *push++ = uint32_t(address);
    *push++ = uint32_t(address >> 32);
    *push++ = seq;
    *push++ = h::IncHeader(0, h::SEM_EXECUTE, 1);
    *push++ = h::SEM_EXECUTE_RELEASE | h::SEM_EXECUTE_RELEASE_TIMESTAMP |
              (waitIdle ? h::SEM_EXECUTE_RELEASE_WFI : 0);
    return push;
}
inline constexpr uint32_t Slot(uint32_t seq) { return seq % kSlots; }
inline constexpr uint32_t PushOffset(uint32_t seq, bool end) { return Slot(seq) * kPushSlotBytes + (end ? kPushEndOffset : 0); }
inline constexpr uint32_t BeginOffset(uint32_t seq) { return kReleaseOffset + Slot(seq) * kEntryBytes; }
inline constexpr uint32_t EndOffset(uint32_t seq) { return BeginOffset(seq) + 16; }
inline constexpr uint32_t SubmitOffset(uint32_t seq) { return kSubmitOffset + Slot(seq) * 8; }

struct Record {
    uint32_t chid = 0, seq = 0;
    uint64_t submit_ns = 0, begin_ns = 0, end_ns = 0;   // PTIMER ns
};

enum class StampCheck : uint8_t { Ok, Missing, Implausible };
// A slot is valid only when both releases carry this job's seqno; anything
// else is an older job's stamps (a skipped release) and is counted, not used.
inline StampCheck Validate(const Entry& e, uint32_t seq) {
    if (e.begin.payload != seq || e.end.payload != seq) return StampCheck::Missing;
    if (!e.begin.ns || e.end.ns < e.begin.ns) return StampCheck::Implausible;
    return StampCheck::Ok;
}

// The newest seqno to harvest after `last`, never more than one ring behind
// `done` (older slots have been overwritten).
inline uint32_t HarvestFrom(uint32_t last, uint32_t done) {
    const uint32_t behind = done - last;
    return behind > kSlots ? done - kSlots : last;
}

inline constexpr uint32_t kRecords = 1024;

struct Percentiles { uint32_t n = 0; uint64_t p50 = 0, p95 = 0, max = 0; };

// In-place insertion sort; n <= kRecords and the caller is a serialized verb.
inline Percentiles Summarize(uint64_t* v, uint32_t n) {
    for (uint32_t i = 1; i < n; ++i) {
        const uint64_t x = v[i];
        uint32_t j = i;
        while (j && v[j - 1] > x) { v[j] = v[j - 1]; --j; }
        v[j] = x;
    }
    Percentiles p;
    p.n = n;
    if (!n) return p;
    p.p50 = v[(n - 1) / 2];
    p.p95 = v[(uint64_t(n - 1) * 95) / 100];
    p.max = v[n - 1];
    return p;
}

class Timeline {
public:
    void Add(const Record& r) {
        records_[head_ % kRecords] = r;
        ++head_;
    }
    void NoteMissing(uint64_t n = 1) { missing_ += n; }
    void NoteImplausible() { ++implausible_; }
    void Reset() { head_ = 0; missing_ = implausible_ = 0; }
    uint64_t Total() const { return head_; }
    uint32_t Held() const { return head_ < kRecords ? uint32_t(head_) : kRecords; }
    uint64_t Missing() const { return missing_; }
    uint64_t Implausible() const { return implausible_; }
    // i = 0 is the oldest retained record.
    const Record& At(uint32_t i) const { return records_[(head_ - Held() + i) % kRecords]; }

    struct Summary { Percentiles duration, queue, gap; uint32_t gaps = 0; };
    // gap: begin of a job minus the end of the previous job on the same
    // channel, i.e. GPU time Glass did not hold between two of its jobs.
    // queue: GPU begin minus CPU submit (both PTIMER), the wait for the slot.
    Summary Summarize(uint64_t* scratch) const {
        Summary s;
        const uint32_t n = Held();
        for (uint32_t i = 0; i < n; ++i) scratch[i] = At(i).end_ns - At(i).begin_ns;
        s.duration = glass::Summarize(scratch, n);
        uint32_t q = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const Record& r = At(i);
            if (r.submit_ns && r.begin_ns >= r.submit_ns) scratch[q++] = r.begin_ns - r.submit_ns;
        }
        s.queue = glass::Summarize(scratch, q);
        uint32_t g = 0;
        for (uint32_t i = 1; i < n; ++i) {
            const Record& a = At(i - 1);
            const Record& b = At(i);
            if (a.chid == b.chid && b.seq == a.seq + 1 && b.begin_ns >= a.end_ns) scratch[g++] = b.begin_ns - a.end_ns;
        }
        s.gaps = g;
        s.gap = glass::Summarize(scratch, g);
        return s;
    }

private:
    Record records_[kRecords]{};
    uint64_t head_ = 0, missing_ = 0, implausible_ = 0;
};

}  // namespace brook::nvgsp::glass
