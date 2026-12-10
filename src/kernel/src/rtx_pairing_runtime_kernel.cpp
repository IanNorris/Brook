// Production binding of the RTX pairing runtime: the checked worker service
// (RtxPairingStartWorker, the private IPC and RtxPairingPaintWorkerView),
// the local Settings syscall (0xB43) and the one runtime instance.
#include "rtx_pairing_runtime_kernel.h"

#include "apic.h"
#include "chrome_style.h"
#include "compositor.h"
#include "debug_bridge_v3.h"
#include "usb_system.h"
#include "klog.h"
#include "monocypher.h"
#include "net.h"
#include "pipe.h"
#include "rtx_pairing_worker_syscall.h"
#include "session_lock.h"
#include "system_notification.h"
#include "rtc.h"
#include "update/payload.h"
#include "window.h"

namespace brook {
const ChromeFontSet& WmChromeFonts();
namespace {
struct RuntimePlace {};
} // namespace
} // namespace brook
inline void* operator new(__SIZE_TYPE__, void* storage, brook::RuntimePlace) noexcept { return storage; }

namespace brook {
namespace {

struct KernelWorker {
    RtxPairingWorkerIpc ipc{};
    RtxPairingWorkerAttachment attachment{};
    RtxPairingWorkerService service{};
    bool released = false;
    unsigned drainedPasses = 0;
    uint8_t maintenance = 0;
    bool checkedBoot = false;
    uint8_t disableRequested = 0;
    uint8_t disableStatus = 0;
    uint64_t nextMaintenanceAttempt = 0;
};

RtxPairingRuntime* g_runtime = nullptr;
KernelWorker* g_worker = nullptr;
constexpr uint32_t PairedConnectionNotice = 0x50414952u; // PAIR
uint64_t noticeGeneration=0;

void DisconnectNotice(uint32_t)
{
    const auto generation=__atomic_load_n(&noticeGeneration,__ATOMIC_ACQUIRE);
    (void)DebugBridgeV3DisconnectPaired(generation);
}

RtxPairingStartupProof ReadProof(void*)
{
    auto* runtime = __atomic_load_n(&g_runtime, __ATOMIC_ACQUIRE);
    if(!runtime)return {};
    const auto purpose=__atomic_load_n(&g_worker->maintenance,__ATOMIC_ACQUIRE);
    // An auxiliary worker has no display or code capability. These service
    // generations use a disjoint range from the protected compositor's.
    if(purpose)
        return {0,0,~uint64_t{0}-purpose,0,static_cast<BrookPairingWorkerPurpose>(purpose)};
    return runtime->Proof();
}

BrookPairingWorkerInfo Endpoint(void*)
{
    BrookPairingWorkerInfo info{};
    if (const auto* interface = NetGetIf()) __builtin_memcpy(info.address, &interface->ipAddr, sizeof(info.address));
    // The paired Command bridge port, 1234; the worker listens on +4.
    info.bridge_port[0] = 1234 >> 8;
    info.bridge_port[1] = 1234 & 0xff;
    return info;
}

ChromeStyle PanelStyle()
{
    return {WmCurrentPalette(), &WmDesktopMetrics(), &WmChromeFonts(), false, 255, nullptr};
}

uint64_t Incarnation(const KernelWorker& w) { return w.attachment.identity.incarnation; }
uint64_t ServiceGeneration(const KernelWorker& w) { return w.attachment.proof.serviceGeneration; }

bool CodeIdentity(KernelWorker& w, uint64_t guard, uint64_t now, RtxPairingPaintIdentity& identity)
{
    identity = {};
    return w.attachment.actions &&
           RtxPairingWorkerCodeIdentity(w.service, Incarnation(w), ServiceGeneration(w), guard, now, identity) &&
           identity.guard == guard && identity.state && identity.code;
}

RtxPairingRuntimeWorker WorkerOps(KernelWorker& worker)
{
    RtxPairingRuntimeWorker ops{};
    ops.context = &worker;
    ops.start = [](void* self, const RtxPairingStartupProof& proof, uint64_t guard, RtxPairingRequest request,bool persistent) {
        auto& w = *static_cast<KernelWorker*>(self);
        if (request != RtxPairingRequest::Pair || w.attachment.actions || proof.privacyGeneration != guard)
            return false;
        w.attachment = {};
        w.released = false;
        w.drainedPasses = 0;
        const int result = RtxPairingStartWorker(w.attachment, ReadProof, nullptr,
                                                 RtxPairingWorkerServicePublication(w.service),persistent);
        KLog("RTX_PAIRING worker_start result=%d incarnation=%lu", result, Incarnation(w));
        if (result) w.attachment = {};
        return !result;
    };
    ops.open = [](void* self, RtxPairingCandidateToken token, uint64_t deadline) {
        auto& w = *static_cast<KernelWorker*>(self);
        if (!w.attachment.actions ||
            !RtxPairingOpenWorkerService(w.service, Incarnation(w), ServiceGeneration(w),
                                         token.prompt, token.lease, deadline))
            return false;
        // The worker opens its one-shot listener only after this request,
        // and reads the prompt and guard back through its INFO call.
        const BrookPairingWorkerRequest request{BROOK_PAIR_SHOW, 0, {}, 0};
        const bool queued = w.attachment.actions->write(reinterpret_cast<const char*>(&request),
                                                        sizeof(request), true) == sizeof(request);
        if (!queued) (void)RtxPairingFenceWorkerService(w.service, Incarnation(w), ServiceGeneration(w));
        return queued;
    };
    ops.fence = [](void* self, uint64_t) {
        auto& w = *static_cast<KernelWorker*>(self);
        if (w.attachment.actions) (void)RtxPairingFenceWorkerService(w.service, Incarnation(w), ServiceGeneration(w));
    };
    ops.ready = [](void* self, uint64_t guard, uint64_t now) {
        RtxPairingPaintIdentity identity{};
        return CodeIdentity(*static_cast<KernelWorker*>(self), guard, now, identity);
    };
    ops.listenerClosed = [](void* self, uint64_t guard) {
        auto& w = *static_cast<KernelWorker*>(self);
        return w.attachment.actions &&
               RtxPairingWorkerListenerClosed(w.service, Incarnation(w), ServiceGeneration(w), guard);
    };
    ops.paint = [](void* self, uint64_t guard, RtxPairingRaster& raster) {
        auto& w = *static_cast<KernelWorker*>(self);
        RtxPairingPaintIdentity identity{};
        if (!CodeIdentity(w, guard, ApicTickCount(), identity)) return false;
        const auto style = PanelStyle();
        return RtxPairingPaintWorkerView(w.service, Incarnation(w), ServiceGeneration(w), identity, raster, style);
    };
    ops.refresh = [](void* self, uint64_t guard, RtxPairingRaster& raster) {
        auto& w = *static_cast<KernelWorker*>(self);
        RtxPairingPaintIdentity identity{};
        if (!CodeIdentity(w, guard, ApicTickCount(), identity)) return false;
        const auto style = PanelStyle();
        return RtxPairingRefreshWorkerCountdown(w.service, Incarnation(w), ServiceGeneration(w), identity, raster, style);
    };
    ops.withdraw = [](void* self, uint64_t) {
        auto& w = *static_cast<KernelWorker*>(self);
        if (!w.attachment.actions) return true;
        // An admitted enrollment must finish writing before the worker is
        // asked to exit. Require two passes in a row to see it drained.
        const bool drained = RtxPairingWorkerServiceDrained(w.service, Incarnation(w), ServiceGeneration(w));
        w.drainedPasses = drained ? w.drainedPasses + 1 : 0;
        return w.drainedPasses >= 2;
    };
    ops.dormant = [](void* self, uint64_t) {
        auto& w = *static_cast<KernelWorker*>(self);
        BrookPairingWorkerRecovery identity{};
        const bool dormant = w.attachment.actions && RtxPairingRuntimeRecoveryIdentity(identity);
        crypto_wipe(&identity, sizeof(identity));
        return dormant;
    };
    ops.stop = [](void* self, uint64_t) {
        auto& w = *static_cast<KernelWorker*>(self);
        if (!w.attachment.actions) return true;
        if (!w.released) {
            // EOF on its action pipe ends the worker.
            PipeReleaseEnd(w.attachment.actions, true);
            w.released = true;
        }
        if (!RtxPairingCollectWorkerExit(w.service, Incarnation(w), ServiceGeneration(w))) return false;
        KLog("RTX_PAIRING worker_stopped incarnation=%lu", Incarnation(w));
        w.attachment = {};
        w.released = false;
        return true;
    };
    return ops;
}

} // namespace

void RtxPairingReportConnection(uint64_t generation,const uint8_t (&operatorKey)[32])
{
    BrookDebugPairingUiStatus current{};
    if(!DebugBridgeV3ReadPairedStatus(current) || current.generation!=generation ||
       !(current.flags&BROOK_DEBUG_PAIRING_CONNECTED))return;
    SystemNotice notice{PairedConnectionNotice,SystemNoticeSeverity::Info,{},DisconnectNotice,10000,true,true};
    notice.content.actionCount=1;
    __builtin_memcpy(notice.content.app,"Remote debugging",17);
    __builtin_memcpy(notice.content.title,"Mission Control connected",26);
    __builtin_memcpy(notice.content.actions[0],"Disconnect",11);
    uint8_t digest[32];
    BrookUpdateHash(operatorKey,sizeof(operatorKey),digest);
    // The toast has one text line; the tray provides the full fingerprint.
    auto* body=notice.content.body;
    constexpr char digits[]="0123456789abcdef";
    __builtin_memcpy(body,"Operator ",9);
    for(unsigned i=0;i<6;++i) {
        body[9+2*i]=digits[digest[i]>>4];
        body[10+2*i]=digits[digest[i]&15];
    }
    __builtin_memcpy(body+21," at ",4);
    RtcFormatTime(body+25,RtcNow(),true);
    __atomic_store_n(&noticeGeneration,generation,__ATOMIC_RELEASE);
    (void)SystemNoticePublish(notice);
    CompositorMarkDirty();
    CompositorWake();
}

void RtxPairingReportDisconnection()
{
    __atomic_store_n(&noticeGeneration,uint64_t{0},__ATOMIC_RELEASE);
    (void)SystemNoticeResolve(PairedConnectionNotice);
    CompositorMarkDirty();
    CompositorWake();
}

// Fail-closed defaults until the worker service owner (WP3) provides the
// locked implementations. Without them the code stage never attaches: the
// session times out after consent and capture reopens.
__attribute__((weak)) bool RtxPairingWorkerCodeIdentity(const RtxPairingWorkerService&, uint64_t, uint64_t,
                                                        uint64_t, uint64_t, RtxPairingPaintIdentity& identity)
{
    identity = {};
    return false;
}

__attribute__((weak)) bool RtxPairingWorkerServiceDrained(const RtxPairingWorkerService& service, uint64_t,
                                                          uint64_t)
{
    return service.ipc && service.ipc->Drained();
}

RtxPairingRuntime* RtxPairingRuntimeCreate(RtxPairingCaptureFence& capture, RtxNeutralRefresh& neutral,
                                           const RtxPairingRuntimePort& port)
{
    if (g_runtime) return g_runtime;
    // Kernel code has no hosted static-initialization guard and the
    // protected rasters must never be destroyed, so both live in static
    // storage constructed once by the compositor thread.
    alignas(KernelWorker) static unsigned char workerStorage[sizeof(KernelWorker)];
    alignas(RtxPairingRuntime) static unsigned char runtimeStorage[sizeof(RtxPairingRuntime)];
    auto* worker = new (workerStorage, RuntimePlace{}) KernelWorker();
    auto* runtime = new (runtimeStorage, RuntimePlace{}) RtxPairingRuntime(capture, neutral, port, WorkerOps(*worker));
    worker->service.ipc = &worker->ipc;
    worker->service.worker = &worker->attachment;
    // CompositorApproveRtxPairingWorker accepts only the bound desktop.
    worker->service.context = &runtime->Desktop();
    worker->service.read = ReadProof;
    worker->service.endpoint = Endpoint;
    worker->service.approve = CompositorApproveRtxPairingWorker;
    g_worker = worker;
    __atomic_store_n(&g_runtime, runtime, __ATOMIC_RELEASE);
    return runtime;
}

void RtxPairingRuntimeServiceMaintenance()
{
    auto* runtime=__atomic_load_n(&g_runtime,__ATOMIC_ACQUIRE);
    if(!runtime)return;
    auto& w=*g_worker;
    if(w.maintenance) {
        bool disabled=false;
        if(!RtxPairingCollectWorkerExit(w.service,Incarnation(w),ServiceGeneration(w),&disabled))return;
        if(w.maintenance==BROOK_PAIR_PURPOSE_DISABLE) {
            __atomic_store_n(&w.disableStatus,uint8_t(disabled?0:BROOK_DEBUG_PAIRING_DISABLE_FAILED),
                             __ATOMIC_RELEASE);
            if(!disabled)KLog("RTX_PAIRING disable_tombstone_failed");
        }
        PipeReleaseEnd(w.attachment.actions,true);
        w.attachment={};
        __atomic_store_n(&w.maintenance,uint8_t{0},__ATOMIC_RELEASE);
    }
    if(w.attachment.actions || runtime->Busy())return;
    constexpr uint64_t RetryMs=1000;
    const auto now=ApicTickCount();
    if(now<w.nextMaintenanceAttempt || !UsbSystemPairingBackingAvailable())return;
    const bool disable=__atomic_load_n(&w.disableRequested,__ATOMIC_ACQUIRE);
    if(!disable && w.checkedBoot)return;
    const auto purpose=disable?BROOK_PAIR_PURPOSE_DISABLE:BROOK_PAIR_PURPOSE_BOOT;
    __atomic_store_n(&w.maintenance,uint8_t(purpose),__ATOMIC_RELEASE);
    const int result=RtxPairingStartWorker(w.attachment,ReadProof,nullptr,
                                          RtxPairingWorkerServicePublication(w.service));
    if(result) {
        __atomic_store_n(&w.maintenance,uint8_t{0},__ATOMIC_RELEASE);
        w.nextMaintenanceAttempt=now+RetryMs;
        if(result!=-19)KLog("RTX_PAIRING maintenance_start purpose=%u error=%d",unsigned(purpose),result);
        return;
    }
    // Disable also suppresses any subsequent boot restore.
    w.checkedBoot=true;
    if(disable)__atomic_store_n(&w.disableRequested,uint8_t{0},__ATOMIC_RELEASE);
}

void RtxPairingRuntimeAbortIfDisabling(RtxPairingRuntime& runtime)
{
    if(__atomic_load_n(&g_worker->disableStatus,__ATOMIC_ACQUIRE)&BROOK_DEBUG_PAIRING_DISABLE_PENDING)
        runtime.AbortForDisable();
}

bool RtxPairingRuntimePaintConsent(RtxPairingRaster& raster)
{
    const auto style = PanelStyle();
    return RtxPairingPaintConsent(raster, style);
}

int RtxPairingRuntimeOpen(const BrookDebugPairingUiRequest& request)
{
    auto* runtime = __atomic_load_n(&g_runtime, __ATOMIC_ACQUIRE);
    if (!runtime) return -19;
    if (request.version != BROOK_DEBUG_PAIRING_UI_VERSION || request.reserved || request.operator_index)
        return -22;
    if (SessionLocked() || !WmIsActive()) return -13;
    RtxPairingRequest kind = RtxPairingRequest::None;
    switch (request.action) {
    case BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR:
        if(DebugBridgeV3PairedPolicyActive() ||
           (__atomic_load_n(&g_worker->disableStatus,__ATOMIC_ACQUIRE)&BROOK_DEBUG_PAIRING_DISABLE_PENDING))
            return -16;
        kind=RtxPairingRequest::Pair;
        break;
    case BROOK_DEBUG_PAIRING_DISABLE:
    case BROOK_DEBUG_PAIRING_REMOVE: {
        const auto current=RtxPairingRuntimeStatus();
        if(request.generation && request.generation!=current.generation)return -116;
        __atomic_store_n(&g_worker->disableStatus,uint8_t(BROOK_DEBUG_PAIRING_DISABLE_PENDING),
                          __ATOMIC_RELEASE);
        DebugBridgeV3RevokeLocalPairing();
        __atomic_store_n(&g_worker->disableRequested,uint8_t{1},__ATOMIC_RELEASE);
        CompositorWake();
        return 0;
    }
    default: return -22;
    }
    const int queued = runtime->Queue(kind, ApicTickCount());
    if (!queued) {
        CompositorMarkDirty();
        CompositorWake();
    }
    return queued;
}

BrookDebugPairingUiStatus RtxPairingRuntimeStatus()
{
    BrookDebugPairingUiStatus out{};
    out.version = BROOK_DEBUG_PAIRING_UI_VERSION;
    auto* runtime = __atomic_load_n(&g_runtime, __ATOMIC_ACQUIRE);
    if (!runtime) {
        out.state = BROOK_DEBUG_PAIRING_UNAVAILABLE;
        return out;
    }
    if(DebugBridgeV3ReadPairedStatus(out))return out;
    out.flags=__atomic_load_n(&g_worker->disableStatus,__ATOMIC_ACQUIRE);
    const auto proof = runtime->Proof();
    out.generation = proof.serviceGeneration;
    out.state = proof.serviceGeneration ? BROOK_DEBUG_PAIRING_READY : BROOK_DEBUG_PAIRING_OFF;
    return out;
}

} // namespace brook
