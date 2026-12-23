#pragma once
// GPU boost controls for `nv-gsp perf tdp ...` and `nv-gsp perf boost cuda|public clear`
// (host test: src/tests/test_nv_gsp_boost). Encoding, parsing and the undo record only; the
// RM calls are in nv_gsp_live.cpp. No kernel dependencies.
//
// Why these controls. GSP-RM 570.144 for TU10x exports only twelve PERF controls (method-table
// scan, ref/perf-p8-tmp/methods.txt), and none of the public controls reads or sets a clock (no
// CLK_*, PERF_LIMITS_* or VPSTATES_*). The live clock is read with a control the public headers do
// not describe (nv_gsp/nv_gpu_clock_read.h); Brook sets no clock directly. The two public controls
// that can raise performance are:
//   - PERF_BOOST (0x2080200a): a pstate request. BOOST_TO_MAX is what `perf boost public` and
//     `perf hold` already send. It reaches P0 but does not, on its own, move the GPC clock within
//     P0. The CUDA flags (bits 4 and 6) select CUDA's boost client instead of the plain one.
//   - PERF_RATED_TDP_SET_CONTROL (0x2080206f): the RATED_TDP arbiter's per-client action. It is the
//     only publicly described control that sets a *clock* bound: FORCE_FLOOR fixes the minimum at the
//     rated-TDP (base clock) vPstate and still allows boosting above it; FORCE_LOCK fixes the clock
//     at that vPstate (the stock profiling lock, the closest this firmware has to -lgc).
// IDs, the parameter layout, the client and action enums and the flag bit positions are from
// NVIDIA's public SDK header ctrl2080perf.h (open-gpu-kernel-modules 570.144). No driver code.
//
// Safety model (docs in T37-claude/README.md and build/brook-inbox/relink-14dec/bg3/gpu-boost/):
//   - Only an explicit verb sends a setter. Nothing here runs at boot, from a marker file, or from a
//     poller, and nothing is persisted: GSP-RM keeps the request in its own memory, so a reboot (GPU
//     reset) clears it.
//   - The RATED_TDP setter may only name the GLOBAL, OS or PROFILE arbitration clients. RM's own
//     client cannot be set (the header says so, and RM refuses), and the WAR_BUG_1785342 client is
//     left alone. The first change to a client records its previous action; `perf tdp restore`
//     puts every changed client back, and every change also expires (default 300 s, at most
//     3600 s), after which the kernel restores it by itself.
//   - Stock VF points only. These are client requests that RM arbitrates below its thermal, power
//     and reliability limits. No VBIOS or NV write, no voltage, fan or clock offset, no overclock.
#include <stdint.h>

