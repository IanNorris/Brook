# VFS Subsystem — Brook OS

## Overview

The Virtual File System (VFS) provides a unified path-based namespace over multiple
filesystem implementations. Kernel code and syscalls operate on Vnodes — opaque handles
with a vtable for read/write/readdir/stat operations. The VFS dispatches operations to
the correct filesystem driver based on mount-point prefix matching.

**Files:**
| File | Lines | Purpose |
|------|-------|---------|
| `vfs.h` | ~190 | Vnode/VnodeOps/VfsFsOps structs, public API |
| `vfs.cpp` | ~575 | Mount table, path resolution, dispatch layer |
| `ext2_vfs.cpp` | ~2440 | Ext2 read/write filesystem driver |
| `ext2_vfs.h` | ~20 | Ext2 driver registration and globals |
| `fatfs_vfs.cpp` | ~570 | FAT32 filesystem driver (boot partition) |
| `procfs.cpp` | ~1290 | /proc virtual filesystem |
| `procfs_vfs.cpp` | ~50 | Procfs VfsFsOps adapter |

## Architecture

```
┌──────────────┐
│  Syscalls    │  open/read/write/close/stat/readdir/unlink/mkdir/rename
│  (syscall.cpp)│
└──────┬───────┘
       │  VfsOpen(path) / VfsRead(vn,...) / etc.
┌──────┴───────┐
│  VFS Layer   │  Mount table (8 entries max), longest-prefix matching
│  (vfs.cpp)   │  Path → MountEntry → relPath → driver dispatch
└──────┬───────┘
       │  VfsFsOps vtable callbacks
┌──────┼───────────────┬───────────────┐
│  ext2_vfs    │  fatfs_vfs    │  procfs_vfs   │
│  /nix, /home │  /boot (ESP)  │  /proc        │
│  Read/Write  │  Read/Write   │  Read-only     │
│  Symlinks    │  FAT32+LFN    │  Dynamic gen   │
└──────────────┴───────────────┴───────────────┘
       │
┌──────┴───────┐
│  Block Layer │  virtio-blk / ramdisk
└──────────────┘
```

## Mount Table

- Heap-allocated attachment records with stable addresses while held paths/vnodes exist
- Attachments retain shared driver/device backing; additional attachments do not remount the driver
- Retained-object lookup follows attachment edges, preserving overmount and directory-handle identity
- Legacy global name dispatch follows visible edges, with prefix matching only for unsupported retained backends
- The registry is still the initial global topology; per-process namespace integration is pending
- Enumeration copies are individually synchronized; concurrent mutation can omit or repeat entries across calls
- Mount/unmount at runtime via `VfsMount()` / `VfsUnmount()`

### Typical Mount Layout
| Mount Point | Filesystem | Device | Purpose |
|-------------|-----------|--------|---------|
| `/boot` | fatfs | drive 0 | ESP (UEFI boot partition) |
| `/nix` | ext2 | drive 1 | Nix store + closures |
| `/proc` | procfs | — | Virtual process info |
| `/home` | ext2 | drive 1 | User home directory |

### Compatibility paths (`/bin`, `/usr/bin`)

The FAT root initrd cannot hold symlinks, so `compat_paths.cpp` mounts one
small root-owned 0755 tmpfs (nodev, nosuid, 64 KiB quota) per directory in
`kCompatPathLinks` (`compat_paths.h`) right after `/dev/shm`, on both the
QEMU and Dell initrds: `/bin/sh -> /nix/profile/bin/sh` and
`/usr/bin/env -> /nix/profile/bin/env`. Missing mount points are created in
the RAM initrd; an existing non-empty directory or non-directory is left
unmasked. Non-root cannot add entries; root can. These mounts are registered
with `VfsPathBrokerTransparentRegister`, so the historical exec/stat aliases
(`/bin/bash` -> `/boot/BIN/bash`, busybox applets) still apply for names not
present in them; other directories bound over them mask aliases as before.
Mount namespaces copy them like any mount. `/lib64/ld-linux-x86-64.so.2` is a
candidate table entry, but provider initrds already ship a real FAT `/lib64`.

## Vnode Model

```c
struct Vnode {
    const VnodeOps* ops;    // vtable: open/read/write/readdir/close/stat
    VnodeType       type;   // File, Dir, Device
    void*           priv;   // FS-private (e.g. ext2 inode state, FIL*)
    uint32_t        refCount; // for fork/dup sharing
    uint64_t        cacheId;  // unique file identity for block cache dedup
};
```

Callers own the Vnode pointer — call `VfsClose()` to release it. Fork/dup
increment `refCount`; the vnode is freed only when refCount reaches 0.

## Filesystem Driver Interface (VfsFsOps)

Each driver registers via `VfsRegisterFs(name, ops)`:

