#pragma once
// `nv-gsp clk status`: every clock-, power- or perf-related control that GSP-RM 570.144 for TU10x
// actually exports, each read once and reported with its own rm_status (host test:
// src/tests/host/test_nv_gsp_clk). Read-only by construction: only "GET" controls are listed, and
// none of them takes a pointer or changes state. No kernel dependencies.
//
// Where the list comes from. Control IDs and parameter layouts are from NVIDIA's public
// open-gpu-kernel-modules 570.144 SDK headers (ctrl2080perf.h, ctrl2080bus.h, ctrl2080pmgr.h,
// ctrl2080internal.h). Which of them the firmware has is from the scan of the GSP-RM image's
// exported method table (notes/m5/perf-p8-research.md section 4.1; ref/perf-p8-tmp/methods.txt),
// whose recorded parameter sizes are checked below. That scan found no CLK control at the public
// interface 0x10, and no PERF_LIMITS, VPSTATES, PMGR power-policy or THERMAL control; the public 570
// headers define none of them either (ctrl2080clk.h is empty). Those are listed as absent and never
// sent. The live graphics clock comes from a control the public headers do not describe, whose
// layout we observed on our own card: nv_gsp/nv_gpu_clock_read.h, printed as `gpu_clock` beside this
// table. PERF_GET_LEVEL_INFO_V2, which also returns frequencies, needs NV2080_CTRL_CLK_DOMAIN_* bits that the public
// headers do not define; it stays behind the separate opt-in `perf levels` verb (see the warning
// there) and is not part of `clk status`.
#include <stdint.h>