namespace brook::nvboost {

constexpr uint32_t kPerfBoost = 0x2080200au;        // NV2080_CTRL_CMD_PERF_BOOST {u32 flags, duration}
constexpr uint32_t kRatedTdpGetControl = 0x2080206eu;   // NV2080_CTRL_CMD_PERF_RATED_TDP_GET_CONTROL
constexpr uint32_t kRatedTdpSetControl = 0x2080206fu;   // NV2080_CTRL_CMD_PERF_RATED_TDP_SET_CONTROL
constexpr uint32_t kCurrentPstate = 0x20802068u;    // NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE (readback)

// NV2080_CTRL_PERF_BOOST_FLAGS_*: CMD is bits 1:0, CUDA bit 4, ASYNC bit 5, CUDA_PRIORITY bit 6.
constexpr uint32_t kBoostCommandClear = 0u;
constexpr uint32_t kBoostCommandToMax = 2u;
constexpr uint32_t kBoostCudaYes = 1u << 4;
constexpr uint32_t kBoostCudaPriorityHigh = 1u << 6;
constexpr uint32_t kBoostDurationMaxSeconds = 3600u;     // NV2080_CTRL_PERF_BOOST_DURATION_MAX
// The same 60 s window as `perf boost public`: long enough to measure a BG3 scene, and it lapses by
// itself if nobody clears it.
constexpr uint32_t kBoostDefaultSeconds = 60u;

struct BoostParams { uint32_t flags, duration; };
static_assert(sizeof(BoostParams) == 8, "NV2080_CTRL_PERF_BOOST_PARAMS");

enum class BoostRequest : uint8_t {
    PublicClear,   // clear the plain boost client (what `perf boost public` / `perf hold` set)
    Cuda,          // BOOST_TO_MAX from the CUDA client at high CUDA priority, for `seconds`
    CudaClear,     // clear the CUDA client's boost
};

inline BoostParams EncodeBoost(BoostRequest request, uint32_t seconds = kBoostDefaultSeconds) {
    if (seconds == 0 || seconds > kBoostDurationMaxSeconds) seconds = kBoostDefaultSeconds;
    switch (request) {
    case BoostRequest::Cuda: return {kBoostCommandToMax | kBoostCudaYes | kBoostCudaPriorityHigh, seconds};
    case BoostRequest::CudaClear: return {kBoostCommandClear | kBoostCudaYes, 0u};
    case BoostRequest::PublicClear: default: return {kBoostCommandClear, 0u};
    }
}

// NV2080_CTRL_PERF_RATED_TDP_CONTROL_PARAMS {client, input, vPstateType}, 12 bytes as recorded in
// the firmware's method table for both 0x2080206e and 0x2080206f.
struct RatedTdpControl { uint32_t client, input, vPstateType; };
static_assert(sizeof(RatedTdpControl) == 12, "NV2080_CTRL_PERF_RATED_TDP_CONTROL_PARAMS");

// NV2080_CTRL_PERF_RATED_TDP_CLIENT (descending priority).
enum TdpClient : uint32_t { kTdpClientRm = 0, kTdpClientWar1785342 = 1, kTdpClientGlobal = 2, kTdpClientOs = 3, kTdpClientProfile = 4 };
constexpr uint32_t kTdpClientCount = 5;
// NV2080_CTRL_PERF_RATED_TDP_ACTION.
enum TdpAction : uint32_t { kTdpDefault = 0, kTdpForceExceed = 1, kTdpForceLimit = 2, kTdpForceLock = 3, kTdpForceFloor = 4 };
constexpr uint32_t kTdpActionCount = 5;
// NV2080_CTRL_PERF_RATED_TDP_VPSTATE_TYPE.
enum TdpVpstate : uint32_t { kTdpVpstateRatedTdp = 0, kTdpVpstateTurboBoost = 1 };

constexpr uint32_t kTdpDefaultSeconds = 300u;   // auto-restore if the operator forgets
constexpr uint32_t kTdpMinSeconds = 10u;        // shorter than one measurement window is a typo
constexpr uint32_t kTdpMaxSeconds = 3600u;

inline bool TdpClientSettable(uint32_t client) {
    return client == kTdpClientGlobal || client == kTdpClientOs || client == kTdpClientProfile;
}

inline const char* TdpClientName(uint32_t c) {
    switch (c) {
    case kTdpClientRm: return "rm"; case kTdpClientWar1785342: return "war_bug_1785342";
    case kTdpClientGlobal: return "global"; case kTdpClientOs: return "os"; case kTdpClientProfile: return "profile";
    default: return "unknown";
    }
}
inline const char* TdpActionName(uint32_t a) {
    switch (a) {
    case kTdpDefault: return "default"; case kTdpForceExceed: return "exceed"; case kTdpForceLimit: return "limit";
    case kTdpForceLock: return "lock"; case kTdpForceFloor: return "floor"; default: return "unknown";
    }
}
inline const char* TdpVpstateName(uint32_t v) {
    return v == kTdpVpstateRatedTdp ? "rated" : v == kTdpVpstateTurboBoost ? "turbo" : "unknown";
}
// What a request does to the clocks, for the JSON reply and the run plan.
inline const char* TdpActionEffect(uint32_t a) {
    switch (a) {
    case kTdpDefault: return "no request from this client (lower-priority clients or the EXCEED fallback decide)";
    case kTdpForceExceed: return "allow boost above the vPstate";
    case kTdpForceLimit: return "cap the clock at the vPstate (no boost above it)";
    case kTdpForceLock: return "lock the clock at the vPstate (min = max)";
    case kTdpForceFloor: return "raise the minimum clock to the vPstate, boost above still allowed";
    default: return "unknown";
    }
}

struct TdpRequest { uint32_t client, action, vpstate, seconds; };

namespace detail {
inline bool Word(const char*& p, const char* w) {
    const char* q = p;
    while (*w && *q == *w) { ++q; ++w; }
    if (*w || (*q && *q != ' ')) return false;
    p = q;
    while (*p == ' ') ++p;
    return true;
}
}  // namespace detail

// `<global|os|profile> <default|exceed|limit|lock|floor> [rated|turbo] [<seconds>]`.
// Returns nullptr on success, else the reason for the refusal.
inline const char* ParseTdpSet(const char* p, TdpRequest& out) {
    out = TdpRequest{0, 0, kTdpVpstateRatedTdp, kTdpDefaultSeconds};
    while (*p == ' ') ++p;
    if (detail::Word(p, "global")) out.client = kTdpClientGlobal;
    else if (detail::Word(p, "os")) out.client = kTdpClientOs;
    else if (detail::Word(p, "profile")) out.client = kTdpClientProfile;
    else if (detail::Word(p, "rm") || detail::Word(p, "war")) return "only the global, os and profile clients can be set";
    else return "expected <global|os|profile> <default|exceed|limit|lock|floor> [rated|turbo] [seconds]";
    bool action = false;
    for (uint32_t a = 0; a < kTdpActionCount && !action; ++a)
        if (detail::Word(p, TdpActionName(a))) { out.action = a; action = true; }
    if (!action) return "expected an action: default|exceed|limit|lock|floor";
    if (detail::Word(p, "rated")) out.vpstate = kTdpVpstateRatedTdp;
    else if (detail::Word(p, "turbo")) out.vpstate = kTdpVpstateTurboBoost;
    if (*p) {
        uint32_t s = 0;
        for (; *p >= '0' && *p <= '9'; ++p) { s = s * 10 + uint32_t(*p - '0'); if (s > kTdpMaxSeconds) return "seconds must be 10 to 3600"; }
        while (*p == ' ') ++p;
        if (*p) return "unexpected text after the seconds";
        if (s < kTdpMinSeconds) return "seconds must be 10 to 3600";
        out.seconds = s;
    }
    return nullptr;
}

inline RatedTdpControl EncodeTdpSet(const TdpRequest& r) { return {r.client, r.action, r.vpstate}; }
// GET: input and vPstateType are outputs, preset to ~0 so a reply that leaves one alone shows.
inline RatedTdpControl EncodeTdpGet(uint32_t client) { return {client, ~0u, ~0u}; }

// The undo record: each settable client's action before this boot's first change. Only verbs
// and the restore worker touch it, with g_busy held.
struct TdpUndo {
    bool touched[kTdpClientCount] = {};
    uint32_t original[kTdpClientCount] = {};   // the GET input before the first change (DEFAULT if unknown)
    uint32_t current[kTdpClientCount] = {};    // what we last requested
    uint32_t vpstate[kTdpClientCount] = {};
    uint64_t deadline_ms = 0;                  // 0 = nothing to restore

