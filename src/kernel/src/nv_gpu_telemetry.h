#pragma once
// RTX 2080 (TU104, GSP-RM 570.144) read-only telemetry: decode, summary and text formatting
// for `nv-gsp perf status`, the 1 Hz sampler and /proc/brook_gpu (host test:
// src/tests/host/test_nv_gpu_telemetry). No kernel dependencies.
//
// What this firmware lets us read (notes/m5/perf-p8-research.md section 4.1, a scan of the
// GSP-RM image's exported control table): the publicly documented CLK_*, PERF_LIMITS_*,
// VPSTATES_*, PMGR power-policy and THERMAL controls are absent, so there are no clock-event
// (throttle) reasons and no board power over RPC. What there is:
//   clock       the graphics clock, requested and measured, by a control the public headers do
//               not describe (nv_gsp/nv_gpu_clock_read.h; layout observed on our own card)
//   pstate      NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE 0x20802068 {u32 mask}, bit n = Pn
//   util        NV2080_CTRL_CMD_PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2 0x20802096, the
//               PMU perfmon samples RM's own DVFS policy (and nvidia-smi) use
//   link        NV2080_CTRL_CMD_BUS_GET_INFO_V2 0x20801823 index 7 (RM's view)
// plus, without RM:
//   temp        BAR0 0x020460 (nouveau gp100_temp_get; the die sensor RM's policy reads)
//   PCIe        Link Capabilities / Status / Control 2 of the GPU and its upstream port
// Without a clock reading the pstate is the proxy: on a 2080 P8 is ~300 MHz core / 405 MHz memory, P5 is
// 810 MHz memory, P0 is the boost range (1.5-1.9 GHz core) with 7 GHz memory. RM moves the
// PCIe link with it (P8 at 2.5 GT/s, P0 at 8 GT/s; seen on hardware 27 Nov).
#include <stdint.h>
#include "nv_disp_underflow.h"
#include "nv_gpu_clock.h"

namespace brook::nvtelem {

constexpr uint32_t kTempReg = 0x020460;
constexpr int32_t kNoTemp = -273000;

// NV_THERM tsensor: bits 16:3 are 1/256 C (low 3 bits dropped), bit 29 valid, bit 30 the
// reading comes from a shadowed sensor. Returns milli-C, or kNoTemp when not valid.
inline int32_t DecodeTempMilliC(uint32_t v) {
    if (v == 0xffffffffu || !(v & (1u << 29))) return kNoTemp;
    return int32_t(uint64_t(v & 0x0001fff8u) * 1000u / 256u);
}

// Lowest set bit of the pstate mask (RM reports one), or -1.
inline int PstateIndex(uint32_t mask) {
    if (!mask) return -1;
    int i = 0;
    while (!(mask & 1u)) { mask >>= 1; ++i; }
    return i;
}

// PCIe speed code (Link Status bits 3:0, Link Capabilities bits 3:0, Link Control 2 bits 3:0)
// in tenths of GT/s; 0 = unknown.
inline uint32_t GtsTenths(uint32_t code) {
    switch (code) { case 1: return 25; case 2: return 50; case 3: return 80; case 4: return 160; case 5: return 320; default: return 0; }
}
struct PcieLink {
    bool valid = false;
    uint8_t speed = 0, width = 0;          // Link Status: current speed code, negotiated width
    uint8_t cap_speed = 0, cap_width = 0;  // Link Capabilities: maximum
    uint8_t target_speed = 0;              // Link Control 2: target link speed
    bool training = false;
};
inline PcieLink DecodePcie(uint32_t lnkcap, uint16_t lnksta, uint16_t lnkctl2) {
    PcieLink l;
    if (lnkcap == 0xffffffffu || lnksta == 0xffff) return l;
    l.valid = true;
    l.speed = uint8_t(lnksta & 0xf); l.width = uint8_t((lnksta >> 4) & 0x3f); l.training = (lnksta >> 11) & 1;
    l.cap_speed = uint8_t(lnkcap & 0xf); l.cap_width = uint8_t((lnkcap >> 4) & 0x3f);
    l.target_speed = uint8_t(lnkctl2 & 0xf);
    return l;
}
// RM's BUS_GET_INFO_V2 index 7 (PCIE_GPU_LINK_CTRL_STATUS): speed bits 19:16, width 25:20.
inline uint32_t RmLinkSpeed(uint32_t v) { return (v >> 16) & 0xf; }
inline uint32_t RmLinkWidth(uint32_t v) { return (v >> 20) & 0x3f; }

// ---- GPUMON perfmon utilisation (ctrl2080perf.h, 570.144): params are
//   u8 type @0 (2 = PERFMON_UTIL), u32 bufSize @4, u32 count @8, u32 tracker @12,
//   samples[72] @16, 776 B each: u64 timeStamp (ns) @0, then six 128-byte engine records
//   fb @8, gr @136, nvenc @264, nvdec @392, nvjpg @520, nvofa @648; each record starts with
//   u32 util in percent x100.
constexpr uint32_t kUtilSamples = 72;
constexpr uint32_t kUtilSampleBytes = 776;
constexpr uint32_t kUtilBufBytes = kUtilSamples * kUtilSampleBytes;   // 55872
constexpr uint32_t kUtilParamsBytes = 16 + kUtilBufBytes;             // 55888 (the GSP table's paramSize)
constexpr uint32_t kUtilTypePerfmon = 2;
enum UtilEngine : uint32_t { kFb = 0, kGr, kNvenc, kNvdec, kUtilEngines };
constexpr uint32_t kUtilEngineOff[kUtilEngines] = {8, 136, 264, 392};

inline uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t Le64(const uint8_t* p) { return uint64_t(Le32(p)) | uint64_t(Le32(p + 4)) << 32; }
inline void Put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }

