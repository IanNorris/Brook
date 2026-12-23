#pragma once
#include "../../shared/brook_paired_helper.h"
#include <stdint.h>
#include "../../shared/brook_feature_control.h"
namespace brook {
// After the initrd is mounted: read /etc/boot-stick-update and the loader's
// boot volume handoff; logs the identity. Grants nothing by itself.
void BootStickConfigure();
// One status-block line (only when the marker is present).
void BootStickStatusLine();
bool BootStickBootedTrial();
// The running set is the confirmed root set or a confirmed catalog entry
// (no trial in progress, not a fallback). Used to prune stale TPM slots.
bool BootStickRunningConfirmed();
#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
int BootStickQemuPreseal(const uint8_t candidate[32]);
#endif
bool BootStickModuleFailureReadable();
struct BootModuleFailureRecord;
int BootStickRecordModuleFailure(const BootModuleFailureRecord& record);
bool BootStickReadTrialPrevious(char (&out)[48]);
struct TpmShutdownLog;
bool BootStickReadTpmShutdown(TpmShutdownLog& record);
int BootStickRecordTpmShutdown(const TpmShutdownLog& record);
int BootStickSetTrialKeep(bool rearm);
// Whether a trial keep marker could be saved for the running trial now:
// 1 yes; 0 no (not a trial boot, or confirmed/replaced since boot: a keep
// would be refused as stale); negative when the boot volume could not be read.
int BootStickTrialKeepState();
namespace features { struct Journal; struct TrialState; enum class Origin; }
int BootStickCommitFeatureKeep(const features::Journal& expected, const features::TrialState& kept,
                               features::Origin origin);
// Runs on the feature worker after the compositor accepts the displayed edit.
int BootStickStageLocalFeature(uint64_t expectedRevision, unsigned index, const char* value, uint32_t length,
                               const char* expectedRuntime=nullptr,uint64_t* glassId=nullptr);
int BootStickGlassKeepStatus(uint64_t expected, BrookGlassFeatureTransaction& transaction);
int BootStickReconcileGlassKeep(uint64_t expected, bool desktop=false);
// usbN index of the disk holding the loader's boot partition, or -1.
struct Device;
Device* BootStickPartition(int* refusal=nullptr);
// USB system boot (/etc/usb-system) only. Finds the disk the firmware loaded
// this boot from among usb0..usb99 (boot_volume_scan.h), registers its boot
// partition alias and makes that the one answer of BootStickPartition for the
// rest of the boot. requiredSectors: BootVolumeIdentity. Runs once, before the
// scheduler starts, so no USB disk can appear while it looks.
enum class BootVolumeResult : uint8_t;
BootVolumeResult BootStickIdentifyManagedDisk(uint64_t requiredSectors);
// After a refusal: names the disks involved and what to do, on the console.
void BootStickExplainRefusal(BootVolumeResult result);
// The scan could not call this disk unrelated: it carries the boot identity or
// did not answer. Nothing may mount or write it as an ordinary stick.
bool BootStickDiskWithheld(const Device* disk);
// Matches xHCI storage names, usb0 through usb99.
inline unsigned BootStickUsbDiskName(unsigned index,char* name) {
    name[0]='u';name[1]='s';name[2]='b';
    unsigned end=3;
    if(index>=10)name[end++]=char('0'+index/10);
    name[end++]=char('0'+index%10);
    name[end]='\0';
    return end;
}
int BootStickDiskIndex();
constexpr uint32_t BootStickGptEntryLimit = 128;
struct BootStickGptEntry {
    uint64_t first, last; // inclusive, in 512-byte LBAs
    uint32_t number;
    char type[37], name[37]; // canonical GUID and GPT label
    bool loaderVolume;
};
// Inventory of the loader's actual USB disk. No partitions are mounted.
int BootStickGptEntries(BootStickGptEntry* rows, uint32_t capacity, char disk[6]);
// Read-only read of a small file in the loader volume root (arms RO, reads, disarms). 0 = read.
int BootStickReadRootFile(const char* name, char* buf, uint32_t cap, uint32_t* len);
// Read one whole fixed-size archive entry through the identified read-only ESP.
// UINT64_MAX selects the newest complete slot. Partial trailing bytes are excluded.
int BootStickReadFeatureHistory(uint64_t slot, void* bytes, uint64_t& actual, uint64_t& count);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
void BootStickDrainPairedReceiver(uint64_t incarnation);
int BootStickReadPairedStatus(BrookPairedStickStatus& status);
#endif
// BROOK_IOCTL_BOOT_STICK_*; caller has checked CAP_SYS_ADMIN.
int BootStickIoctl(uint32_t cmd, uint64_t arg, bool (*copyOut)(uint64_t, const void*, uint64_t),
                   bool (*copyIn)(void*, uint64_t, uint64_t));
}
