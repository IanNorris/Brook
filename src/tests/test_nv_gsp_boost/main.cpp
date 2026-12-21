// nv_gsp_boost.h: the PERF_BOOST and RATED_TDP encodings match the public ctrl2080perf.h layout,
// the parser refuses RM's and the WAR client and bad durations, and the undo record restores each
// client's first-seen action once.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "nv_gsp_boost.h"

using namespace brook::nvboost;

// paramSize from the GSP-RM 570.144 TU10x exported method table (ref/perf-p8-tmp/methods.txt).
static void TestIds() {
    assert(kPerfBoost == 0x2080200au && kRatedTdpGetControl == 0x2080206eu && kRatedTdpSetControl == 0x2080206fu);
    assert(sizeof(BoostParams) == 8 && sizeof(RatedTdpControl) == 12);
    // All in the subdevice PERF interface (0x20), none INTERNAL or CLK.
    for (uint32_t id : {kPerfBoost, kRatedTdpGetControl, kRatedTdpSetControl, kCurrentPstate})
        assert((id >> 16) == 0x2080u && ((id >> 8) & 0xffu) == 0x20u);
}

static void TestBoost() {
    // ctrl2080perf.h: CMD 1:0 (CLEAR 0, BOOST_1LEVEL 1, BOOST_TO_MAX 2), CUDA 4:4, ASYNC 5:5, CUDA_PRIORITY 6:6.
    BoostParams b = EncodeBoost(BoostRequest::Cuda);
    assert(b.flags == 0x52u && b.duration == 60u);
    assert((b.flags & 3u) == 2u && (b.flags >> 4 & 1u) && !(b.flags >> 5 & 1u) && (b.flags >> 6 & 1u));
    b = EncodeBoost(BoostRequest::Cuda, 120);
    assert(b.duration == 120u);
    b = EncodeBoost(BoostRequest::Cuda, 0);          // never "0 s" or the INFINITE sentinel
    assert(b.duration == 60u);
    b = EncodeBoost(BoostRequest::Cuda, 0xffffffffu);
    assert(b.duration == 60u);
    b = EncodeBoost(BoostRequest::Cuda, 3601);
    assert(b.duration == 60u);
    b = EncodeBoost(BoostRequest::CudaClear);
    assert(b.flags == 0x10u && b.duration == 0u);
    b = EncodeBoost(BoostRequest::PublicClear);
    assert(b.flags == 0u && b.duration == 0u);
}

static void TestParse() {
    TdpRequest r;
    assert(!ParseTdpSet("global floor", r));
    assert(r.client == 2 && r.action == 4 && r.vpstate == 0 && r.seconds == 300);
    assert(!ParseTdpSet("os lock turbo 120", r));
    assert(r.client == 3 && r.action == 3 && r.vpstate == 1 && r.seconds == 120);
    assert(!ParseTdpSet("  profile default rated 3600", r));
    assert(r.client == 4 && r.action == 0 && r.vpstate == 0 && r.seconds == 3600);
    assert(!ParseTdpSet("global exceed 10", r) && r.action == 1 && r.seconds == 10 && r.vpstate == 0);
    assert(!ParseTdpSet("global limit", r) && r.action == 2);
    // Refusals.
    assert(ParseTdpSet("rm floor", r));
    assert(ParseTdpSet("war default", r));
    assert(ParseTdpSet("", r));
    assert(ParseTdpSet("global", r));
    assert(ParseTdpSet("global flor", r));
    assert(ParseTdpSet("globalfloor", r));
    assert(ParseTdpSet("global floor 9", r));
    assert(ParseTdpSet("global floor 3601", r));
    assert(ParseTdpSet("global floor 99999999999", r));
    assert(ParseTdpSet("global floor 60 x", r));
    assert(ParseTdpSet("global floor turbo rated", r));
    assert(ParseTdpSet("global floor -5", r));
    const RatedTdpControl c = EncodeTdpSet(TdpRequest{2, 4, 1, 60});
    assert(c.client == 2 && c.input == 4 && c.vPstateType == 1);
    const RatedTdpControl g = EncodeTdpGet(3);
    assert(g.client == 3 && g.input == ~0u && g.vPstateType == ~0u);
}

static void TestNames() {
    for (uint32_t c = 0; c < kTdpClientCount; ++c) assert(strcmp(TdpClientName(c), "unknown"));
    for (uint32_t a = 0; a < kTdpActionCount; ++a) { assert(strcmp(TdpActionName(a), "unknown")); assert(strcmp(TdpActionEffect(a), "unknown")); }
    assert(!strcmp(TdpActionName(5), "unknown") && !strcmp(TdpClientName(5), "unknown") && !strcmp(TdpVpstateName(2), "unknown"));
    assert(!TdpClientSettable(0) && !TdpClientSettable(1) && TdpClientSettable(2) && TdpClientSettable(3) && TdpClientSettable(4) && !TdpClientSettable(5));
}

static void TestUndo() {
    TdpUndo u;
    assert(!u.Any() && !u.Expired(1000));
    TdpRequest r{2, 4, 0, 300};
    u.Note(2, true, 1, r, 1000);                 // GLOBAL was FORCE_EXCEED, now FLOOR
    assert(u.Any() && u.original[2] == 1 && u.current[2] == 4 && u.deadline_ms == 301000);
    r = TdpRequest{2, 3, 1, 600};
    u.Note(2, true, 4, r, 2000);                 // a second change keeps the first original and the earlier deadline
    assert(u.original[2] == 1 && u.current[2] == 3 && u.vpstate[2] == 1 && u.deadline_ms == 301000);
    r = TdpRequest{3, 4, 0, 10};
    u.Note(3, false, 0, r, 5000);                // GET failed: restore sends DEFAULT
    assert(u.original[3] == 0 && u.deadline_ms == 15000);
    u.Note(4, true, 77, TdpRequest{4, 2, 0, 60}, 5000);   // an out-of-range readback is treated as unknown
    assert(u.original[4] == 0);
    assert(!u.Expired(14999) && u.Expired(15000));
    const RatedTdpControl back = u.RestoreFor(2);
    assert(back.client == 2 && back.input == 1 && back.vPstateType == 0);
    u.Forget(2); u.Forget(3);
    assert(u.Any() && u.deadline_ms);
    u.Forget(4);
    assert(!u.Any() && !u.deadline_ms && !u.Expired(1u << 30));
    u.Note(9, true, 0, r, 0);                    // out of range: ignored
    assert(!u.Any());
}

int main() {
    TestIds(); TestBoost(); TestParse(); TestNames(); TestUndo();
    std::puts("test_nv_gsp_boost: ok");
    return 0;
}