// Request: zero the params, set type and bufSize.
inline void UtilRequest(uint8_t* p) {
    for (uint32_t i = 0; i < kUtilParamsBytes; ++i) p[i] = 0;
    p[0] = uint8_t(kUtilTypePerfmon);
    Put32(p + 4, kUtilBufBytes);
}

struct Util {
    uint32_t samples = 0;             // samples newer than the cut-off that were summarised
    uint32_t avg[kUtilEngines] = {}, max[kUtilEngines] = {};   // percent x100
    uint64_t oldest_ns = 0, newest_ns = 0;
};
// Summarise the samples with timeStamp > after_ns (0 = all valid ones). Entries with a zero
// timestamp are empty ring slots. Values above 100.00 % are clamped. False when the reply
// is malformed (wrong type or buffer size).
inline bool SummariseUtil(const uint8_t* p, uint32_t size, uint64_t after_ns, Util& out) {
    out = Util{};
    if (size < kUtilParamsBytes || p[0] != kUtilTypePerfmon || Le32(p + 4) != kUtilBufBytes) return false;
    uint64_t sum[kUtilEngines] = {};
    for (uint32_t i = 0; i < kUtilSamples; ++i) {
        const uint8_t* s = p + 16 + i * kUtilSampleBytes;
        const uint64_t ts = Le64(s);
        if (!ts || ts <= after_ns) continue;
        ++out.samples;
        if (!out.oldest_ns || ts < out.oldest_ns) out.oldest_ns = ts;
        if (ts > out.newest_ns) out.newest_ns = ts;
        for (uint32_t e = 0; e < kUtilEngines; ++e) {
            uint32_t u = Le32(s + kUtilEngineOff[e]);
            if (u > 10000) u = 10000;
            sum[e] += u;
            if (u > out.max[e]) out.max[e] = u;
        }
    }
    for (uint32_t e = 0; e < kUtilEngines; ++e) out.avg[e] = out.samples ? uint32_t(sum[e] / out.samples) : 0;
    return true;
}

// ---- memory placement (nv-drm owners): VRAM vs GART (sysmem) bytes.
struct OwnerBytes { uint32_t pid = 0; uint64_t vram = 0, gart = 0, fallbacks = 0, bar = 0, bar_overflows = 0; char comm[16] = {}; };
inline uint32_t Permille(uint64_t part, uint64_t whole) {
    if (!whole) return 0;
    const uint64_t p = part * 1000 / whole;
    return p > 1000 ? 1000 : uint32_t(p);
}
// Order the first n rows by total bytes, largest first (insertion sort; n is small).
inline void SortOwners(OwnerBytes* rows, uint32_t n) {
    for (uint32_t i = 1; i < n; ++i) {
        const OwnerBytes v = rows[i];
        uint32_t j = i;
        while (j && rows[j - 1].vram + rows[j - 1].gart < v.vram + v.gart) { rows[j] = rows[j - 1]; --j; }
        rows[j] = v;
    }
}

