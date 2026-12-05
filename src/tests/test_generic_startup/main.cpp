#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include "generic_startup.h"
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
NetIf network{};
Process thread{};

unsigned Count(const char* event) {
    unsigned total = 0;
    for (const auto& existing : events)
        if (existing == event) ++total;
    return total;
}

}

namespace brook {
bool DebugBridgeV3Available() { return operators; }
unsigned DebugBridgeV3OperatorKeyCount() { return operators ? 1 : 0; }
ModuleHandle* ModuleLoad(const char* path) {
    events.emplace_back(path);
    if (!std::strcmp(path, GenericInstalledXhciPath)) {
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
    assert(!std::strcmp(path, GenericEarlyNetworkPath));
    return marker ? &markerFile : nullptr;
}
int VfsLstatPath(const char* path, VnodeStat* out) {
    if (!std::strcmp(path, GenericEarlyNetworkPath)) {
        if (!marker) return -2;
        out->size = markerSize;
        out->mode = markerMode;
        out->isDir = markerDirectory;
        out->isSymlink = markerSymlink;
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
    assert(node == &markerFile && !*offset && markerSize <= capacity);
    ++markerReads;
    std::memcpy(out, marker, markerSize);
    *offset = markerSize;
    return int(markerSize);
}
void VfsRelease(Vnode*) {}
void KLog(const char*, ...) {}
bool SchedulerSwitchPolicy(const char* requested) {
    events.emplace_back(requested);
    if (schedulerFailure) return false;
    selectedScheduler = requested;
    return true;
}
const char* SchedulerPolicyName() { return selectedScheduler; }
void BootModuleRequiredFailure(const char*, const char*) { events.emplace_back("degraded"); }
bool ShutdownLaunchAllowed() { return ready; }
bool CompositorInitCheckedStore() {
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
    events.emplace_back(GenericInstalledInitPath);
    return desktopResult;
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
    const bool recovery = profile == "recovery" || profile == "recovery-invalid" ||
                          profile == "recovery-early" || profile == "recovery-keyless";
    failEarly = profile == "failed-early";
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
    const bool earlyXhci = keyedEarly || profile == "recovery";
    assert(Count("/drivers/XHCI.MOD") == unsigned(earlyXhci));
    assert(Count(GenericInstalledXhciPath) == 0 && Count("compositor-init") == 0);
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
    assert(!GenericDesktopReady() && !Count(GenericInstalledInitPath));
    ready = true;
    GenericStartupAfterCheckedStore();
    GenericStartupAfterCheckedStore(); // already continued
    const unsigned lateXhci = unsigned(!recovery && !earlyXhci);
    assert(Count(GenericInstalledXhciPath) == lateXhci);
    assert(Count("net-poll") == lateXhci && Count("generic_late_dhcp") == lateXhci);
    assert(Count("compositor-init") == unsigned(!recovery));
    assert(Count("compositor-start") == unsigned(!recovery && initFramebuffer));
    const bool desktop = !recovery && initFramebuffer;
    assert(GenericDesktopReady() == desktop);
    assert(Count(GenericInstalledInitPath) == unsigned(desktop));
    assert(Count("desktop-failed") == unsigned(desktopResult < 0));
}
