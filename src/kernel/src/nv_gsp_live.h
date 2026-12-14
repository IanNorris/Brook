#pragma once
// GSP-RM live path (BROOK_NV_GSP): `bridge hardware nv-gsp <verb>`, plus the boot-time
// autostart (NvGspAutostart). Everything needs /etc/nv-gsp = "1\n" in the initrd, and the
// GPU-writing verbs (p3, p4, fini) run at most once per boot.

#include <stdint.h>

namespace brook {
struct BootProtocol;
// Read the pool configuration and prepare all CPU aliases before starting APs.
void NvGspPrepareStaticBar1(const BootProtocol* boot);
// Handles "bridge hardware nv-gsp ..."; false if the command is not ours.
bool NvGspHandle(const char* command);
// Called by nv-disp's desktop-start thread once head 0 presents: with /etc/nv-gsp set and
// no /etc/nv-gsp-no-autostart, boots GSP-RM (p4 keep-display) and turns the CE present
// path on. Any failure leaves the CPU path (and, before INIT_DONE, no RM) in place.
void NvGspAutostart();
// Headless boot: GSP-RM with a plain p4 (no keep-display, no CE present), on its own thread.
void NvGspAutostartHeadless();
// /etc/nv-disp-rm boot: GSP-RM keep-display p4 (BAR1 identity map, compositor scanout writes held
// off across the boot) on its own thread; no CE present, no head fence (no direct heads).
void NvGspAutostartDispRm();
struct MappingBacking;
namespace nvtelem { struct Sample; }
namespace features { enum class LiveControl; }
inline constexpr unsigned NvRuntimeFeatureValueSize = 8;
using NvRuntimeFeatureCommit = int (*)(void*);
struct NvRuntimeFeatureEdit {
    unsigned index;
    const char* value; // null restores this image's default
    unsigned length;
    const char* expected; // optional exact value shown in the local preview
};
#ifdef BROOK_NV_GSP
// Read the current value without blocking a compositor thread. Changes are
// conditional on the value shown in the confirmation preview.
int NvGspRuntimeFeatureRead(unsigned index, char (&out)[NvRuntimeFeatureValueSize]);
bool NvGspAuxRuntimeSupported();
// A null request samples the policy. A non-null request performs a transient
// change under the runtime policy lock without writing the feature journal.
int NvGspAuxRuntimeControl(features::LiveControl control, const bool* request, bool& effective);
bool NvGspFeatureImageDefault(unsigned index, char* out, unsigned capacity);
int NvGspRuntimeFeaturesApply(const NvRuntimeFeatureEdit* edits, unsigned count,
                              NvRuntimeFeatureCommit commit, void* context);
// RTX telemetry (nv_gpu_telemetry.h): the 1 Hz sampler's newest sample (die temperature, PCIe
// link of both ends, nv-drm VRAM/GART bytes; pstate and PMU utilisation when its RM part is on).
// False before the first sample or when stale. Any thread; copies under a sequence counter.
bool NvGpuTelemetryRead(nvtelem::Sample* out);
// The /proc/brook_gpu text ("key value" lines); returns the length.
uint32_t NvGpuTelemetryProcText(char* out, uint32_t cap);
bool NvGspMapVisibleVram(uint64_t vram, uint64_t size, uint64_t offset,
                        uint64_t* physical, MappingBacking** life);
bool NvGspFlushVisibleVram();
// Caller holds NvAuxSharedLock. Event consumption does not issue an RPC.
bool NvGspDpSubscribeLocked();
uint32_t NvGspDpTakeEventsLocked(uint32_t& plug);
namespace nvdisp { struct DpRmStream; struct DpRmResult; struct DpRmTraceObserver; }
bool NvGspDpRetrainLocked(unsigned head, unsigned sor, unsigned link,
                          unsigned rate, unsigned lanes, uint8_t cap2, uint8_t cap3,
                          const nvdisp::DpRmStream& stream, nvdisp::DpRmResult& result, const char*& stage,
                          const nvdisp::DpRmTraceObserver* trace = nullptr);
// Caller holds NvAuxSharedLock. One NV5070 underflow/IMP control on RM's display object
// (nv_disp_underflow.h allow-list); status is RM's NV_STATUS or an nvdisp::kRmStatus* word.
bool NvGspDispControlLocked(uint32_t cmd, void* params, uint32_t size, uint32_t& status);
// `nv-disp rm ...` (nv_disp_rm.h), caller holds NvAuxSharedLock: kind 0 RM_ALLOC (handle under
// parent, class = code), 1 RM_CONTROL (cmd = code on handle), 2 RM_FREE. status is RM's NV_STATUS
// or an nvdisp::kRmStatus* word.
bool NvGspDispRmCallLocked(uint32_t kind, uint32_t client, uint32_t parent, uint32_t handle, uint32_t code,
                           void* params, uint32_t size, uint32_t& status);
struct NvGspDispRmInfo {
    bool rmUp, bar1Identity, internalRoot, internalCommon;   // internal*: the diagnostics' lazy objects
    uint32_t internalClient, internalDevice, internalSubdevice;
};
NvGspDispRmInfo NvGspDispRmInfoGet();
bool NvGspColdDisplayRangeLocked(uint64_t bar1, uint64_t begin, uint64_t end);
// Allocates (once) the internal client's NV04_DISPLAY_COMMON 0x00730000 the DP retrain uses.
bool NvGspDispInternalCommonLocked(bool& allocated, uint32_t& status);
// Called about once a second from the RM event drainer, nv-aux lock held, no RPC in flight
// (nullptr: none). Not called while RM is down or a verb owns the RM channel.
void NvGspSetSecondHook(void (*hook)());
#else
inline int NvGspRuntimeFeatureRead(unsigned, char (&)[NvRuntimeFeatureValueSize]) { return -19; }
inline bool NvGspAuxRuntimeSupported() { return false; }
inline int NvGspAuxRuntimeControl(features::LiveControl, const bool*, bool&) { return -19; }
inline bool NvGspFeatureImageDefault(unsigned, char*, unsigned) { return false; }
inline int NvGspRuntimeFeaturesApply(const NvRuntimeFeatureEdit*, unsigned, NvRuntimeFeatureCommit, void*) { return -19; }
inline bool NvGpuTelemetryRead(nvtelem::Sample*) { return false; }
inline bool NvGspMapVisibleVram(uint64_t, uint64_t, uint64_t, uint64_t*, MappingBacking**) { return false; }
inline bool NvGspFlushVisibleVram() { return true; }
inline bool NvGspDispControlLocked(uint32_t, void*, uint32_t, uint32_t& status) { status = 0xffffffffu; return false; }
inline void NvGspSetSecondHook(void (*)()) {}
#endif
}
