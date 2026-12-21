// `nv-gsp clk status` control table and parameter encode/decode (nv_gsp_clk.h): every control is a
// read-only GET with the parameter size the GSP-RM 570.144 TU10x method table records, internal
// controls go to RM's internal client, nothing from the absent CLK interface is sent, and the
// bus, rated-TDP and pstate helpers decode as the public SDK headers define.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nv_gsp_clk.h"

using namespace brook::nvclk;

// paramSize from the firmware's exported method table (ref/perf-p8-tmp/methods.txt).
struct Recorded { uint32_t id, bytes; };
constexpr Recorded kFirmware[] = {
    {0x20802068u, 4}, {0x2080205au, 4}, {0x2080206eu, 12}, {0x20801823u, 420},
    {0x20802609u, 8}, {0x20800a81u, 4}, {0x20800a80u, 16},
};

static void TestTable() {
    assert(kControlCount == sizeof(kFirmware) / sizeof(kFirmware[0]));
    for (uint32_t i = 0; i < kControlCount; ++i) {
        const Control& c = kControls[i];
        bool found = false;
        for (const Recorded& r : kFirmware) if (r.id == c.id) { assert(r.bytes == c.param_bytes); found = true; }
        assert(found);                                             // the firmware exports it
        assert(strstr(c.name, "GET") != nullptr);                  // read-only controls only
        assert((c.id >> 16) == 0x2080u);                           // subdevice class
        assert(((c.id >> 8) & 0xffu) != 0x10u);                    // never the (absent) CLK interface
        const bool internal = ((c.id >> 8) & 0xffu) == 0x0au;      // INTERNAL interface
        assert(internal == (c.client == Client::Internal));
        assert(internal == (strncmp(c.name, "INTERNAL_", 9) == 0));
        for (uint32_t j = 0; j < i; ++j) assert(kControls[j].id != c.id);
    }
    // Setters that share the interfaces are not in the table.
    for (uint32_t i = 0; i < kControlCount; ++i) {
        assert(kControls[i].id != 0x2080200au);   // PERF_BOOST
        assert(kControls[i].id != 0x2080200bu);   // PERF_GET_LEVEL_INFO_V2 stays opt-in
        assert(kControls[i].id != 0x2080206fu);   // PERF_RATED_TDP_SET_CONTROL
        assert(kControls[i].id != 0x2080205bu);   // PERF_SET_POWERSTATE
        assert(kControls[i].id != 0x20802092u);   // PERF_SET_AUX_POWER_STATE
    }
    assert(sizeof(BusInfoParams) == 420 && sizeof(RatedTdpParams) == 12);
    assert(sizeof(PmgrModuleInfoParams) == 8 && sizeof(BoostSyncInfoParams) == 16);
    assert(kAbsentCount == 5 && strstr(kAbsent[0], "CLK_") == kAbsent[0]);
}

static void TestBus() {
    BusInfoParams b;
    memset(&b, 0xab, sizeof(b));
    EncodeBusInfo(b);
    assert(b.n == 3 && b.e[0].index == 7 && b.e[1].index == 3 && b.e[2].index == 0x2d);
    assert(b.e[0].data == 0 && b.e[51].index == 0 && b.e[51].data == 0);   // the rest zeroed
    const uint32_t gen3x16 = (3u << 16) | (16u << 20);
    assert(LinkGts10(gen3x16) == 80 && LinkWidth(gen3x16) == 16);
    assert(LinkGts10(1u << 16) == 25 && LinkGts10(2u << 16) == 50 && LinkGts10(0) == 0 && LinkGts10(0xfu << 16) == 0);
}

static void TestTdp() {
    const RatedTdpParams t = EncodeRatedTdp(3);
    assert(t.client == 3 && t.input == ~0u && t.vPstateType == ~0u);
    assert(!strcmp(RatedTdpClientName(0), "RM") && !strcmp(RatedTdpClientName(4), "PROFILE") && !strcmp(RatedTdpClientName(5), "unknown"));
    assert(!strcmp(RatedTdpActionName(0), "DEFAULT") && !strcmp(RatedTdpActionName(2), "FORCE_LIMIT"));
    assert(!strcmp(RatedTdpActionName(~0u), "unknown"));   // the preset, if RM left it alone
}

static void TestHints() {
    assert(strstr(PstateClockHint(0), "P0") && strstr(PstateClockHint(8), "P8"));
    assert(!strcmp(PstateClockHint(-1), "unknown") && !strcmp(PstateClockHint(2), "other pstate"));
}

int main() {
    TestTable(); TestBus(); TestTdp(); TestHints();
    std::puts("test_nv_gsp_clk: ok");
    return 0;
}
