#pragma once
#include "nv_aux_lock.h"
// RTX 2080 display step 3, live path: `bridge hardware nv-disp ...` (see
// nv_disp_runner.h for the verbs). Off by default; nothing runs at boot.
#include "nv_disp_underflow.h"
#include "nv_glass_refusal.h"
#include "nv_glass_light.h"

struct BrookGpuNvFlipLog;
struct BrookGpuNvVblankPhase;
struct BrookGpuNvVblankClock;
struct BrookGpuNvDirectStatus;
struct BrookGpuNvDirectPolicy;

namespace brook {
// Handles "bridge hardware nv-disp <verb>"; false if the command is not ours.
bool NvDispHandle(const char* command);
namespace nvdisp { struct DpTrainResult; }
// Opt-in recovery for a qualified resident route. Caller holds nv-aux.
// False leaves dispatch to the legacy auxiliary retrain.
bool NvDispRetrainSinkLocked(uint32_t channel, uint32_t sor, uint32_t link,
                             nvdisp::DpTrainResult& result);
// The nv-aux lock (debug_hardware.cpp): serialises nv-disp with nv-aux and dp-idle.
NvAuxLock* NvAuxSharedLock();
// Caller holds nv-aux. Raw VRAM readers have no pixel layout to redact.
#if defined(BROOK_NV_DISPLAY)
bool NvDispProtectedVramRangeLocked(uint64_t offset, uint64_t bytes);
#else
inline bool NvDispProtectedVramRangeLocked(uint64_t, uint64_t) { return false; }
#endif
// Called with the nv-aux lock held. Checks the layout for both display heads.
bool NvDispBar1PoolFits(uint64_t bar1);
bool NvDispStaticBar1Fits(uint64_t bar1);
// Under nv-aux, adopt boot-lifetime VRAM reserved by the ordinary heap.
bool NvDispAdoptGlassExtraSlots(uint64_t vram, uint64_t bytes);
// Resolved once from the embedded image and boot journal, before static BAR1
// and any display/DP activity. The request sequesters DP even if RM fails.
void NvDispConfigureBootPolicy();
bool NvDispRmRequested();
bool NvDispGlassBootProvisioned();
bool NvDispGlassBootEnabled();
bool NvDispFeatureImageDefault(const char* name, bool& enabled);
// D2: with /etc/nv-display = "1\n", bring head-0 flips up at desktop start and let the
// compositor present into them (falls back to the GOP framebuffer on any failure).
void NvDisplayDesktopStart();
void NvDisplayHeadlessStart();
// True after selecting the RM-owned desktop boot (phase 0): the direct path stays off, the
// desktop draws on the GOP framebuffer and there is no NV presenter for Glass.
bool NvDispRmBoot();
// The authenticated renderer must keep the PRIME producer idle through this
// synchronous CE copy. A successful call may queue the flip for next vblank.
// The caller serializes with compositor presentation/layout changes.
struct OutputRect;
struct NvGlassDamageUpdate;
struct OutputBackendOps;
bool NvGlassAvailable();
uint32_t NvGlassBlankedHeadMask();
uint32_t NvGlassPausedHeadMask();
uint32_t NvGlassUnavailableHeadMask();
bool NvGlassAllHeadsReady(uint32_t required);
int NvGlassPolicyLoadv(uint64_t revision,uint32_t required,uint32_t& confirmed,uint64_t material,
                       bool (*publish)(void*,uint32_t)=nullptr,void* context=nullptr);
bool DpIdleGlassPublisherSnapshot(uint64_t& sequence);
uint64_t DpIdleGlassRouteGeneration();
void NvGlassLogRefusal(NvGlassRefusal reason, NvGlassStage stage, int64_t error,
                       uint32_t head, uint32_t detail = 0);
// One compositor path (glass_cpu_policy.h): while set, the NV presenter refuses every software
// (CPU / software-CE) slot write and flip, including deferred damage flushed by the poll hook.
// The compositor publishes it each frame. Refusals are counted (stats_glass_retry
// "cpu_refused") and logged rate-limited.
void NvDispSetCpuScanoutBlocked(bool blocked);
uint64_t NvDispCpuScanoutRefused();
bool NvGlassIsSecondary(const OutputBackendOps* backend);
// Whether the head's accepted Glass frame is `serial` (Busy: lock contended).
NvGlassRetained NvGlassRetainedCurrent(uint32_t head,uint64_t owner,uint64_t display,uint64_t serial);
bool NvGlassDirectAvailable();
// Who armed the direct-scanout admission and why it was last disarmed.
struct NvGlassDirectProvenance { const char* armedBy; const char* lastDisarm; uint64_t arms, disarms; bool bootArmPending, everUsed; };
NvGlassDirectProvenance NvGlassDirectProvenanceRead();
// fullscreenCopy (T34 light present): a sibling present whose skipped head
// shows a fullscreen CE copy rather than a client scanout; offer is then 0.
struct NvGlassClientUpdate { uint64_t owner, display, offer, modifier; bool fullscreenCopy = false; };
// The head can take Glass presents now (ready, not paused for a DP relink);
// Busy when the display lock is contended.
NvGlassRetained NvGlassHeadPresentable(uint32_t head);
NvGlassRetained NvGlassDirectRetained(uint32_t head, const NvGlassClientUpdate& client);
int64_t NvGlassDirectPresent(uint32_t head, void* prime, uint32_t stride, const OutputRect& rect,
                             const NvGlassClientUpdate& client, uint64_t epoch);
int64_t NvGlassDirectStatus(uint64_t owner, struct ::BrookGpuNvDirectStatus& status);
int64_t NvGlassDirectPolicy(int mode, uint64_t observer, uint64_t display, struct ::BrookGpuNvDirectPolicy& status);
// Frame stamps: copy the head's flip-completion records after log.cursor (see
// BROOK_GPU_HANDOFF_NV_FLIP_LOG). -11 when the nv-aux lock stays busy, -22 bad head.
int64_t NvGlassFlipLog(struct ::BrookGpuNvFlipLog& log);
int64_t NvGlassVblankPhase(struct ::BrookGpuNvVblankPhase& phase,
                           const struct ::BrookGpuNvVblankClock* clock = nullptr);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
class RtxPairingNvLease;
class RtxPairingVisiblePrompt;
struct RtxNeutralFrame;
struct RtxNeutralRoutes;
bool NvGlassNeutralRoutes(uint32_t heads,RtxNeutralRoutes& routes);
using NvGlassNeutralCommit=bool(*)(void*);
bool NvGlassWithNeutralFronts(const RtxNeutralFrame (&frames)[2],uint32_t heads,
                             NvGlassNeutralCommit commit,void* context,RtxPairingNvLease* const* cleanup=nullptr);
RtxPairingVisiblePrompt NvGlassReadPairingPrompt(const RtxPairingNvLease& lease);
// Diagnostics only: per-head neutral front state, head 0 in bits 0-3 and
// head 1 in bits 4-7 (NvFlipper::NeutralFront codes); 0xF = head not
// requested; bit 8 = AUX lock busy (nothing sampled).
uint32_t NvGlassNeutralFrontState(const RtxNeutralFrame (&frames)[2],uint32_t heads);
#endif
int64_t NvGlassPresent(uint32_t head, void* prime, uint32_t width, uint32_t height,
                       uint32_t stride, const OutputRect& rect, uint64_t epoch, bool fullscreenCopy,
                       const NvGlassDamageUpdate* damage,uint64_t fullscreenModifier,
                       uint64_t policyMarker,uint64_t policyMaterial,
                       uint64_t owner,uint64_t display,uint64_t replacementGeneration
#if defined(BROOK_RTX_PAIRING_RUNTIME)
                       , RtxPairingNvLease* pairingRaster=nullptr, const RtxNeutralFrame* neutral=nullptr
#endif
                       );
enum class NvGlassCaptureResult : uint8_t { Live, Missing, Busy, Ready };
struct NvGlassCaptureView {
    uint32_t width = 0, height = 0;
    uint64_t order = 0, epoch = 0, tick = 0;
    bool direct = false;
};
#if defined(BROOK_RTX_PAIRING_RUNTIME)
struct RtxPairingSceneCapture;
NvGlassCaptureResult NvGlassReadPairingFront(uint32_t head,const RtxPairingSceneCapture& permit,
                                            NvGlassCaptureView& view,uint32_t* pixels=nullptr,
                                            uint32_t stride=0);
#endif
// Probe metadata with no pixels, then copy the exact retained slot via CE.
// A detached head is never ticked, retrained or rearmed by capture.
NvGlassCaptureResult NvGlassReadRetained(uint32_t head, NvGlassCaptureView& view,
                                        uint32_t* pixels = nullptr, bool exactHead = false);
// Sample the completed head-0 front, which may predate a queued flip. Set
// the epoch when it really came from Glass. A null destination only probes it.
bool NvGlassReadFront(uint32_t* pixels, uint32_t width, uint32_t height, uint64_t* epoch);
// The same for any head, into rows stride pixels apart (the snip freeze reads every head).
bool NvGlassReadFrontHead(uint32_t head, uint32_t* pixels, uint32_t width, uint32_t height, uint32_t stride,
                          uint64_t* epoch);
// Head-0 window ARM state (ISO ctxdma handle, offset) and the flip fence: while fenced, no
// head-0 flip is submitted (damage stays pending). Both log a "fence" line with the ARM state.
struct NvHead0Arm { bool live; uint32_t state, iso, offset; };
NvHead0Arm NvDispHead0Arm();
NvHead0Arm NvDispHead0Fence(bool on, const char* why);
// NVK head-freeze diagnostics (27 Nov): one kernel-log snapshot of the display state (window
// ARM/status/LOADV, last ring kick via BAR1 vs PRAMIN, BAR1 PD3[0]). Locked = caller holds the
// nv-aux lock. nv-gsp registers its PRAMIN reader and PD3[0] address after the BAR1 map.
void NvDispSnapLocked(const char* why);
void NvDispSnap(const char* why);
void NvDispSetBar1Diag(uint32_t (*pramin)(uint64_t), uint64_t pd3Addr, uint64_t pd3Want);
// Display underflow totals for telemetry (nv_disp_underflow.h). Caller holds NvAuxSharedLock; no RM control.
#ifdef BROOK_NV_DISPLAY
void NvDispUnderflowSnapshotLocked(nvdisp::UnderflowSnap& out);
#else
inline void NvDispUnderflowSnapshotLocked(nvdisp::UnderflowSnap&) {}
#endif
// Suspend/restore dp-idle (idle-off, link watch) around a head-1 session.
void DpIdleSuspendForDisplay(bool suspend);
#ifdef BROOK_NV_DISPLAY
bool NvDispDpWatchOwnsAux(uint32_t channel);
#else
inline bool NvDispDpWatchOwnsAux(uint32_t) { return false; }
#endif
// dp-idle (debug_hardware.cpp), lock-free: the AUX channel dp-idle has blanked (D3), or ~0u;
// the AUX controller's sink-detect (HPD) bit for `ch`: 1/0, or -1 when unknown.
uint32_t DpIdleBlankedAux();
int NvAuxSinkDetect(uint32_t ch);
// Display heads a viewer can see (bit per head), for nv-gsp perf hold. A head is awake when the
// desktop presents on it (presenter active, driver output Live), its sink is attached (HPD),
// and the link watch (when on) last saw its link trained or has not sampled it yet. No head
// is awake once dp-idle has put its sink in D3 (the user is idle). Lock-free (atomic loads of state the display code already keeps,
// one read-only AUX status register): never takes the nv-aux lock.
uint32_t NvDispAwakeHeads();
// Monitor standby (nv_display_standby.h, nv_disp_live.cpp): live feature
// state (nv-display-standby, display-standby-minutes) and the bridge verbs.
bool NvDispStandbySupported();
bool NvDispStandbyEnabled();
void NvDispStandbySetEnabled(bool on);
unsigned NvDispStandbyMinutes();
void NvDispStandbySetMinutes(unsigned minutes);
bool NvDispStandbyImageDefault();
bool NvDispStandbyHandle(const char* command);
// debug_hardware.cpp: bracket a Glass route change (blanked heads) so policy
// transactions retry across it (begin, then end after publishing).
void DpGlassRouteChanged(bool begin);
inline bool NvDispAnyHeadAwake() { return NvDispAwakeHeads() != 0; }
}
