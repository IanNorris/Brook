// RTX telemetry decode (nv_gpu_telemetry.h): die temperature, pstate mask, PCIe link
// registers, the GPUMON perfmon reply (layout, cut-off, clamps, malformed replies), owner
// ordering, the published-sample sequence counter, the verdict and the /proc/brook_gpu text.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "nv_gpu_telemetry.h"

using namespace brook::nvtelem;

static void TestTemp() {
    assert(DecodeTempMilliC(0) == kNoTemp);                                // not valid
    assert(DecodeTempMilliC(0xffffffffu) == kNoTemp);                      // read failed / fell off the bus
    assert(DecodeTempMilliC((1u << 29) | (45u << 8)) == 45000);            // 45 C
    assert(DecodeTempMilliC((1u << 29) | (45u << 8) | 0x80) == 45500);     // + 128/256
    assert(DecodeTempMilliC((1u << 29) | (45u << 8) | 0x7) == 45000);      // bits 2:0 are not part of the value
    assert(DecodeTempMilliC((1u << 30) | (1u << 29) | (83u << 8)) == 83000);   // shadowed sensor still reads
    assert(DecodeTempMilliC(45u << 8) == kNoTemp);
}

static void TestPstate() {
    assert(PstateIndex(0) == -1);
    assert(PstateIndex(0x1) == 0);
    assert(PstateIndex(0x20) == 5);
    assert(PstateIndex(0x100) == 8);
}

static void TestPcie() {
    assert(GtsTenths(1) == 25 && GtsTenths(2) == 50 && GtsTenths(3) == 80 && GtsTenths(4) == 160 && GtsTenths(0) == 0 && GtsTenths(9) == 0);
    // The RTX desktop: GPU LnkCap Gen3 x16, LnkSta at P0 0x1083 (8 GT/s x8), LnkCtl2 target 8 GT/s.
    PcieLink g = DecodePcie(0x0040a003u | (16u << 4), 0x1083, 0x0003);
    assert(g.valid && g.speed == 3 && g.width == 8 && g.cap_speed == 3 && g.cap_width == 16 && g.target_speed == 3 && !g.training);
    // Idle P8: 0x1081 (2.5 GT/s x8); training bit 11.
    g = DecodePcie(0x00000003u | (16u << 4), 0x1081 | 0x0800, 0x0003);
    assert(g.speed == 1 && g.width == 8 && g.training);
    assert(!DecodePcie(0xffffffffu, 0x1083, 3).valid && !DecodePcie(0x103, 0xffff, 3).valid);
    // RM BUS_GET_INFO_V2 index 7 as captured (perf watch): 0x10830140 = 8 GT/s x8, 0x10810140 = 2.5 GT/s x8.
    assert(RmLinkSpeed(0x10830140u) == 3 && RmLinkWidth(0x10830140u) == 8);
    assert(RmLinkSpeed(0x10810140u) == 1 && RmLinkWidth(0x10810140u) == 8);
}

static void PutSample(std::vector<uint8_t>& p, uint32_t slot, uint64_t ts, uint32_t fb, uint32_t gr, uint32_t enc, uint32_t dec) {
    uint8_t* s = p.data() + 16 + slot * kUtilSampleBytes;
    for (int i = 0; i < 8; ++i) s[i] = uint8_t(ts >> (8 * i));
    Put32(s + 8, fb); Put32(s + 136, gr); Put32(s + 264, enc); Put32(s + 392, dec);
    Put32(s + 136 + 8, 1234);   // procId: must not be read as util
}

