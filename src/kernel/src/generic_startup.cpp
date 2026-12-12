#include "generic_startup.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "boot_modules.h"
#include "boot_logo.h"
#include "boot_status.h"
#include "compositor.h"
#include "debug_bridge_v3.h"
#include "dell_input_diagnostics.h"
#if defined(BROOK_GENERIC_DELL_MEDIA)
#include "intel_bdw_scanout.h"
#endif
#if defined(BROOK_GENERIC_DELL_GLASS)
#include "debug_hardware.h"
#endif
#include "klog.h"
#include "module.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"
#include "shell.h"
#include "shutdown.h"
#include "vfs.h"

namespace brook {
namespace {

GenericXhciPhase xhciPhase = GenericXhciPhase::Disabled;
BootInstallScheduler scheduler = BootInstallScheduler::Rr;
bool normal = false;
bool continued = false;
bool desktopReady = false;

bool CapsuleRegularFile(const VnodeStat& info) {
    // Ordinary FatFs path stats leave mode unset. The kind flags still
    // identify directories and symlinks, and explicit types must agree.
    const unsigned type = info.mode & 0170000;
    return !info.isDir && !info.isSymlink && (!type || type == 0100000);
}

GenericNetworkMarker ReadNetworkMarker() {
    VnodeStat info{};
    const int status = VfsLstatPath(GenericEarlyNetworkPath, &info);
    if (status == -2) return GenericNetworkMarker::Absent;
    if (status || !CapsuleRegularFile(info) || info.size != 2)
        return GenericNetworkMarker::Invalid;

    auto* file = VfsOpen(GenericEarlyNetworkPath, VFS_O_STREAM);
    if (!file) return GenericNetworkMarker::Invalid;
    if (file->type != VnodeType::File) {
        VfsRelease(file);
        return GenericNetworkMarker::Invalid;
    }
    char marker[2]{};
    uint64_t offset = 0;
    const int bytes = VfsRead(file, marker, sizeof(marker), &offset);
    VfsRelease(file);
    return GenericParseEarlyNetwork(marker, bytes > 0 ? size_t(bytes) : 0);
}

void LoadOptional(const char* path) {
    VnodeStat info{};
    if (!VfsLstatPath(path, &info) && CapsuleRegularFile(info))
        (void)ModuleLoad(path);
}

const char* PublishMachineId() {
    VnodeStat directory{}, source{};
    if (VfsLstatPath("/nix/etc", &directory) || !directory.isDir || directory.isSymlink)
        return "missing installed identity directory";
    const int status = VfsLstatPath(GenericInstalledMachineId, &source);
    if (status == -2) return "no installed machine ID";
    if (status || source.isDir || source.isSymlink || (source.mode & 0170000) != 0100000 ||
        source.uid != 0 || source.gid != 0 || (source.mode & 022) ||
        source.size != GenericMachineIdBytes)
        return "invalid installed machine ID metadata";

    auto* input = VfsOpen(GenericInstalledMachineId, VFS_O_STREAM);
    if (!input) return "installed machine ID could not be opened";
    char bytes[GenericMachineIdBytes]{};
    uint64_t offset = 0;
    const int count = input->type == VnodeType::File ? VfsRead(input, bytes, sizeof(bytes), &offset) : -1;
    VfsClose(input);
    if (count != int(sizeof(bytes)) || !GenericMachineIdValid(bytes, sizeof(bytes)))
        return "invalid installed machine ID contents";

    // '/' is the capsule's private RAM-backed FAT, and the installed identity
    // is the only source. Never overwrite a pre-existing capsule entry.
    auto* output = VfsOpenModeChecked(GenericRuntimeMachineId, VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL,
                                      0644, nullptr);
    if (!output) return "runtime machine ID could not be created";
    offset = 0;
    const bool written = VfsWrite(output, bytes, sizeof(bytes), &offset) == int(sizeof(bytes)) &&
                         VfsFsync(output) == 0;
    VfsClose(output);
    if (written) return nullptr;
    (void)VfsUnlink(GenericRuntimeMachineId);
    return "runtime machine ID could not be written";
}

void ConfigureLateNetwork(void*) {
    // Use the ordinary runtime client, with no synchronous boot-time polling.
    while (ShutdownLaunchAllowed()) {
        bool pending = false;
        for (unsigned i = 0; i < NetIfCount(); ++i) {
            const auto* interface = NetIfAt(i);
            pending |= interface && !interface->ipAddr;
        }
        if (!pending) return;
        (void)DhcpService();
        SchedulerSleepMs(250);
    }
}

#if defined(BROOK_GENERIC_DELL_GLASS)
bool glassExecCaptureHint = false;

bool CapsuleExecutable(const char* path) {
    VnodeStat info{};
    return !VfsLstatPath(path, &info) && CapsuleRegularFile(info) && info.size;
}

void StartCapsuleGlass() {
    // Every outcome goes to KLog: the Dell bridge log does not carry serial output.
    VnodeStat optOut{};
    const bool optedOut = VfsLstatPath(GenericGlassOptOutPath, &optOut) == 0;
    // The render path becomes ready only after the one-shot Intel bootstrap,
    // which otherwise runs lazily at the first i915 client ioctl (often
    // Xwayland, seconds after INIT.RC). Run or join that same bootstrap here;
    // it is bounded (5 s) and shared, so a concurrent client never replays it.
    bool intel = BdwRenderExperimentEnabled();
    const bool waited = !intel && BdwAutomaticRenderRequested();
    if (waited) {
        intel = DebugHardwareAutoInitializeIntel();
        KLog("glass: Intel bootstrap for the renderer ready=%u", unsigned(intel));
    }
    const bool supervisor = CapsuleExecutable(GenericGlassSupervisorPath);
    const bool renderer = CapsuleExecutable(GenericGlassRendererPath);
    // The same check that puts VK_DRIVER_FILES in the launch environment.
    const bool brookIcd = ShellDellVulkanAvailable();
    VnodeStat stockMarker{};
    const bool stockHasvk = VfsLstatPath(GenericGlassStockHasvkPath, &stockMarker) == 0;
    const auto decision = GenericChooseGlass(optedOut, intel, supervisor, renderer, brookIcd, stockHasvk);
    KLog("glass: generic Dell renderer %s (opt_out=%u intel_render=%u vksup=%u vkrender=%u brook_icd=%u stock_hasvk=%u)",
         GenericGlassStartName(decision), unsigned(optedOut), unsigned(intel),
         unsigned(supervisor), unsigned(renderer), unsigned(brookIcd), unsigned(stockHasvk));
    if (!GenericGlassStarts(decision) || !ShutdownLaunchAllowed()) return;
    if (decision == GenericGlassStart::StartStockHasvk)
        __atomic_store_n(&glassExecCaptureHint, true, __ATOMIC_RELEASE);
    const int status = ShellExecString(GenericGlassStartLine);
    KLog("glass: generic Dell renderer start status=%d (%s)", status, GenericGlassStartLine);
}
#endif

void StartLateXhci() {
    // A diagnostic INITRD carries its kernel's matched full xHCI so the shared
    // /nix module, which the confirmed slot's kernel also loads, stays unchanged.
    VnodeStat diagnostic{};
    const bool matched = DellNormalInputDiagnostics() &&
        VfsLstatPath(GenericDiagnosticXhciPath, &diagnostic) == 0 && CapsuleRegularFile(diagnostic);
    const char* path = matched ? GenericDiagnosticXhciPath : GenericInstalledXhciPath;
    KLog("generic-startup: loading full xHCI from %s", matched ? "the verified diagnostic INITRD" : "checked /nix");
    if (ModuleFind("xhci") || !ModuleLoad(path)) {
        KLog("generic-startup: installed xHCI unavailable; preserving the current controller state");
        return;
    }
    if (!NetIfCount()) return;
    for (unsigned i = 0; i < NetIfCount(); ++i) {
        if (auto* interface = NetIfAt(i))
            (void)NetApplyStaticConfig(interface);
    }
    NetStartPollThread();
    if (!BootStatusEnabled()) {
        if (auto* worker = KernelThreadCreate("generic_late_dhcp", ConfigureLateNetwork, nullptr))
            SchedulerAddProcess(worker);
    }
}

}

void GenericStartupLoadEarly(bool recovery, const BootInstallPolicy* policy) {
    normal = !recovery;
    scheduler = GenericChooseScheduler(policy);
    const auto marker = ReadNetworkMarker();
    const bool usableOperators = DebugBridgeV3Available() && DebugBridgeV3OperatorKeyCount();
    xhciPhase = GenericChooseXhci(recovery, marker, usableOperators);
    if (marker != GenericNetworkMarker::Absent && xhciPhase != GenericXhciPhase::EarlyNetwork)
        KLog("generic-startup: early networking declined by capsule marker or operator policy");

    (void)ModuleLoad("/drivers/PS2_KBD.MOD");
    (void)ModuleLoad("/drivers/PS2_MOUSE.MOD");
    LoadOptional("/drivers/VIRTIO_INPUT.MOD");
    if (scheduler == BootInstallScheduler::Eevdf)
        (void)ModuleLoad("/drivers/SCHED_EEVDF.MOD");

    if (xhciPhase == GenericXhciPhase::EarlyNetwork) {
        KLog("generic-startup: loading authenticated early xHCI");
        (void)ModuleLoad("/drivers/XHCI.MOD");
        LoadOptional("/drivers/E1000.MOD");
        LoadOptional("/drivers/VIRTIO_NET.MOD");
    } else if (xhciPhase == GenericXhciPhase::RecoveryBootstrap) {
        KLog("generic-startup: loading NIC-free Recovery xHCI");
        (void)ModuleLoad("/drivers/XHCI.MOD");
    } else if (xhciPhase == GenericXhciPhase::Deferred) {
        KLog("generic-startup: default normal xHCI deferred to checked /nix");
    }
}

void GenericStartupApplyScheduler() {
    const char* requested = scheduler == BootInstallScheduler::Eevdf ? "eevdf" : "rr";
    if (!SchedulerSwitchPolicy(requested))
        BootModuleRequiredFailure("scheduler policy", requested);
    KLog("generic-startup: scheduler requested=%s active=%s", requested, SchedulerPolicyName());
}

void GenericStartupAfterCheckedStore() {
    if (!normal || continued || !ShutdownLaunchAllowed())
        return;
    continued = true;
#if defined(BROOK_GENERIC_DELL_MEDIA)
    if (BdwArmCheckedGenericDesktop())
        KLog("generic-startup: Broadwell reset route armed after checked /nix");
#endif
    const bool displayReady = CompositorInitCheckedStore();
    if (displayReady) {
        __atomic_store_n(&desktopReady, true, __ATOMIC_RELEASE);
        CompositorStartThread();
        KLog("generic-startup: compositor framebuffer adopted after checked /nix");
    } else {
        KLog("generic-startup: GOP retained because compositor handoff was unavailable");
    }
    if (xhciPhase == GenericXhciPhase::Deferred)
        StartLateXhci();
    if (!displayReady || !ShutdownLaunchAllowed()) return;
    if (const char* reason = PublishMachineId())
        KLog("generic-startup: session D-Bus machine ID unavailable (%s)", reason);
    else
        KLog("generic-startup: installed machine ID ready for session D-Bus");
    {
        // Glass blur comes from the supervised Vulkan desktop renderer. The
        // generic kernel omits its desktop-layer syscalls, and the installed
        // image would start it from INIT.RC; say which half is missing.
        VnodeStat supervisor{};
        const bool installed = !VfsLstatPath(GenericInstalledSupervisorPath, &supervisor) &&
                               !supervisor.isDir && !supervisor.isSymlink;
#if defined(BROOK_SSD_AUTO_RECOVERY) || defined(BROOK_NV_DISPLAY) || defined(BROOK_GENERIC_DELL_GLASS)
        constexpr unsigned support = 1;
#else
        constexpr unsigned support = 0;
#endif
#if defined(BROOK_GENERIC_DELL_GLASS)
        constexpr const char* plan = "Glass comes from the capsule renderer after INIT.RC";
#else
        const char* plan = support && installed ? "Glass depends on INIT.RC starting it"
                                                : "Glass resolves to the Opaque stand-in (software composition)";
#endif
        KLog("generic-startup: Glass renderer kernel_support=%u %s %s; %s", support,
             GenericInstalledSupervisorPath, installed ? "present" : "absent", plan);
    }
    const int result = ShellExecCheckedDesktop();
    KLog("generic-startup: checked desktop script completed status=%d", result);
    if (result < 0) BootLogoStatus(92, "Installed desktop startup failed");
#if defined(BROOK_GENERIC_DELL_GLASS)
    StartCapsuleGlass();
#endif
}

bool GenericDesktopReady() { return __atomic_load_n(&desktopReady, __ATOMIC_ACQUIRE); }
#if defined(BROOK_GENERIC_DELL_GLASS)
bool GenericGlassExecCaptureHint() { return __atomic_load_n(&glassExecCaptureHint, __ATOMIC_ACQUIRE); }
#endif

} // namespace brook
#endif
