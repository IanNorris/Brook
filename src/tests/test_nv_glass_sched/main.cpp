// Glass scheduling (nv_gsp/nv_glass_sched.h, nv_glass_light.h): the priority
// levels for the live switch, the GPU stamp layout and push words, harvest
// validation, the timeline summary, and which heads a light sibling present
// may skip.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "nv_gsp/nv_glass_sched.h"
#include "nv_glass_light.h"

using namespace brook::nvgsp;
namespace gl = brook::nvgsp::glass;

static void TestLevels() {
    // On is the int30 setting; off is exactly what RM gives a new group.
    static_assert(gl::LevelsFor(true).interleave == rm570::NVA06C_CTRL_INTERLEAVE_LEVEL_HIGH);
    static_assert(gl::LevelsFor(true).timesliceUs == 2000);
    static_assert(gl::LevelsFor(false).interleave == rm570::NVA06C_CTRL_INTERLEAVE_LEVEL_MEDIUM);
    static_assert(gl::LevelsFor(false).timesliceUs == 1024);
    assert(!strcmp(gl::InterleaveName(2), "high") && !strcmp(gl::InterleaveName(1), "medium") &&
           !strcmp(gl::InterleaveName(7), "unknown"));
    assert(strstr(gl::LiveResultName(gl::LiveResult::Refused), "next Glass start"));
    assert(strstr(gl::LiveResultName(gl::LiveResult::NoGroup), "next Glass start"));
    assert(!strstr(gl::LiveResultName(gl::LiveResult::AppliedUnverified), "pending"));
}

static void TestReadbackClassification() {
    using R = gl::Readback;
    const auto on = gl::LevelsFor(true), off = gl::LevelsFor(false);
    assert(gl::ClassifyReadback(true, 0) == R::Ok);
    assert(gl::ClassifyReadback(false, gl::kRmStatusNotSupported) == R::Unsupported);
    assert(gl::ClassifyReadback(false, 0x1f) == R::Failed);
    // T34 on GSP-RM 570: SET accepted, GET_INTERLEAVE unsupported, GET_TIMESLICE ok.
    gl::GroupOutcome t34;
    t34.setAttempted = true; t34.setOk = true;
    t34.interleave = R::Unsupported; t34.timeslice = R::Ok; t34.rm.timesliceUs = on.timesliceUs;
    assert(gl::ClassifyGroup(t34, on) == gl::LiveResult::AppliedUnverified);
    // A status query (no SET) on that firmware is not a refusal either.
    gl::GroupOutcome q = t34; q.setAttempted = false;
    assert(gl::ClassifyGroup(q, on) == gl::LiveResult::AppliedUnverified);
    // The supported timeslice readback still catches a mismatch.
    assert(gl::ClassifyGroup(t34, off) == gl::LiveResult::Mismatch);
    // A refused SET wins, whatever the readback says.
    gl::GroupOutcome refused = t34; refused.setOk = false;
    assert(gl::ClassifyGroup(refused, on) == gl::LiveResult::Refused);
    // Both readbacks ok and matching: verified.
    gl::GroupOutcome full; full.setAttempted = true;
    full.interleave = R::Ok; full.timeslice = R::Ok; full.rm = on;
    assert(gl::ClassifyGroup(full, on) == gl::LiveResult::Applied);
    full.rm.interleave = off.interleave;
    assert(gl::ClassifyGroup(full, on) == gl::LiveResult::Mismatch);
    // Worst group wins.
    assert(gl::Worse(gl::LiveResult::Applied, gl::LiveResult::AppliedUnverified) == gl::LiveResult::AppliedUnverified);
    assert(gl::Worse(gl::LiveResult::Refused, gl::LiveResult::Mismatch) == gl::LiveResult::Refused);
    assert(gl::Worse(gl::LiveResult::AppliedUnverified, gl::LiveResult::Applied) == gl::LiveResult::AppliedUnverified);
}

static void TestLayout() {
    // Push slots, releases and CPU submit times never overlap, and the GPU
    // window stays inside the channel's 64 KiB ring VA after the kernel push.
    static_assert(gl::kReleaseOffset == 0x2000 && gl::kSubmitOffset == 0x3000 && gl::kRegionBytes == 0x4000);
    static_assert(gl::kRegionVaOffset >= 0x3000 + 0x4000);   // after the largest (cached) kernel push area
    static_assert(gl::kRegionVaOffset + gl::kGpuVisibleBytes <= 0x10000);
    for (uint32_t seq : {0u, 1u, 127u, 128u, 129u, 0xffffffffu}) {
        assert(gl::PushOffset(seq, false) + gl::kStampWords * 4 <= gl::PushOffset(seq, true));
        assert(gl::PushOffset(seq, true) + gl::kStampWords * 4 <= gl::kReleaseOffset);
        assert(gl::EndOffset(seq) == gl::BeginOffset(seq) + 16 && gl::EndOffset(seq) + 16 <= gl::kSubmitOffset);
        assert(gl::SubmitOffset(seq) + 8 <= gl::kRegionBytes);
    }
    assert(gl::Slot(129) == 1 && gl::BeginOffset(129) == gl::BeginOffset(1));
}

