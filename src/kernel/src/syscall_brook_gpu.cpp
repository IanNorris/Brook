// syscall_brook_gpu.cpp -- Brook GPU syscalls: output buffers, handoff control, window validation, per-process virgl.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "kprintf.h"
#include "klog.h"
#include "glass_cpu_policy.h"
#include "apic.h"
#include "desktop_identity.h"

#include "syscall.h"
#include "gpu_output_abi.h"
#include "gpu_buffer_abi.h"
#include "gpu_window_source_abi.h"
#include "desktop_layers_export.h"
#include "desktop_capture_access.h"
#include "fs_context.h"
#include "mount_namespace.h"
#include "process_fs.h"
#include "vfs.h"
#include "nv_disp_live.h"
#include "nv_glass_vblank_control.h"
#include "bridge_reply.h"
#include "tsc_clock.h"
#include "net.h"
#include "boot_features.h"
#include "nv_glass_layout.h"
#include "intel_bdw_buffer.h"
#include "intel_bdw_scanout.h"
#include "intel_bdw_scanout_target.h"
#include "intel_bdw_refusal.h"
#include "compositor.h"
#include "desktop_present_policy.h"
#include "ahci_readonly.h"
#include "audio.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_unix_socket.h"
#include "syscall_drm.h"
#include "sync_file.h"
#include "syscall_handlers.h"
#include "pipe.h"
#include "process_user_namespace.h"

