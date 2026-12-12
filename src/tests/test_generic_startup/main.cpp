#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include "generic_startup.h"
#include "dell_input_diagnostics.h"
#include "boot_logo.h"
#include "shell.h"
#include "module.h"
#include "net.h"
#include "process.h"
#include "vfs.h"

using namespace brook;
namespace {

std::vector<std::string> events;
const char* marker = nullptr;
size_t markerSize = 0;
bool markerDirectory = false, markerSymlink = false, optionalTypes = false;
uint16_t markerMode = 0;
unsigned markerReads = 0;
bool operators = false;
bool dellDiagnostics = false, diagnosticModule = false;
bool ready = true;
bool controllerLoaded = false;
bool late = false;
bool schedulerFailure = false;
bool initFramebuffer = true;
bool failEarly = false;
int desktopResult = 0;
const char* selectedScheduler = "rr";
ModuleHandle module{};
Vnode markerFile{};
Vnode identityFile{}, runtimeIdentity{};
const char* installedIdentity = nullptr;
bool identitySymlink = false, identityWriteFailure = false;
NetIf network{};
Process thread{};
// Generic Dell Glass (BROOK_GENERIC_DELL_GLASS builds only).
bool glassOptOut = false, glassIntel = true, glassSupervisor = true, glassRenderer = true;
bool glassIcd = true, glassStock = false;

unsigned Count(const char* event) {
    unsigned total = 0;
    for (const auto& existing : events)
        if (existing == event) ++total;
    return total;
}

}