static void TestUtil() {
    static_assert(kUtilParamsBytes == 55888, "GSP table paramSize for 0x20802096");
    std::vector<uint8_t> p(kUtilParamsBytes, 0xee);
    UtilRequest(p.data());
    assert(p[0] == 2 && Le32(p.data() + 4) == 55872 && Le32(p.data() + 8) == 0 && p[100] == 0 && p[kUtilParamsBytes - 1] == 0);
    Util u;
    // An empty ring (RM has no samples yet) is well-formed with no samples.
    assert(SummariseUtil(p.data(), kUtilParamsBytes, 0, u) && u.samples == 0 && u.avg[kGr] == 0);
    // Ring order is irrelevant: wrap the tracker, three samples, one above 100 % (clamped).
    PutSample(p, 70, 1000, 2000, 9000, 0, 0);
    PutSample(p, 71, 2000, 4000, 9600, 100, 0);
    PutSample(p, 0, 3000, 6000, 12000, 200, 300);
    assert(SummariseUtil(p.data(), kUtilParamsBytes, 0, u));
    assert(u.samples == 3 && u.oldest_ns == 1000 && u.newest_ns == 3000);
    assert(u.avg[kGr] == (9000 + 9600 + 10000) / 3 && u.max[kGr] == 10000);
    assert(u.avg[kFb] == 4000 && u.max[kFb] == 6000);
    assert(u.avg[kNvenc] == 100 && u.avg[kNvdec] == 100 && u.max[kNvdec] == 300);
    // Cut-off: only samples newer than the previous newest are summarised.
    assert(SummariseUtil(p.data(), kUtilParamsBytes, 2000, u) && u.samples == 1 && u.avg[kGr] == 10000);
    assert(SummariseUtil(p.data(), kUtilParamsBytes, 3000, u) && u.samples == 0);
    // Malformed: short reply, wrong type, wrong buffer size.
    assert(!SummariseUtil(p.data(), kUtilParamsBytes - 1, 0, u));
    p[0] = 1; assert(!SummariseUtil(p.data(), kUtilParamsBytes, 0, u)); p[0] = 2;
    Put32(p.data() + 4, 776); assert(!SummariseUtil(p.data(), kUtilParamsBytes, 0, u));
}

static void TestOwners() {
    OwnerBytes rows[4];
    rows[0].pid = 1; rows[0].vram = 10;
    rows[1].pid = 2; rows[1].vram = 100; rows[1].gart = 900;
    rows[2].pid = 3; rows[2].gart = 50;
    rows[3].pid = 4; rows[3].vram = 2000;
    SortOwners(rows, 4);
    assert(rows[0].pid == 4 && rows[1].pid == 2 && rows[2].pid == 3 && rows[3].pid == 1);
    assert(Permille(900, 1000) == 900 && Permille(1, 0) == 0 && Permille(5, 3) == 1000);
}

static void TestPublished() {
    Published pub;
    Sample s;
    assert(!pub.Read(s));             // nothing yet
    Sample v; v.at_ms = 5; v.seq = 1; v.temp_mc = 41000; v.pstate_mask = 0x100; v.rm = true;
    pub.Publish(v);
    assert(pub.seq == 2 && pub.Read(s) && s.temp_mc == 41000 && s.pstate_mask == 0x100 && s.seq == 1);
    v.seq = 2; v.temp_mc = 42000; pub.Publish(v);
    assert(pub.seq == 4 && pub.Read(s) && s.temp_mc == 42000);
    pub.seq = 5;                      // a writer mid-copy: readers give up rather than return a torn sample
    assert(!pub.Read(s));
}