// ---- one sample (the sampler publishes it; the popup and /proc/brook_gpu read it)
struct Sample {
    uint64_t at_ms = 0;               // kernel clock of the sample; 0 = none yet
    uint32_t seq = 0;
    int32_t temp_mc = kNoTemp;
    bool rm = false;                  // pstate / util / rm_link below came from RM this sample
    uint32_t pstate_mask = 0;
    uint32_t rm_link = ~0u;
    Util util;
    PcieLink gpu, port;
    uint64_t vram_bytes = 0, gart_bytes = 0;   // all nv-drm owners
    nvclockread::Reading clock;                // the graphics clock; older than the sample by at most 3 s
    nvdisp::UnderflowSnap uf;                  // display underflow totals the poll keeps (no RM control to read)
};

inline bool SampleFresh(const Sample& s, uint64_t now_ms) {
    return s.at_ms && now_ms >= s.at_ms && now_ms - s.at_ms <= 3000;
}

// Readers copy under a sequence counter (one writer: the sampler).
struct Published {
    uint32_t seq = 0;                 // odd while the writer is copying
    Sample s;
    void Publish(const Sample& v) {
        __atomic_store_n(&seq, seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        Copy(s, v);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&seq, seq + 1, __ATOMIC_RELEASE);
    }
    bool Read(Sample& out) const {
        for (int tries = 0; tries < 64; ++tries) {
            const uint32_t a = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
            if (a & 1) continue;
            Copy(out, s);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&seq, __ATOMIC_RELAXED) == a) return out.at_ms != 0;
        }
        return false;
    }
    static void Copy(Sample& d, const Sample& src) {   // byte copy through volatile: no torn-read UB assumptions
        const volatile uint8_t* f = reinterpret_cast<const volatile uint8_t*>(&src);
        volatile uint8_t* t = reinterpret_cast<volatile uint8_t*>(&d);
        for (uint32_t i = 0; i < sizeof(Sample); ++i) t[i] = f[i];
    }
};

// A one-line reading of the numbers for the RTX check (inference from pstate and load, not clocks).
inline const char* Verdict(const Sample& s) {
    if (!s.rm) return "no RM sample (pstate/util unknown)";
    const int p = PstateIndex(s.pstate_mask);
    const uint32_t gr = s.util.samples ? s.util.avg[kGr] : 0;
    if (p < 0) return "pstate unknown";
    if (p >= 5 && gr >= 5000) return "GR busy but not at P0: a perf cap (limits are not readable on this firmware)";
    if (p >= 5) return "idle or light load: RM keeps the low pstate (utilisation-driven)";
    if (s.temp_mc != kNoTemp && s.temp_mc >= 83000) return "P0 and hot: thermal slowdown likely";
    if (gr >= 8000) return "P0 and GR busy: GPU-bound at P0";
    return "P0";
}