namespace brook {
bool DebugBridgeV3Available() { return operators; }
bool DellNormalInputDiagnostics() { return dellDiagnostics; }
unsigned DebugBridgeV3OperatorKeyCount() { return operators ? 1 : 0; }
ModuleHandle* ModuleLoad(const char* path) {
    events.emplace_back(path);
    if (!std::strcmp(path, GenericInstalledXhciPath) || !std::strcmp(path, GenericDiagnosticXhciPath)) {
        assert(!controllerLoaded);
        controllerLoaded = true;
        late = true;
    } else if (!std::strcmp(path, "/drivers/XHCI.MOD")) {
        assert(!controllerLoaded);
        controllerLoaded = true;
        if (failEarly) return nullptr;
    }
    return &module;
}
ModuleHandle* ModuleFind(const char*) { return controllerLoaded ? &module : nullptr; }
Vnode* VfsOpen(const char* path, int) {
    if (!std::strcmp(path, GenericInstalledMachineId))
        return installedIdentity ? &identityFile : nullptr;
    assert(!std::strcmp(path, GenericEarlyNetworkPath));
    return marker ? &markerFile : nullptr;
}
int VfsLstatPath(const char* path, VnodeStat* out) {
    if (!std::strcmp(path, "/nix/etc")) {
        out->isDir = true;
        return 0;
    }
    if (!std::strcmp(path, GenericInstalledMachineId)) {
        if (!installedIdentity) return -2;
        out->mode = 0100644;
        out->size = GenericMachineIdBytes;
        out->isSymlink = identitySymlink;
        return 0;
    }
    if (!std::strcmp(path, GenericEarlyNetworkPath)) {
        if (!marker) return -2;
        out->size = markerSize;
        out->mode = markerMode;
        out->isDir = markerDirectory;
        out->isSymlink = markerSymlink;
        return 0;
    }
    if (!std::strcmp(path, GenericDiagnosticXhciPath)) {
        events.emplace_back("diagnostic-stat");
        return diagnosticModule ? 0 : -2;
    }
    if (!std::strcmp(path, GenericGlassOptOutPath)) {
        events.emplace_back("glass-opt-out-stat");
        return glassOptOut ? 0 : -2;
    }
    if (!std::strcmp(path, GenericGlassStockHasvkPath)) {
        events.emplace_back("glass-stock-stat");
        return glassStock ? 0 : -2;
    }
    if (!std::strcmp(path, GenericGlassSupervisorPath) || !std::strcmp(path, GenericGlassRendererPath)) {
        const bool present = !std::strcmp(path, GenericGlassSupervisorPath) ? glassSupervisor : glassRenderer;
        if (!present) return -2;
        out->size = 4096;
        return 0;
    }
    if (!std::strcmp(path, "/drivers/E1000.MOD"))
        out->isDir = optionalTypes;
    else if (!std::strcmp(path, "/drivers/VIRTIO_NET.MOD"))
        out->isSymlink = optionalTypes;
    else if (!std::strcmp(path, "/drivers/VIRTIO_INPUT.MOD"))
        out->mode = optionalTypes ? 020600 : 0;
    else
        return -2;
    return 0;
}
int VfsRead(Vnode* node, void* out, uint64_t capacity, uint64_t* offset) {
    if (node == &identityFile) {
        assert(!*offset && capacity == GenericMachineIdBytes);
        events.emplace_back("identity-read");
        std::memcpy(out, installedIdentity, capacity);
        *offset = capacity;
        return int(capacity);
    }
    assert(node == &markerFile && !*offset && markerSize <= capacity);
    ++markerReads;
    std::memcpy(out, marker, markerSize);
    *offset = markerSize;
    return int(markerSize);
}
void VfsRelease(Vnode*) {}
void VfsClose(Vnode*) {}
Vnode* VfsOpenModeChecked(const char* path, int flags, uint16_t mode, int*) {
    assert(!std::strcmp(path, GenericRuntimeMachineId));
    assert(flags == (VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL) && mode == 0644);
    events.emplace_back("identity-create");
    return &runtimeIdentity;
}
int VfsWrite(Vnode* node, const void* data, uint64_t size, uint64_t* offset) {
    assert(node == &runtimeIdentity && !*offset && size == GenericMachineIdBytes);
    assert(std::memcmp(data, installedIdentity, size) == 0);
    *offset = size;
    events.emplace_back("identity-write");
    return int(size);
}
int VfsFsync(Vnode* node) {
    assert(node == &runtimeIdentity);
    events.emplace_back("identity-sync");
    return identityWriteFailure ? -5 : 0;
}
int VfsUnlink(const char* path) {
    assert(!std::strcmp(path, GenericRuntimeMachineId));
    events.emplace_back("identity-cleanup");
    return 0;
}
void KLog(const char* message, ...) {
    if (!std::strcmp(message, "generic-startup: installed machine ID ready for session D-Bus"))
        events.emplace_back("identity-ready");
    if (!std::strcmp(message, "generic-startup: session D-Bus machine ID unavailable (%s)"))
        events.emplace_back("identity-unavailable");
}
bool SchedulerSwitchPolicy(const char* requested) {
    events.emplace_back(requested);
    if (schedulerFailure) return false;
    selectedScheduler = requested;
    return true;
}
const char* SchedulerPolicyName() { return selectedScheduler; }
void BootModuleRequiredFailure(const char*, const char*) { events.emplace_back("degraded"); }
bool ShutdownLaunchAllowed() { return ready; }
bool BdwArmCheckedGenericDesktop() {
    assert(ready);
    events.emplace_back("arm-intel-graphics");
    return true;
}
bool CompositorInitCheckedStore() {
    assert(Count("arm-intel-graphics") == 1);
    events.emplace_back("compositor-init");
    return initFramebuffer;
}
void CompositorStartThread() {
    assert(GenericDesktopReady());
    events.emplace_back("compositor-start");
}
int ShellExecCheckedDesktop() {
    assert(GenericDesktopReady());
    assert(Count("compositor-start") == 1);
    assert(Count("identity-ready") + Count("identity-unavailable") == 1);
    events.emplace_back(GenericInstalledInitPath);
    return desktopResult;
}
bool BdwRenderExperimentEnabled() { return glassIntel; }
bool ShellDellVulkanAvailable() { events.emplace_back("glass-icd-check"); return glassIcd; }
// Late bootstrap: the render path is configured but not yet ready at startup.
bool glassLate = false;
bool BdwAutomaticRenderRequested() { return glassLate; }
bool DebugHardwareAutoInitializeIntel() {
    assert(glassLate && !glassIntel);
    events.emplace_back("glass-bootstrap");
    glassIntel = true;
    return true;
}
int ShellExecString(const char* script) {
    assert(!std::strcmp(script, GenericGlassStartLine));
    // After the installed script: the renderer must not race INIT.RC's services.
    assert(Count(GenericInstalledInitPath) == 1);
    events.emplace_back("glass-start");
    return 0;
}
void BootLogoStatus(uint8_t, const char* status) {
    assert(!std::strcmp(status, "Installed desktop startup failed"));
    events.emplace_back("desktop-failed");
}
uint32_t NetIfCount() { return late ? 1 : 0; }
NetIf* NetIfAt(uint32_t index) { return late && !index ? &network : nullptr; }
bool NetApplyStaticConfig(NetIf*) { events.emplace_back("static-network"); return false; }
void NetStartPollThread() { events.emplace_back("net-poll"); }
bool DhcpService() { return false; }
bool BootStatusEnabled() { return false; }
Process* KernelThreadCreate(const char* name, KernelThreadFn, void*, uint8_t) {
    events.emplace_back(name);
    return &thread;
}
void SchedulerAddProcess(Process* process) { assert(process == &thread); }
extern "C" void SchedulerSleepMs(uint32_t) {}
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string profile(argv[1]);
    glassOptOut = profile == "glass-opt-out";
    glassLate = profile == "glass-late-bootstrap";
    glassIntel = profile != "glass-no-intel" && !glassLate;
    glassRenderer = profile != "glass-no-renderer";
    glassIcd = profile != "glass-no-icd" && profile != "glass-stock-hasvk";
    glassStock = profile == "glass-stock-hasvk";
    static_assert(GenericChooseGlass(false, true, true, true, true, false) == GenericGlassStart::Start);
    static_assert(GenericChooseGlass(false, true, true, true, true, true) == GenericGlassStart::Start);
    static_assert(GenericChooseGlass(true, true, true, true, true, true) == GenericGlassStart::OptedOut);
    static_assert(GenericChooseGlass(false, false, true, true, true, true) == GenericGlassStart::IntelRenderOff);
    static_assert(GenericChooseGlass(false, true, false, true, true, true) == GenericGlassStart::CapsuleIncomplete);
    static_assert(GenericChooseGlass(false, true, true, false, true, true) == GenericGlassStart::CapsuleIncomplete);
    static_assert(GenericChooseGlass(false, true, true, true, false, false) == GenericGlassStart::NoVulkanIcd);
    static_assert(GenericChooseGlass(false, true, true, true, false, true) == GenericGlassStart::StartStockHasvk);
    static_assert(GenericGlassStarts(GenericGlassStart::Start) && GenericGlassStarts(GenericGlassStart::StartStockHasvk));
    static_assert(!GenericGlassStarts(GenericGlassStart::NoVulkanIcd));
    const bool recovery = profile == "recovery" || profile == "recovery-invalid" ||
                          profile == "recovery-early" || profile == "recovery-keyless" ||
                          profile == "identity-recovery";
    identityFile.type = VnodeType::File;
    identitySymlink = profile == "identity-symlink";
    identityWriteFailure = profile == "identity-sync-fail";
    const bool validIdentity = profile == "identity" || profile == "identity-recovery" ||
                               identitySymlink || identityWriteFailure;
    if (validIdentity) installedIdentity = "5e7238873728409d8e449133cfcd9da0\n";
    if (profile == "identity-zero") installedIdentity = "00000000000000000000000000000000\n";
    failEarly = profile == "failed-early";
    // Dell input diagnostic boots prefer the INITRD's matched full xHCI; others keep /nix.
    dellDiagnostics = profile == "diagnostic-xhci" || profile == "diagnostic-absent";
    diagnosticModule = profile == "diagnostic-xhci" || profile == "diagnostic-off";
    markerDirectory = profile == "marker-directory";
    markerSymlink = profile == "marker-symlink";
    const bool specialMarker = profile == "marker-special";
    const bool nonFileVnode = profile == "marker-vnode-device";
    const bool deniedMarker = markerDirectory || markerSymlink || specialMarker || nonFileVnode;
    optionalTypes = profile == "optional-types";
    const bool posixMode = profile == "early-posix";
    markerMode = posixMode ? 0100644 : specialMarker ? 020600 : 0;
    markerFile.type = nonFileVnode ? VnodeType::Device : VnodeType::File;
    operators = profile == "early" || profile == "recovery-early" || failEarly ||
                posixMode || deniedMarker || optionalTypes;
    const bool requestEarly = operators || profile == "keyless" || profile == "recovery-keyless";
    if (requestEarly) {
        marker = "1\n";
        markerSize = 2;
    } else if (profile == "recovery-invalid") {
        marker = "1\r\n";
        markerSize = 3;
    }
    BootInstallPolicy policy{};
    policy.version = BootInstallPolicyVersion;
    policy.size = sizeof(policy);
    policy.scheduler = profile == "default" || profile == "degraded" ? BootInstallScheduler::Eevdf
                                                                       : BootInstallScheduler::Rr;
    if (operators) {
        policy.operatorCount = 1;
        policy.operatorKeys[0][0] = 1;
    }
    schedulerFailure = profile == "degraded";
    initFramebuffer = profile != "headless";
    desktopResult = profile == "desktop-failed" ? -1 : 0;
    assert(GenericParseEarlyNetwork("1\n", 2) == GenericNetworkMarker::EarlyNetwork);
    assert(GenericParseEarlyNetwork("1", 1) == GenericNetworkMarker::Invalid);
    assert(GenericParseEarlyNetwork("0\n", 2) == GenericNetworkMarker::Invalid);
    assert(GenericParseEarlyNetwork("1\r\n", 3) == GenericNetworkMarker::Invalid);
    assert(GenericParseEarlyNetwork(nullptr, 2) == GenericNetworkMarker::Invalid);