namespace brook {

static uint64_t g_gpuBootProviderIncarnation;

bool GpuWindowPinBootProvider(uint64_t incarnation) {
    uint64_t empty = 0;
    return incarnation && __atomic_compare_exchange_n(&g_gpuBootProviderIncarnation, &empty, incarnation,
                                                      false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

void GpuWindowRevokeBootProvider(uint64_t incarnation) {
    if (incarnation)
        (void)__atomic_compare_exchange_n(&g_gpuBootProviderIncarnation, &incarnation, 0,
                                          false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static_assert(BROOK_SYS_GPU_OUTPUT_ALLOC!=BROOK_SYS_WM_APPEARANCE &&
              BROOK_SYS_GPU_OUTPUT_ALLOC!=BROOK_SYS_WM_TASKBAR_METRICS &&
              BROOK_SYS_GPU_OUTPUT_ALLOC!=BROOK_SYS_AUDIO_CONTROL &&
              BROOK_SYS_GPU_OUTPUT_ALLOC!=BROOK_SYS_DEBUG_FRAME &&
              BROOK_SYS_GPU_OUTPUT_ALLOC!=BROOK_SYS_AHCI_EXPORT,
              "GPU output syscall must not overlap existing Brook extensions");
int64_t sys_brook_gpu_output_alloc(uint64_t bytes,uint64_t flags,uint64_t a,uint64_t b,uint64_t c,uint64_t d)
{
#if defined(BROOK_BDW_OFFSCREEN_RENDERER) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc || !proc->fds)return -ESRCH;
    KernelOperationGuard operation(proc);
    if(!bytes || bytes>BROOK_GPU_OUTPUT_MAX_BYTES || flags || a || b || c || d)return -EINVAL;
    if(!brook::BdwRenderExperimentEnabled())return -ENODEV;
    auto* buffer=brook::BdwGpuBufferCreateHandoff(bytes);if(!buffer)return -ENOMEM;
    brook::BdwGpuBufferRecordCreator(buffer,proc->tgid?proc->tgid:proc->pid,
        proc->isThread?proc->leaderIncarnation:proc->incarnation);
    FdEntry owned{};owned.type=FdType::IntelPrime;owned.handle=buffer;owned.fdFlags=1;
    brook::BdwGpuBufferTrackUserRef(buffer,brook::BdwBufferUserRef::Prime,true);
    const int fd=FdPublishNew(proc,owned,0);
    if(fd<0){brook::BdwGpuBufferTrackUserRef(buffer,brook::BdwBufferUserRef::Prime,false);brook::BdwGpuBufferUnref(buffer);}
    return fd;
#else
    (void)bytes;(void)flags;(void)a;(void)b;(void)c;(void)d;return -ENODEV;
#endif
}

static_assert(BROOK_SYS_GPU_BUFFER_TRY_CPU_READ==0xB1B && BROOK_SYS_GPU_BUFFER_TRY_CPU_READ!=BROOK_SYS_DESKTOP_OVERLAY,
              "GPU shared-buffer syscall must be distinct");
int64_t sys_brook_gpu_buffer_try_cpu_read(uint64_t fd,uint64_t flags,uint64_t a,uint64_t b,uint64_t c,uint64_t d)
{
#if defined(BROOK_BDW_OFFSCREEN_RENDERER) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc || !proc->fds)return -ESRCH;
    KernelOperationGuard operation(proc);
    if(flags || a || b || c || d)return -EINVAL;
    if(fd>=MAX_FDS)return -EBADF;
    FdRef ref(proc,static_cast<int>(fd));if(!ref)return -EBADF;
    auto* entry=ref.get();
    if(entry->type!=FdType::IntelPrime || !entry->handle)return -95; // ENOTSUP
    auto* buffer=static_cast<brook::BdwGpuBuffer*>(entry->handle);
    if(!brook::BdwGpuBufferAllowsUserMapping(buffer))return -13; // EACCES
    const auto result=brook::BdwGpuBufferTryCpuTransition(buffer);
    if(result==brook::BdwCpuTransitionResult::Ready)return 0;
    return result==brook::BdwCpuTransitionResult::Busy?-EAGAIN:-EIO;
#else
    (void)fd;(void)flags;(void)a;(void)b;(void)c;(void)d;return -ENODEV;
#endif
}

int64_t sys_brook_gpu_buffer_snapshot_fence(uint64_t fd,uint64_t flags,uint64_t a,uint64_t b,uint64_t c,uint64_t d)
{
#if defined(BROOK_BDW_OFFSCREEN_RENDERER) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc || !proc->fds)return -ESRCH;
    KernelOperationGuard operation(proc);
    if(flags || a || b || c || d)return -EINVAL;
    if(fd>=MAX_FDS)return -EBADF;
    FdRef ref(proc,static_cast<int>(fd));if(!ref)return -EBADF;
    auto* entry=ref.get();if(entry->type!=FdType::IntelPrime || !entry->handle)return -95;
    auto* buffer=static_cast<brook::BdwGpuBuffer*>(entry->handle);
    if(!brook::BdwGpuBufferAllowsUserMapping(buffer))return -13;
    brook::BdwFence* fence=nullptr;
    const auto result=brook::BdwAcquireApplicationBufferFence(buffer,&fence);if(result)return result;
    const int published=CreateIntelSyncFile(proc,fence);brook::BdwFenceUnref(fence);
    if(published<0)return published;
    SyncFilePublicationPin pin(proc,published);return published;
#else
    (void)fd;(void)flags;(void)a;(void)b;(void)c;(void)d;return -ENODEV;
#endif
}

static_assert(BROOK_SYS_GPU_HANDOFF_CTL!=BROOK_SYS_GPU_OUTPUT_ALLOC && BROOK_SYS_GPU_HANDOFF_CTL==0xB18,
              "GPU handoff syscall must be distinct");
static int64_t ValidateGpuWindowProvider(Process* proc,uint64_t fdValue,uint64_t window,uint64_t incarnation)
{
    if(fdValue>=MAX_FDS || !window || window>WM_MAX_WINDOWS || !incarnation)return -EINVAL;
    FdRef descriptor(proc,static_cast<int>(fdValue));auto* entry=descriptor.get();
    if(!entry || entry->type!=FdType::UnixSocket || !entry->handle)return -EBADF;
    auto* socket=static_cast<UnixSocketData*>(entry->handle);
    UnixCredentials peer{};uint64_t peerIncarnation=0;
    SpinLockAcquire(&g_unixRegistryLock);
    const bool accepted=socket->state==UnixSocketData::State::Connected && socket->acceptedEndpoint && socket->socketType==5;
    if(accepted){peer=socket->peerCredentials.raw;peerIncarnation=socket->peerIncarnation;}
    SpinLockRelease(&g_unixRegistryLock);
    if(!accepted || peer.pid<=0 || !peerIncarnation)return -EPERM;
    return brook::WmGpuSourceProviderMatches(static_cast<uint32_t>(window),incarnation,
                                             static_cast<uint32_t>(peer.pid),peerIncarnation)?0:-EPERM;
}

#if (defined(BROOK_BDW_OFFSCREEN_RENDERER) || defined(BROOK_NV_DISPLAY)) && !defined(BROOK_HOST_TEST)
static bool DesktopBootGpuServiceAuthorized(Process* proc, bool bootExecutable)
{
    const bool service = proc->lifecycleRole == ProcessLifecycleRole::Service;
    const bool originalNamespace = !proc->userNamespace &&
        __atomic_load_n(&proc->mountNamespaceMember, __ATOMIC_ACQUIRE) == VfsMountNamespaceInitial();
    if (!DesktopLayerContentAllowed(service, originalNamespace, bootExecutable, true)) return false;
    auto* fs = ProcessFsAcquire(proc);
    const bool globalRoot = fs && FsContextHasNamespaceRoot(fs);
    if (fs) FsContextRelease(fs);
    return globalRoot;
}

bool DesktopBootRendererAuthorized(Process* proc)
{
    return DesktopBootGpuServiceAuthorized(proc, !strcmp(proc->exePath, "/boot/VKRENDER.ELF") ||
                                                !strcmp(proc->exePath, "/BOOT/VKRENDER.ELF"));
}
#endif

#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static uint64_t g_nvRendererOwner;
static uint64_t g_nvRendererAttachedTick, g_nvRendererDetachedTick;
static bool g_nvRendererEverAttached;
static SpinLock g_vblankClockLock;
static NvGlassVblankControl g_vblankClock;
constexpr char kVblankClockFlag[] = "nv-glass-vblank-clock";

bool DesktopVblankPinBootConsumer(uint64_t incarnation)
{
    SpinLockAcquire(&g_vblankClockLock);
    const bool pinned = g_vblankClock.Pin(incarnation);
    SpinLockRelease(&g_vblankClockLock);
    return pinned;
}

void DesktopVblankRevokeBootConsumer(uint64_t incarnation)
{
    SpinLockAcquire(&g_vblankClockLock);
    g_vblankClock.Revoke(incarnation);
    SpinLockRelease(&g_vblankClockLock);
}

static bool VblankClockSupported()
{
    return NvDispGlassBootEnabled() && !NvDispRmBoot();
}

bool DesktopVblankClockCommand(const char* command)
{
    constexpr char verb[] = "vblank-clock";
    const unsigned len = sizeof(verb) - 1;
    if (strncmp(command, verb, len) || (command[len] && command[len] != ' ')) return false;
    command += len;
    while (*command == ' ') ++command;
    const bool on = !strcmp(command, "on");
    const bool off = !strcmp(command, "off");
    if (*command && !on && !off && strcmp(command, "status")) {
        DebugChannelSend("{\"error\":\"expected vblank-clock on|off|status\"}\n");
        return true;
    }

    const bool supported = VblankClockSupported();
    const auto boot = BootFeatureOverride(kVblankClockFlag, features::Platform::Nvidia);
    const bool bootOn = features::Matches(boot, "on");
    SpinLockAcquire(&g_vblankClockLock);
    const uint64_t display = CompositorPublishedDisplayGeneration();
    if (supported && (on || off)) g_vblankClock.Set(on, bootOn);
    const auto clock = g_vblankClock;
    SpinLockRelease(&g_vblankClockLock);
    const uint64_t nowUs = ElapsedClockNs() / 1000;
    const bool ack = clock.acknowledged && clock.Current(clock.accepted, clock.consumer, display) &&
                     (clock.accepted.state == BROOK_GPU_NV_VBLANK_CLOCK_OFF || clock.Fresh(nowUs));
    BridgeReplyBuffer<DebugChannelSend> reply;
    reply.text("{");
    reply.field("supported", supported);
    reply.text(",");
    reply.field("requested", clock.Requested(bootOn));
    reply.text(",");
    reply.field("transient", clock.overridden);
    reply.text(",");
    reply.field("epoch", clock.epoch);
    reply.text(",");
    reply.field("consumer", clock.consumer);
    reply.text(",");
    reply.field("provider", clock.provider);
    reply.text(",");
    reply.field("display", display);
    reply.text(",\"status\":");
    reply.quoted(!supported ? "unsupported" : !ack ? "pending" :
                 clock.accepted.state == BROOK_GPU_NV_VBLANK_CLOCK_OFF ? "off" : "on");
    reply.text("}\n");
    reply.send();
    return true;
}

static int64_t NvVblankClockCtl(uint64_t arg, bool ack)
{
    if (!VblankClockSupported()) return -ENODEV;
    auto* proc = ProcessCurrent();
    if (!proc || !proc->fds) return -ESRCH;
    KernelOperationGuard operation(proc);
    const bool bootWayland = !proc->isThread &&
        (!strcmp(proc->exePath, "/boot/bin/WAYLANDD") || !strcmp(proc->exePath, "/BOOT/BIN/WAYLANDD"));
    if (!DesktopBootGpuServiceAuthorized(proc, bootWayland)) return -EPERM;
    const uint64_t owner = proc->incarnation;
    const auto boot = BootFeatureOverride(kVblankClockFlag, features::Platform::Nvidia);
    const bool bootOn = features::Matches(boot, "on");
    BrookGpuNvVblankClock clock{};
    if (ack && !CopyFromUser(&clock, arg, sizeof(clock))) return -EFAULT;

    const uint64_t nowUs = ack ? ElapsedClockNs() / 1000 : 0;
    SpinLockAcquire(&g_vblankClockLock);
    const uint64_t display = CompositorPublishedDisplayGeneration();
    if (!owner || g_vblankClock.consumer != owner) {
        SpinLockRelease(&g_vblankClockLock);
        return -EPERM;
    }
    if (ack) {
        const bool accepted = g_vblankClock.Acknowledge(clock, owner, display, bootOn, nowUs);
        const bool applyBoot = accepted && !g_vblankClock.overridden;
        SpinLockRelease(&g_vblankClockLock);
        if (applyBoot && (bootOn || boot.data)) BootFeatureApplied(kVblankClockFlag);
        return accepted ? 0 : -116; // ESTALE
    }
    clock.epoch = g_vblankClock.epoch;
    clock.provider = g_vblankClock.provider;
    clock.display = display;
    const bool requested = g_vblankClock.Requested(bootOn);
    SpinLockRelease(&g_vblankClockLock);

    clock.state = BROOK_GPU_NV_VBLANK_CLOCK_OFF;
    if (requested) {
        clock.state = BROOK_GPU_NV_VBLANK_CLOCK_WAITING;
        if (clock.provider && clock.display) {
            const int64_t sample = NvGlassVblankPhase(clock.phase, &clock);
            if (!sample) clock.state = BROOK_GPU_NV_VBLANK_CLOCK_READY;
            else if (sample == -EAGAIN) clock.state = BROOK_GPU_NV_VBLANK_CLOCK_BUSY;
        }
    } else {
        // A busy renderer cannot delay the consumer's transition to free-run.
        (void)NvGlassVblankPhase(clock.phase, &clock);
    }
    const bool copied = CopyToUser(arg, &clock, sizeof(clock));
    SpinLockAcquire(&g_vblankClockLock);
    const bool current = g_vblankClock.Current(clock, owner, CompositorPublishedDisplayGeneration());
    if (current) g_vblankClock.Offer(clock, copied);
    SpinLockRelease(&g_vblankClockLock);
    if (!copied) return -EFAULT;
    return current ? 0 : -EAGAIN;
}

DesktopNvRendererHistory DesktopNvRendererState()
{
    return {__atomic_load_n(&g_nvRendererOwner, __ATOMIC_ACQUIRE) != 0,
            __atomic_load_n(&g_nvRendererEverAttached, __ATOMIC_ACQUIRE),
            __atomic_load_n(&g_nvRendererAttachedTick, __ATOMIC_ACQUIRE),
            __atomic_load_n(&g_nvRendererDetachedTick, __ATOMIC_ACQUIRE)};
}
uint64_t DesktopNvRendererCurrentOwner()
{
    return __atomic_load_n(&g_nvRendererOwner, __ATOMIC_ACQUIRE);
}
bool DesktopNvRendererOwnedBy(uint64_t owner)
{
    return owner && DesktopNvRendererCurrentOwner()==owner;
}

void DesktopNvRendererRevoke(uint64_t owner)
{
    if (DesktopNvRendererOwnedBy(owner)) {
        const uint64_t departing = owner;
        SpinLockAcquire(&g_vblankClockLock);
        const bool released = __atomic_compare_exchange_n(&g_nvRendererOwner, &owner, 0, false,
                                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (released) g_vblankClock.Provider(false);
        SpinLockRelease(&g_vblankClockLock);
        if (released) {
            // The CPU path may present for a bounded recovery window (glass_cpu_policy.h).
            __atomic_store_n(&g_nvRendererDetachedTick, ApicTickCount(), __ATOMIC_RELEASE);
            KLog("glass: renderer detached; CPU presenter recovery window %u ms",unsigned(kGlassRecoveryMs));
#if defined(BROOK_RTX_PAIRING_RUNTIME)
            // Renderer-loss recovery (WP2): protected pairing slots stay off
            // limits to the CPU presenter until clean retirement.
            if (!CompositorRtxPairingRendererRevoked(departing))
#endif
            NvDispSetCpuScanoutBlocked(false);
            CompositorReleasePresentLease(departing);
        }
    }
}

static int64_t NvRendererHandoff(uint64_t op,uint64_t arg,uint64_t policySerial)
{
    auto* proc = ProcessCurrent();
    if (!proc || !proc->fds) return -ESRCH;
    KernelOperationGuard operation(proc);
    if (!DesktopBootRendererAuthorized(proc)) return -EPERM;
    const uint64_t owner = proc->leaderIncarnation ? proc->leaderIncarnation : proc->incarnation;
    if (op == BROOK_GPU_HANDOFF_NV_ATTACH) {
        if (arg || !owner) return -EINVAL;
        if (!NvDispGlassBootEnabled()) return -ENODEV;
        // RM display boot: no NV presenter this boot. ENODEV is the renderer's permanent
        // "unsupported" answer (desktop_renderer.c NV attach), so its supervisor falls back once.
        if (NvDispRmBoot()) return -ENODEV;
        if (!CompositorNvGlassAttachReady()) return -EAGAIN;
        uint64_t empty = 0;
        SpinLockAcquire(&g_vblankClockLock);
        const bool claimed = __atomic_compare_exchange_n(&g_nvRendererOwner, &empty, owner, false,
                                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (claimed) g_vblankClock.Provider(true);
        SpinLockRelease(&g_vblankClockLock);
        if (!claimed && empty != owner) {
            NvGlassLogRefusal(NvGlassRefusal::Owner,NvGlassStage::Attach,-16,NvGlassHeads);
            return -16;
        }
        if (!empty) {   // a new attachment (not a repeat by the same owner)
            __atomic_store_n(&g_nvRendererAttachedTick, ApicTickCount(), __ATOMIC_RELEASE);
            const bool again = __atomic_exchange_n(&g_nvRendererEverAttached, true, __ATOMIC_ACQ_REL);
            KLog("glass: renderer attached%s; the CPU presenter no longer writes scanout", again ? " again" : "");
            NvDispSetCpuScanoutBlocked(true);
        }
        return 0;
    }
    if (!DesktopNvRendererOwnedBy(owner)) return -EPERM;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(op==BROOK_GPU_HANDOFF_NV_NEUTRAL_QUERY) {
        // Renderer-loss recovery (WP2): a boot renderer that speaks the
        // neutral protocol may take over an orphaned panel's cleanup only.
        (void)CompositorAdoptNvPairingCleanup(owner,DesktopBootRendererAuthorized(proc));
        BrookGpuNvNeutralQuery query{};
        const int result=CompositorReadNvNeutral(owner,query.display,query.generation);
        if(result<0)return result;
        return CopyToUser(arg,&query,sizeof(query))?result:-EFAULT;
    }
    if(op==BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME) {
        BrookGpuNvNeutralFrame echo{};
        if(!CopyFromUser(&echo,arg,sizeof(echo)))return -EFAULT;
        const auto& frame=echo.frame;
        if(!echo.generation || !BrookGpuNvGlassFrameFits(frame.width,frame.height) ||
           frame.stride!=frame.width*4u || frame.fd<0 || uint32_t(frame.fd)>=MAX_FDS)return -EINVAL;
        FdRef source(proc,frame.fd);
        if(!source || source->type!=FdType::NvPrime || !source->handle)return -EBADF;
        return CompositorPresentNvGlass(owner,frame.display,source->handle,frame.width,frame.height,
            frame.stride,0,0,nullptr,NvGlassAnyOutput,0,0,0,false,0,nullptr,NvGlassAnyOutput,0,echo.generation);
    }
#endif
    if (op==BROOK_GPU_HANDOFF_NV_GLASS_POLICY) {
        BrookGpuGlassPolicy policy{};
        if(!CopyFromUser(&policy,arg,sizeof(policy)))return -EFAULT;
        if(policy.version!=BROOK_GPU_GLASS_POLICY_VERSION || (policy.configured&~BROOK_GPU_GLASS_POLICY_MASK))
            return -EINVAL;
        const int result=CompositorNvGlassPolicy(NvGlassPolicyAction::Negotiate,owner,0,false,policy);
        if(result)return result;
        return CopyToUser(arg,&policy,sizeof(policy))?0:-EFAULT;
    }
    if (op==BROOK_GPU_HANDOFF_NV_GLASS_LATCH_ACK) {
        BrookGpuGlassLatchAck ack{};
        if(!CopyFromUser(&ack,arg,sizeof(ack)))return -EFAULT;
        if(!ack.revision || ack.enabled>1 || ack.reserved)return -EINVAL;
        return CompositorNvGlassLatchAck(owner,ack);
    }
    if (op == BROOK_GPU_HANDOFF_NV_FLIP_LOG) {
        BrookGpuNvFlipLog log{};
        if (!CopyFromUser(&log, arg, sizeof(log))) return -EFAULT;
        const int64_t r = NvGlassFlipLog(log);
        if (r) return r;
        return CopyToUser(arg, &log, sizeof(log)) ? 0 : -EFAULT;
    }
    if (op == BROOK_GPU_HANDOFF_NV_DETACH) {
        if (arg) return -EINVAL;
        DesktopNvRendererRevoke(owner);
        return 0;
    }
    if (op == BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP && arg != BROOK_GPU_NV_REGIONAL_CAP_RECTS) {
        if (arg) return -EINVAL;
        constexpr char flag[] = "nv-glass-regional-draw";
        const auto request = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (request.data) BootFeatureApplied(flag);
        return features::Matches(request, "on") ? 1 : 0;
    }
    if (op == BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP && arg == BROOK_GPU_NV_REGIONAL_CAP_RECTS) {
        return features::Matches(BootFeatureOverride("nv-glass-regional-draw", features::Platform::Nvidia), "on") ? 1 : 0;
    }
    if (op == BROOK_GPU_HANDOFF_NV_DIRECT_CAP || op == BROOK_GPU_HANDOFF_NV_DIRECT_STATUS ||
        op == BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT || op == BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING ||
        op == BROOK_GPU_HANDOFF_NV_DIRECT_POLICY) {
        constexpr char flag[]="nv-glass-direct-scanout";
        const auto request=BootFeatureOverride(flag,features::Platform::Nvidia);
        const bool enabled=features::Matches(request,"on");
        if (op==BROOK_GPU_HANDOFF_NV_DIRECT_CAP) {
            if (arg) return -EINVAL;
            const bool available=enabled && NvGlassDirectAvailable();
            if (request.data && !enabled) BootFeatureApplied(flag);
            return available ? 1 : 0;
        }
        if (op==BROOK_GPU_HANDOFF_NV_DIRECT_POLICY) {
            BrookGpuNvDirectPolicy status{};
            const int64_t result=CompositorNvDirectPolicy(-1,owner,status);
            if(result)return result;
            if(!CopyToUser(arg,&status,sizeof(status)))return -EFAULT;
            if(request.data && status.phase==BROOK_GPU_NV_DIRECT_ON)BootFeatureApplied(flag);
            return 0;
        }
        if (op==BROOK_GPU_HANDOFF_NV_DIRECT_STATUS) {
            BrookGpuNvDirectStatus status{};
            const int64_t result=NvGlassDirectStatus(owner,status);
            if (result) return result;
            return CopyToUser(arg,&status,sizeof(status)) ? 0 : -EFAULT;
        }
        if (!enabled) return -ENODEV;
        if (op==BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING) {
            BrookGpuNvDirectSibling wire{};
            if (!CopyFromUser(&wire,arg,sizeof(wire))) return -EFAULT;
            const auto& r=wire.regions;
            if (wire.output>=OutputMax || !wire.window || !wire.incarnation || !wire.offer || r.reserved ||
                r.frame.fd<0 || uint32_t(r.frame.fd)>=MAX_FDS || !r.serial || r.base>=r.serial ||
                !BrookGpuNvGlassFrameFits(r.frame.width,r.frame.height)) return -EINVAL;
            NvGlassDamageUpdate damage{};
            damage.owner=owner;damage.display=r.frame.display;damage.serial=r.serial;damage.base=r.base;
            if (!NvGlassDamageFromRects(r.rects,r.count,r.frame.width,r.frame.height,damage)) return -EINVAL;
            FdRef source(proc,r.frame.fd);
            if (!source || source->type!=FdType::NvPrime || !source->handle) return -EBADF;
            const NvGlassClientUpdate client{owner,r.frame.display,wire.offer,0};
            return CompositorPresentNvGlass(owner,r.frame.display,source->handle,r.frame.width,r.frame.height,
                r.frame.stride,wire.window,wire.incarnation,&damage,NvGlassAnyOutput,0,0,0,false,0,&client,wire.output);
        }
        BrookGpuNvDirectPresent wire{};
        if (!CopyFromUser(&wire,arg,sizeof(wire))) return -EFAULT;
        const auto& copy=wire.head.copy;
        if (wire.head.output>=OutputMax || wire.head.reserved || wire.reserved || !wire.offer || !copy.window ||
            !copy.incarnation || copy.primeFd<0 || copy.providerSocket<0 || wire.fenceFd<0 ||
            uint32_t(copy.primeFd)>=MAX_FDS || uint32_t(copy.providerSocket)>=MAX_FDS ||
            uint32_t(wire.fenceFd)>=MAX_FDS) return -EINVAL;
        const int64_t provider=ValidateGpuWindowProvider(proc,copy.providerSocket,copy.window,copy.incarnation);
        if (provider) return provider;
        FdRef source(proc,copy.primeFd);
        FdRef ready(proc,wire.fenceFd);
        if (!source || source->type!=FdType::NvPrime || !source->handle ||
            !ready || ready->type!=FdType::SyncFile || !ready->handle) return -EBADF;
        const auto* fence=static_cast<const SyncFileData*>(ready->handle)->fence;
        const uint32_t state=fence ? GpuFenceState(fence) : 1;
        if (state!=1) return state==2 ? -EINVAL : -EAGAIN;
        const NvGlassClientUpdate client{owner,copy.display,wire.offer,wire.modifier};
        return CompositorPresentNvGlass(owner,copy.display,source->handle,copy.width,copy.height,
            copy.stride,copy.window,copy.incarnation,nullptr,wire.head.output,wire.head.baseline,0,0,false,0,&client);
    }
    if (op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_CAP || op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY ||
        op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY ||
        op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_BLOCK_COPY || op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING) {
        constexpr char flag[] = "nv-glass-fullscreen-copy";
        const auto request = BootFeatureOverride(flag, features::Platform::Nvidia);
        const bool enabled = features::Matches(request, "on");
        // CAP reports only the boot flag: the renderer reads the live light
        // policy every frame from BROOK_DESKTOP_FOCUS_QUERY instead.
        if (op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_CAP) {
            if (arg) return -EINVAL;
            if (request.data) BootFeatureApplied(flag);
            return enabled ? 1 : 0;
        }
        if (!enabled && !DesktopPresentLightEnabled()) return -ENODEV;
        if (op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING) {
            if (!features::Matches(BootFeatureOverride("nv-glass-regional-draw", features::Platform::Nvidia), "on"))
                return -ENODEV;
            BrookGpuNvDirectSibling wire{};
            if (!CopyFromUser(&wire,arg,sizeof(wire))) return -EFAULT;
            const auto& r=wire.regions;
            if (wire.output>=OutputMax || !wire.window || !wire.incarnation || wire.offer || r.reserved ||
                r.frame.fd<0 || uint32_t(r.frame.fd)>=MAX_FDS || !r.serial || r.base>=r.serial ||
                !BrookGpuNvGlassFrameFits(r.frame.width,r.frame.height)) return -EINVAL;
            NvGlassDamageUpdate damage{};
            damage.owner=owner;damage.display=r.frame.display;damage.serial=r.serial;damage.base=r.base;
            if (!NvGlassDamageFromRects(r.rects,r.count,r.frame.width,r.frame.height,damage)) return -EINVAL;
            FdRef source(proc,r.frame.fd);
            if (!source || source->type!=FdType::NvPrime || !source->handle) return -EBADF;
            NvGlassClientUpdate client{owner,r.frame.display,0,0};
            client.fullscreenCopy=true;
            const int64_t result=CompositorPresentNvGlass(owner,r.frame.display,source->handle,r.frame.width,r.frame.height,
                r.frame.stride,wire.window,wire.incarnation,&damage,NvGlassAnyOutput,0,0,0,false,0,&client,wire.output);
            DesktopLightNoteSibling(result);
            return result;
        }
        BrookGpuNvFullscreenCopy copy{};
        uint32_t output=NvGlassAnyOutput;
        uint64_t baseline=0,modifier=0;
        if(op==BROOK_GPU_HANDOFF_NV_FULLSCREEN_BLOCK_COPY){
            BrookGpuNvFullscreenBlockCopy target{};
            if(!CopyFromUser(&target,arg,sizeof(target)))return -EFAULT;
            if(target.head.reserved || target.head.output>=OutputMax || !target.modifier)return -EINVAL;
            copy=target.head.copy;
            output=target.head.output;
            baseline=target.head.baseline;
            modifier=target.modifier;
        } else if(op==BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY){
            BrookGpuNvFullscreenHeadCopy target{};
            if(!CopyFromUser(&target,arg,sizeof(target)))return -EFAULT;
            if(target.reserved || target.output>=OutputMax)return -EINVAL;
            copy=target.copy;
            output=target.output;
            baseline=target.baseline;
        } else if (!CopyFromUser(&copy, arg, sizeof(copy))) return -EFAULT;
        if (!copy.window || !copy.incarnation || copy.primeFd < 0 || copy.providerSocket < 0 ||
            uint32_t(copy.primeFd) >= MAX_FDS || uint32_t(copy.providerSocket) >= MAX_FDS) return -EINVAL;
        const int64_t provider = ValidateGpuWindowProvider(proc, copy.providerSocket, copy.window, copy.incarnation);
        if (provider) return provider;
        FdRef source(proc, copy.primeFd);
        if (!source || source->type != FdType::NvPrime || !source->handle) return -EBADF;
        const uint64_t start = ElapsedClockNs();
        const int64_t result = CompositorPresentNvGlass(owner, copy.display, source->handle, copy.width, copy.height,
                                        copy.stride, copy.window, copy.incarnation, nullptr, output, baseline, modifier);
        DesktopLightNoteCopy(result, ElapsedClockNs() - start);
        return result;
    }
    BrookGpuNvPresent wire{};
    NvGlassDamageUpdate damage{};
    uint64_t policyMarker=0,replacementGeneration=0;
    bool drewBlur=false;
    const bool partial=op==BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL;
    const bool rects=op==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS || partial;
    const bool regional=op==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL || rects;
    if (rects) {
        if (!features::Matches(BootFeatureOverride("nv-glass-regional-draw", features::Platform::Nvidia), "on"))
            return -ENODEV;
        BrookGpuNvRegionalRectsPresent update{};
        if(partial){
            BrookGpuGlassPolicyPartial observed{};
            if(!CopyFromUser(&observed,arg,sizeof(observed)))return -EFAULT;
            if(observed.version!=BROOK_GPU_GLASS_POLICY_PARTIAL_VERSION || !observed.revision ||
               observed.blur>1 || !observed.regions.base)return -EINVAL;
            update=observed.regions;
            policyMarker=observed.revision;
            drewBlur=observed.blur!=0;
        }else if(!CopyFromUser(&update,arg,sizeof(update)))return -EFAULT;
        wire=update.frame;
        if (update.reserved || !BrookGpuNvGlassFrameFits(wire.width,wire.height) ||
            !update.serial || update.base>=update.serial)
            return -EINVAL;
        damage.owner=owner;damage.display=wire.display;damage.serial=update.serial;damage.base=update.base;
        if (!NvGlassDamageFromRects(update.rects,update.count,wire.width,wire.height,damage)) return -EINVAL;
    } else if (regional) {
        if (!features::Matches(BootFeatureOverride("nv-glass-regional-draw", features::Platform::Nvidia), "on"))
            return -ENODEV;
        BrookGpuNvRegionalPresent update{};
        if (!CopyFromUser(&update, arg, sizeof(update))) return -EFAULT;
        wire=update.frame;
        if (!BrookGpuNvGlassFrameFits(wire.width,wire.height) ||
            !update.serial || update.base>=update.serial ||
            !update.width || !update.height ||
            uint64_t(update.x)+update.width>wire.width || uint64_t(update.y)+update.height>wire.height)
            return -EINVAL;
        damage={owner,wire.display,update.serial,update.base,
                {int32_t(update.x),int32_t(update.y),int32_t(update.x+update.width),int32_t(update.y+update.height)}};
    } else if(op==BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME){
        BrookGpuGlassPolicyFrame update{};
        if(!CopyFromUser(&update,arg,sizeof(update)))return -EFAULT;
        wire=update.frame;
        if(!update.revision || update.drewBlur>1 || update.reserved ||
           !BrookGpuNvGlassFrameFits(wire.width,wire.height))return -EINVAL;
        if(policySerial &&
           !features::Matches(BootFeatureOverride("nv-glass-regional-draw",features::Platform::Nvidia),"on"))
            return -EINVAL;
        policyMarker=update.revision;
        drewBlur=update.drewBlur!=0;
    } else if (op==BROOK_GPU_HANDOFF_NV_DIRECT_REPLACEMENT) {
        BrookGpuNvDirectReplacement update{};
        if(!CopyFromUser(&update,arg,sizeof(update)))return -EFAULT;
        wire=update.frame;
        if(!update.generation || !BrookGpuNvGlassFrameFits(wire.width,wire.height))return -EINVAL;
        replacementGeneration=update.generation;
    } else if (!CopyFromUser(&wire, arg, sizeof(wire))) return -EFAULT;
    if (wire.fd < 0 || uint32_t(wire.fd) >= MAX_FDS) return -EBADF;
    FdRef source(proc, wire.fd);
    if (!source || source->type != FdType::NvPrime || !source->handle) return -EBADF;
    return CompositorPresentNvGlass(owner, wire.display, source->handle, wire.width, wire.height,
                                    wire.stride,0,0,regional?&damage:nullptr,NvGlassAnyOutput,0,0,
                                    policyMarker,drewBlur,policySerial,nullptr,NvGlassAnyOutput,replacementGeneration);
}
#else
bool DesktopVblankPinBootConsumer(uint64_t) { return false; }
void DesktopVblankRevokeBootConsumer(uint64_t) {}
bool DesktopVblankClockCommand(const char*) { return false; }
#endif

int64_t sys_brook_gpu_handoff_ctl(uint64_t op,uint64_t arg,uint64_t a,uint64_t b,uint64_t c,uint64_t d)
{
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (op == BROOK_GPU_HANDOFF_NV_REARM_READY) {
        if (arg || a || b || c || d) return -EINVAL;
        auto* proc=ProcessCurrent();
        if (!proc || !proc->fds) return -ESRCH;
        KernelOperationGuard operation(proc);
        const bool supervisor=!strcmp(proc->exePath,"/boot/VKSUP.ELF") ||
                              !strcmp(proc->exePath,"/BOOT/VKSUP.ELF");
        if(!DesktopBootGpuServiceAuthorized(proc,supervisor))return -EPERM;
        if (!NvDispGlassBootEnabled() || NvDispRmBoot()) return -ENODEV;
        return !__atomic_load_n(&g_nvRendererOwner,__ATOMIC_ACQUIRE) && CompositorNvGlassAttachReady();
    }
    if (op == BROOK_GPU_HANDOFF_NV_IMPORT_CACHE)
        return arg || a || b || c || d ? -EINVAL : NvAuxSharedLock()->ImportCacheEnabled();
    if (op == BROOK_GPU_HANDOFF_NV_VBLANK_PHASE) {
        if (a == BROOK_GPU_NV_VBLANK_CLOCK_V1 && b <= BROOK_GPU_NV_VBLANK_CLOCK_ACK && !c && !d)
            return NvVblankClockCtl(arg, b == BROOK_GPU_NV_VBLANK_CLOCK_ACK);
        if (a || b || c || d) return -EINVAL;
        constexpr char flag[] = "nv-glass-vblank-clock";
        const auto request = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (!features::Matches(request, "on")) {
            if (request.data) BootFeatureApplied(flag);
            return -95; // EOPNOTSUPP
        }
        auto* proc = ProcessCurrent();
        if (!proc || !proc->fds) return -ESRCH;
        KernelOperationGuard operation(proc);
        const bool bootWayland = !strcmp(proc->exePath, "/boot/bin/WAYLANDD") ||
                                 !strcmp(proc->exePath, "/BOOT/BIN/WAYLANDD");
        if (!DesktopBootGpuServiceAuthorized(proc, bootWayland)) return -EPERM;
        const uint64_t renderer = __atomic_load_n(&g_nvRendererOwner, __ATOMIC_ACQUIRE);
        if (!renderer) return -61; // ENODATA
        BrookGpuNvVblankPhase phase{};
        const int64_t status = NvGlassVblankPhase(phase);
        if (status) return status;
        if (!DesktopNvRendererOwnedBy(renderer)) return -61; // ENODATA
        if (!CopyToUser(arg, &phase, sizeof(phase))) return -EFAULT;
        BootFeatureApplied(flag);
        return 0;
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(op==BROOK_GPU_HANDOFF_NV_NEUTRAL_QUERY || op==BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME)
        return a || b || c || d ? -EINVAL : NvRendererHandoff(op,arg,0);
#endif
    if (op == BROOK_GPU_HANDOFF_NV_ATTACH || op == BROOK_GPU_HANDOFF_NV_PRESENT || op == BROOK_GPU_HANDOFF_NV_DETACH ||
        op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_CAP || op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY ||
        op == BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP || op == BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL ||
        op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY || op == BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS ||
        op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_BLOCK_COPY || op == BROOK_GPU_HANDOFF_NV_DIRECT_CAP ||
        op == BROOK_GPU_HANDOFF_NV_DIRECT_STATUS || op == BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT ||
        op == BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING || op == BROOK_GPU_HANDOFF_NV_DIRECT_POLICY ||
        op == BROOK_GPU_HANDOFF_NV_DIRECT_REPLACEMENT ||
        op == BROOK_GPU_HANDOFF_NV_GLASS_POLICY || op == BROOK_GPU_HANDOFF_NV_GLASS_LATCH_ACK ||
        op == BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME || op == BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL ||
        op == BROOK_GPU_HANDOFF_NV_FLIP_LOG || op == BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING)
        return (a && op!=BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME) || b || c || d ?
            -EINVAL : NvRendererHandoff(op,arg,a);
#endif
#if defined(BROOK_BDW_OFFSCREEN_RENDERER) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc || !proc->fds)return -ESRCH;
    KernelOperationGuard operation(proc);
    if((a && op!=BROOK_GPU_HANDOFF_RESERVE_DEPENDENT) || b || c || d)return -EINVAL;
    const uint64_t owner=proc->leaderIncarnation?proc->leaderIncarnation:proc->incarnation;
    if(op==BROOK_GPU_HANDOFF_PRESENT_CAPS)
        return arg?-EINVAL:(BROOK_GPU_PRESENT_CAP_FRAME|BROOK_GPU_PRESENT_CAP_ASYNC|BROOK_GPU_PRESENT_CAP_DEPENDENT
#if defined(BROOK_BDW_ZERO_COPY_SCANOUT)
            |BROOK_GPU_PRESENT_CAP_SCANOUT
#if defined(BROOK_BDW_SCANOUT_FLIP)
            |BROOK_GPU_PRESENT_CAP_CLIENT_SCANOUT
#endif
#endif
            );
#if defined(BROOK_BDW_ZERO_COPY_SCANOUT)
#if defined(BROOK_BDW_SCANOUT_FLIP)
    if(op==BROOK_GPU_HANDOFF_CLIENT_SCANOUT_PRESENT){
        if(!(DesktopPresentPolicy()&BROOK_DESKTOP_POLICY_DIRECT_ON))return -95;
        BrookGpuClientScanoutPresent wire{};
        if(!CopyFromUser(&wire,arg,sizeof(wire)))return -EFAULT;
        const BdwClientScanoutLayout layout{wire.stride,wire.tiling==1};
        if(wire.version!=BROOK_GPU_CLIENT_SCANOUT_VERSION || wire.reserved || !wire.offer ||
           wire.width!=BdwZeroCopyWidth || wire.height!=BdwZeroCopyHeight ||
           wire.fourcc!=BROOK_GPU_SCANOUT_FOURCC_XRGB8888 || wire.tiling>1 || !layout.Valid())return -EINVAL;
        if(wire.primeFd<0 || uint32_t(wire.primeFd)>=MAX_FDS ||
           wire.providerSocket<0 || uint32_t(wire.providerSocket)>=MAX_FDS)return -EBADF;
        if(!BdwOffscreenRendererOwnedBy(owner))return -EPERM;
        const auto provider=ValidateGpuWindowProvider(proc,wire.providerSocket,wire.window,wire.incarnation);
        if(provider)return provider;
        CapturePrivacy privacy{};
        if(!WmClientScanoutWindowMatches(wire.window,wire.incarnation,wire.width,wire.height,privacy) ||
           !WmTaskbarHidden())return -EPERM;
        FdRef ref(proc,wire.primeFd);
        if(!ref || ref->type!=FdType::IntelPrime || !ref->handle)return -EBADF;
        auto* buffer=static_cast<BdwGpuBuffer*>(ref->handle);
        uint32_t tiling=0,stride=0;
        BdwGpuBufferTiling(buffer,tiling,stride);
        if(tiling!=wire.tiling || (tiling && stride!=wire.stride))return -EINVAL;
        if(!CompositorRefreshClientScanoutLease(owner))return -EAGAIN;
        return BdwClientScanoutPresent(owner,buffer,layout,wire.offer,privacy);
    }
    if(op==BROOK_GPU_HANDOFF_CLIENT_SCANOUT_STATUS){
        BrookGpuClientScanoutStatus status{};
        const auto result=BdwClientScanoutStatus(owner,status);
        return result?result:CopyToUser(arg,&status,sizeof(status))?0:-EFAULT;
    }
    if(op==BROOK_GPU_HANDOFF_CLIENT_SCANOUT_LEAVE)
        return arg?-EINVAL:BdwClientScanoutLeave(owner);
#endif
    if(op==BROOK_GPU_HANDOFF_SCANOUT_REGISTER){
        BrookGpuScanoutImages wire{};
        if(!CopyFromUser(&wire,arg,sizeof(wire)))return -EFAULT;
        if(wire.reserved || !wire.count || wire.count>BROOK_GPU_SCANOUT_MAX_IMAGES)return -EINVAL;
        static_assert(BROOK_GPU_SCANOUT_MAX_IMAGES==brook::BdwZeroCopyMaxImages,"zero-copy image limits must match");
        // Hold a buffer reference (not the fd) across registration.
        brook::BdwGpuBuffer* buffers[BROOK_GPU_SCANOUT_MAX_IMAGES]{};
        auto drop=[&](){for(auto* b:buffers)brook::BdwGpuBufferUnref(b);};
        for(uint32_t i=0;i<wire.count;++i){
            if(wire.fds[i]<0 || uint32_t(wire.fds[i])>=uint32_t(MAX_FDS)){drop();return -EBADF;}
            FdRef ref(proc,wire.fds[i]);
            if(!ref || ref->type!=FdType::IntelPrime || !ref->handle){drop();return -EBADF;}
            buffers[i]=static_cast<brook::BdwGpuBuffer*>(ref->handle);brook::BdwGpuBufferRef(buffers[i]);
        }
        brook::BdwZeroCopyRefusal refusal{};
        const brook::BdwZeroCopyGeometry geometry{wire.width,wire.height,wire.stride,wire.fourcc};
        const int64_t result=brook::BdwZeroCopyRegister(owner,buffers,wire.count,geometry,refusal);
        drop();return result;
    }
    if(op==BROOK_GPU_HANDOFF_SCANOUT_ADOPT){
        if(!UserBufferWritable(arg,sizeof(BrookGpuScanoutImages)))return -EFAULT;
        brook::BdwGpuBuffer* images[BROOK_GPU_SCANOUT_MAX_IMAGES]{};uint32_t count=0;
        const int64_t adopted=brook::BdwZeroCopyAdopt(owner,images,count);
        if(adopted)return adopted==-2?-ENOENT:adopted==-1?-EPERM:adopted;
        BrookGpuScanoutImages wire{count,brook::BdwZeroCopyWidth,brook::BdwZeroCopyHeight,brook::BdwZeroCopyStride,
            BROOK_GPU_SCANOUT_FOURCC_XRGB8888,0,{-1,-1,-1,-1}};
        int64_t result=0;
        for(uint32_t i=0;i<count;++i){
            if(result){brook::BdwGpuBufferUnref(images[i]);continue;}
            FdEntry owned{};owned.type=FdType::IntelPrime;owned.handle=images[i];owned.fdFlags=1;
            brook::BdwGpuBufferTrackUserRef(images[i],brook::BdwBufferUserRef::Prime,true);
            const int fd=FdPublishNew(proc,owned,0);
            if(fd<0){brook::BdwGpuBufferTrackUserRef(images[i],brook::BdwBufferUserRef::Prime,false);brook::BdwGpuBufferUnref(images[i]);result=fd;continue;}
            wire.fds[i]=fd; // the fd table now holds the reference
        }
        if(!result && !CopyToUser(arg,&wire,sizeof(wire)))result=-EFAULT;
        if(result)for(uint32_t i=0;i<count;++i)if(wire.fds[i]>=0)(void)CloseProcessFd(proc,wire.fds[i]);
        return result;
    }
    if(op==BROOK_GPU_HANDOFF_SCANOUT_STATUS){
        brook::BdwZeroCopyStatus s{};brook::BdwZeroCopyReadStatus(s);
        BrookGpuScanoutStatus wire{};
        wire.flags=(s.registered?BROOK_GPU_SCANOUT_REGISTERED:0u)|(s.requested?BROOK_GPU_SCANOUT_REQUESTED:0u)|
            (s.active?BROOK_GPU_SCANOUT_ACTIVE:0u)|(s.disabled?BROOK_GPU_SCANOUT_DISABLED:0u);
        wire.images=s.images;wire.freeMask=s.freeMask;wire.front=s.front;wire.armed=s.armed;wire.queued=s.queued;
        wire.refusal=uint32_t(s.refusal);wire.sequence=s.sequence;wire.presents=s.stats.presents;
        wire.latched=s.stats.latched;wire.missedVblanks=s.stats.missedVblanks;
        if(!UserBufferWritable(arg,sizeof(wire)) || !CopyToUser(arg,&wire,sizeof(wire)))return -EFAULT;
        return 0;
    }
#endif
    if(op==BROOK_GPU_HANDOFF_BUFFER_FAILED){
        if(arg>=MAX_FDS)return -EBADF;
        FdRef ref(proc,static_cast<int>(arg));
        if(!ref || ref->type!=FdType::IntelPrime || !ref->handle)return -EBADF;
        return brook::BdwGpuBufferGpuFailed(static_cast<brook::BdwGpuBuffer*>(ref->handle))?1:0;
    }
    if(op==BROOK_GPU_HANDOFF_PRESENT_RESULT)return brook::BdwOffscreenPresentResult(owner,arg);
    if(op==BROOK_GPU_HANDOFF_PRESENT_FRAME || op==BROOK_GPU_HANDOFF_QUEUE_FRAME){
        BrookGpuPresentFrame wire{};
        if(!CopyFromUser(&wire,arg,sizeof(wire)))return -EFAULT;
        if(op==BROOK_GPU_HANDOFF_QUEUE_FRAME){
            if(wire.reserved)return -EINVAL;
            return brook::BdwQueueOffscreenPresent(owner,wire.ticket,wire.width,wire.height,wire.stride,nullptr,0);
        }
        BrookGpuPresentProbe frame{wire.ticket,0,0,wire.width,wire.height,wire.stride,wire.reserved,{}};
        return brook::BdwOffscreenHandoffPresentProbe(owner,frame,true,false,false);
    }
    if(op==BROOK_GPU_HANDOFF_PRESENT_REGIONS || op==BROOK_GPU_HANDOFF_QUEUE_REGIONS){
        BrookGpuPresentRegions wire{};
        if(!CopyFromUser(&wire,arg,sizeof(wire)))return -EFAULT;
        static_assert(BROOK_GPU_PRESENT_MAX_REGIONS==brook::COMPOSITOR_MAX_REGIONS,"region limits must match");
        if(!wire.ticket || wire.reserved || !wire.count || wire.count>BROOK_GPU_PRESENT_MAX_REGIONS)return -EINVAL;
        brook::CompositorPresentRegion regions[brook::COMPOSITOR_MAX_REGIONS]{};
        for(uint32_t i=0;i<wire.count;++i){const auto& r=wire.regions[i];
            if(r.reserved)return -EINVAL;
            regions[i]={r.x,r.y,r.width,r.height,r.stride,r.offset};
        }
        if(op==BROOK_GPU_HANDOFF_QUEUE_REGIONS)
            return brook::BdwQueueOffscreenPresent(owner,wire.ticket,0,0,0,regions,wire.count);
        return brook::BdwOffscreenHandoffPresentRegions(owner,wire.ticket,regions,wire.count);
    }
    if(op==BROOK_GPU_HANDOFF_PRESENT_PROBE || op==BROOK_GPU_HANDOFF_PRESENT_LEASE){
        BrookGpuPresentProbe probe{};
        if(!CopyFromUser(&probe,arg,sizeof(probe)) || !UserBufferWritable(arg,sizeof(probe)))return -EFAULT;
        const int64_t result=brook::BdwOffscreenHandoffPresentProbe(owner,probe,op==BROOK_GPU_HANDOFF_PRESENT_LEASE);
        if(result)return result;
        return CopyToUser(arg,&probe,sizeof(probe))?0:-EFAULT;
    }
    if(op==BROOK_GPU_HANDOFF_RESERVE || op==BROOK_GPU_HANDOFF_RESERVE_DEPENDENT){
        if(arg>=MAX_FDS)return -EBADF;
        FdRef ref(proc,static_cast<int>(arg));
        if(!ref || ref->type!=FdType::IntelPrime || !ref->handle)return -EBADF;
        const int64_t result=brook::BdwOffscreenHandoffControl(owner,op,arg,static_cast<brook::BdwGpuBuffer*>(ref->handle),a);
        if(result<0 && result!=-116){ // -116 (ESTALE): a dependent baseline moved, the renderer's normal retry
            static uint64_t refusals=0;const char* why=brook::BdwTakeRefusal();
            if(brook::BdwRefusalLogDue(refusals))
                KPrintf("gpu-handoff: reserve refused pid=%u errno=%ld reason=%s count=%lu\n",proc->pid,-result,why?why:"unrecorded",refusals);
        }else (void)brook::BdwTakeRefusal();
        // Reserving proves the renderer alive through a refused-present streak.
        if(result>0)(void)CompositorRenewLiveRendererLease(owner);
        return result;
    }
    const int64_t handoff=brook::BdwOffscreenHandoffControl(owner,op,arg,nullptr);
#if defined(BROOK_GENERIC_DELL_GLASS)
    if(op==BROOK_GPU_HANDOFF_ATTACH || op==BROOK_GPU_HANDOFF_DETACH)
        KLog("glass: renderer handoff %s pid=%u exe=%s result=%ld boot_renderer=%u",
             op==BROOK_GPU_HANDOFF_ATTACH?"attach":"detach",proc->pid,proc->exePath,handoff,
             unsigned(DesktopBootRendererAuthorized(proc)));
#endif
    return handoff;
#else
    (void)op;(void)arg;(void)a;(void)b;(void)c;(void)d;return -ENODEV;
#endif
}

static_assert(BROOK_SYS_DESKTOP_LAYERS!=BROOK_SYS_GPU_HANDOFF_CTL && BROOK_SYS_DESKTOP_LAYERS!=BROOK_SYS_GPU_OUTPUT_ALLOC,
              "desktop layers syscall must be distinct");

int64_t sys_brook_gpu_window_validate(uint64_t fdValue,uint64_t window,uint64_t incarnation,
                                       uint64_t a,uint64_t b,uint64_t c)
{
    auto* proc=ProcessCurrent();if(!proc)return -ESRCH;
    KernelOperationGuard operation(proc);
    if(a || b || c)return -EINVAL;
    return ValidateGpuWindowProvider(proc,fdValue,window,incarnation);
}

int64_t sys_brook_gpu_window_peer_recovery(uint64_t fdValue,uint64_t op,uint64_t bufferFd,
                                            uint64_t a,uint64_t b,uint64_t c)
{
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if(op==BROOK_GPU_WINDOW_PEER_AUTH){
        auto* caller=ProcessCurrent();
        if(!caller || !caller->fds)return -ESRCH;
        KernelOperationGuard operation(caller);
        if(fdValue>=MAX_FDS || bufferFd || a || b || c)return -EINVAL;
        FdRef descriptor(caller,static_cast<int>(fdValue));
        if(!descriptor || descriptor->type!=FdType::UnixSocket || !descriptor->handle)return -EBADF;
        auto* socket=static_cast<UnixSocketData*>(descriptor->handle);
        SpinLockAcquire(&g_unixRegistryLock);
        const bool authenticated=socket->state==UnixSocketData::State::Connected &&
            !socket->acceptedEndpoint && socket->socketType==5 && socket->peerCredentials.raw.pid>0 &&
            DesktopNvRendererOwnedBy(socket->peerIncarnation);
        if(authenticated)socket->gpuPeerAuthorized=true;
        SpinLockRelease(&g_unixRegistryLock);
        if(authenticated)return 0;
    }
#endif
#if defined(BROOK_BDW_OFFSCREEN_RENDERER) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc || !proc->fds)return -ESRCH;
    KernelOperationGuard operation(proc);
    if(fdValue>=MAX_FDS || a || b || c || op>BROOK_GPU_WINDOW_PEER_RESTART ||
       (op!=BROOK_GPU_WINDOW_PEER_DRAIN && bufferFd))return -EINVAL;
    FdRef descriptor(proc,static_cast<int>(fdValue));auto* entry=descriptor.get();
    if(!entry || entry->type!=FdType::UnixSocket || !entry->handle)return -EBADF;
    auto* socket=static_cast<UnixSocketData*>(entry->handle);
    if(op==BROOK_GPU_WINDOW_PEER_RETIRE){
        const uint64_t owner=UnixCurrentIncarnation(proc);
        if(!owner || !brook::BdwOffscreenRendererOwnedBy(owner))return -EPERM;
        SpinLockAcquire(&g_unixRegistryLock);
        const bool accepted=socket->state==UnixSocketData::State::Connected && socket->acceptedEndpoint &&
            socket->socketType==5 && socket->rxPipe && socket->txPipe && socket->peerIncomingFds;
        SpinLockRelease(&g_unixRegistryLock);
        if(!accepted)return -EPERM;
        // FdRef pins both directional queues. Stop additional fd transfers
        // before publishing the exact accepted renderer's retirement.
        UnixShutdownDirection(socket->rxPipe,false);
        UnixShutdownDirection(socket->txPipe,true);
        SpinLockAcquire(&g_unixRegistryLock);
        const auto result=socket->peerIncomingFds->gpuRendererRetirement.Record(owner);
        SpinLockRelease(&g_unixRegistryLock);
        using Retirement=GpuWindowPeerRetirement::Result;
        return result==Retirement::Recorded?0:result==Retirement::RestartClaimed?-16:-EPERM;
    }
    UnixCredentials peer{};uint64_t peerIncarnation=0;bool authorized=false,retired=false;
    SpinLockAcquire(&g_unixRegistryLock);
    const bool connected=socket->state==UnixSocketData::State::Connected && !socket->acceptedEndpoint && socket->socketType==5;
    if(connected){
        peer=socket->peerCredentials.raw;peerIncarnation=socket->peerIncarnation;authorized=socket->gpuPeerAuthorized;
        retired=socket->incomingFds && socket->incomingFds->gpuRendererRetirement.Retired(peerIncarnation);
    }
    SpinLockRelease(&g_unixRegistryLock);
    if(!connected || peer.pid<=0 || peer.pid>65535 || !peerIncarnation)return -EPERM;
    if(op==BROOK_GPU_WINDOW_PEER_AUTH){
        if(!brook::BdwOffscreenRendererOwnedBy(peerIncarnation))return -EPERM;
        SpinLockAcquire(&g_unixRegistryLock);
        const bool same=socket->state==UnixSocketData::State::Connected && socket->peerIncarnation==peerIncarnation && socket->peerCredentials.raw.pid==peer.pid;
        if(same)socket->gpuPeerAuthorized=true;
        SpinLockRelease(&g_unixRegistryLock);return same?0:-116; // ESTALE
    }
    if(!authorized)return -EPERM;
    if(op==BROOK_GPU_WINDOW_PEER_RESTART){
        const auto ids = ProcessReadIds(proc, false);
        const uint64_t caller = UnixCurrentIncarnation(proc);
        const uint64_t bootProvider = __atomic_load_n(&g_gpuBootProviderIncarnation, __ATOMIC_ACQUIRE);
        const bool desktop = ids.real == DesktopUid && ids.effective == DesktopUid && ids.saved == DesktopUid &&
            !proc->userNamespace;
        const bool admin = ids.effective == 0 && ProcessCapable(proc, nullptr, CapSysAdmin);
        if (!GpuWindowRestartProvider(caller, socket->connectingIncarnation, bootProvider, desktop, admin))
            return -EPERM;
        if(!socket->rxPipe || !socket->txPipe ||
           !__atomic_load_n(&socket->rxPipe->unixReadShutdown,__ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&socket->txPipe->unixWriteShutdown,__ATOMIC_ACQUIRE))return -EPERM;
        const auto recovery = BdwOffscreenRendererRecovery(peerIncarnation);
        if (recovery == BdwRendererRecovery::NoOwner) return -ENOTCONN;
        if (retired) return -EALREADY;
        auto* target=SchedulerFindProcessReference(static_cast<uint16_t>(peer.pid));
        if(!target)return -ESRCH;
        if(target->isThread || target->isKernelThread || target->incarnation!=peerIncarnation){
            ProcessUnref(target);
            return -116; // ESTALE
        }
        // Give receipt and escalation one winning decision on this channel.
        // Resolve the process first, and signal outside the registry lock.
        SpinLockAcquire(&g_unixRegistryLock);
        auto* direction=socket->incomingFds;
        using Restart = GpuWindowPeerRetirement::Restart;
        // Pending work gets bounded grace. Neither the deadline, this
        // snapshot, nor the resulting signal proves any buffer is reusable.
        const auto decision = direction ? direction->gpuRendererRetirement.CheckRestart(
            peerIncarnation, recovery != BdwRendererRecovery::NoOwner,
            recovery == BdwRendererRecovery::Pending, ApicTickCount()) : Restart::NoOwner;
        const bool restart = decision == Restart::Ready && direction->gpuRendererRetirement.ClaimRestart(peerIncarnation);
        SpinLockRelease(&g_unixRegistryLock);
        if (restart) SchedulerRequestFatalSignal(target, BROOK_GPU_WINDOW_RESTART_SIGNAL);
        ProcessUnref(target);
        if (restart) return 0;
        if (decision == Restart::Busy) return -EAGAIN;
        return decision == Restart::NoOwner ? -ENOTCONN : -EALREADY;
    }
    if(bufferFd>=MAX_FDS)return -EBADF;
    FdRef source(proc,static_cast<int>(bufferFd));auto* bufferEntry=source.get();
    if(!bufferEntry || bufferEntry->type!=FdType::IntelPrime || !bufferEntry->handle)return -EBADF;
    auto* buffer=static_cast<brook::BdwGpuBuffer*>(bufferEntry->handle);
    if(!brook::BdwGpuBufferAllowsUserMapping(buffer))return -13;
    if(!retired && !brook::SchedulerThreadGroupGone(static_cast<uint16_t>(peer.pid),peerIncarnation))return -EAGAIN;
    const auto state=brook::BdwGpuBufferTryCpuTransition(buffer);
    return state==brook::BdwCpuTransitionResult::Ready?0:state==brook::BdwCpuTransitionResult::Busy?-EAGAIN:-EIO;
#else
    (void)fdValue;(void)op;(void)bufferFd;(void)a;(void)b;(void)c;return -ENODEV;
#endif
}

// ===========================================================================
// App-GPU syscalls (0xB10..): per-process virgl context for userspace GL-style
// rendering. The app gets its own context + resource ids, submits virgl command
// streams, and reads results back into its window VFB. Backed by GpuAppOps,
// which a 3D display driver registers. All gate on the caller owning the ctx
// (proc->gpuAppCtx). Numbers sit in the high 0xB00 block (clear of Linux/Windows).
// ===========================================================================

// 0xB10: GPU_CTX_CREATE() -> ctxId (>0), or <0. One context per process.
int64_t sys_brook_gpu_ctx_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->CtxCreate) return -ENODEV;
    if (proc->gpuAppCtx > 0) return proc->gpuAppCtx;   // already have one
    int32_t ctx = ga->CtxCreate(proc->pid, {});
    if (ctx < 0) return -ENOMEM;
    proc->gpuAppCtx = ctx;
    return ctx;
}

// 0xB11: GPU_RESOURCE_CREATE(ctx, format, bind, w, h) -> host-global resId (>0)
// or <0. The returned id is used directly in the app's virgl streams.
int64_t sys_brook_gpu_resource_create(uint64_t ctx, uint64_t format,
                                      uint64_t bind, uint64_t w, uint64_t h,
                                      uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->ResourceCreate3D) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return -EINVAL;
    // This native ABI only creates 2-D textures; pass PIPE_TEXTURE_2D (2) so the
    // driver picks the texture path (target 0 is reserved for PIPE_BUFFER).
    int32_t res = ga->ResourceCreate3D((int32_t)ctx, /*PIPE_TEXTURE_2D=*/2u,
                                       (uint32_t)format, (uint32_t)bind,
                                       (uint32_t)w, (uint32_t)h,
                                       /*depth=*/1u, /*arraySize=*/1u,
                                       /*lastLevel=*/0u, /*nrSamples=*/0u,
                                       /*flags=*/0u);
    return res < 0 ? -ENOMEM : res;
}

// 0xB12: GPU_ATTACH_WINDOW(ctx, resId, wmId) — back a resource with the caller's
// window VFB (kernel-mapped), so host-rendered pixels land straight in the
// window. Convenience for the common "render into my window" case.
int64_t sys_brook_gpu_attach_window(uint64_t ctx, uint64_t resId,
                                    uint64_t wmId, uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->ResourceAttachUser) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    brook::Window* win = brook::WmFindWindowById(proc, static_cast<uint32_t>(wmId));
    if (!win || !win->vfb || !win->vfbBytes) return -EINVAL;
    int32_t r = ga->ResourceAttachUser((int32_t)ctx, (int32_t)resId,
                                       reinterpret_cast<uint64_t>(win->vfb),
                                       static_cast<uint32_t>(win->vfbBytes));
    return r < 0 ? -EINVAL : 0;
}

// A program's bytes, copied once. The driver checks a command stream and then
// reads it again to send it, so it must not see memory the program can change
// or unmap in between.
class GpuUserBytes {
public:
    GpuUserBytes() = default;
    ~GpuUserBytes() { if (bytes_) kfree(bytes_); }
    GpuUserBytes(const GpuUserBytes&) = delete;
    GpuUserBytes& operator=(const GpuUserBytes&) = delete;
    int Copy(uint64_t address, uint64_t length) {
        bytes_ = kmalloc(length);
        if (!bytes_) return -ENOMEM;
        return CopyFromUser(bytes_, address, length) ? 0 : -EFAULT;
    }
    const void* data() const { return bytes_; }
private:
    void* bytes_ = nullptr;
};

// 0xB16: GPU_UPLOAD_BUFFER(ctx, srcPtr, bytes) -> host-global resId (>0) or <0.
// Creates a vertex-buffer resource holding a copy of the app's data (e.g.
// vertices) and pushes it to the host; the returned id is used in the app's
// virgl SET_VERTEX_BUFFERS command.
int64_t sys_brook_gpu_upload_buffer(uint64_t ctx, uint64_t srcPtr,
                                    uint64_t bytes, uint64_t,
                                    uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->BufferUpload) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    if (bytes == 0 || bytes > 16u * 1024 * 1024) return -EINVAL;
    KernelOperationGuard operation(proc);
    GpuUserBytes source;
    if (const int error = source.Copy(srcPtr, bytes)) return error;
    int32_t r = ga->BufferUpload((int32_t)ctx, source.data(), (uint32_t)bytes);
    return r < 0 ? -EINVAL : r;
}

// 0xB13: GPU_SUBMIT(ctx, cmdPtr, nDwords) — submit a virgl command stream.
int64_t sys_brook_gpu_submit(uint64_t ctx, uint64_t cmdPtr, uint64_t nDwords,
                             uint64_t, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->Submit3D) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    if (nDwords == 0 || nDwords > 8192) return -EINVAL;
    KernelOperationGuard operation(proc);
    GpuUserBytes commands;
    if (const int error = commands.Copy(cmdPtr, nDwords * sizeof(uint32_t))) return error;
    int32_t r = ga->Submit3D((int32_t)ctx, static_cast<const uint32_t*>(commands.data()),
                             (uint32_t)nDwords);
    return r < 0 ? -EIO : 0;
}

// 0xB14: GPU_TRANSFER(ctx, resId, dir, w, h) — dir 0=to host, 1=from host.
int64_t sys_brook_gpu_transfer(uint64_t ctx, uint64_t resId, uint64_t dir,
                               uint64_t w, uint64_t h, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->Transfer3D) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    if (w == 0 || h == 0 || w > 8192 || h > 8192 || dir > 1) return -EINVAL;
    const brook::GpuTransfer3D transfer{
        0,0,0,(uint32_t)w,(uint32_t)h,1,0,0,(uint32_t)w*4,(uint32_t)(w*h*4)};
    int32_t r = ga->Transfer3D((int32_t)ctx, (int32_t)resId, (int)dir,
                               transfer);
    return r < 0 ? -EIO : 0;
}

// 0xB15: GPU_CTX_DESTROY(ctx) — release the process's GPU context.
int64_t sys_brook_gpu_ctx_destroy(uint64_t ctx, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -ESRCH;
    const brook::GpuAppOps* ga = brook::GpuAppGet();
    if (!ga || !ga->CtxDestroy) return -ENODEV;
    if ((int32_t)ctx != proc->gpuAppCtx || proc->gpuAppCtx <= 0) return -EPERM;
    ga->CtxDestroy((int32_t)ctx);
    proc->gpuAppCtx = 0;
    return 0;
}

} // namespace brook