| Callback | Purpose |
|----------|---------|
| `mount(pdrv, mountPriv)` | Initialize driver state for this mount |
| `unmount(mountPriv)` | Clean up driver state |
| `open(mountPriv, pdrv, relPath, flags)` | Open file/directory → Vnode* |
| `stat_path(mountPriv, pdrv, relPath, st)` | Stat without opening |
| `lstat_path(...)` | Stat without following final symlink |
| `unlink(mountPriv, pdrv, relPath)` | Delete a file |
| `mkdir(mountPriv, pdrv, relPath)` | Create a directory |
| `rename(mountPriv, pdrv, old, new)` | Rename/move |
| `symlink(mountPriv, pdrv, target, link)` | Create symbolic link |
| `readlink(mountPriv, pdrv, path, buf, sz)` | Read symlink target |
| `chmod(mountPriv, pdrv, relPath, mode)` | Change file permissions |
| `chown(mountPriv, pdrv, relPath, uid, gid)` | Change file ownership |
| `sync(mountPriv)` | Flush dirty metadata to disk |

The ext2 driver enforces Unix permission checks on `open()` — access is denied
if the caller's euid/egid lacks the required read/write bits in the inode's
`i_mode`. Permission checks are skipped for paths under `/nix` (read-only
store). chmod and chown modify the on-disk inode and flush via `sync()`.

## Open Flags

| Flag | Value | Meaning |
|------|-------|---------|
| `VFS_O_READ` | 0x00 | Read-only (default) |
| `VFS_O_WRITE` | 0x01 | Write access |
| `VFS_O_CREATE` | 0x02 | Create if not exists |
| `VFS_O_TRUNC` | 0x04 | Truncate existing file |
| `VFS_O_APPEND` | 0x08 | Seek to end after open |

## Ext2 Driver

The ext2 driver provides full read/write support for Linux ext2 filesystems.

### Features
- Superblock parsing and block group descriptor table
- Inode lookup with directory traversal
- Block mapping: direct (0–11), indirect, doubly-indirect, triply-indirect
- Block/inode allocation from bitmaps (first-fit within group)
- File read and write (extending files, allocating new blocks)
- Directory operations: create entries, remove entries, rename
- Symbolic link resolution (up to 8 levels)
- `mkdir`, `unlink`, `rename`, `symlink`
- Automatic dirty metadata flush via `sync()`

### Locking
- Single `KRwLock` (`g_ext2Lock`) protects all metadata operations
- Read lock for: reads, stat, readdir
- Write lock for: write, unlink, mkdir, rename, symlink, block/inode alloc
- `Ext2ForceUnlockForPid()`: emergency unlock on process death (prevents deadlock)

### Block Cache Integration
- 4096-entry block cache shared across all ext2 mounts
- Entries keyed by (device, blockNumber)
- Write-back: dirty blocks flushed on sync or eviction
- Reduces disk I/O for repeated reads of metadata and small files

### Limitations
- No journaling (ext3/ext4 journal is ignored)
- No extended attributes
- No sparse file support
- Single global lock limits concurrent I/O throughput

### Linux xattr syscall compatibility

The x86-64 get, list, set and remove xattr calls resolve the requested path
or open descriptor. The `l*` variants act on the final symlink itself.
Existing targets return `EOPNOTSUPP` because Brook VFS has no xattr backend.
Mutations on a read-only mount return `EROFS`. Extended attributes remain
unavailable on ext2, FAT and tmpfs. The ext4 module does not export the
vendored library's xattr routines through Brook VFS. No call stores metadata.
The limited IA-32 WoW64 entry does not implement these syscalls.

## FAT32 Driver

Wraps the FatFS library for FAT32/FAT16 access (typically the UEFI boot partition).

### Features
- FAT32 with long filename (LFN) support
- Read, write, create, delete, mkdir, rename
- Directory iteration via FatFS `f_readdir`

## Procfs Driver

Virtual filesystem generating process and system information on the fly.

### Global Files (`/proc/`)
| File | Content |
|------|---------|
| `stat` | Per-CPU tick counters (user/nice/system/idle), fork count |
| `meminfo` | PMM totals, Cached (file and executable page caches), MemAvailable (free pages plus executable pages held only by the cache), and other kernel memory classes |
| `uptime` | Seconds since boot, idle time (from per-CPU counters) |
| `version` | Kernel version string |
| `loadavg` | Approximate load average |
| `cpuinfo` | Per-CPU model name, MHz, features |
| `modules` | Loaded kernel modules (name, size, state) |
| `mounts` | Mounted filesystems (device, mountpoint, type) |
| `diskstats` | Block device I/O statistics (reads, writes, sectors) |
| `filesystems` | Registered filesystem drivers |
| `net/dev` | Per-interface traffic counters (bytes/packets Rx/Tx) |
| `net/tcp` | TCP socket table (Linux-compatible format) |
| `net/udp` | UDP socket table |
| `net/sockstat` | Socket count summary (TCP, UDP, RAW in-use) |

### Per-PID Files (`/proc/[pid]/`)
| File | Content |
|------|---------|
| `stat` | PID, name, state, ppid, threads, utime, stime, vsize, rss |
| `status` | Human-readable: Name, Pid, PPid, Pgid, Sid, VmSize, VmRSS, Threads |
| `statm` | Memory usage in pages |
| `cmdline` | NUL-terminated command name |
| `maps` | VM map (heap and stack regions) |
| `exe` | Executable path |
| `cwd` | Current working directory |
| `limits` | Resource limits (open files, stack, data, max processes) |
| `fd/` | Directory listing open file descriptors (entries are fd numbers, reading shows target path/type) |