    GenericStartupLoadEarly(recovery, recovery ? nullptr : &policy);
    GenericStartupApplyScheduler();
    const bool keyedEarly = operators && !deniedMarker;
    const bool earlyXhci = keyedEarly || profile == "recovery" || profile == "identity-recovery";
    assert(Count("/drivers/XHCI.MOD") == unsigned(earlyXhci));
    assert(Count(GenericInstalledXhciPath) == 0 && Count("compositor-init") == 0);
    assert(!Count("arm-intel-graphics"));
    assert(!GenericDesktopReady() && !Count(GenericInstalledInitPath));
    assert(markerReads == unsigned(requestEarly && !deniedMarker));
    assert(Count("/drivers/E1000.MOD") == unsigned(keyedEarly && !optionalTypes));
    assert(Count("/drivers/VIRTIO_NET.MOD") == unsigned(keyedEarly && !optionalTypes));
    assert(Count("/drivers/VIRTIO_INPUT.MOD") == unsigned(!optionalTypes));
    assert(Count("/drivers/SCHED_EEVDF.MOD") == unsigned(policy.scheduler == BootInstallScheduler::Eevdf));
    assert(Count(policy.scheduler == BootInstallScheduler::Eevdf ? "eevdf" : "rr") == 1);
    assert(Count("degraded") == unsigned(schedulerFailure));