namespace brook::nvclk {

// Which RM client a control goes to: INTERNAL controls need RM's internal client/subdevice;
// public ones use the scrub client once `gr golden` has run, else the internal pair too.
enum class Client : uint8_t { Public, Internal };

struct Control {
    uint32_t id;
    const char* name;      // the NV2080_CTRL_CMD_* name without the prefix
    uint32_t param_bytes;  // sizeof the public params struct; equals the firmware table's paramSize
    Client client;
};

constexpr uint32_t kCurrentPstate = 0x20802068u;   // PERF_GET_CURRENT_PSTATE {u32 currPstate}
constexpr uint32_t kPowerState = 0x2080205au;      // PERF_GET_POWERSTATE {u32 powerState}: 0 AC, 1 battery
constexpr uint32_t kRatedTdpGet = 0x2080206eu;     // PERF_RATED_TDP_GET_CONTROL {u32 client, input, vPstateType}
constexpr uint32_t kBusInfoV2 = 0x20801823u;       // BUS_GET_INFO_V2 {u32 n; {u32 index, data}[52]}
constexpr uint32_t kPmgrModuleInfo = 0x20802609u;  // PMGR_GET_MODULE_INFO {u32 moduleId; u8 nvswitchSupport}
constexpr uint32_t kAuxPowerState = 0x20800a81u;   // INTERNAL_PERF_GET_AUX_POWER_STATE {u32 powerState}
constexpr uint32_t kBoostSyncInfo = 0x20800a80u;   // INTERNAL_PERF_GPU_BOOST_SYNC_GET_INFO {u64 hysteresisus; u8, u8}

constexpr Control kControls[] = {
    {kCurrentPstate, "PERF_GET_CURRENT_PSTATE", 4, Client::Public},
    {kPowerState, "PERF_GET_POWERSTATE", 4, Client::Public},
    {kRatedTdpGet, "PERF_RATED_TDP_GET_CONTROL", 12, Client::Public},
    {kBusInfoV2, "BUS_GET_INFO_V2", 420, Client::Public},
    {kPmgrModuleInfo, "PMGR_GET_MODULE_INFO", 8, Client::Public},
    {kAuxPowerState, "INTERNAL_PERF_GET_AUX_POWER_STATE", 4, Client::Internal},
    {kBoostSyncInfo, "INTERNAL_PERF_GPU_BOOST_SYNC_GET_INFO", 16, Client::Internal},
};
constexpr uint32_t kControlCount = sizeof(kControls) / sizeof(kControls[0]);

// Families the directive asked for that this firmware does not export (method-table scan) and the
// public headers do not define. Reported by name so the output says what cannot be read.
constexpr const char* kAbsent[] = {
    "CLK_* (public interface 0x10: GET_DOMAINS, GET_INFO, MEASURE_FREQ, clock counters)",
    "PERF_LIMITS_* (perf-limit / clock-event reasons)",
    "PERF_VPSTATES_*",
    "PMGR power policy / power monitor status",
    "THERMAL_* (policy and slowdown status)",
};
constexpr uint32_t kAbsentCount = sizeof(kAbsent) / sizeof(kAbsent[0]);

// The bus indices read (ctrl2080bus.h): 7 PCIE_GPU_LINK_CTRL_STATUS, 3 PCIE_GPU_LINK_CAPS,
// 0x2d PCIE_GEN_INFO. Link speed bits 19:16 (1/2/3 = 2.5/5/8 GT/s), width bits 25:20.
constexpr uint32_t kBusIndices[3] = {7u, 3u, 0x2du};

struct BusInfoParams { uint32_t n; struct { uint32_t index, data; } e[52]; };
struct RatedTdpParams { uint32_t client, input, vPstateType; };
struct PmgrModuleInfoParams { uint32_t moduleId; uint8_t nvswitchSupport; uint8_t pad[3]; };
struct BoostSyncInfoParams { uint64_t hysteresisus; uint8_t bHysteresisEnable, bSliGpuBoostSyncEnable; uint8_t pad[6]; };
static_assert(sizeof(BusInfoParams) == 420, "BUS_GET_INFO_V2_PARAMS");
static_assert(sizeof(RatedTdpParams) == 12, "PERF_RATED_TDP_CONTROL_PARAMS");
static_assert(sizeof(PmgrModuleInfoParams) == 8, "PMGR_MODULE_INFO_PARAMS");
static_assert(sizeof(BoostSyncInfoParams) == 16, "INTERNAL_PERF_GPU_BOOST_SYNC_GET_INFO_PARAMS");

// NV2080_CTRL_PERF_RATED_TDP_CLIENT: RM 0, WAR_BUG_1785342 1, GLOBAL 2, OS 3, PROFILE 4.
constexpr uint32_t kRatedTdpClients = 5;
// NV2080_CTRL_PERF_RATED_TDP_ACTION. Anything but DEFAULT from any client is an arbitration
// input on the boost (above rated-TDP) clocks; FORCE_LIMIT would cap them at rated TDP.
inline const char* RatedTdpActionName(uint32_t a) {
    switch (a) {
    case 0: return "DEFAULT"; case 1: return "FORCE_EXCEED"; case 2: return "FORCE_LIMIT";
    case 3: return "FORCE_LOCK"; case 4: return "FORCE_FLOOR"; default: return "unknown";
    }
}
inline const char* RatedTdpClientName(uint32_t c) {
    switch (c) {
    case 0: return "RM"; case 1: return "WAR_BUG_1785342"; case 2: return "GLOBAL";
    case 3: return "OS"; case 4: return "PROFILE"; default: return "unknown";
    }
}

inline void EncodeBusInfo(BusInfoParams& p) {
    __builtin_memset(&p, 0, sizeof(p));
    p.n = 3;
    for (uint32_t i = 0; i < 3; ++i) p.e[i].index = kBusIndices[i];
}
// Request for one rated-TDP client: input and vPstateType are outputs, preset to ~0 so a reply
// that leaves them alone is visible.
inline RatedTdpParams EncodeRatedTdp(uint32_t client) { return RatedTdpParams{client, ~0u, ~0u}; }

inline uint32_t LinkGts10(uint32_t ctrlStatus) {   // GT/s x10 from LINK_CTRL_STATUS, 0 if unknown
    switch ((ctrlStatus >> 16) & 0xf) { case 1: return 25; case 2: return 50; case 3: return 80; case 4: return 160; default: return 0; }
}
inline uint32_t LinkWidth(uint32_t ctrlStatus) { return (ctrlStatus >> 20) & 0x3f; }

// The pstate's typical TU104 range, for the reader of the JSON: a hint, not a measurement
// (the shader-clock probe, tools/gpu-clock-probe, is the measurement).
inline const char* PstateClockHint(int p) {   // p from nvtelem::PstateIndex
    switch (p) {
    case 0: return "P0: boost range, core ~1.5-1.9 GHz, memory 7 GHz";
    case 5: return "P5: memory 810 MHz, core reduced";
    case 8: return "P8: idle, core ~300 MHz, memory 405 MHz";
    default: return p < 0 ? "unknown" : "other pstate";
    }
}

}  // namespace brook::nvclk