// ---- /proc/brook_gpu text: "key value" lines.
struct Text {
    char* p; uint32_t cap, n = 0;
    Text(char* out, uint32_t c) : p(out), cap(c) { if (cap) p[0] = 0; }
    void s(const char* v) { while (*v && n + 1 < cap) p[n++] = *v++; if (cap) p[n] = 0; }
    void u(uint64_t v) { char b[24]; int i = 0; do { b[i++] = char('0' + v % 10); v /= 10; } while (v); while (i && n + 1 < cap) p[n++] = b[--i]; if (cap) p[n] = 0; }
    void i(int64_t v) { if (v < 0) { s("-"); u(uint64_t(-v)); } else u(uint64_t(v)); }
    void x(uint64_t v) { s("0x"); char b[17]; int k = 0; do { b[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v); while (k && n + 1 < cap) p[n++] = b[--k]; if (cap) p[n] = 0; }
    void gts(uint32_t code) { const uint32_t t = GtsTenths(code); if (!t) { s("?"); return; } u(t / 10); s("."); u(t % 10); }
    void kv(const char* k, uint64_t v) { s(k); s(" "); u(v); s("\n"); }
};

// Width-conscious readout for the owned Clearwater temperature-popup model.
inline void FormatPopupActivity(const Sample& s, char* out, uint32_t cap) {
    Text text(out, cap);
    const int pstate = s.rm ? PstateIndex(s.pstate_mask) : -1;
    if (pstate >= 0) { text.s("P"); text.u(uint32_t(pstate)); }
    if (s.rm && s.util.samples) {
        if (text.n) text.s(" / ");
        text.u((s.util.avg[kGr] + 50) / 100);
        text.s("%");
    }
    if (s.gpu.valid && s.gpu.width && GtsTenths(s.gpu.speed)) {
        if (text.n) text.s(" / ");
        text.s("PCIe ");
        text.u(s.gpu.speed);
        text.s(" x");
        text.u(s.gpu.width);
    }
    if (!text.n) text.s("Unavailable");
}
inline void FormatLink(Text& t, const char* key, const PcieLink& l) {
    t.s(key); t.s(" ");
    if (!l.valid) { t.s("unknown\n"); return; }
    t.gts(l.speed); t.s("GT/s x"); t.u(l.width); t.s(" cap "); t.gts(l.cap_speed); t.s("GT/s x"); t.u(l.cap_width);
    t.s(" target "); t.gts(l.target_speed); t.s("GT/s\n");
}
// Returns the length written (always NUL-terminated when cap > 0).
inline uint32_t FormatProc(const Sample& s, uint64_t now_ms, char* out, uint32_t cap) {
    Text t(out, cap);
    if (!s.at_ms) { t.s("valid 0\n"); return t.n; }
    t.kv("valid", 1);
    t.kv("age_ms", now_ms >= s.at_ms ? now_ms - s.at_ms : 0);
    t.kv("seq", s.seq);
    if (s.temp_mc != kNoTemp) { t.s("temp_mc "); t.i(s.temp_mc); t.s("\n"); } else t.s("temp_mc unknown\n");
    t.kv("rm", s.rm ? 1 : 0);
    if (s.rm) {
        const int p = PstateIndex(s.pstate_mask);
        t.s("pstate "); if (p >= 0) { t.s("P"); t.u(uint32_t(p)); } else t.s("unknown"); t.s("\n");
        t.s("pstate_mask "); t.x(s.pstate_mask); t.s("\n");
        t.kv("util_samples", s.util.samples);
        t.kv("gr_util_x100", s.util.avg[kGr]); t.kv("gr_util_max_x100", s.util.max[kGr]);
        t.kv("fb_util_x100", s.util.avg[kFb]); t.kv("fb_util_max_x100", s.util.max[kFb]);
        t.kv("nvenc_util_x100", s.util.avg[kNvenc]); t.kv("nvdec_util_x100", s.util.avg[kNvdec]);
        if (s.rm_link != ~0u) { t.s("rm_link "); t.gts(RmLinkSpeed(s.rm_link)); t.s("GT/s x"); t.u(RmLinkWidth(s.rm_link)); t.s("\n"); }
    }
    FormatLink(t, "pcie_gpu", s.gpu);
    FormatLink(t, "pcie_port", s.port);
    t.kv("vram_bytes", s.vram_bytes); t.kv("gart_bytes", s.gart_bytes);
    t.kv("gart_permille", Permille(s.gart_bytes, s.vram_bytes + s.gart_bytes));
    t.s("underflow_auto "); t.u(s.uf.autoOn ? 1 : 0); t.s(" watch "); t.u(s.uf.watch ? 1 : 0); t.s("\n");
    for (uint32_t h = 0; h < nvdisp::kUnderflowHeads; ++h) {
        const auto& u = s.uf.h[h];
        t.s("underflow_head"); t.u(h); t.s(" total "); t.u(u.total); t.s(" epfifo_total "); t.u(u.epfifo);
        t.s(" last_age_s "); if (u.seen) t.u(nvdisp::UnderflowAgeS(u, s.uf.nowMs)); else t.s("none");
        t.s(" mode "); t.s(nvdisp::UnderflowSnapMode(u)); t.s(" enabled "); t.u(u.enabled ? 1 : 0); t.s("\n");
    }
    t.s("verdict "); t.s(Verdict(s)); t.s("\n");
    // Judged now, not when the sample was published: a stopped sampler leaves its last sample here.
    const nvclockread::Reading clock = nvclockread::ReadingAt(s.clock, now_ms);
    if (clock.Available()) {
        t.kv("gpu_clock_requested_mhz", nvclockread::RoundedMegahertz(clock.requestedKilohertz));
        t.kv("gpu_clock_measured_mhz", nvclockread::RoundedMegahertz(clock.measuredKilohertz));
        t.kv("gpu_clock_age_ms", nvclockread::ReadingAge(clock, now_ms));
    } else {
        t.s("gpu_clock unavailable ("); t.s(nvclockread::ReadingStateText(clock.state)); t.s(")\n");
    }
    return t.n;
}

} // namespace brook::nvtelem