static void TestVerdictAndText() {
    Sample s;
    assert(!strcmp(Verdict(s), "no RM sample (pstate/util unknown)"));
    s.rm = true; s.pstate_mask = 0x100; s.util.samples = 10; s.util.avg[kGr] = 300;
    assert(strstr(Verdict(s), "utilisation-driven"));
    s.util.avg[kGr] = 9000;
    assert(strstr(Verdict(s), "perf cap"));
    s.pstate_mask = 1;
    assert(strstr(Verdict(s), "GPU-bound at P0"));
    s.temp_mc = 84000;
    assert(strstr(Verdict(s), "thermal"));

    char buf[2048];
    Sample none;
    assert(FormatProc(none, 100, buf, sizeof(buf)) == strlen("valid 0\n") && !strcmp(buf, "valid 0\n"));
    Sample t; t.at_ms = 1000; t.seq = 7; t.temp_mc = 45500; t.rm = true; t.pstate_mask = 1; t.rm_link = 0x10830140u;
    t.util.samples = 20; t.util.avg[kGr] = 9512; t.util.max[kGr] = 10000; t.util.avg[kFb] = 4100;
    t.gpu = DecodePcie(0x003u | (16u << 4), 0x1083, 3); t.port = DecodePcie(0x003u | (8u << 4), 0x1083, 3);
    t.vram_bytes = 3ull << 30; t.gart_bytes = 1ull << 30;
    t.uf.autoOn = true; t.uf.nowMs = 100000;
    t.uf.h[0] = {3, 1, 70000, true, true, true, 1};
    t.clock.state = brook::nvclockread::ReadingState::Available; t.clock.atMilliseconds = 1250;
    t.clock.requestedKilohertz = 1515000; t.clock.measuredKilohertz = 1519444;
    const uint32_t n = FormatProc(t, 1500, buf, sizeof(buf));
    assert(n < 1400);   // `perf sample status` formats this into 1536 bytes
    const std::string text(buf, n);
    assert(text.size() == strlen(buf));
    const char* want[] = {"valid 1\n", "age_ms 500\n", "seq 7\n", "temp_mc 45500\n", "rm 1\n", "pstate P0\n", "pstate_mask 0x1\n",
                          "util_samples 20\n", "gr_util_x100 9512\n", "gr_util_max_x100 10000\n", "fb_util_x100 4100\n",
                          "rm_link 8.0GT/s x8\n", "pcie_gpu 8.0GT/s x8 cap 8.0GT/s x16 target 8.0GT/s\n",
                          "pcie_port 8.0GT/s x8 cap 8.0GT/s x8 target 8.0GT/s\n", "vram_bytes 3221225472\n",
                          "gart_bytes 1073741824\n", "gart_permille 250\n", "underflow_auto 1 watch 0\n",
                          "underflow_head0 total 3 epfifo_total 1 last_age_s 30 mode red enabled 1\n",
                          "underflow_head1 total 0 epfifo_total 0 last_age_s none mode none enabled 0\n", "verdict P0 and GR busy",
                          "gpu_clock_requested_mhz 1515\n", "gpu_clock_measured_mhz 1519\n", "gpu_clock_age_ms 250\n"};
    for (const char* w : want) {
        if (text.find(w) == std::string::npos) { std::fprintf(stderr, "missing %s in:\n%s", w, buf); assert(false); }
    }
    // A sampler that stopped leaves its last sample behind: past the limit there is a reason, no number.
    FormatProc(t, 1250 + brook::nvclockread::kFreshMilliseconds, buf, sizeof(buf));
    assert(strstr(buf, "gpu_clock_measured_mhz 1519\ngpu_clock_age_ms 3000\n"));
    FormatProc(t, 1251 + brook::nvclockread::kFreshMilliseconds, buf, sizeof(buf));
    assert(strstr(buf, "gpu_clock unavailable (stale)\n") && !strstr(buf, "_mhz"));
    // No temperature, no RM, unknown link: still well-formed.
    Sample u; u.at_ms = 1; u.seq = 1;
    FormatProc(u, 0, buf, sizeof(buf));
    assert(strstr(buf, "temp_mc unknown\n") && strstr(buf, "rm 0\n") && !strstr(buf, "pstate ") && strstr(buf, "pcie_gpu unknown\n"));
    assert(strstr(buf, "gpu_clock unavailable (not read recently)\n") && !strstr(buf, "_mhz"));   // no number without a reading
    // Truncation keeps the terminator.
    char small[16];
    const uint32_t m = FormatProc(t, 1500, small, sizeof(small));
    assert(m == 15 && small[15] == 0 && !strncmp(small, "valid 1\nage_ms ", 15));
}

static void TestPopupActivity() {
    Sample sample;
    char activity[64];
    assert(!SampleFresh(sample, 1000));
    FormatPopupActivity(sample, activity, sizeof(activity));
    assert(!strcmp(activity, "Unavailable"));
    sample.at_ms = 1000;
    assert(!SampleFresh(sample, 999));
    assert(SampleFresh(sample, 4000) && !SampleFresh(sample, 4001));
    sample.gpu = DecodePcie(0x103, 0x1081, 3);
    FormatPopupActivity(sample, activity, sizeof(activity));
    assert(!strcmp(activity, "PCIe 1 x8"));
    sample.rm = true;
    sample.pstate_mask = 0x100;
    FormatPopupActivity(sample, activity, sizeof(activity));
    assert(!strcmp(activity, "P8 / PCIe 1 x8"));
    sample.pstate_mask = 1;
    sample.util.samples = 1;
    sample.util.avg[kGr] = 9550;
    sample.gpu.speed = 3;
    FormatPopupActivity(sample, activity, sizeof(activity));
    assert(!strcmp(activity, "P0 / 96% / PCIe 3 x8"));
}

int main() {
    TestTemp();
    TestPstate();
    TestPcie();
    TestUtil();
    TestOwners();
    TestPublished();
    TestVerdictAndText();
    TestPopupActivity();
    std::printf("test_nv_gpu_telemetry: OK\n");
    return 0;
}
