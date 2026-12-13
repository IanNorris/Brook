#pragma once

#include <stdint.h>
#include "device.h"

// FatFS glue — binds our Device registry to FatFS's diskio interface.
//
// Usage:
//   FatFsBindDrive(0, ramdiskDevice);   // map physical drive 0 → device
//   FATFS fs; f_mount(&fs, "0:", 1);    // mount volume "0:" on drive 0

extern "C" {
#include "ff.h"
}

namespace brook {

// Bind a block Device to a FatFS physical drive number (0-3).
// Must be called before f_mount() for that drive.
bool FatFsBindDrive(uint8_t pdrv, Device* dev);
// Boot's explicit USB read-only policy follows every FAT attachment.
bool FatFsBindBootReadOnlyDrive(uint8_t pdrv, Device* dev);
// Boot-stick update gate only: flip an existing, unmounted, non-exclusive
// binding of `dev` between read-only and writable.
bool FatFsSetBootStickWritable(uint8_t pdrv,Device* dev,bool writable,uint64_t ownerIncarnation=0);
bool FatFsBootStickHasOwner(uint8_t pdrv);
// The boot owner already holds a private block reservation. Atomically
// acquire the unmounted read-only binding without publishing it to VFS.
bool FatFsAcquirePrivateBootWriter(uint8_t pdrv, Device* dev);
void FatFsReleasePrivateBootWriter(uint8_t pdrv);
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
bool FatFsAcquireGenericEspWriter(uint8_t pdrv, Device* esp, uint64_t writer);
void FatFsReleaseGenericEspWriter(uint8_t pdrv, uint64_t writer);
#if defined(BROOK_GENERIC_INSTALL)
bool FatFsAcquireGenericEspReader(uint8_t pdrv, Device* esp);
void FatFsReleaseGenericEspReader(uint8_t pdrv, Device* esp);
#endif
#endif
// Boot-only reservation for a pinned device. The slot cannot be rebound and
// the same Device cannot be bound elsewhere for the remainder of this boot.
// Ordinary FatFsAcquireDrive cannot acquire this slot. Exclusive acquisition
// is one-shot until reboot, including on mount/setup failure.
bool FatFsBindExclusiveDrive(uint8_t pdrv, Device* dev);
// Removable volumes: forget every unmounted, unreserved binding of dev (for
// example the boot probe's writable binding of a partition without BROOK.MNT)
// so it can be bound read-only. Slot 0 (the boot ramdisk) is never touched.
void FatFsReleaseIdleBinding(Device* dev);
bool FatFsAcquireExclusiveDrive(uint8_t pdrv, Device* expected, bool* readOnly);
int FatFsFlushDrive(uint8_t pdrv);
// Borrow a pathname for one synchronous FatFS operation under the filesystem
// lock. Raw boot-time FatFS callers may have no pathname.
const char* FatFsCurrentWritePath();
// One actual FatFS instance per drive. Keeps the binding and its immutable
// read-only capability stable until the last retained mount is destroyed.
bool FatFsAcquireDrive(uint8_t pdrv, bool* readOnly, bool* bootUpdate = nullptr);
void FatFsReleaseDrive(uint8_t pdrv);
bool FatFsDriveReadOnly(uint8_t pdrv);
// Borrowed boot-lifetime binding; caller retains the FAT mount/lease.
Device* FatFsBoundDevice(uint8_t pdrv);
#if defined(BROOK_EFI_SHUTDOWN_TEST)
bool FatFsInjectRamWriteFailureForTest();
#endif

} // namespace brook