static void TestStampWords() {
    uint32_t w[8] = {};
    namespace h = rm570::host;
    const uint64_t address = 0x0000009000018000ull + 0x2020;
    uint32_t* end = gl::EmitStamp(w, address, 77, false);
    assert(end - w == gl::kStampWords);
    assert(w[0] == h::IncHeader(0, h::SEM_ADDR_LO, 3) && w[1] == uint32_t(address) && w[2] == uint32_t(address >> 32));
    assert(w[3] == 77 && w[4] == h::IncHeader(0, h::SEM_EXECUTE, 1));
    // Begin: timestamp, no WFI (so it does not wait for the previous job).
    assert(w[5] == (h::SEM_EXECUTE_RELEASE | h::SEM_EXECUTE_RELEASE_TIMESTAMP));
    gl::EmitStamp(w, address, 78, true);
    assert(w[5] == (h::SEM_EXECUTE_RELEASE | h::SEM_EXECUTE_RELEASE_TIMESTAMP | h::SEM_EXECUTE_RELEASE_WFI));
}

static void TestValidate() {
    gl::Entry e{{5, 0, 1000}, {5, 0, 1500}};
    assert(gl::Validate(e, 5) == gl::StampCheck::Ok);
    assert(gl::Validate(e, 133) == gl::StampCheck::Missing);   // same slot, an older job's stamps
    e.end.payload = 4;
    assert(gl::Validate(e, 5) == gl::StampCheck::Missing);     // the end release has not landed
    e = {{6, 0, 2000}, {6, 0, 1999}};
    assert(gl::Validate(e, 6) == gl::StampCheck::Implausible);
    e = {{6, 0, 0}, {6, 0, 10}};
    assert(gl::Validate(e, 6) == gl::StampCheck::Implausible);
}

static void TestHarvestFrom() {
    assert(gl::HarvestFrom(10, 12) == 10);
    assert(gl::HarvestFrom(10, 10 + gl::kSlots) == 10);
    assert(gl::HarvestFrom(10, 11 + gl::kSlots) == 11);        // the oldest slot was reused
    assert(gl::HarvestFrom(0xfffffff0u, 5) == 0xfffffff0u);   // seqno wrap
}

static void TestSummarize() {
    uint64_t v[] = {9, 1, 5, 3, 7, 2, 8, 4, 6, 10};
    const auto p = gl::Summarize(v, 10);
    assert(p.n == 10 && p.p50 == 5 && p.p95 == 9 && p.max == 10);
    for (uint32_t i = 1; i < 10; ++i) assert(v[i - 1] <= v[i]);
    assert(gl::Summarize(v, 0).n == 0 && gl::Summarize(v, 1).p50 == 1);
}

