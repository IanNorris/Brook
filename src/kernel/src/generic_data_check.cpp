#include "generic_data_check.h"
#include "generic_startup.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "boot_logo.h"
#include "device_storage_policy.h"
#include "exec_image.h"
#include "ext2_vfs.h"
#include "klog.h"
#include "mount_namespace.h"
#include "process.h"
#include "scheduler.h"
#include "shutdown.h"
#include "usb_system_fsck.h"
#include "usb_system_fsck_policy.h"
#include "vfs.h"
#include "writable_desktop.h"
#if defined(BROOK_GENERIC_FSCK_STALL_TEST) || defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
#include "fw_cfg.h"
#endif
#if defined(BROOK_GENERIC_FSCK_STALL_TEST)
#include "generic_fsck_stall_test.h"
#endif

namespace brook {
namespace {

Device* pending = nullptr;
uint64_t targetBytes = 0;

#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
bool reserveData = false;
uint64_t targetEpoch = 0;
#endif

#if defined(BROOK_GENERIC_FSCK_STALL_TEST)
unsigned stallSeconds = 0;

void ReadStallFixture() {
    // FwCfgInit validates the QEMU signature. Snapshot the switch on the
    // BSP before scheduler workers can use the shared fw_cfg selector.
    if (!FwCfgAvailable()) return;
    char bytes[5]{};
    const uint32_t count = FwCfgReadFile(GenericFsckStallFwCfg, bytes, sizeof(bytes));
    stallSeconds = GenericFsckStallSeconds(bytes, count);
    if (count && !stallSeconds)
        KLog("BROOK_GENERIC_FSCK_STALL_INVALID");
}

bool SleepStallFixture() {
    if (!stallSeconds) return true;
    KLog("BROOK_GENERIC_FSCK_STALL_BEGIN seconds=%u", stallSeconds);
    constexpr uint32_t stepMs = 250;
    const uint32_t durationMs = stallSeconds * 1000;
    uint32_t elapsed = 0;
    for (; elapsed < durationMs && ShutdownLaunchAllowed(); elapsed += stepMs)
        SchedulerSleepMs(stepMs);
    const bool resume = elapsed == durationMs && ShutdownLaunchAllowed();
    KLog("BROOK_GENERIC_FSCK_STALL_END seconds=%u reason=%s", stallSeconds, resume ? "elapsed" : "shutdown");
    return resume;
}
#endif

void Refuse(const char* reason) {
    KLog("generic-storage: /nix remains unavailable (%s)", reason);
    BootLogoStatus(92, "Data check refused");
}

bool ReadHeader(Device* data, uint8_t (&header)[1024]) {
    return data->ops->read(data, 1024, header, sizeof(header)) == int(sizeof(header));
}

bool CheckFilesystem(Device* data) {
    ExecutableImage executable{};
    const char* problem = nullptr;
    if (ReadPinnedBootFsck(&executable, &problem)) {
        Refuse(problem);
        return false;
    }
    const char* argv[]{UsbSystemFsckPath, "-f", "-n", GenericDataFsckDevice, nullptr};
    const char* env[]{"PATH=/boot", "LANG=C", nullptr};
    FdEntry fds[3]{};
    fds[0].type = FdType::DevNull;
    fds[1].type = fds[2].type = FdType::DebugConsole;
    auto* child = ProcessCreateExecutable(executable, 4, argv, 2, env, fds, 0, 0);
    FreeExecutableImage(&executable);
    if (!child) {
        Refuse("cannot create the checker process");
        return false;
    }
    auto* worker = ProcessCurrent();
    child->parentPid = worker->tgid;
    FdReleaseOwnedEntry(child->fds[3]);
    child->fds[3] = {};
    const uint16_t pid = child->pid;
    const uint64_t incarnation = child->incarnation;
    if (!UsbSystemFsckSessionBegin(data, child, BootFsckAccess::GenericReadOnly)) {
        ProcessDiscardUnpublished(child);
        Refuse("cannot open the pinned read-only checker view");
        return false;
    }
#if defined(BROOK_GENERIC_FSCK_STALL_TEST)
    // The checked device view is reserved, but the checker is unpublished.
    // Only this worker sleeps; the bridge and normal scheduler keep running.
    if (!SleepStallFixture()) {
        (void)UsbSystemFsckSessionEnd();
        ProcessDiscardUnpublished(child);
        Refuse("checker fixture cancelled by shutdown");
        return false;
    }
#endif
    SchedulerAddProcess(child);
    KLog("generic-storage: running pinned e2fsck -f -n before /nix mount");
    constexpr unsigned waitMs = 100, limitMs = 15 * 60 * 1000;
    ChildWaitSnapshot result{};
    int waited = 0;
    for (unsigned elapsed = 0; elapsed < limitMs && !waited && ShutdownLaunchAllowed(); elapsed += waitMs) {
        waited = SchedulerWaitChild(worker, 1, pid, 4, &result);
        if (!waited) SchedulerSleepMs(waitMs);
    }
    const bool closed = UsbSystemFsckSessionEnd();
    if (waited != 1) {
        if (auto* active = SchedulerFindProcessReference(pid)) {
            if (active->incarnation == incarnation) SchedulerRequestFatalSignal(active, 9);
            ProcessUnref(active);
        }
        Refuse(waited < 0 ? "checker wait failed" : "checker wait expired or shut down");
        return false;
    }
    KLog("generic-storage: checker completion code=%d status=%d closed=%u",
         result.code, result.status, unsigned(closed));
    if (!GenericDataCheckSucceeded(true, result.incarnation == incarnation, closed, result.code, result.status)) {
        Refuse("checker did not return a clean read-only result");
        return false;
    }
    return true;
}

constexpr uint8_t CheckedStoreDrive = 1;

bool MountStore(Device* data, uint64_t& publication) {
    VnodeStat target{};
    int status = VfsLstatPath("/nix", &target);
    if (status == -2) {
        status = VfsMkdir("/nix", 0755);
        if (!status) status = VfsLstatPath("/nix", &target);
    }
    if (status || !target.isDir || target.isSymlink) return false;

    // The generic boot path reserves drive 0 for the capsule and leaves 1
    // free for this one persistent read-only mount.
    constexpr uint8_t drive = CheckedStoreDrive;
    if (!Ext2DriveAvailable(drive) || !Ext2BindDevice(drive, data)) return false;
    if (!DeviceAdmitCheckedGenericBootMount(data, true)) return false;
    if (!VfsMountConfiguredWithPublication("/nix", "ext2", drive, MountReadOnly | MountNoSuid | MountNoDev,
                                           &publication)) {
        DeviceAdmitCheckedGenericBootMount(data, false);
        VfsDrainMountCleanup();
        return false;
    }
    const auto profile = WritableDesktopValidateDirectProfile();
    if (profile.status) {
        KLog("generic-storage: /nix profile rejected (%s, %s, %d)",
             profile.path, profile.check, profile.status);
        DeviceAdmitCheckedGenericBootMount(data, false);
        if (!VfsUnmount("/nix"))
            KLog("generic-storage: failed to retire the rejected read-only /nix mount");
        return false;
    }
    return true;
}

void Work(void*) {
    BootLogoStatus(92, "Checking data read-only");
    uint8_t before[1024], after[1024];
    LargeExt2Geometry geometry{};
    if (!ReadHeader(pending, before) || !GenericDataCheckPreflight(before, targetBytes, geometry)) {
        Refuse("incompatible classic ext2 header");
        return;
    }
    if (!CheckFilesystem(pending)) return;
    LargeExt2Geometry verified{};
    if (!ReadHeader(pending, after) ||
        LargeExt2ClassifyHeader(after, sizeof(after), targetBytes, before + 104, verified) !=
            LargeExt2HeaderState::Clean ||
        geometry.blocks != verified.blocks || geometry.groups != verified.groups) {
        Refuse("data identity or geometry changed during the checker");
        return;
    }
    uint64_t publication = 0;
#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
    WritableDesktopFailure destination{};
    const bool prepareWritable = reserveData && ShutdownLaunchAllowed() && WritableDesktopPrepareDirect(&destination);
    if (reserveData && destination.status)
        KLog("generic-storage: checked-data home destination rejected (%s, %d)", destination.check, destination.status);
#endif
    if (!ShutdownLaunchAllowed() || !MountStore(pending, publication)) {
        Refuse("read-only mount or installed profile validation failed");
        return;
    }
#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
    if (prepareWritable && ShutdownLaunchAllowed()) {
        const auto profile = WritableDesktopValidateCheckedProfile(publication, CheckedStoreDrive);
        if (profile.status)
            KLog("generic-storage: scoped checked-data profile rejected (%s, %s, %d)",
                 profile.path, profile.check, profile.status);
        else {
            uint8_t uuid[16]{};
            for (unsigned i = 0; i < sizeof(uuid); ++i) uuid[i] = after[104 + i];
            const bool reserved = DeviceReserveCheckedGenericData(pending, targetEpoch, targetBytes, uuid, publication);
            if (reserved) {
                switch (VfsPublishCheckedGenericBacking(pending, CheckedStoreDrive, publication)) {
                case GenericWritablePublish::Ready:
                    KLog("generic-storage: checked /nix ready writable; home bound");
                    BootLogoStatus(92, "Data checked writable");
                    GenericStartupAfterCheckedStore();
                    return;
                case GenericWritablePublish::RecoveryRequired:
                    Refuse("writable diagnostic after read-only retirement; boot again for a full check");
                    return;
                case GenericWritablePublish::RetainedReadOnly:
                    KLog("generic-storage: writable diagnostic refused; retaining checked read-only /nix");
                    break;
                }
            } else {
                KLog("generic-storage: checked-data fixture ownership refused");
            }
        }
    }
#endif
    KLog("generic-storage: checked /nix ready read-only");
    BootLogoStatus(92, "Data checked read-only");
    GenericStartupAfterCheckedStore();
}
}

#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
bool GenericWritableDataFixtureRequested() {
    if (!FwCfgAvailable()) return false;
    char value[2]{};
    const uint32_t count = FwCfgReadFile("opt/brook/generic-writable-data", value, sizeof(value));
    return count == 1 && value[0] == '1';
}
#endif

void GenericDataCheckPrepare(Device* data, uint64_t inventoryEpoch, uint64_t bytes) {
    if (data && bytes && DevicePinGenericBootReadOnly(data, inventoryEpoch)) {
        pending = data;
        targetBytes = bytes;
#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
        targetEpoch = inventoryEpoch;
        reserveData = GenericWritableDataFixtureRequested();
#endif
#if defined(BROOK_GENERIC_FSCK_STALL_TEST)
        ReadStallFixture();
#endif
    } else KLog("generic-storage: cannot pin normal data in the read-only snapshot");
}

void GenericDataCheckStart() {
    if (!pending) return;
    if (auto* worker = KernelThreadCreate("generic_data_check", Work, nullptr))
        SchedulerAddProcess(worker);
    else Refuse("cannot queue the checker worker");
}

} // namespace brook
#endif