### Special Paths
- `/proc/self` → resolves to current process's PID directory

## Device directory (`/dev`)

`/dev` is a boot-mounted tmpfs instance (`devtmpfs.cpp`, reported as `tmpfs`,
`nosuid` only) that covers the initrd's FAT `/DEV`. It is seeded before the
canonical device/DRM anchors are pinned with real inodes:

| Entry | Type | Device |
|-------|------|--------|
| `null`, `zero`, `full`, `random`, `urandom` | char 0666 | 1:3, 1:5, 1:7, 1:8, 1:9 |
| `tty` (0666), `console` (0600) | char | 5:0, 5:1 |
| `dsp` | char 0666 | 14:3 (metadata for the canonical audio broker) |
| `fd`, `stdin`, `stdout`, `stderr` | symlink | `/proc/self/fd[/0-2]` |
| `shm` (01777), `dri` (0755) | directory | `/dev/shm` tmpfs mountpoint; DRM anchor |

The standard character devices are ordinary tmpfs inodes (`TmpfsSeedEntry`,
only on the instance from `TmpfsCreateDeviceDirectory`). Userspace `mknod`
stays FIFO-only. Their `st_rdev` selects the driver: after the ordinary retained VFS open,
`OpenCharacterDevice` (`syscall_open.cpp`) maps 1:3/1:5/1:7/1:8/1:9/5:0/5:1 to
the existing descriptor types and anything else to ENXIO. Because the device
is a property of the inode, not of its name, stat/access/O_PATH work, and a
bind of `/dev` (bubblewrap `--dev-bind`) or of single nodes onto files
(`--dev`) keeps working in any mount namespace. Opening a device through a
NODEV mount is EACCES. Like FIFOs and sockets, character devices ignore
`O_TRUNC` and stay writable on read-only mounts.

Brook-specific names (`/dev/fb0`, `/dev/keyboard`, `/dev/klog`, `/dev/dsp`,
guard and maintenance nodes) and the DRM render nodes are still served by path
text. DSP also has a static boot inode so stat, access and directory
enumeration agree with descriptor metadata. The canonical audio open still
checks the applicable NODEV flag and returns ENODEV if no audio driver is
registered. DSP activation remains exclusive to the canonical path broker.
The boot `/dev` attachment and whole binds of it are registered with
`VfsPathBrokerTransparentRegister`, so they do not mask those names.

## Public API

| Function | Description |
|----------|-------------|
| `VfsInit()` | Initialize mount table |
| `VfsMount(point, fsName, pdrv)` | Mount a filesystem |
| `VfsUnmount(point)` | Unmount |
| `VfsOpen(path, flags)` | Open file → Vnode* (caller owns) |
| `VfsRead(vn, buf, len, offset)` | Read from vnode |
| `VfsWrite(vn, buf, len, offset)` | Write to vnode |
| `VfsReaddir(vn, out, cookie)` | Read directory entry |
| `VfsStat(vn, st)` | Stat a vnode |
| `VfsStatPath(path, st)` | Stat by path (no open) |
| `VfsLstatPath(path, st)` | Lstat by path (no follow symlink) |
| `VfsUnlink(path)` | Delete file |
| `VfsMkdir(path)` | Create directory |
| `VfsRename(old, new)` | Rename |
| `VfsSymlink(target, link)` | Create symlink |
| `VfsReadlink(path, buf, sz)` | Read symlink target |
| `VfsClose(vn)` | Release vnode |
| `VfsSync(vn)` | Flush pending writes |

## Known Limitations

1. **Max 8 mounts**: Fixed table size. Adequate for current use.
2. **No inotify/dnotify**: No filesystem change notifications.
3. **Hard links**: `link`/`linkat` are implemented by the retained-object
   `link` callback on ext2 and tmpfs only (others return EOPNOTSUPP). tmpfs
   separates names (`Entry`) from inodes (`Node`): every entry owns one inode
   reference, `nlink` counts non-directory names, and data lives until the
   last name and the last open reference are gone. Directory hard links are
   refused (EPERM); cross-attachment links return EXDEV. A hard-linked tmpfs
   inode reports its oldest surviving name via `object_path`, while
   `entry_parent` refuses (EOPNOTSUPP) rather than guess between names.
4. **No file locking**: No flock/fcntl advisory locks.
5. **Single ext2 lock**: All ext2 operations serialize globally. Performance
   impact mitigated by block cache but heavy concurrent I/O will bottleneck.
6. **tmpfs**: `/tmp` and other tmpfs mounts are memory-backed (`tmpfs.cpp`).

### Security Notes
- No permission checks on /proc — any process can read any `/proc/[pid]/*`
- Kernel pointers exposed in `/proc/[pid]/maps` (acceptable for hobby OS)
