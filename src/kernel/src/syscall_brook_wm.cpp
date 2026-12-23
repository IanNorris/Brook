// syscall_brook_wm.cpp -- Brook window-manager syscalls.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "mouse.h"

#include "string.h"
#include "memory/mapping_transaction.h"
#include "compositor.h"
#include "window.h"
#include "idle_inhibit.h"
#include "shutdown.h"
#include "boot_timing_runtime.h"
#include "boot_features.h"
#include "boot_stick.h"
#include "apic.h"
#include "scheduler.h"
#include "feature_confirmation.h"
#include "keyboard.h"
#include "../../shared/input_preferences.h"
#include "desktop_identity.h"
#include "pid_namespace.h"
#include "shell_service.h"
#include "gpu_compositor.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_unix_socket.h"
#include "syscall_drm.h"
#include "syscall_memory.h"
#include "syscall_handlers.h"
#include "../../shared/wm_input_abi.h"
#include "../../shared/brook_glass_body.h"
#include "../../shared/brook_experience_config.h"
#include "../../shared/brook_outputs.h"
#include "display_output.h"
#include "display_idle.h"
#include "nv_layer.h"
#include "nv_drm.h"
#include "../../shared/wm_nv_layer_abi.h"

namespace brook {

int WmReadFeatureHistory(uint64_t index, BrookFeatureHistory& view);
int64_t WmRequestFeatureEdit(uint64_t owner,const BrookFeatureEdit& edit,FeatureEditKind kind,
                             const uint64_t* highresEpoch=nullptr);
int WmFeatureEditResult(uint64_t owner,uint64_t token,FeatureEditKind kind,uint64_t* admission=nullptr);
int WmCancelFeatureEdit(uint64_t owner, uint64_t token);

int64_t sys_brook_feature_control(uint64_t op, uint64_t version, uint64_t index,
                                 uint64_t address, uint64_t size, uint64_t reserved)
{
    const auto* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (version != BROOK_FEATURE_CONTROL_VERSION || reserved) return -EINVAL;
    if (proc->uid != DesktopUid || proc->euid != DesktopUid || proc->userNamespace || ProcessPidView(proc))
        return -EPERM;
    switch (op) {
    case BROOK_FEATURE_STATUS: {
        if (index || size != sizeof(BrookFeatureStatus)) return -EINVAL;
        const auto state = BootFeaturesStatus();
        const auto& trial = state.journal.trial;
        BrookFeatureStatus output{};
        output.revision = state.journal.revision;
        output.selected = state.selected.generation;
        output.known_good = trial.good.generation;
        output.proposal = trial.proposal.generation;
        output.requested_at = state.proposalRequestedAt;
        output.count = features::kFlagCount;
        output.phase = unsigned(trial.phase);
        output.safe = state.safe;
        output.has_history = state.hasEsp;
        output.runtime_commit = trial.attempt == features::kRuntimeCommit;
        memcpy(output.actor, state.proposalActor, sizeof(output.actor));
        return CopyToUser(address, &output, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_ROW: {
        if (index >= features::kFlagCount || size != sizeof(BrookFeatureRow)) return -EINVAL;
        BrookFeatureRow row{};
        const auto state = BootFeaturesStatus();
        BootFeatureDescribe(state, unsigned(index), row);
        if (state.journal.revision != row.revision) return -116; // ESTALE
        return CopyToUser(address, &row, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_HISTORY: {
        if (size != sizeof(BrookFeatureHistory)) return -EINVAL;
        auto* view = static_cast<BrookFeatureHistory*>(kmalloc(sizeof(BrookFeatureHistory)));
        if (!view) return -ENOMEM;
        *view = {};
        const int read = WmReadFeatureHistory(index, *view);
        const int result = CopyToUser(address, view, size) ? read : -EFAULT;
        kfree(view);
        return result;
    }
    case BROOK_FEATURE_REQUEST:
    case BROOK_FEATURE_GLASS_KEEP_REQUEST: {
        if (index || size != sizeof(BrookFeatureEdit)) return -EINVAL;
        BrookFeatureEdit request{};
        if (!CopyFromUser(&request, address, size)) return -EFAULT;
        return WmRequestFeatureEdit(proc->incarnation, request, op == BROOK_FEATURE_GLASS_KEEP_REQUEST ?
            FeatureEditKind::GlassKeep : FeatureEditKind::Ordinary);
    }
    case BROOK_FEATURE_LOOKUP: {
        if (index || size != sizeof(BrookFeatureName)) return -EINVAL;
        BrookFeatureName request{};
        if (!CopyFromUser(&request, address, size)) return -EFAULT;
        request.name[sizeof(request.name) - 1] = 0;
        const auto found = features::Lookup({request.name, features::Length(request.name)});
        return found < features::kFlagCount ? int64_t(found) : -ENOENT;
    }
    case BROOK_FEATURE_REQUEST_NAMED: {
        if (index > 1 || size != sizeof(BrookFeatureNamedEdit)) return -EINVAL;
        BrookFeatureNamedEdit named{};
        if (!CopyFromUser(&named, address, size)) return -EFAULT;
        if (named.reserved) return -EINVAL;
        named.name[sizeof(named.name) - 1] = 0;
        const auto found = features::Lookup({named.name, features::Length(named.name)});
        if (found >= features::kFlagCount) return -ENOENT;
        BrookFeatureEdit request{};
        request.revision = named.revision;
        request.index = uint32_t(found);
        request.reset = named.reset;
        static_assert(sizeof(request.value) == sizeof(named.value));
        memcpy(request.value, named.value, sizeof(request.value));
        return WmRequestFeatureEdit(proc->incarnation, request, index ? FeatureEditKind::GlassKeep :
            FeatureEditKind::Ordinary);
    }
    case BROOK_FEATURE_GLASS_KEEP_STATUS: {
        // Compatibility with callers that only display the latest receipt.
        if (index || size != sizeof(BrookGlassFeatureReceipt)) return -EINVAL;
        BrookGlassFeatureTransaction output{};
        (void)BootStickGlassKeepStatus(0, output);
        return CopyToUser(address, &output.receipt, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_GLASS_KEEP_RESULT: {
        if (!index || size != sizeof(BrookGlassFeatureAdmission)) return -EINVAL;
        BrookGlassFeatureAdmission output{};
        const int result = WmFeatureEditResult(proc->incarnation, index, FeatureEditKind::GlassKeep, &output.id);
        if (result) return result;
        return CopyToUser(address, &output, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_GLASS_KEEP_LOOKUP: {
        if (size != sizeof(BrookGlassFeatureTransaction)) return -EINVAL;
        BrookGlassFeatureTransaction output{};
        const int result = BootStickGlassKeepStatus(index, output);
        if (result) return result;
        return CopyToUser(address, &output, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_GLASS_KEEP_RECONCILE:
        if (!index || address || size) return -EINVAL;
        return BootStickReconcileGlassKeep(index, true);
    case BROOK_FEATURE_RESULT:
        return address || size ? -EINVAL : WmFeatureEditResult(proc->incarnation, index, FeatureEditKind::Ordinary);
    case BROOK_FEATURE_CANCEL:
        return address || size ? -EINVAL : WmCancelFeatureEdit(proc->incarnation, index);
#if defined(BROOK_HIGHRES_TRANSIENT)
    case BROOK_FEATURE_HIGHRES_STATUS: {
        constexpr char name[] = BROOK_FEATURE_HIGHRES_NAME;
        if (index != features::Lookup({name, sizeof(name) - 1}) ||
            size != sizeof(BrookFeatureHighresStatus)) return -EINVAL;
        const auto state = SchedulerHighresModeStatus();
        BrookFeatureHighresStatus output{state.epoch, state.requested, state.participants,
            state.periodic, state.oneShot, state.pending, state.clockFallback,
            state.canEnable, state.canDisable};
        return CopyToUser(address, &output, size) ? 0 : -EFAULT;
    }
    case BROOK_FEATURE_HIGHRES_REQUEST: {
        if (index || size != sizeof(BrookFeatureHighresRequest)) return -EINVAL;
        BrookFeatureHighresRequest request{};
        if (!CopyFromUser(&request, address, size)) return -EFAULT;
        return WmRequestFeatureEdit(proc->incarnation, request.edit, FeatureEditKind::HighresLive,
            &request.expected_epoch);
    }
    case BROOK_FEATURE_HIGHRES_RESULT: {
        if (size != sizeof(BrookFeatureHighresAdmission)) return -EINVAL;
        BrookFeatureHighresAdmission output{};
        const int result = WmFeatureEditResult(proc->incarnation, index, FeatureEditKind::HighresLive, &output.epoch);
        if (result) return result;
        return CopyToUser(address, &output, size) ? 0 : -EFAULT;
    }
#endif
    default:
        return -EINVAL;
    }
}

// ---------------------------------------------------------------------------
// Brook WM syscalls 506-509 — multi-window-per-process WM API.
// Phase A of the wayland↔WM unification.  Lets one process (e.g. waylandd)
// own multiple top-level windows, each backed by its own kernel-allocated
// VFB mapped read/write into the caller's address space.
// ---------------------------------------------------------------------------

// 506: WM_CREATE_WINDOW
//   arg0 = clientW (uint16)
//   arg1 = clientH (uint16)
//   arg2 = title pointer (user, 0-terminated)
//   arg3 = out struct pointer (user) — receives:
//          uint32_t wmId, uint32_t vfbStride, uint64_t vfbUser
//   arg4 = flags:
//          bit 0 requests initial client-side decoration/noChrome
//          bit 1 creates a raised but non-keyboard-focusable popup/tool window
//          bit 2 identifies this process itself as the native application client
//          bit 3 opts into fine scroll in WM_POP_INPUT
// Returns 0 on success, -errno on failure.
struct BrookWmCreateOut {
    uint32_t wmId;
    uint32_t vfbStride;
    uint64_t vfbUser;
};

// Read the policy title before the WM truncates the display label.
static int64_t CopyWindowTitle(uint64_t address, char (&title)[BROOK_WM_POLICY_TITLE_BYTES], bool& incomplete)
{
    const int result = CopyUserCStringResult(address, title, sizeof(title));
    incomplete = result == -36; // ENAMETOOLONG
    return incomplete ? 0 : result;
}

static int64_t CopyCreateOut(uint64_t outPtr, const WmCreateWindowResult& res)
{
    BrookWmCreateOut out{};
    out.wmId      = res.wmId;
    out.vfbStride = res.vfbStride;
    out.vfbUser   = reinterpret_cast<uint64_t>(res.vfbUser);
    return CopyToUser(outPtr, &out, sizeof(out)) ? 0 : -EFAULT;
}

int64_t sys_brook_wm_create_window(uint64_t cW, uint64_t cH,
                                    uint64_t titlePtr, uint64_t outPtr,
                                    uint64_t flags, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (cW == 0 || cH == 0 || cW > 0xFFFF || cH > 0xFFFF) return -EINVAL;
    if (!outPtr) return -EFAULT;

    char titleBuf[BROOK_WM_POLICY_TITLE_BYTES] = {};
    bool incomplete = false;
    if (titlePtr) {
        if (int64_t error = CopyWindowTitle(titlePtr, titleBuf, incomplete)) return error;
    }

    if (flags & ~(7ull | BROOK_WM_CREATE_FLAG_FINE_SCROLL | BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED |
                  BROOK_WM_CREATE_FLAG_DRAG_ROUTE | BROOK_WM_CREATE_FLAG_POINTER_TRANSPARENT)) return -EINVAL;
    const bool pointerTransparent = flags & BROOK_WM_CREATE_FLAG_POINTER_TRANSPARENT;
    if (pointerTransparent && !(flags & 2u)) return -EINVAL;
    // Check the result buffer before creating anything; a raced unmap after
    // creation is rolled back below.
    if (!UserBufferWritable(outPtr, sizeof(BrookWmCreateOut))) return -EFAULT;
    bool focusable = (flags & 2u) == 0;
    auto res = brook::WmCreateWindowForProcess(proc,
                                                 static_cast<uint16_t>(cW),
                                                 static_cast<uint16_t>(cH),
                                                 titlePtr ? titleBuf : nullptr,
                                                 focusable, (flags & 4u) != 0,
                                                 (flags & BROOK_WM_CREATE_FLAG_FINE_SCROLL) != 0,
                                                 incomplete || (flags & BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED),
                                                 (flags & BROOK_WM_CREATE_FLAG_DRAG_ROUTE) != 0,
                                                 pointerTransparent);
    if (res.wmId == 0) return -ENOMEM;
    if (flags & 1u) {
        brook::WmSetClientSideDecoration(static_cast<int>(res.wmId) - 1, true);
    }

    if (int64_t error = CopyCreateOut(outPtr, res)) {
        brook::WmDestroyWindowById(proc, res.wmId);
        return error;
    }
    return 0;
}

// 507: WM_DESTROY_WINDOW(wmId)
int64_t sys_brook_wm_destroy_window(uint64_t wmId, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFFFFFu) return -EINVAL;
    brook::WmDestroyWindowById(proc, static_cast<uint32_t>(wmId));
    return 0;
}

// 508: WM_SIGNAL_DIRTY(wmId) — caller has finished writing to the VFB.
int64_t sys_brook_wm_signal_dirty(uint64_t wmId, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0) return -EINVAL;
    brook::WmSignalDirtyById(proc, static_cast<uint32_t>(wmId));
    return 0;
}

int64_t sys_brook_wm_publish_source_commit(uint64_t wmId,uint64_t incarnation,uint64_t commit,
                                            uint64_t a,uint64_t b,uint64_t c)
{
    Process* proc=ProcessCurrent();
    if(!proc)return -ESRCH;
    if(!wmId || wmId>0xffffffffULL || a || b || c)return -EINVAL;
    return brook::WmPublishSourceCommit(proc,static_cast<uint32_t>(wmId),incarnation,commit);
}
int64_t sys_brook_wm_begin_source_write(uint64_t wmId,uint64_t incarnation,uint64_t a,
                                         uint64_t b,uint64_t c,uint64_t d)
{
    Process* proc=ProcessCurrent();if(!proc)return -ESRCH;
    constexpr uint64_t flags=BROOK_WM_SOURCE_WRITE_FORCE|BROOK_WM_SOURCE_WRITE_CURRENT;
    const bool current=a&BROOK_WM_SOURCE_WRITE_CURRENT;
    if(!wmId || wmId>0xffffffffULL || (a&~flags) || b || c || d || (current && incarnation))return -EINVAL;
    return brook::WmBeginSourceWrite(proc,static_cast<uint32_t>(wmId),incarnation,a&BROOK_WM_SOURCE_WRITE_FORCE,current);
}
int64_t sys_brook_wm_query_source_commit(uint64_t wmId,uint64_t incarnation,uint64_t generation,
                                          uint64_t output,uint64_t a,uint64_t b)
{
    if(!wmId || wmId>0xffffffffULL || !output || a || b || !UserBufferWritable(output,sizeof(uint64_t)))return -EINVAL;
    uint64_t commit=0;const auto result=brook::WmQuerySourceCommit(static_cast<uint32_t>(wmId),incarnation,generation,&commit);
    if(result)return result;
    return CopyToUser(output,&commit,sizeof(commit))?0:-EFAULT;
}

// 525: WM_PRESENT_GRES(wmId, gres, w, h) — present a hardware-GL (dmabuf) frame.
// waylandd resolves a client's dmabuf to a host virgl resource id (gres) and
// calls this to wait for a compositor-owned capture of the source frame.
// The gres must be one the caller legitimately holds (it came from the
// caller importing a PRIME fd the client sent it over the Wayland socket).
int64_t sys_brook_wm_present_gres(uint64_t wmId, uint64_t gres,
                                  uint64_t w, uint64_t h,
                                  uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    constexpr uint64_t wireMax=0xffffffffULL;
    if (!wmId || wmId>wireMax || !gres || gres>wireMax || !w || !h ||
        w>wireMax || h>wireMax) return -EINVAL;
    // This legacy ABI names a resource numerically, but the caller must own
    // its GEM capability. In particular, never permit an unexported resource
    // to become an untracked compositor source before enabling reclamation.
    MappingBackingGuard pin;
    DrmResource* resource=nullptr;
    for (uint32_t fd=0;fd<MAX_FDS && !resource;++fd) {
        FdRef descriptor(proc,static_cast<int>(fd));
        if (!descriptor || descriptor->type!=FdType::DevDri || !descriptor->handle) continue;
        auto* context=static_cast<DrmCtx*>(descriptor->handle);
        DrmMappingGuard guard(context);
        for (auto& gem:context->gem) {
            if (!gem.used || gem.resource->gres!=gres) continue;
            if (!__atomic_load_n(&gem.resource->everExported,__ATOMIC_ACQUIRE)) return -EINVAL;
            resource=gem.resource;MappingBackingRef(resource->lifetime);
            pin.value=resource->lifetime;break;
        }
    }
    if (!resource || resource->owner->config.capsetId==4 || resource->target!=2 || !brook::GpuCaptureFormatSupported(resource->format) ||
        w>resource->width || h>resource->height) return -EINVAL;
    brook::WmCaptureToken token{};
    if (!brook::WmReserveCapture(proc,static_cast<uint32_t>(wmId),
                               static_cast<uint32_t>(w),static_cast<uint32_t>(h),&token)) return -ENOENT;
    return brook::CompositorCaptureExternal(proc,token,resource->lifetime,
                                           resource->owner->ctxId,resource->gres,resource->format);
}

int64_t sys_brook_wm_place_window(uint64_t window, uint64_t incarnation,
                                  uint64_t x, uint64_t y, uint64_t flags, uint64_t reserved)
{
    auto* proc=ProcessCurrent(); if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    const int64_t clientX=static_cast<int64_t>(x), clientY=static_cast<int64_t>(y);
    if (!window || window>WM_MAX_WINDOWS || !incarnation || flags || reserved ||
        clientX < -32768 || clientX > 32767 || clientY < -32768 || clientY > 32767) return -EINVAL;
    return brook::WmPlaceOwnedWindow(proc,static_cast<uint32_t>(window),incarnation,
                                     static_cast<int32_t>(clientX),static_cast<int32_t>(clientY));
}

int64_t sys_brook_wm_window_state(uint64_t window, uint64_t incarnation,
                                  uint64_t output, uint64_t size,
                                  uint64_t flags, uint64_t reserved)
{
    auto* proc = ProcessCurrent(); if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    if (!window || window > WM_MAX_WINDOWS || size != sizeof(BrookWindowState) || flags || reserved)
        return -EINVAL;
    // Prefault outside the window lock. Copy a local snapshot after unlocking,
    // so user faults never run under the compositor's window mutex.
    if (!UserBufferWritable(output, sizeof(BrookWindowState))) return -EFAULT;
    BrookWindowState state{};
    const int result = brook::WmSnapshotOwnedWindowState(proc, static_cast<uint32_t>(window), incarnation, &state);
    if (result) return result;
    return CopyToUser(output, &state, sizeof(state)) ? 0 : -EFAULT;
}

int64_t sys_brook_wm_glass_body(uint64_t op, uint64_t version, uint64_t window,
                                 uint64_t incarnation, uint64_t flags, uint64_t reserved)
{
    auto* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    if (version != BROOK_GLASS_BODY_VERSION || !window || window > WM_MAX_WINDOWS ||
        !incarnation || reserved) return -EINVAL;
    if (op == BROOK_GLASS_BODY_SET && brook_glass_body_flags_valid(flags))
        return brook::WmSetOwnedGlassBody(proc, static_cast<uint32_t>(window), incarnation, flags);
    if (op == BROOK_GLASS_BODY_STATUS && !flags)
        return brook::WmOwnedGlassBodyStatus(proc, static_cast<uint32_t>(window), incarnation,
                                             brook::CompositorBodyRendererToken(0, true));
    return -EINVAL;
}

// 0xB03: notify the desktop that installed application metadata changed.
int64_t sys_brook_wm_refresh_apps(uint64_t, uint64_t, uint64_t,
                                 uint64_t, uint64_t, uint64_t)
{
    auto* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    const auto uid = ProcessReadIds(proc, false).effective;
    if (uid == DesktopUid) WmRequestUserLauncherRefresh();
    else if (!uid && !proc->userNamespace) WmRequestLauncherRefresh();
    else return -EPERM;
    return 0;
}

// 0xB02: desktop theme (brook_theme.h). Ops 0/1: the legacy palette id
// (query; set chooses its hue). Ops 2/3: the Clearwater selection word
// (theme, mode, hue). Ops 6/7 support independent material and custom RGB.
int64_t sys_brook_wm_theme(uint64_t op, uint64_t theme,
                          uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (!ProcessCurrent()) return -ESRCH;
    if (op == BROOK_THEME_OP_LEGACY_QUERY) return brook_hue_legacy_palette(brook_selection_hue(brook::WmGetThemeSelection()));
    if (op == BROOK_THEME_OP_MATERIAL_QUERY) return brook::WmGetThemeSelection();
    if (op == BROOK_THEME_OP_MATERIAL_SET) return brook::WmSetThemeSelection(theme) ? 0 : -EINVAL;
    if (op == BROOK_THEME_OP_QUERY) return brook_selection_legacy(brook::WmGetThemeSelection());
    if (op == BROOK_THEME_OP_SET) {
        uint64_t selection;
        return brook_selection_from_legacy(theme,&selection) && brook::WmSetThemeSelection(selection) ? 0 : -EINVAL;
    }
    if (op == BROOK_THEME_OP_STATUS)
        return (brook::WmBackendBlur() ? BROOK_THEME_STATUS_GLASS_AVAILABLE : 0u) |
               (brook::CompositorGlassActive() ? BROOK_THEME_STATUS_GLASS_ACTIVE : 0u) |
               (brook::CompositorSnowAvailable() ? BROOK_THEME_STATUS_SNOW_AVAILABLE : 0u) |
               // glass-snow is a kill switch (9 Dec): enabled unless explicitly "off".
               (!brook::features::Matches(brook::BootFeatureOverride("glass-snow"), "off") ?
                   BROOK_THEME_STATUS_SNOW_ENABLED : 0u);
    // Stage 2.3: one app content colour of the theme in use (hue, and the
    // content mode it resolves to), for GTK and native apps.
    if (op == BROOK_THEME_OP_CONTENT) {
        if (theme >= BROOK_CONTENT_COUNT) return -EINVAL;
        return brook::WmContentColour(static_cast<unsigned>(theme));
    }
    if (op != BROOK_THEME_OP_LEGACY_SET || theme > 0xffffffffULL) return -EINVAL;
    return brook::WmSetTheme(static_cast<uint32_t>(theme)) ? 0 : -EINVAL;
}

// 0xB0B: atomic appearance preferences, independent of material palette/scale.
int64_t sys_brook_wm_appearance(uint64_t op,uint64_t value,uint64_t,uint64_t,uint64_t,uint64_t){
    if(!ProcessCurrent())return -ESRCH;
    if (op==BROOK_APPEARANCE_OP_DISPLAY_IDLE_QUERY || op==BROOK_APPEARANCE_OP_DISPLAY_IDLE_SET) {
        const auto seconds=DisplayIdleGet();
        if (seconds<0) return -ENODEV;
        if (op==BROOK_APPEARANCE_OP_DISPLAY_IDLE_QUERY) return seconds;
        if (value>BROOK_DISPLAY_IDLE_MAX) return -EINVAL;
        return DisplayIdleSet(static_cast<uint32_t>(value)) ? 0 : -EIO;
    }
    if(op==0)return WmGetAppearance();
    if(op!=1||value>0xffffffffULL)return -EINVAL;
    return WmSetAppearance(static_cast<uint32_t>(value))?0:-EINVAL;
}

int64_t sys_brook_pointer_speed(uint64_t op,uint64_t value,uint64_t,uint64_t,uint64_t,uint64_t){
    if(!ProcessCurrent())return -ESRCH;
    if(op==0)return MouseTouchpadSpeed();
    if(op!=1||value>0xffffffffULL)return -EINVAL;
    return MouseTouchpadSetSpeed(static_cast<uint32_t>(value))?0:-EINVAL;
}
// 0xB23: touchpad tap-to-click (0 off, 1 on).
int64_t sys_brook_touchpad_tap(uint64_t op,uint64_t value,uint64_t,uint64_t,uint64_t,uint64_t){
    if(!ProcessCurrent())return -ESRCH;
    if(op==0)return MouseTouchpadTap()?1:0;
    if(op!=1||value>1)return -EINVAL;
    MouseTouchpadSetTap(value!=0);
    return 0;
}
// 0xB0C: taskbar telemetry widgets and popup-opening preference.
int64_t sys_brook_wm_taskbar_metrics(uint64_t op,uint64_t value,uint64_t,uint64_t,uint64_t,uint64_t){
    if(!ProcessCurrent())return -ESRCH;
    switch(op){
    case BROOK_TASKBAR_OP_GET_METRICS:
        return WmGetTaskbarMetrics();
    case BROOK_TASKBAR_OP_SET_METRICS:
        return value<=0xffffffffULL && WmSetTaskbarMetrics(static_cast<uint32_t>(value))?0:-EINVAL;
    case BROOK_TASKBAR_OP_GET_MEDIA:
        return WmGetTaskbarMedia()?1:0;
    case BROOK_TASKBAR_OP_SET_MEDIA:
        if(value>1)return -EINVAL;
        WmSetTaskbarMedia(value!=0);
        return 0;
    case BROOK_TASKBAR_OP_GET_PRO_MODE:
        return WmGetProMode()?1:0;
    case BROOK_TASKBAR_OP_SET_PRO_MODE:
        if(!brook_experience_pro_mode_valid(value))return -EINVAL;
        WmSetProMode(value!=0);
        return 0;
    default:
        return -EINVAL;
    }
}

// 0xB04: native desktop scale. Query requested (0), request (1), query applied (2).
int64_t sys_brook_wm_scale(uint64_t op,uint64_t scale,uint64_t,uint64_t,uint64_t,uint64_t)
{
    if (!ProcessCurrent()) return -ESRCH;
    if (op==0) return WmGetRequestedScale();
    if (op==2) return WmGetAppliedScale();
    if (op!=1 || scale>0xffffffffULL) return -EINVAL;
    return WmSetScale(static_cast<uint32_t>(scale)) ? 0 : -EINVAL;
}

// 0xB01: WM_SET_APP_ID(wmId, appId*) — metadata for an owned window.
// 0xB05: WM_SET_CLIENT_SOCKET(wmId, accepted AF_UNIX stream fd). The kernel
// authenticates connection origin; the provider supplies the surface association.
// This metadata grants no authority to signal another process.
int64_t sys_brook_wm_set_client_socket(uint64_t wmId,uint64_t fdValue,
    uint64_t,uint64_t,uint64_t,uint64_t)
{
    Process* proc=ProcessCurrent();
    if (!proc) return -ESRCH;
    if (!wmId || wmId>0xffffffffULL || fdValue>0x7fffffffULL) return -EINVAL;
    KernelOperationGuard operation(proc);
    FdRef descriptor(proc,static_cast<int>(fdValue));
    auto* entry=descriptor.get();
    if (!entry) return -EBADF;
    if (entry->type!=FdType::UnixSocket || !entry->handle) return -88; // ENOTSOCK
    auto* socket=static_cast<UnixSocketData*>(entry->handle);
    UnixCredentials credentials{};uint64_t incarnation=0,launchId=0;
    SpinLockAcquire(&g_unixRegistryLock);
    const bool accepted=socket->state==UnixSocketData::State::Connected &&
                        socket->acceptedEndpoint && socket->socketType==1;
    if (accepted) {
        credentials=socket->peerCredentials.raw;incarnation=socket->peerIncarnation;launchId=socket->peerLaunchId;
    }
    SpinLockRelease(&g_unixRegistryLock);
    if (!accepted) return -95; // EOPNOTSUPP
    if (credentials.pid<=0 || credentials.pid>65535 || !incarnation) return -ESRCH;
    return WmRegisterClientOrigin(proc,static_cast<uint32_t>(wmId),
        static_cast<uint16_t>(credentials.pid),incarnation,launchId)?0:-EPERM;
}

int64_t sys_brook_wm_set_app_id(uint64_t wmId, uint64_t appIdPtr,
                               uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (!wmId || wmId > 0xffffffffULL || !appIdPtr) return -EINVAL;
    char appId[128] = {};
    if (!CopyUserCString(appIdPtr, appId, sizeof(appId))) return -EFAULT;
    return brook::WmSetAppIdById(proc, static_cast<uint32_t>(wmId), appId) ? 0 : -ENOENT;
}

// 509: WM_SET_TITLE(wmId, title*)
int64_t sys_brook_wm_set_title(uint64_t wmId, uint64_t titlePtr,
                                uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || !titlePtr) return -EINVAL;
    char buf[BROOK_WM_POLICY_TITLE_BYTES] = {};
    bool incomplete = false;
    if (int64_t error = CopyWindowTitle(titlePtr, buf, incomplete)) return error;
    brook::WmSetTitleById(proc, static_cast<uint32_t>(wmId), buf, incomplete);
    {
        extern volatile uint64_t g_blockCacheHits;
        extern volatile uint64_t g_blockCacheMisses;
        SerialPrintf("[PROFILE] set_title t=%lums pid=%u"
                     " opens=%lu mmaps=%lu faults=%lu"
                     " cache_hit=%lu cache_miss=%lu preloaded=%lu"
                     " blkcache_hit=%lu blkcache_miss=%lu\n",
                     ApicTickCount(), proc->pid,
                     g_profOpenCount, g_profMmapCount, g_profFaultCount,
                     g_profCacheHit, g_profCacheMiss, g_profPreloadPages,
                     g_blockCacheHits, g_blockCacheMisses);
    }
    return 0;
}

// 0xB0A: owned-window pointer lease. Query is independent of event delivery,
// so a full user queue cannot keep a revoked capture active in userspace.
int64_t sys_brook_wm_pointer_capture(uint64_t wmId,uint64_t operation,uint64_t token,
                                    uint64_t output,uint64_t size,uint64_t reserved) {
    Process* proc=ProcessCurrent();
    if(!proc)return -ESRCH;
    if(!wmId || wmId>WM_MAX_WINDOWS || operation==4 || operation>BROOK_WM_DRAG_FEEDBACK || token>0xffffffffu)return -EINVAL;
    KernelOperationGuard operationGuard(proc);
    if(operation==BROOK_WM_DRAG_FEEDBACK) {
        if(reserved || size || output>BROOK_WM_DRAG_CURSOR_MASK)return -EINVAL;
        return brook::WmPointerDragFeedback(proc,static_cast<uint32_t>(wmId),static_cast<uint32_t>(token),
                                            static_cast<uint32_t>(output));
    }
    if(operation>=BROOK_WM_DRAG_BEGIN) {
        BrookWmDragSample sample{};
        const bool read=operation==BROOK_WM_DRAG_SAMPLE;
        if(reserved || (read ? size!=sizeof(sample) : (output || size)))return -EINVAL;
        if(read && !UserBufferWritable(output,sizeof(sample)))return -EFAULT;
        const int64_t result=brook::WmPointerDrag(proc,static_cast<uint32_t>(wmId),
            static_cast<uint32_t>(operation),static_cast<uint32_t>(token),read?&sample:nullptr);
        if(result || !read)return result;
        return CopyToUser(output,&sample,sizeof(sample))?0:-EFAULT;
    }
    return brook::WmPointerCapture(proc,static_cast<uint32_t>(wmId),
                                   static_cast<uint32_t>(operation),static_cast<uint32_t>(token));
}

// 510: WM_POP_INPUT(wmId, buf*, max) — drain per-window input queue.
// Each event written is a brook::Window::WmInputEvent (12 bytes).
// Returns number of events written, or -errno.
int64_t sys_brook_wm_pop_input(uint64_t wmId, uint64_t bufPtr,
                                uint64_t max, uint64_t,
                                uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || !bufPtr || !max) return -EINVAL;
    if (max > 256) max = 256;
    using Event = brook::Window::WmInputEvent;
    // Check before popping so a bad buffer does not discard events. Pop
    // into kernel memory under the window lock, then copy with it dropped.
    if (!UserBufferWritable(bufPtr, max * sizeof(Event))) return -EFAULT;
    static constexpr uint32_t Batch = 64;
    Event staged[Batch];
    uint64_t produced = 0;
    while (produced < max) {
        const uint32_t want = static_cast<uint32_t>(max - produced < Batch ? max - produced : Batch);
        const int got = brook::WmInputPopById(proc, static_cast<uint32_t>(wmId), staged, want);
        if (got < 0) return produced ? static_cast<int64_t>(produced) : got;
        if (!got) break;
        // A raced unmap loses only this batch; report what already landed.
        if (!CopyToUser(bufPtr + produced * sizeof(Event), staged, static_cast<uint64_t>(got) * sizeof(Event)))
            return produced ? static_cast<int64_t>(produced) : -EFAULT;
        produced += static_cast<uint64_t>(got);
        if (static_cast<uint32_t>(got) < want) break;
    }
    return static_cast<int64_t>(produced);
}

// 511: WM_RESIZE_VFB(wmId, newW, newH, outPtr)
//   Reallocates the kernel VFB for an existing waylandd-hosted toplevel
//   to (newW × newH).  Old user mapping is unmapped and a fresh user
//   mapping is returned via outPtr (BrookWmCreateOut layout).  Should be
//   called by waylandd after the client commits a buffer at the size we
//   asked for via xdg_toplevel.configure.
int64_t sys_brook_wm_resize_vfb(uint64_t wmId, uint64_t newW,
                                 uint64_t newH, uint64_t outPtr,
                                 uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFFFFFu) return -EINVAL;
    if (newW == 0 || newH == 0 || newW > 0xFFFF || newH > 0xFFFF) return -EINVAL;
    if (!outPtr) return -EFAULT;
    // The old mapping is gone once the resize succeeds, so check the result
    // buffer first. A raced unmap afterwards still reports -EFAULT.
    if (!UserBufferWritable(outPtr, sizeof(BrookWmCreateOut))) return -EFAULT;

    brook::WmCreateWindowResult res = {};
    int rc = brook::WmResizeVfbForProcess(proc, static_cast<uint32_t>(wmId),
                                           static_cast<uint16_t>(newW),
                                           static_cast<uint16_t>(newH),
                                           &res);
    if (rc != 0) return rc;
    return CopyCreateOut(outPtr, res);
}

// 512: WM_SET_DECORATION_MODE(wmId, mode, insets)
//   Toggle CSD (client-side decoration) mode for a waylandd-hosted window.
//   Used to honour zxdg_toplevel_decoration_v1.set_mode.  mode 0 is server
//   side; any other value is CSD: the kernel WM stops drawing chrome and the
//   whole outer area is client.  mode 2 additionally keeps the WM's caption
//   buttons over the client's top-right corner; insets packs the client's
//   right (bits 0-15) and top (bits 16-31) shadow margins in VFB pixels, and
//   height is the client's title-strip height in VFB pixels (0: native title
//   height), so the buttons span the whole strip. style is the client's
//   sampled strip colour and corner radius (DesktopCaptionStyle* packing in
//   desktop_metrics.h; 0 keeps Brook's title colours). An optional final
//   pointer supplies per-output-row colours in mode 3, including the client's rim.
//   Returns 2 or 3 for the accepted caption mode (older kernels return 0
//   and treat mode 2 as plain CSD), otherwise 0.
int64_t sys_brook_wm_set_decoration_mode(uint64_t wmId, uint64_t csd,
                                          uint64_t insets, uint64_t height,
                                          uint64_t style, uint64_t stripPtr)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;
    if (insets > 0xFFFFFFFFull || height > 0xFFFFu || style > 0xFFFFFFFFull) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    int idx = static_cast<int>(wmId) - 1;
    const bool rows = csd == 3;
    const bool overlay = csd == 2 || rows;
    BrookCaptionStrip strip{};
    if (rows) {
        if (!CopyFromUser(&strip, stripPtr, sizeof(strip))) return -EFAULT;
        if (strip.count > BROOK_CAPTION_STRIP_MAX_ROWS || strip.count != height) return -EINVAL;
    }
    brook::WmSetClientSideDecoration(idx, csd != 0, overlay,
                                     static_cast<uint16_t>(overlay ? insets & 0xFFFFu : 0),
                                     static_cast<uint16_t>(overlay ? insets >> 16 : 0),
                                     static_cast<uint16_t>(overlay ? height : 0),
                                     static_cast<uint32_t>(overlay ? style : 0), rows ? &strip : nullptr);
    return overlay ? static_cast<int64_t>(csd) : 0;
}

// 0xB00 (2816): WM_SET_WINDOW_PROPERTIES(wmId, mask, opacity, blurRadius)
//   Set per-window display properties. `mask` selects which to apply:
//     bit 0 (WM_PROP_OPACITY) -> opacity  (0..255, 255 = opaque)
//     bit 1 (WM_PROP_BLUR)    -> blurRadius (0 = off)
//   A high (0xB00) number deliberately clear of the Linux and Windows syscall
//   ranges. Replaces the opt/gpuopacity demo hook with a real per-window API;
//   the GPU DRAW path composites each window at its own opacity (and, for frosted
//   glass, its blur radius). Only the owning process may set its window's props.
int64_t sys_brook_wm_set_window_properties(uint64_t wmId, uint64_t mask,
                                            uint64_t opacity, uint64_t blurRadius,
                                            uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;

    return brook::WmSetOwnedWindowProperties(proc, static_cast<uint32_t>(wmId),
                                             static_cast<uint32_t>(mask),
                                             static_cast<uint8_t>(opacity & 0xFF),
                                             static_cast<uint8_t>(blurRadius & 0xFF)) ? 0 : -EINVAL;
}

// 513: WM_BEGIN_MOVE(wmId)
//   Begin moving a waylandd-hosted window. Used to honour xdg_toplevel.move
//   for client-side-decorated windows, where the titlebar click lands in
//   client space and the client asks the compositor to start an interactive move.
int64_t sys_brook_wm_begin_move(uint64_t wmId, uint64_t,
                                 uint64_t, uint64_t,
                                 uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    int idx = static_cast<int>(wmId) - 1;
    return brook::CompositorBeginWindowMove(idx) ? 0 : -EINVAL;
}

int64_t sys_brook_input_preferences(uint64_t selector, uint64_t a, uint64_t b,
                                   uint64_t c, uint64_t d, uint64_t e)
{
    if (b || c || d || e) return -EINVAL;
#ifdef BROOK_HOST_TEST
    (void)selector;
    (void)a;
    return -ENOSYS;
#else
    if (!a) {
        if (selector == BROOK_INPUT_PREF_KEYBOARD) return KbdLayout();
        if (selector == BROOK_INPUT_PREF_CURSOR) return WmCursorSize();
        if (selector == BROOK_INPUT_PREF_LOCATOR) return WmCursorLocator();
    }
    if (selector == BROOK_INPUT_PREF_SET_CURSOR || selector == BROOK_INPUT_PREF_SET_LOCATOR) {
        Process* proc = ProcessCurrent();
        if (!proc) return -ESRCH;
        const auto uid = ProcessReadIds(proc, false).effective;
        if (proc->userNamespace || (uid != 0 && uid != 1000)) return -EPERM;
        if (selector == BROOK_INPUT_PREF_SET_CURSOR) {
            if (a > 64 || !brook_cursor_size_valid(static_cast<uint32_t>(a))) return -EINVAL;
            WmSetCursorSize(static_cast<uint32_t>(a));
        } else {
            if (a > 1) return -EINVAL;
            WmSetCursorLocator(a != 0);
        }
        return 0;
    }
    return -EINVAL;
#endif
}

int64_t sys_brook_wm_pointer_timeline(uint64_t op, uint64_t wmId, uint64_t type,
                                      uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
#ifdef BROOK_HOST_TEST
    (void)op; (void)wmId; (void)type;
    return -ENOSYS;
#else
    if (proc->userNamespace) return -EPERM;
    if (op == BROOK_POINTER_TIMELINE_SEAT && !wmId && !type) {
        // Diagnostic only. The fixed boot provider and the profile Wayland
        // provider both have an executable basename from this allowlist.
        const char* name = proc->exePath;
        for (const char* p = name; *p; ++p) if (*p == '/') name = p + 1;
        if (strcmp(name, "INTLWL.ELF") && strcmp(name, "waylandd")) return -EPERM;
        BootTimingPointerMark(BootPointerEvent::Seat);
        return 0;
    }
    if (op != BROOK_POINTER_TIMELINE_DELIVERY || !wmId || wmId > WM_MAX_WINDOWS ||
        type < uint64_t(InputEventType::MouseMove) || type > uint64_t(InputEventType::MouseRelativeMove))
        return -EINVAL;
    BrookWindowState state{};
    if (const int result = WmSnapshotOwnedWindowState(proc, static_cast<uint32_t>(wmId), 0, &state)) return result;
    BootTimingPointerMark(BootPointerEvent::Wayland, static_cast<uint32_t>(type));
    return 0;
#endif
}

namespace {
struct ShutdownPeerProof {
    uint16_t proxyPid, clientPid;
    uint64_t proxyIncarnation, clientIncarnation;
    bool redeemed;
};

void ReleaseShutdownPeerProof(Vnode* node) { kfree(node->priv); }
constexpr VnodeOps shutdownPeerProofOps = [] {
    VnodeOps ops{};
    ops.close=ReleaseShutdownPeerProof;
    ops.deny_mapping=true;
    return ops;
}();

bool ShutdownProgram(const Process& proc, const char* basename) {
    const char* name=proc.exePath;
    for(const char* p=name;*p;++p)if(*p=='/')name=p+1;
    return !strcmp(name,basename) && !proc.pidNamespaceIds.Active();
}

bool ShutdownProxy(const Process& proc) {
    return ShutdownProgram(proc,"xdg-dbus-proxy");
}

int AcceptedShutdownPeer(Process* caller, uint64_t fd, uint16_t& pid, uint64_t& incarnation) {
    if(fd>=MAX_FDS)return -EBADF;
    FdRef socketRef(caller,static_cast<int>(fd));
    if(!socketRef || socketRef->type!=FdType::UnixSocket || !socketRef->handle)return -EBADF;
    auto* socket=static_cast<UnixSocketData*>(socketRef->handle);
    // The credential snapshot belongs to the connector at accept time.
    SpinLockAcquire(&g_unixRegistryLock);
    const bool accepted=socket->state==UnixSocketData::State::Connected &&
        socket->acceptedEndpoint && socket->socketType==1;
    const auto peer=socket->peerCredentials;
    incarnation=socket->peerIncarnation;
    SpinLockRelease(&g_unixRegistryLock);
    if(!accepted || peer.raw.pid<=0 || peer.raw.pid>0xffff || !incarnation)return -EPERM;
    pid=static_cast<uint16_t>(peer.raw.pid);
    return 0;
}

int64_t MintShutdownPeerProof(Process* proxy,uint64_t fd) {
    if(!ShutdownProxy(*proxy))return -EPERM;
    KernelOperationGuard operation(proxy);
    uint16_t pid=0;
    uint64_t incarnation=0;
    if(const int error=AcceptedShutdownPeer(proxy,fd,pid,incarnation))return error;
    auto* proof=static_cast<ShutdownPeerProof*>(kmalloc(sizeof(ShutdownPeerProof)));
    if(!proof)return -ENOMEM;
    auto* node=static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    if(!node){kfree(proof);return -ENOMEM;}
    *proof={static_cast<uint16_t>(proxy->tgid?proxy->tgid:proxy->pid),
            pid,UnixCurrentIncarnation(proxy),incarnation,false};
    *node={};
    node->type=VnodeType::File;
    node->ops=&shutdownPeerProofOps;
    node->priv=proof;
    node->refCount=1;
    const int result=FdAlloc(proxy,FdType::Vnode,node,0,0,1); // FD_CLOEXEC
    if(result<0)VfsRelease(node);
    return result;
}

int64_t AcquireProxiedShutdownHold(Process* issuer,uint64_t fd,uint64_t sender,const char* reason) {
    if(fd>=MAX_FDS)return -EBADF;
    KernelOperationGuard operation(issuer);
    FdRef descriptor(issuer,static_cast<int>(fd));
    if(!descriptor || descriptor->type!=FdType::Vnode || !descriptor->handle)return -EBADF;
    auto* node=static_cast<Vnode*>(descriptor->handle);
    if(node->ops!=&shutdownPeerProofOps)return -EPERM;
    auto& proof=*static_cast<ShutdownPeerProof*>(node->priv);
    if(sender!=proof.proxyPid)return -EPERM;
    Process* proxy=SchedulerFindProcessReference(proof.proxyPid);
    if(!proxy)return -ESRCH;
    const bool proxyMatches=proxy->state!=ProcessState::Terminated &&
        proxy->incarnation==proof.proxyIncarnation && ShutdownProxy(*proxy) &&
        (!issuer->euid || issuer->euid==proxy->euid);
    ProcessUnref(proxy);
    if(!proxyMatches)return -EPERM;
    Process* client=SchedulerFindProcessReference(proof.clientPid);
    if(!client)return -ESRCH;
    int64_t result=-ESRCH;
    if(client->state!=ProcessState::Terminated && client->incarnation==proof.clientIncarnation) {
        // The isolated app's original connection identity must be live.
        // An ordinary host-side client of a proxy cannot use this operation.
        if(!client->pidNamespaceIds.Active() ||
           __atomic_exchange_n(&proof.redeemed,true,__ATOMIC_ACQ_REL))result=-EPERM;
        else result=ShutdownAcquireInhibitor(*issuer,*client,reason);
    }
    ProcessUnref(client);
    return result;
}

int64_t ShutdownXsmpOperation(Process* caller,uint64_t op,uint64_t value,uint64_t text) {
    if(caller->lifecycleRole!=ProcessLifecycleRole::Service || !ShutdownProgram(*caller,"brook-xsmp"))
        return -EPERM;
    if(op==BROOK_SHUTDOWN_XSMP_UNREGISTER)return ShutdownXsmpUnregister(*caller,value);
    if(op==BROOK_SHUTDOWN_XSMP_POLL) {
        brook_shutdown_xsmp_request request{};
        if(const int error=ShutdownXsmpPoll(*caller,request))return error;
        return CopyToUser(value,&request,sizeof(request)) ? 0 : -EFAULT;
    }
    if(op==BROOK_SHUTDOWN_XSMP_REPLY) {
        char id[33];
        if(const int error=CopyUserCStringResult(text,id,sizeof(id)))return error;
        return ShutdownXsmpReply(*caller,id,value);
    }
    KernelOperationGuard operation(caller);
    uint16_t pid=0;
    uint64_t incarnation=0;
    if(const int error=AcceptedShutdownPeer(caller,value,pid,incarnation))return error;
    Process* peer=SchedulerFindProcessReference(pid);
    if(!peer)return -ESRCH;
    const int64_t result=peer->incarnation==incarnation && peer->state!=ProcessState::Terminated ?
        ShutdownXsmpRegister(*caller,*peer) : -ESRCH;
    ProcessUnref(peer);
    return result;
}

}

int64_t sys_brook_shutdown_inhibit(uint64_t op,uint64_t value,uint64_t text,
                                       uint64_t sender,uint64_t,uint64_t)
{
    Process* caller=ProcessCurrent();
    if(!caller)return -ESRCH;
    if(op==BROOK_SHUTDOWN_INHIBIT_MINT_PEER)return MintShutdownPeerProof(caller,value);
    if(caller->userNamespace || caller->pidNamespaceIds.Active())return -EPERM;
    if(op>=BROOK_SHUTDOWN_XSMP_REGISTER && op<=BROOK_SHUTDOWN_XSMP_REPLY)
        return ShutdownXsmpOperation(caller,op,value,text);
    if(op==BROOK_SHUTDOWN_INHIBIT_RELEASE)return ShutdownReleaseInhibitor(*caller,value);
    if((op!=BROOK_SHUTDOWN_INHIBIT_ACQUIRE && op!=BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED) ||
       value>0xffffu)return -EINVAL;
    char reason[ShutdownInhibitReasonBytes]{};
    if(text) {
        const int error=CopyUserCStringResult(text,reason,sizeof(reason));
        if(error)return error;
    }
    if(op==BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED)return AcquireProxiedShutdownHold(caller,value,sender,reason);
    if(!value)return ShutdownAcquireInhibitor(*caller,*caller,reason);
    Process* target=SchedulerFindProcessReference(static_cast<uint16_t>(value));
    if(!target)return -ESRCH;
    const int64_t result=target->state==ProcessState::Terminated ? -ESRCH :
        ShutdownAcquireInhibitor(*caller,*target,reason);
    ProcessUnref(target);
    return result;
}

// 0xB2C: WM_SET_CONTENT_PROCESS(wmId, pid). The provider of an owned window
// (waylandd for an X11 window of its Xwayland) names the process whose content
// it shows. Its launch token is recorded, so the launch it belongs to can end
// its feedback, and its pid/incarnation, so a restart counts it as a window
// owner (closed through the window, not signalled as windowless). The provider
// is the trusted compositor; this grants no origin or signal authority.
int64_t sys_brook_wm_set_content_process(uint64_t wmId, uint64_t pid, uint64_t,
                                         uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (!wmId || wmId > WM_MAX_WINDOWS || !pid || pid > 0xffffULL) return -EINVAL;
    return brook::WmSetContentProcess(proc, static_cast<uint32_t>(wmId), static_cast<uint16_t>(pid)) ? 0 : -ESRCH;
}

// 0xB28: irrevocably exclude one owned window from capture.
int64_t sys_brook_wm_exclude_capture(uint64_t wmId, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (!wmId || wmId > WM_MAX_WINDOWS) return -EINVAL;
    return brook::WmExcludeOwnedWindowFromCapture(proc, static_cast<uint32_t>(wmId)) ? 0 : -ENOENT;
}

// 0xB2B: WM_SET_NV_LAYER (zero-copy step 2; see shared/wm_nv_layer_abi.h).
int64_t sys_brook_wm_set_nv_layer(uint64_t wmId, uint64_t fd, uint64_t offset,
                                  uint64_t stride, uint64_t size, uint64_t flags)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (!wmId || wmId > WM_MAX_WINDOWS || (flags & ~uint64_t(BROOK_WM_NV_LAYER_ATTACH))) return -EINVAL;
    uint64_t identity = 0;
    if (!brook::WmNvLayerTarget(proc, static_cast<uint32_t>(wmId), &identity)) return -ENOENT;
    const uint32_t slot = static_cast<uint32_t>(wmId) - 1;
    if (!(flags & BROOK_WM_NV_LAYER_ATTACH)) { brook::NvLayerDetach(slot, identity); return 0; }
    const uint32_t w = uint32_t(size & 0xffff), h = uint32_t((size >> 16) & 0xffff);
    if (!w || !h || w > 16384 || h > 16384 || (size >> 32) || (stride & 3) || (offset & 3) ||
        stride < uint64_t(w) * 4 || stride > (1u << 20)) return -EINVAL;
    if (fd >= MAX_FDS) return -EBADF;
    uint64_t phys = 0;
    brook::MappingBacking* life = nullptr;
    {
        FdRef ref(proc, static_cast<int>(fd));
        if (!ref || ref->type != FdType::DevNvDri || !ref->handle) return -EBADF;
        const uint64_t length = stride * (h - 1) + uint64_t(w) * 4;
        bool wc = false;
        if (!brook::NvDrmMapBo(static_cast<brook::NvDrmFile*>(ref->handle), offset, length, &phys, &life, &wc)) return -EINVAL;
        if (wc) { brook::MappingBackingUnref(life); return -EINVAL; }
    }
    brook::NvLayer next{};
    next.phys = phys; next.stride = uint32_t(stride); next.w = w; next.h = h; next.life = life;
    (void)brook::NvLayerSet(slot, identity, next);
    // Lost a race with the window's destruction: drop what was just attached.
    if (!brook::WmNvLayerPublish(proc, static_cast<uint32_t>(wmId), identity)) {
        brook::NvLayerDetach(slot, identity);
        return -ENOENT;
    }
    return 0;
}

// 0xB27: WM_SET_IDLE_INHIBIT(wmId, count)
//   waylandd's live zwp_idle_inhibitor_v1 count for one owned window (its
//   surface tree). Replaces the previous count; destroying the window clears
//   it. Visibility is decided here (idle_inhibit.h), not by the caller.
int64_t sys_brook_wm_set_idle_inhibit(uint64_t wmId, uint64_t count,
                                      uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu || count > brook::IdleInhibitMaxPerWindow) return -EINVAL;
    return brook::WmSetOwnedIdleInhibit(proc, static_cast<uint32_t>(wmId),
                                        static_cast<uint32_t>(count)) ? 0 : -EINVAL;
}

// 0xB25: WM_SHOW_WINDOW_MENU(wmId, x, y)
//   xdg_toplevel.show_window_menu: open the window menu at (x, y), physical
//   pixels relative to the caller's window surface (client origin).
int64_t sys_brook_wm_show_window_menu(uint64_t wmId, uint64_t x, uint64_t y,
                                      uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;
    const int32_t rx = static_cast<int32_t>(x), ry = static_cast<int32_t>(y);
    if (rx < -0x8000 || rx > 0x7fff || ry < -0x8000 || ry > 0x7fff) return -EINVAL;
    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    const int idx = static_cast<int>(wmId) - 1;
    return brook::WmShowWindowMenu(idx, w->clientX() + rx, w->clientY() + ry) ? 0 : -EINVAL;
}

// 514: WM_MOVE_RELATIVE(wmId, parentWmId, relX, relY)
//   Position a waylandd-hosted popup relative to the parent window's client
//   area. xdg_popup positioners use parent-surface coordinates, while the
//   kernel WM stores outer window coordinates including optional chrome.
int64_t sys_brook_wm_move_relative(uint64_t wmId, uint64_t parentWmId,
                                    uint64_t relX, uint64_t relY,
                                    uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;
    if (parentWmId == 0 || parentWmId > 0xFFFFu) return -EINVAL;

    bool ok = brook::WmMoveWindowRelativeToParent(proc,
        static_cast<uint32_t>(wmId),
        static_cast<uint32_t>(parentWmId),
        static_cast<int32_t>(relX),
        static_cast<int32_t>(relY));
    return ok ? 0 : -EINVAL;
}

// 515: WM_SET_MAXIMIZED(wmId, enable)
int64_t sys_brook_wm_set_maximized(uint64_t wmId, uint64_t enable,
                                    uint64_t, uint64_t,
                                    uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    brook::WmSetMaximized(static_cast<int>(wmId) - 1, enable != 0, true);
    return 0;
}

// 526: WM_SET_FULLSCREEN(wmId, enable) — cover the whole output without
// chrome (enable 1) or return to the earlier geometry and state (0). The
// window receives WM_EVT_RESIZED with WM_RESIZE_FULLSCREEN while fullscreen.
int64_t sys_brook_wm_set_fullscreen(uint64_t wmId, uint64_t enable,
                                     uint64_t, uint64_t,
                                     uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu || enable > 1) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    return brook::WmSetFullscreen(static_cast<int>(wmId) - 1, enable != 0) ? 0 : -EAGAIN;
}

// 516: WM_SET_MINIMIZED(wmId)
int64_t sys_brook_wm_set_minimized(uint64_t wmId, uint64_t,
                                    uint64_t, uint64_t,
                                    uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    brook::WmMinimizeWindow(static_cast<int>(wmId) - 1);
    return 0;
}

// 517: WM_BEGIN_RESIZE(wmId, edges)
// Edge bits are Brook-local: 1=top, 2=bottom, 4=left, 8=right.
int64_t sys_brook_wm_begin_resize(uint64_t wmId, uint64_t edges,
                                   uint64_t, uint64_t,
                                   uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    if (wmId == 0 || wmId > 0xFFFFu) return -EINVAL;
    if ((edges & ~0xFULL) != 0 || edges == 0) return -EINVAL;

    brook::Window* w = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!w) return -EINVAL;
    bool top = (edges & 1u) != 0;
    bool bottom = (edges & 2u) != 0;
    bool left = (edges & 4u) != 0;
    bool right = (edges & 8u) != 0;
    if ((top && bottom) || (left && right)) return -EINVAL;

    return brook::CompositorBeginWindowResize(static_cast<int>(wmId) - 1,
                                               left, right, top, bottom)
        ? 0 : -EINVAL;
}

// 518: WM_SET_CURSOR_VISIBLE(visible)
// Mechanism for userspace compositors to hide/show Brook's built-in cursor.
// This does not implement Wayland cursor surfaces or hotspot rendering.
int64_t sys_brook_wm_set_cursor_visible(uint64_t visible, uint64_t,
                                         uint64_t, uint64_t,
                                         uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    return brook::CompositorSetCursorVisible(proc, visible != 0) ? 0 : -EPERM;
}

// 519: WM_SET_CURSOR_IMAGE(pixels_ptr, w, h, hotX, hotY, owner)
// Upload a custom ARGB8888 cursor image (max BROOK_CURSOR_PHYSICAL_MAX per side). Pass w=0 to reset.
// `owner` is BROOK_CURSOR_OWNER_TAG | wmId of the caller's window the cursor
// was set for; the image is then shown only over that window's client area.
// Without the tag (older providers pass whatever is in the register) the
// image is owned by the window hovered now, if that window is the caller's;
// otherwise it has no owner and is never shown.
int64_t sys_brook_wm_set_cursor_image(uint64_t pixelsAddr, uint64_t w,
                                       uint64_t h, uint64_t hotX,
                                       uint64_t hotY, uint64_t ownerArg)
{
    if (w == 0) {
        brook::CompositorSetCursorImage(nullptr, 0, 0, 0, 0);
        return 0;
    }
    if (w > BROOK_CURSOR_PHYSICAL_MAX || h > BROOK_CURSOR_PHYSICAL_MAX) return -EINVAL;
    if (h == 0) {
        brook::CompositorSetCursorImage(nullptr, 0, 0, 0, 0);
        return 0;
    }
    Process* proc = ProcessCurrent();
    if (!proc || !proc->addressSpace) return -ESRCH;
    KernelOperationGuard operation(proc);
    const uint64_t byteSize = w * h * 4;
    // Populate lazy pages before acquiring the AS lock. Validation alone is
    // not a lifetime pin: a sibling may unmap/protect the buffer immediately.
    if (!UserBufferReadable(pixelsAddr, byteSize)) return -EFAULT;
    auto* staged = static_cast<uint8_t*>(kmalloc(byteSize));
    if (!staged) return -ENOMEM;
    int64_t result = 0;
    {
        MappingTransaction lifetime(proc, proc->addressSpace);
        // Read-only resident copy: mutation serializes leaf retirement,
        // protection changes and file invalidation. No backing escapes this lock.
        KRwLockWriteLock(&proc->addressSpace->mutation);
        uint64_t offset = 0;
        while (!result && offset < byteSize) {
            const uint64_t address = pixelsAddr + offset;
            const auto* range = MappingRangeFind(proc->addressSpace->ranges, address);
            if (!range || !(range->protection & 1)) { result = -EFAULT; break; }
            const uint64_t leaf = VmmReadLeaf(proc->addressSpace->pageTable, VirtualAddress(address));
            if ((leaf & (VMM_PRESENT | VMM_USER)) != (VMM_PRESENT | VMM_USER)) { result = -EFAULT; break; }
            uint64_t chunk = 4096 - (address & 4095);
            if (chunk > byteSize - offset) chunk = byteSize - offset;
            if (chunk > range->end - address) chunk = range->end - address;
            memcpy(staged + offset, reinterpret_cast<const void*>(address), chunk);
            offset += chunk;
        }
        KRwLockWriteUnlock(&proc->addressSpace->mutation);
    }
    uint64_t owner = brook::WmPointerHoverIdentityOf(proc);
    const auto tag = ownerArg & ~0xFFFFFFull;
    const bool nativeSize = tag == BROOK_CURSOR_NATIVE_TAG;
    if (tag == BROOK_CURSOR_OWNER_TAG || nativeSize) {
        // Accept older providers that populated the optional size byte.
        // A tagged wmId that is not the caller's (closed meanwhile) keeps the
        // image unowned rather than attaching it to an unrelated window.
        owner = brook::WmWindowCreationIdentity(proc, static_cast<uint32_t>(ownerArg & 0xFFFFu));
    }
    // Cursor publication reads kernel memory only, after releasing the AS lock.
    if (!result && !brook::CompositorSetCursorImage(reinterpret_cast<const uint32_t*>(staged),
            static_cast<uint32_t>(w), static_cast<uint32_t>(h),
            static_cast<int32_t>(hotX), static_cast<int32_t>(hotY), owner, nativeSize)) result = -EINVAL;
    kfree(staged);
    return result;
}

// 520: WM_GET_SCREEN_INFO(out_ptr) — return screen width and height
// Writes two uint32_t values [width, height] to the user-supplied buffer.
int64_t sys_brook_wm_get_screen_info(uint64_t outAddr, uint64_t, uint64_t,
                                      uint64_t, uint64_t, uint64_t)
{
    if (!UserBufferWritable(outAddr, 8)) return -EFAULT;
    uint32_t w = 0, h = 0;
    brook::CompositorSnapshotPhysDims(&w, &h);
    // Until waylandd reads WM_GET_OUTPUTS (D4) it has one wl_output at 0,0: report the
    // primary output, not the multi-output union, so clients size to one monitor.
    if (const brook::OutputRect primary = brook::CompositorPrimaryOutputRect(); !primary.empty()) {
        w = primary.w;
        h = primary.h;
    }
    const uint32_t size[2] = {w, h};
    return CopyToUser(outAddr, size, sizeof(size)) ? 0 : -EFAULT;
}

// 527: WM_GET_OUTPUTS(header_ptr, outputs_ptr, capacity) — the display
// outputs (shared/brook_outputs.h). WM_GET_SCREEN_INFO returns the primary
// output until waylandd is multi-output (D4). Returns the number of descriptors written.
static_assert(brook::OutputMax == BROOK_OUTPUTS_MAX, "brook_outputs.h capacity");
int64_t sys_brook_wm_get_outputs(uint64_t headerAddr, uint64_t outputsAddr, uint64_t capacity,
                                 uint64_t, uint64_t, uint64_t)
{
    if (!headerAddr) return -EFAULT;
    if (capacity > 0xffffu) return -EINVAL;
    brook::OutputLayout layout;
    brook::CompositorGetOutputs(layout);
    brook_outputs_header header{};
    header.count = layout.count;
    header.generation = layout.generation;
    const uint32_t written = capacity < layout.count ? static_cast<uint32_t>(capacity) : layout.count;
    if (written && !outputsAddr) return -EFAULT;
    brook_output_desc out[BROOK_OUTPUTS_MAX]{};
    for (uint32_t i = 0; i < written; ++i) {
        const brook::OutputInfo& info = layout.outputs[i];
        out[i].id = i;
        out[i].x = info.x;
        out[i].y = info.y;
        out[i].width = info.w;
        out[i].height = info.h;
        out[i].refresh_mhz = info.refreshMhz;
        out[i].scale_percent = info.scalePercent;
        out[i].flags = (info.connected ? BROOK_OUTPUT_CONNECTED : 0u) |
                       (layout.enabled(i) ? BROOK_OUTPUT_ENABLED : 0u) | (i == 0 ? BROOK_OUTPUT_PRIMARY : 0u);
        memcpy(out[i].name, info.name, sizeof(out[i].name));
        out[i].name[sizeof(out[i].name) - 1] = 0;
    }
    if (written && !CopyToUser(outputsAddr, out, uint64_t(written) * sizeof(brook_output_desc))) return -EFAULT;
    if (!CopyToUser(headerAddr, &header, sizeof(header))) return -EFAULT;
    return written;
}

// ---------------------------------------------------------------------------
// 521: WM_SCANOUT_MAP(out_ptr) — map compositor backbuffer into caller's space.
// Writes a ScanoutMapResult struct to out_ptr.
// ---------------------------------------------------------------------------
int64_t sys_brook_wm_scanout_map(uint64_t outAddr, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t)
{
    if (!UserBufferWritable(outAddr, sizeof(brook::ScanoutMapResult)))
        return -EFAULT;

    Process* proc = ProcessCurrent();
    brook::ScanoutMapResult mapped{};
    if (!brook::CompositorScanoutMap(proc, &mapped)) return -ENOMEM;
    return CopyToUser(outAddr, &mapped, sizeof(mapped)) ? 0 : -EFAULT;
}

// ---------------------------------------------------------------------------
// 522: WM_SCANOUT_FLIP(minY, maxY) — copy dirty rows to MMIO framebuffer.
// ---------------------------------------------------------------------------
int64_t sys_brook_wm_scanout_flip(uint64_t minY, uint64_t maxY, uint64_t,
                                   uint64_t, uint64_t, uint64_t)
{
    return brook::CompositorScanoutFlip(static_cast<uint32_t>(minY),
                                        static_cast<uint32_t>(maxY));
}

// ---------------------------------------------------------------------------
// 523: WM_GET_WINDOWS(out_ptr, max_count) — query window state for usermode compositor
// ---------------------------------------------------------------------------
int64_t sys_brook_wm_get_windows(uint64_t outAddr, uint64_t maxCount, uint64_t,
                                  uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc || !ShellServiceAllowsWindowCapture(*proc)) return -EPERM;
    if (!maxCount) return 0;
    KernelOperationGuard operation(proc);
    const uint32_t limit = maxCount > WM_MAX_WINDOWS ? WM_MAX_WINDOWS : static_cast<uint32_t>(maxCount);
    const uint64_t bytes = uint64_t(limit) * sizeof(brook::WmWindowDesc);
    if (!UserBufferWritable(outAddr, bytes)) return -EFAULT;
    auto* windows = static_cast<brook::WmWindowDesc*>(kmalloc(bytes));
    if (!windows) return -ENOMEM;
    memset(windows, 0, bytes); // title tails and padding must not carry heap contents
    const uint32_t count = brook::CompositorGetWindows(proc, windows, limit);
    const bool copied = !count || CopyToUser(outAddr, windows, uint64_t(count) * sizeof(*windows));
    kfree(windows);
    return copied ? static_cast<int64_t>(count) : -EFAULT;
}

// ---------------------------------------------------------------------------
// 524: WM_MAP_WINDOW_VFB(wmId) — map a window's VFB into compositor process
// ---------------------------------------------------------------------------
int64_t sys_brook_wm_map_window_vfb(uint64_t wmId, uint64_t, uint64_t,
                                     uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc || !ShellServiceAllowsWindowCapture(*proc)) return -EPERM;
    if (!wmId || wmId > 0xffffffffULL) return -ENOENT;
    KernelOperationGuard operation(proc);
    uint64_t addr = brook::CompositorMapWindowVfb(proc, static_cast<uint32_t>(wmId));
    return addr ? static_cast<int64_t>(addr) : -ENOENT;
}

} // namespace brook