    ready = false;
    GenericStartupAfterCheckedStore();
    assert(Count("compositor-init") == 0 && Count(GenericInstalledXhciPath) == 0);
    assert(!Count("arm-intel-graphics"));
    assert(!GenericDesktopReady() && !Count(GenericInstalledInitPath));
    ready = true;
    GenericStartupAfterCheckedStore();
    GenericStartupAfterCheckedStore(); // already continued
    const unsigned lateXhci = unsigned(!recovery && !earlyXhci);
    const unsigned diagnosticXhci = unsigned(lateXhci && dellDiagnostics && diagnosticModule);
    assert(Count(GenericDiagnosticXhciPath) == diagnosticXhci);
    assert(Count(GenericInstalledXhciPath) == lateXhci - diagnosticXhci);
    assert(Count("diagnostic-stat") == unsigned(lateXhci && dellDiagnostics));
    assert(Count("net-poll") == lateXhci && Count("generic_late_dhcp") == lateXhci);
    assert(Count("arm-intel-graphics") == unsigned(!recovery));
    assert(Count("compositor-init") == unsigned(!recovery));
    assert(Count("compositor-start") == unsigned(!recovery && initFramebuffer));
    const bool desktop = !recovery && initFramebuffer;
    const bool readsIdentity = desktop && installedIdentity && !identitySymlink;
    const bool writesIdentity = readsIdentity && validIdentity;
    const bool publishesIdentity = writesIdentity && !identityWriteFailure;
    assert(GenericDesktopReady() == desktop);
    assert(Count(GenericInstalledInitPath) == unsigned(desktop));
    assert(Count("desktop-failed") == unsigned(desktopResult < 0));
    assert(Count("identity-read") == unsigned(readsIdentity));
    assert(Count("identity-create") == unsigned(writesIdentity));
    assert(Count("identity-write") == unsigned(writesIdentity));
    assert(Count("identity-sync") == unsigned(writesIdentity));
    assert(Count("identity-cleanup") == unsigned(identityWriteFailure));
    assert(Count("identity-ready") == unsigned(publishesIdentity));
    assert(Count("identity-unavailable") == unsigned(desktop && !publishesIdentity));
#if defined(BROOK_GENERIC_DELL_GLASS)
    assert(Count("glass-bootstrap") == unsigned(glassLate && desktop));
    const bool reached = desktop && !glassOptOut && glassIntel && glassSupervisor && glassRenderer;
    const bool glass = reached && (glassIcd || glassStock);
    assert(Count("glass-opt-out-stat") == unsigned(desktop));
    assert(Count("glass-icd-check") == unsigned(desktop));
    assert(Count("glass-start") == unsigned(glass));
    assert(GenericGlassExecCaptureHint() == (glass && !glassIcd));
#else
    assert(!Count("glass-opt-out-stat") && !Count("glass-start"));
#endif
}
