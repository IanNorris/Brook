#pragma once
// volumes.h -- removable-volume discovery and automount (/media/<label>).
//
// Candidates are whole disks named usbN (USB mass storage/UAS) and virtioN.
// Internal disks (ahciN; NVMe has no driver) are listed but never read.
// A disk is skipped when it holds the boot partition, any filesystem mounted
// by another subsystem (BROOK.MNT, /nix, /boot, cryptvol, live store), or an
// encrypted (BRKVOL1/LUKS) partition.
//
// Write safety is enforced in the block layer before any filesystem driver
// sees the disk: the whole parent disk is sealed (DeviceSealRanges) except the
// extents of partitions explicitly allowed read-write, and every read-only
// partition is sealed itself (DeviceSealReadOnly). Seals are permanent until
// reboot, so the GPT/MBR and every read-only volume cannot be written through
// any alias, whatever a filesystem driver does. NTFS is always read-only.
// A volume is read-write only when its filesystem UUID is listed in
// /etc/brook-volumes-rw, its filesystem is FAT or ext2/ext3, and the disk
// driver itself admits writes (USB-system machines keep USB read-only).
//
// The boot flag `volume-automount` (default on) disables discovery; NTFS
// partitions that older code paths always mounted (the RTX boot disk P3,
// BROOK.MNT probing) are still mounted read-only and listed.
#include <stdint.h>

namespace brook {
struct Device;

enum class VolumeOrigin : uint8_t { Scan, Hotplug, BootProbe, UsbSystem };

// After every boot storage mount: read the flag, scan candidate disks and
// start the hotplug worker (insert mounts, removal detaches lazily).
void VolumesBootScan();
// One NTFS (or BitLocker) volume found by an older boot path. Seals it,
// mounts it read-only at /media/<label or device name> and records it.
// Returns true when mounted.
bool VolumesMountNtfs(Device* device, VolumeOrigin origin);
// The /media path of a mounted volume on this device; false if not mounted.
bool VolumesMountPath(Device* device, char* out, uint32_t capacity);
// /proc/brook_volumes text. Returns bytes written (NUL-terminated).
uint32_t VolumesFormat(char* out, uint32_t capacity);
} // namespace brook
