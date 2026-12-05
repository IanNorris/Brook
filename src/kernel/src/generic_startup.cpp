#include "generic_startup.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "boot_modules.h"
#include "boot_status.h"
#include "compositor.h"
#include "debug_bridge_v3.h"
#include "klog.h"
#include "module.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"
#include "shutdown.h"
#include "vfs.h"

namespace brook {
namespace {

GenericXhciPhase xhciPhase = GenericXhciPhase::Disabled;
BootInstallScheduler scheduler = BootInstallScheduler::Rr;
bool normal = false;
bool continued = false;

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

void StartLateXhci() {
    KLog("generic-startup: loading full xHCI from checked /nix");
    if (ModuleFind("xhci") || !ModuleLoad(GenericInstalledXhciPath)) {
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
    if (CompositorInitCheckedStore()) {
        CompositorStartThread();
        KLog("generic-startup: compositor framebuffer adopted after checked /nix");
    } else {
        KLog("generic-startup: GOP retained because compositor handoff was unavailable");
    }
    if (xhciPhase == GenericXhciPhase::Deferred)
        StartLateXhci();
}

} // namespace brook
#endif
