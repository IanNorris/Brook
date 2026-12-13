#pragma once

// ext2_vfs.h — Ext2 filesystem driver for Brook VFS.

#include <stdint.h>

namespace brook {

struct Device;
#if defined(BROOK_GENERIC_INSTALL)
// Only VFS may stage the backing under its namespace mutation lock. Abandoning
// an unpublished backing never flushes or removes a drive-table entry.
bool Ext2OpenUnpublishedCheckedBacking(uint8_t drive, Device* data, void** instance);
void Ext2DiscardUnpublishedCheckedBacking(void* instance);
void Ext2PublishCheckedBacking(uint8_t drive, void* instance);
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY)
struct MountNamespace;
struct VfsPath;
bool Ext2MountGuardProfile(MountNamespace* ns,const VfsPath& target,Device* device,uint8_t& drive);
#endif

// Cumulative mount-lifetime diagnostics, snapshotted under the filesystem lock.
struct Ext2SyncProbe {
    uint64_t autoCount, fsyncCount, mountCount, errors, waitNs, autoNs, fsyncNs, mountNs;
    uint32_t autoOps, pendingOps;
    uint64_t backgroundCount, backgroundNs;
    bool backingDirty, writeFailed, syncErrorPending;
    // 13 Dec: syncs for O_SYNC/O_DSYNC writes and for O_APPEND log writes.
    uint64_t osyncCount, osyncNs, logCount, logNs;
};
bool Ext2GetSyncProbe(uint8_t pdrv, Ext2SyncProbe& out);
// Set a mounted drive's automatic sync interval (alloc/free operations).
// Used by cryptvol to fall back to 256 when no boot checker is available.
bool Ext2SetAutoSyncOps(uint8_t pdrv, uint32_t ops);
struct Ext2WritebackProbe {
    uint64_t capacity, queued, records, inputs, merges, writes, bytes;
    uint64_t drains, capacityDrains, syncDrains, backgroundDrains, errors;
};
bool Ext2GetWritebackProbe(uint8_t pdrv,Ext2WritebackProbe& out);
void Ext2StartWriteback();
bool Ext2BootWritebackAdmitted();
void Ext2StopWriteback();
void Ext2TryReclaimBlockCache(uint32_t limit);

// Register "ext2" filesystem driver with the VFS.
void Ext2VfsRegister();
// Boot-only admission check; a later bind still independently refuses reuse.
bool Ext2DriveAvailable(uint8_t pdrv);
// Call once after fw_cfg initialization and before mounting block devices.
void Ext2ConfigureAutoSync();

// Force-release the ext2 lock if held by a dying process.
void Ext2ForceUnlockForPid(uint32_t pid);

// Change inode mode (permissions only, preserves type bits).
// Returns 0 on success, -errno on failure.
int Ext2Chmod(const char* path, uint16_t mode);

// Change inode uid/gid. Pass (uint32_t)-1 to leave unchanged.
int Ext2Chown(const char* path, uint32_t uid, uint32_t gid);

// Mark an ext2 mount (by pdrv) as skipping permission checks.
// Used for /nix — packages must remain world-accessible regardless of user.
void Ext2SetSkipPermChecks(uint8_t pdrv, bool skip);
// Mounts of this drive made after the call never update access times, so a
// read never writes the device (removable automounts).
void Ext2SetDriveNoAtime(uint8_t pdrv, bool noAtime);

} // namespace brook

// Bind a block device to an ext2 physical-drive slot (0-based).
// Must be called before VfsMount(..., "ext2", pdrv).
extern "C" bool Ext2BindDevice(uint8_t pdrv, brook::Device* dev);
extern "C" brook::Device* Ext2BoundDevice(uint8_t pdrv);
