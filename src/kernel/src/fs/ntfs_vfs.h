#pragma once
// ntfs_vfs.h -- read-only NTFS filesystem ("ntfs") for the Brook VFS.
//
// Read-only is structural:
//  * the parser (ntfs_volume.cpp) only receives a read callback;
//  * this adapter calls only Device read operations, never DeviceWrite;
//  * every vnode/object/filesystem mutation returns -EROFS, and write_fenced
//    reports the backing as fenced so the VFS forces MountReadOnly on every
//    attachment, including bind mounts;
//  * before the first byte is read, the block device is sealed read-only in
//    the block layer (DeviceSealReadOnly) until reboot, which refuses writes
//    through the partition and through its parent disk aliases.
#include <stdint.h>
#include "ntfs_volume.h"

namespace brook {
struct Device;
struct VfsFsOps;

void NtfsVfsRegister();
const VfsFsOps* NtfsVfsOperations();
// Read and classify the first sector of a block device. Reads only.
NtfsProbeResult NtfsProbeDevice(Device* device);
// Boot probing: seal the device and mount it read-only at /media/<device>.
// Returns true when mounted. BitLocker volumes are sealed and refused.
bool NtfsAutomount(const char* label, Device* device, uint8_t drive);
// mount(2): create an unattached mount instance (device sealed first).
// Negative errno on failure. The VFS owns the instance once it is published;
// otherwise release it with NtfsDestroyInstance.
int NtfsCreateInstance(Device* device, void** instance);
// Point an unused legacy drive number at a device for VfsMountConfigured("ntfs").
bool NtfsBindDrive(uint8_t drive, Device* device);
// The device bound to a legacy drive number (storage policy lookups).
Device* NtfsBoundDevice(uint8_t drive);
void NtfsDestroyInstance(void* instance);
// UTF-8 volume label of an unpublished or published instance; false if empty.
bool NtfsInstanceLabel(void* instance, char* out, uint32_t capacity);
} // namespace brook