static void TestTimeline() {
    static gl::Timeline t;
    static uint64_t scratch[gl::kRecords];
    assert(t.Held() == 0 && t.Summarize(scratch).duration.n == 0);
    // Jobs every 16.6 ms lasting 4 ms, queued 300 us behind their submit.
    for (uint32_t i = 0; i < 10; ++i) {
        const uint64_t begin = 1'000'000 + uint64_t(i) * 16'600'000;
        t.Add({9, 100 + i, begin - 300'000, begin, begin + 4'000'000});
    }
    auto s = t.Summarize(scratch);
    assert(s.duration.n == 10 && s.duration.p50 == 4'000'000 && s.duration.max == 4'000'000);
    assert(s.queue.n == 10 && s.queue.p50 == 300'000);
    assert(s.gaps == 9 && s.gap.p50 == 12'600'000);
    // A seqno jump or another channel never forms a gap.
    t.Add({9, 200, 0, 300'000'000, 300'001'000});
    t.Add({10, 201, 0, 300'002'000, 300'003'000});
    s = t.Summarize(scratch);
    assert(s.gaps == 9 && s.queue.n == 10);
    // The ring keeps the newest kRecords.
    for (uint32_t i = 0; i < gl::kRecords + 5; ++i) t.Add({9, 1000 + i, 0, 1, 2});
    assert(t.Total() == 12 + gl::kRecords + 5 && t.Held() == gl::kRecords);
    assert(t.At(0).seq == 1005 && t.At(gl::kRecords - 1).seq == 1000 + gl::kRecords + 4);
    t.NoteMissing(3); t.NoteImplausible();
    assert(t.Missing() == 3 && t.Implausible() == 1);
    t.Reset();
    assert(t.Total() == 0 && t.Held() == 0 && t.Missing() == 0);
}

static void TestLightHeads() {
    brook::NvGlassLightHeads l;
    constexpr uint64_t owner = 0x41, display = 7, inc = 99;
    constexpr uint32_t window = 3;
    assert(!l.Shows(0, owner, display, window, inc));
    // The fullscreen copy put the game on head 0.
    l.NotePresented(1u << 0, true, owner, display, window, inc);
    assert(l.Shows(0, owner, display, window, inc));
    assert(!l.Shows(1, owner, display, window, inc));
    assert(!l.Shows(0, owner + 1, display, window, inc) && !l.Shows(0, owner, display + 1, window, inc) &&
           !l.Shows(0, owner, display, window + 1, inc) && !l.Shows(0, owner, display, window, inc + 1));
    assert(!l.Shows(0, 0, display, window, inc) && !l.Shows(5, owner, display, window, inc));
    // A sibling present on head 1 leaves head 0 alone.
    l.NotePresented(1u << 1, false, owner, display, 0, 0);
    assert(l.Shows(0, owner, display, window, inc));
    // An ordinary composed frame on head 0 means it no longer shows the copy.
    l.NotePresented(1u << 0, false, owner, display, 0, 0);
    assert(!l.Shows(0, owner, display, window, inc));
    l.NotePresented(3u, true, owner, display, window, inc);
    assert(l.Shows(1, owner, display, window, inc));
    l.ForgetAll();
    assert(!l.Shows(0, owner, display, window, inc) && !l.Shows(1, owner, display, window, inc));
}

// T34: lock contention in the sibling check refused 20% of light copies
// with EOPNOTSUPP (a full two-head composite each). Busy is now a retry.
static void TestSiblingCheck() {
    using C = brook::NvGlassSiblingCheck;
    using R = brook::NvGlassRetained;
    assert(brook::ClassifySibling(true, true, true, false, R::Current) == C::Current);
    assert(brook::ClassifySibling(true, true, true, false, R::Busy) == C::Busy);
    assert(brook::ClassifySibling(true, true, true, false, R::Stale) == C::Stale);
    // Permanent causes win over a busy lock, so the counter names them.
    assert(brook::ClassifySibling(false, true, true, false, R::Busy) == C::Unrouted);
    assert(brook::ClassifySibling(true, false, true, false, R::Busy) == C::LeaseInactive);
    assert(brook::ClassifySibling(true, true, false, false, R::Busy) == C::NoLeasedFrame);
    assert(brook::ClassifySibling(true, true, true, true, R::Busy) == C::NeedsRepair);
    assert(brook::NvGlassSiblingErrno(C::Current) == 0);
    assert(brook::NvGlassSiblingErrno(C::Busy) == -11);
    for (C c : {C::Unrouted, C::LeaseInactive, C::NoLeasedFrame, C::NeedsRepair, C::Stale})
        assert(brook::NvGlassSiblingErrno(c) == -95);
    // Direct scanout beside a composed head: the same rule. A busy lock was a
    // refusal here, which redrew both screens for each lost try.
    assert(brook::NvGlassSiblingErrno(brook::NvGlassDirectSiblingCheck(true, R::Current)) == 0);
    assert(brook::NvGlassSiblingErrno(brook::NvGlassDirectSiblingCheck(true, R::Busy)) == -11);
    assert(brook::NvGlassSiblingErrno(brook::NvGlassDirectSiblingCheck(true, R::Stale)) == -95);
    assert(brook::NvGlassSiblingErrno(brook::NvGlassDirectSiblingCheck(false, R::Busy)) == -95);
    assert(!strcmp(brook::NvGlassSiblingCheckName(C::Busy), "lock_busy"));
    static_assert(uint32_t(C::Count) == 7);
}

int main() {
    TestLevels();
    TestSiblingCheck();
    TestReadbackClassification();
    TestLayout();
    TestStampWords();
    TestValidate();
    TestHarvestFrom();
    TestSummarize();
    TestTimeline();
    TestLightHeads();
    std::puts("test_nv_glass_sched: ok");
    return 0;
}