    bool Any() const { for (bool t : touched) if (t) return true; return false; }
    // Record a change. `known` false means the GET failed: restore then sends DEFAULT, the
    // "no request" action, which is what an untouched client reads on this firmware's RM client.
    void Note(uint32_t client, bool known, uint32_t before, const TdpRequest& r, uint64_t now_ms) {
        if (client >= kTdpClientCount) return;
        if (!touched[client]) { touched[client] = true; original[client] = known && before < kTdpActionCount ? before : uint32_t(kTdpDefault); }
        current[client] = r.action; vpstate[client] = r.vpstate;
        const uint64_t d = now_ms + uint64_t(r.seconds) * 1000u;
        // The earliest deadline wins: one restore puts every client back.
        if (!deadline_ms || d < deadline_ms) deadline_ms = d;
    }
    bool Expired(uint64_t now_ms) const { return deadline_ms && now_ms >= deadline_ms; }
    // The request that undoes `client`'s change (vPstate RATED_TDP: GET does not report the old one).
    RatedTdpControl RestoreFor(uint32_t client) const { return {client, original[client], kTdpVpstateRatedTdp}; }
    void Forget(uint32_t client) { if (client < kTdpClientCount) touched[client] = false; if (!Any()) deadline_ms = 0; }
};

}  // namespace brook::nvboost
