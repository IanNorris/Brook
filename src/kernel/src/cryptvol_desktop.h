#pragma once
// Desktop view of the unlocked BRKVOL1 data volume (14 Dec).
//
// The volume is mounted at /mnt/crypt (proof tools, brkvolctl, docs and the
// clean-state tracking all name it). Files lists local mounts through GIO's
// own Unix volume monitor, which shows only mounts under /media,
// /run/media/$USER and $HOME and names them after the mount directory. It
// never reads x-gvfs-show or x-gvfs-name (only GVfs's udisks2 monitor does,
// and Brook has no udisks), so mount options cannot surface /mnt/crypt.
//
// Instead the same filesystem is attached a second time at /media/Encrypted:
// one shared backing (the VFS refcounts it), two mount-table rows. Files
// shows "Encrypted"; /mnt/crypt stays where everything expects it. Removing
// the view only drops its row; the backing stays mounted at /mnt/crypt.
// Unmount from Files is refused: the kernel lets the desktop user unmount
// only volumes the /media automounter created (volumes.cpp), so umount2
// returns EPERM and brook-media-umount falls through to util-linux, which
// refuses ("must be superuser to unmount").
#include "mount_namespace.h"
#include "vfs.h"
#include "volume_probe.h"

namespace brook {

inline constexpr char CryptVolMountPoint[] = "/mnt/crypt";
inline constexpr char CryptVolDesktopName[] = "Encrypted";
inline constexpr uint64_t CryptVolDesktopAttributes = MountNoSuid | MountNoDev;

// The formatter (brkvol_ext2_format.h) and mkfs leave the root directory
// root:root 0755, which the desktop user cannot write. A root still in
// exactly that state is given to the desktop user on a writable mount; any
// other owner or mode was chosen deliberately and is left alone.
inline bool CryptVolRootNeedsDesktopOwner(const VnodeStat& root) {
    return root.isDir && root.uid == 0 && root.gid == 0 && (root.mode & 07777) == 0755;
}

// Attach the mounted filesystem (fsName, drive) at /media/Encrypted, or
// /media/Encrypted-2 ... if a removable volume already took the name.
// path receives the chosen mount point; false if none was published.
inline bool CryptVolPublishDesktopView(const char* fsName, uint8_t drive, bool readOnly,
                                       char* path, uint32_t capacity) {
    if (!path || capacity < 32) return false;
    path[0] = 0;
    char name[24];
    for (uint32_t i = 0; i < sizeof(name); ++i) if (!(name[i] = CryptVolDesktopName[i])) break;
    char candidate[32];
    auto build = [&](const char* leaf) {
        const char prefix[] = "/media/";
        uint32_t at = 0;
        for (; prefix[at]; ++at) candidate[at] = prefix[at];
        for (uint32_t i = 0; leaf[i] && at + 1 < sizeof(candidate); ++i) candidate[at++] = leaf[i];
        candidate[at] = 0;
    };
    auto taken = [&](const char* leaf) {
        build(leaf);
        const uint32_t count = VfsMountMaxSlots();
        for (uint32_t i = 0; i < count; ++i) {
            const auto snap = VfsMountSnapshotAt(i);
            if (!snap.used) continue;
            uint32_t k = 0;
            while (snap.mountPoint[k] && snap.mountPoint[k] == candidate[k]) ++k;
            if (snap.mountPoint[k] == candidate[k]) return true;
        }
        return false;
    };
    if (!VolumeUniqueName(name, sizeof(name), taken)) return false;
    build(name);
    const uint64_t attributes = CryptVolDesktopAttributes | (readOnly ? MountReadOnly : 0);
    if (!VfsMountConfigured(candidate, fsName, drive, attributes)) return false;
    for (uint32_t i = 0; i < capacity; ++i) if (!(path[i] = candidate[i])) break;
    return true;
}

// Drop the desktop view before /mnt/crypt itself is unmounted, so that
// unmount really releases the backing. path is cleared on success.
inline bool CryptVolWithdrawDesktopView(char* path) {
    if (!path || !path[0]) return true;
    if (!VfsUnmount(path)) return false;
    path[0] = 0;
    return true;
}

} // namespace brook
