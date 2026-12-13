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
// extents of partitions allowed read-write, and every read-only partition is
// sealed itself (DeviceSealReadOnly). Seals are permanent until reboot, so the
// GPT/MBR and every read-only volume cannot be written through any alias,
// whatever a filesystem driver does.
// Read-write policy (VolumeDecideWrite, volume_probe.h): FAT12/16/32 and clean
// ext2 are read-write by default; /etc/brook-volumes-ro (UUIDs, or "*") opts
// out; /etc/brook-volumes-rw (UUIDs) also admits ext3 and multi-boot sticks.
// Never written: NTFS, exFAT, ext4, BitLocker, any volume on a disk holding
// NTFS/BitLocker or a Microsoft GPT partition type, an unclean ext2/3.
// Multi-boot sticks (E2B \_ISO, Ventoy, YUMI, grub4dos) are read-only unless
// allowlisted. Mounting and reading never write: FatFs writes nothing until a
// file changes, ext2 mounts here keep no access times.
// USB-system machines (the RTX): the xHCI driver refuses USB writes outside
// its windows; each read-write stick volume gets a per-device volume window
// over exactly its extent, opened before mounting and closed at unmount or
// removal. The driver refuses volume windows on the boot/system disk.
// Generic installs (the Dell): a USB disk leaves the generic storage
// dispatcher (DeviceGenericReleaseRemovable) only after the boot disk is
// pinned and only if no checked volume refers to it.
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
// umount(2) of an automounted volume, by its exact /media path. Unmounts
// (never lazily: EBUSY while files are open), closes the volume's write
// window and seals it read-only until it is plugged in again. Returns 1 when
// the path is not a scan/hotplug automount (the caller applies its usual
// rules; for an unprivileged caller -1/EPERM), else 0 or a negative errno.
// privileged: the caller holds CAP_SYS_ADMIN; otherwise the syscall has
// already checked that it is the desktop user in the initial namespace.
int VolumesUnmount(const char* path, bool privileged);
// The /media path of a mounted volume on this device; false if not mounted.
bool VolumesMountPath(Device* device, char* out, uint32_t capacity);
// /proc/brook_volumes text. Returns bytes written (NUL-terminated).
uint32_t VolumesFormat(char* out, uint32_t capacity);
} // namespace brook
