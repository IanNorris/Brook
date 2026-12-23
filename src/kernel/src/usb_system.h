#pragma once

#include "device.h"

namespace brook {
struct Device;
struct Vnode;

extern "C" bool UsbSystemRequested();
void UsbSystemConfigure();
// Repeats why the desktop is stopped, if it is: later boot output scrolls the
// first message out of the console before anyone can read it.
void UsbSystemStatusLine();
bool UsbSystemBoot(uint8_t* nextDrive);
// After UsbSystemBoot: seal the boot disk outside P1, BROOK_SYSTEM and the
// identified encryption target (usb_disk_seal_map.h), then register entries
// 3.. as <disk>p<N>, seal each one except the target and mount NTFS read-only.
void UsbSystemExposeDataPartitions(uint8_t* nextDrive);
bool UsbSystemAllowsBootUpdates(Device* disk,uint64_t start,uint64_t length);
bool UsbSystemUasImageDefault(bool& enabled);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
// Process context only. Check again before using a previously admitted worker.
bool UsbSystemPairingBackingAvailable();
// Returns an owned directory vnode from the exact checked mount publication.
Vnode* UsbSystemPairingOpenRoot();
// The checked mount publication behind the backing, or 0 when unavailable.
uint64_t UsbSystemPairingCheckedVolume();
#endif

// An old module can only run its marker-selected behavior. Never call it on
// behalf of an explicit on or off request that it cannot read or confirm.
inline int UsbSystemSelectTransport(Device* device, bool requested, UsbSystemTransportPolicy& policy) {
    const int result = device->ops->ioctl(device, DEVICE_IOCTL_USB_SYSTEM_TRANSPORT_POLICY, &policy);
    if (result == -95 && policy.observed == UsbSystemTransport::Unknown && !requested)
        return device->ops->ioctl(device, DEVICE_IOCTL_USB_SYSTEM_TRANSPORT, nullptr);
    return result;
}
int UsbSystemFinalSync(int syncError);
// A not-clean BROOK_SYSTEM with the pinned checker available leaves boot
// pending: start the repair thread instead of the boot script. It runs
// e2fsck -p -f, then mounts and runs /boot/INIT.RC, reboots, or keeps the
// refusal and starts the kernel console.
bool UsbSystemRepairPending();
bool UsbSystemStartRepair();
// QEMU seal fixture builds only (BROOK_USB_SEAL_TEST_HOOKS); false otherwise.
bool UsbSealTestRunsBootInit();
// kernel.cpp: home preparation, repeated once the persistent home is bound.
void UsbSystemPrepareDesktopHome();

struct UsbSystemStatus {
    const char* stage="absent";
    // none, disabled, unavailable, pending, running, repaired, reboot, refused
    const char* fsck="none";
    bool configured=false, parsed=false, window=false, mounted=false;
    bool profileTransferReady=false;
    bool dirty=false, clean=false, uncertain=false, finalAttempted=false;
    int disk=-1, error=0, finalError=0, fsckExit=-1;
    uint64_t firstLba=0, sectors=0, reads=0, writes=0, flushes=0, errors=0;
    char partitionGuid[33]{}, fsUuid[33]{};
};
UsbSystemStatus UsbSystemRead();

#if defined(BROOK_VOLUME_ENCRYPTION)
struct UsbEncryptedTarget;
enum class UsbEncryptedTargetCheck : uint8_t;
// Admit one BRKVOL target partition on the attested system disk: validate both
// live GPT copies and the exact entry, register the private view, install its
// write lease, then open the driver window. Permanent for this boot; a second
// call must name the same extent. Returns the view or nullptr with a reason.
struct UsbBrkvolAdmission {
    Device* view = nullptr;
    const char* stage = "";
    int error = 0;
    UsbEncryptedTargetCheck check{};
};
UsbBrkvolAdmission UsbSystemAdmitBrkvolTarget(const UsbEncryptedTarget& target);

// Read-only owner receipt of the system disk (no writes, no window changes).
struct UsbBrkvolReceiptEntry {
    uint32_t number;
    uint8_t type[16], guid[16];
    uint64_t first, last;
    char name[37];
    bool system, boot, basicData;
    char signature[16];   // what the first sectors look like (read-only probe)
};
struct UsbBrkvolReceipt {
    int error = 0;
    const char* stage = "";
    UsbStorageIdentity identity{};
    int identityError = 0;
    uint32_t blockSize = 0;
    uint64_t sectors = 0;
    uint8_t diskGuid[16]{};
    bool bothCopiesValid = false;
    uint32_t entryCount = 0;
    UsbBrkvolReceiptEntry entries[16]{};
    bool targetAdmitted = false;
    uint64_t targetFirst = 0, targetSectors = 0;
};
void UsbSystemBrkvolReceipt(UsbBrkvolReceipt& out);
#endif
bool UsbSystemTiming(UsbStorageTiming* out);
int UsbSystemBenchRead(uint64_t at,void* data,uint32_t bytes);
}
