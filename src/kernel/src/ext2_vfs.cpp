#include "path_buffer.h"
#include "process_user_namespace.h"
// ext2_vfs.cpp — Ext2 filesystem driver for Brook VFS (read/write).
//
// Implements: superblock parsing, inode lookup, block mapping (direct/indirect/
// doubly-indirect/triply-indirect), directory traversal, symlink resolution,
// block/inode allocation from bitmaps, file write, mkdir, unlink, rename,
// symlink creation, and the VfsFsOps vtable.

#include "ext2_vfs.h"
#include "ext2_options.h"
#include "fs/write_behind_queue.h"
#include "fs/ext2_sequential_read.h"
#include "vfs.h"
#include "vfs_object.h"
#include "mount_namespace.h"
#include "memory/file_object.h"
#include "memory/file_page_cache.h"
#include "device.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "device_storage_policy.h"
#endif
#include "kprintf.h"
#include "process.h"
#include "process_fs.h"
#include "memory/heap.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "serial.h"
#include "panic.h"
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
#include <cstring>
#else
#include "string.h"
#endif
#include "sync/krwlock.h"
#include "spinlock.h"
#include "rtc.h"
#ifndef BROOK_HOST_TEST
#include "apic.h"
#include "boot_features.h"
#include "fw_cfg.h"
#include "scheduler.h"
#endif

namespace brook {

// Verbose tracing (per-file kernel debug prints).  Default off because each
// SerialPrintf busy-waits the UART; in nix-install vlc, the not-found print
// alone costs ~35s of UART time while holding g_ext2Lock.  Set true at
// runtime to re-enable.
bool g_kdebugTrace = false;

// ---------------------------------------------------------------------------
// On-disk structures (Linux ext2 format)
// ---------------------------------------------------------------------------

struct Ext2Superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;       // block size = 1024 << this
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;                // 0xEF53
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    // EXT2_DYNAMIC_REV fields
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algo_bitmap;
    // ... more fields we don't need for read-only
};

static_assert(sizeof(Ext2Superblock) <= 1024, "Ext2Superblock too large");

static constexpr uint16_t EXT2_SUPER_MAGIC = 0xEF53;
static constexpr uint32_t EXT2_ROOT_INO    = 2;

// Inode type flags (i_mode)
static constexpr uint16_t EXT2_S_IFMT   = 0xF000;
static constexpr uint16_t EXT2_S_IFREG  = 0x8000;
static constexpr uint16_t EXT2_S_IFDIR  = 0x4000;
static constexpr uint16_t EXT2_S_IFLNK  = 0xA000;
static constexpr uint16_t EXT2_S_IFIFO = 0010000;
static constexpr uint16_t EXT2_S_IFSOCK = 0xC000;

struct Ext2BlockGroupDesc {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint8_t  bg_reserved[12];
};

static_assert(sizeof(Ext2BlockGroupDesc) == 32, "Ext2BlockGroupDesc size mismatch");

struct Ext2Inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;         // lower 32 bits of size
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;       // 512-byte block count
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];    // 0-11 direct, 12 indirect, 13 double, 14 triple
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;      // upper 32 bits of size for regular files (ext2 rev1)
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
};

static_assert(sizeof(Ext2Inode) == 128, "Ext2Inode size mismatch");
// Linux ext2 stores the upper halves at inode byte offsets 120/122.
// Read/write bytes explicitly: preserve the other OS-dependent fields.
static_assert(__builtin_offsetof(Ext2Inode, i_osd2) == 116, "ext2 owner layout");
static uint32_t Ext2Uid(const Ext2Inode& inode)
{
    return inode.i_uid | (uint32_t(inode.i_osd2[4]) << 16) | (uint32_t(inode.i_osd2[5]) << 24);
}
static uint32_t Ext2Gid(const Ext2Inode& inode)
{
    return inode.i_gid | (uint32_t(inode.i_osd2[6]) << 16) | (uint32_t(inode.i_osd2[7]) << 24);
}
static void Ext2SetUid(Ext2Inode& inode, uint32_t uid)
{
    inode.i_uid = static_cast<uint16_t>(uid);
    inode.i_osd2[4] = static_cast<uint8_t>(uid >> 16);
    inode.i_osd2[5] = static_cast<uint8_t>(uid >> 24);
}
static void Ext2SetGid(Ext2Inode& inode, uint32_t gid)
{
    inode.i_gid = static_cast<uint16_t>(gid);
    inode.i_osd2[6] = static_cast<uint8_t>(gid >> 16);
    inode.i_osd2[7] = static_cast<uint8_t>(gid >> 24);
}

static constexpr uint32_t EXT2_MAX_TIMESTAMP = 0xffffffffu;

static uint32_t Ext2Now()
{
    uint64_t now = RtcNow();
    return now > EXT2_MAX_TIMESTAMP ? EXT2_MAX_TIMESTAMP : static_cast<uint32_t>(now);
}

static void Ext2Touch(Ext2Inode* inode, bool created = false)
{
    inode->i_mtime = inode->i_ctime = Ext2Now();
    if (created) inode->i_atime = inode->i_mtime;
}

struct Ext2DirEntry2 {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[]; // variable-length, NOT null-terminated on disk
};

// file_type values (used in readdir)
static constexpr uint8_t EXT2_FT_DIR      = 2;

// Validate a directory entry from untrusted disk data.
// `pos` is the byte offset within the block, `blockSize` is the block size.
// Returns false if the entry is corrupt (rec_len misaligned, too small, or
// name_len exceeds rec_len).
static inline bool Ext2DirEntryValid(const Ext2DirEntry2* de, uint32_t pos,
                                     uint32_t blockSize)
{
    if (de->rec_len < 8)              return false; // minimum: header only
    if ((de->rec_len & 3) != 0)       return false; // must be 4-byte aligned
    if (pos + de->rec_len > blockSize) return false; // must not exceed block
    if (de->inode != 0 && de->name_len > de->rec_len - 8)
        return false; // name must fit in entry
    return true;
}

// ---------------------------------------------------------------------------
// Mount-private state
// ---------------------------------------------------------------------------

struct Ext2Mount {
    Device*  dev;
    bool      hasWriteFence;
#if defined(BROOK_GENERIC_INSTALL)
    bool      unpublished; // A staged checked-data backing cannot perform mutations.
    bool      checkedBacking;
#endif
    uint32_t cacheNamespace; // unique for this mount's lifetime, including remounts
    bool taggedReads;
    uint32_t readBurst;      // maximum coalesced data read in bytes
    uint32_t appendBlocks;   // file blocks per append transaction (Ext2AppendInodeData)
    // Per-file log durability (13 Dec, cryptvol mounts): every O_APPEND write
    // call ends with a sync, so a log loses at most its last write call.
    bool logAppendSync;
    bool sequentialReads;
    uint32_t blockSize;      // bytes per block
    uint32_t blockShift;     // log2(blockSize)
    uint32_t inodeSize;      // bytes per inode on disk
    uint32_t inodesPerGroup;
    uint32_t blocksPerGroup;
    uint32_t groupCount;
    uint32_t firstDataBlock;
    uint32_t totalInodes;    // s_inodes_count
    uint32_t totalBlocks;    // s_blocks_count
    uint32_t reservedBlocks; // s_r_blocks_count, unavailable to ordinary users
    uint32_t revLevel;       // s_rev_level
    uint32_t roCompat;       // s_feature_ro_compat as last read or written
    // Largest regular-file size: the block tree limit, capped so a dense file's
    // 32-bit i_blocks (512-byte units, data plus indirect blocks) cannot
    // overflow, as Linux ext2_max_size does without HUGE_FILE.
    uint64_t maxFileBytes;
    uint64_t bgdtDiskOff;    // byte offset of BGDT on disk
    Ext2BlockGroupDesc* bgdt; // block group descriptor table (heap allocated)

    // --- Metadata write-back cache ---
    // Without this, every file create performs ~4–6 sector writes for
    // bitmap and BGDT updates even though they're all rewrites of the
    // same blocks.  Cache dirty-tracks the BGDT and per-group bitmaps
    // and defers writes until Ext2Sync (called on unmount, periodic
    // safety flush, or sys_sync).  Crash window is bounded by
    // Ext2FsSync being called at the configured allocation/free threshold.
    bool      bgdtDirty;
    // Byte range [bgdtDirtyFrom, bgdtDirtyTo) of descriptors changed since the
    // last successful sync. Ext2Sync writes only the table blocks it covers;
    // the others already match the disk. Empty with bgdtDirty = whole table.
    uint32_t  bgdtDirtyFrom, bgdtDirtyTo;
    uint8_t** blockBitmapCache;   // [groupCount] — lazy-alloced
    bool*     blockBitmapDirty;   // [groupCount]
    uint8_t** inodeBitmapCache;   // [groupCount]
    bool*     inodeBitmapDirty;   // [groupCount]
    Ext2SyncProbe syncProbe;
    WriteBehindQueue writeback;
    uint32_t  pendingMetaOps;     // ops since last auto-sync
    bool      backingDirty;       // device writes not followed by checked flush
    int       deferredSyncError;  // an automatic sync failure not yet reported
    // A failed data/pointer/inode write may have been partially committed or
    // ignored by a legacy caller. No retry ledger exists for those writes:
    // retain EIO for this mount's lifetime, unlike retryable FLUSH failures.
    int       writeError;
    bool      barrierFailed; // only FLUSH may advance the device after a failed barrier

    // --- Indirect-block read cache ---
    // BlockMap() is called once per file-block during sequential reads,
    // and for every fileBlock past the first 12 it has to read
    // indirect blocks from disk. Associativity keeps a hot parent and its
    // leaves resident even when those blocks hash to the same set.
    static constexpr uint32_t IND_CACHE_SLOTS = 256;
    static constexpr uint32_t IND_CACHE_WAYS = 4;
    SpinLock indCacheLock;
    uint32_t indCacheBlockNum[IND_CACHE_SLOTS];  // 0 = empty
    uint8_t* indCacheData[IND_CACHE_SLOTS];      // blockSize bytes each; lazy-alloced
    uint64_t indCacheUsed[IND_CACHE_SLOTS];
    uint64_t indCacheClock;

    // --- Bitmap allocation hints ---
    // Without these, Ext2AllocBlock/Ext2AllocInode rescan each bitmap from
    // bit 0 every call.  Writing a 1MB file (256 blocks) on a partially
    // filled FS becomes O(N * blocksUsedSoFar).  Hints track "first bit
    // we haven't seen used yet" per group, are reset to <= freed_bit on
    // Ext2FreeBlock/FreeInode, and clamped on every miss so they remain
    // valid even if disk state lies.
    uint32_t* nextFreeBlockHint;  // [groupCount], lazy-init to 0
    uint32_t* nextFreeInodeHint;  // [groupCount], lazy-init to 0

    // --- Inode read cache ---
    // Direct-mapped (1024 slots).  Without this, every Ext2ReadInode
    // hits the disk for 256 bytes -- and path resolution does one
    // ReadInode per component, so opening "/store/<hash>/lib/foo.so"
    // is 5+ disk reads even on cache-warm code.  nix-install opens
    // hundreds of files per invocation, almost all repeat lookups
    // through the same /store/<hash>/... prefixes.  Slot is keyed on
    // ino number (not hash) so collisions just mean replacement.
    // Entry.ino==0 means empty.  Protected by inodeCacheLock on SMP
    // (g_ext2Lock only guarantees mutual exclusion with writers, not
    // between concurrent readers which both call Ext2InodeCachePut).
    SpinLock inodeCacheLock;
    void* inodeCache;             // Ext2InodeCacheEntry[1024]; lazy-alloced

    // --- Directory entry name cache ---
    // Path resolution does Ext2DirLookup once per component, which
    // reads the dir's data block(s) and linear-scans entries.  /store
    // can have thousands of entries, so this dominates lookup cost.
    // Direct-mapped 1024-slot cache of (parentIno, name) -> childIno.
    // Names longer than EXT2_DIRENT_CACHE_NAMELEN are not cached.
    // Protected by direntCacheLock on SMP (same reason as inodeCacheLock).
    SpinLock direntCacheLock;
    void* direntCache;            // Ext2DirentCacheEntry[1024]; lazy-alloced

    // --- Data block read cache ---
    // Without this, every read() syscall hits disk even for blocks that
    // were just read by another process (e.g. every GTK app re-reads
    // libgtk-4.so).  Direct-mapped 8192 slots keyed on disk block
    // number.  Each slot stores a full block (blockSize bytes).
    // Invalidated on Ext2WriteBlock.  ~32 MB for 4KB blocks.
    static constexpr uint32_t BLOCK_CACHE_SLOTS = 8192;
    // At most 2 GiB of cached 4 KiB frames on a large USB system.
    static constexpr uint32_t MAX_BLOCK_CACHE_SLOTS = 524288;
    uint32_t blockCacheSlots;
    uint32_t blockCacheReclaimCursor;
    SpinLock blockCacheLock;
    uint32_t* blockCacheBlockNum;  // [blockCacheSlots]; 0 = empty
    uint8_t** blockCacheData;      // [blockCacheSlots]; lazy-alloced per slot

    // --- Access control ---
    // When true, Unix permission checks are skipped for this mount.
    // Used for /nix (packages must remain world-readable/executable).
    bool skipPermChecks;
    // No access-time updates (removable automounts: reading never writes).
    bool noAtime;
    // Why this mount may never write, or nullptr. Decided once at mount; the
    // VFS then shows the mount as read-only (Ext2WriteFenced).
    const char* writeRefusal;
};
static constexpr uint32_t EXT2_INODE_CACHE_SIZE = 1024;
static constexpr uint32_t EXT2_DIRENT_CACHE_SIZE = 1024;
static constexpr uint32_t EXT2_DIRENT_CACHE_NAMELEN = 95;
struct Ext2InodeCacheEntry {
    uint32_t ino;
    Ext2Inode data;
};
struct Ext2DirentCacheEntry {
    uint32_t parentIno;   // 0 = empty
    uint32_t childIno;
    uint8_t  nameLen;
    char     name[EXT2_DIRENT_CACHE_NAMELEN];
};

static uint32_t g_ext2AutoSyncOps = 256;
// Sync interval for stacked stream mounts (cryptvol /mnt/crypt) only. 13 Dec
// (Ian): default 4096 operations, about 16 MiB of appended data; O_SYNC,
// O_APPEND logs, fsync, sync and unmount still sync at once. Override with
// boot feature ext2-crypt-auto-sync-ops or /etc/ext2-crypt-auto-sync-ops
// (1..65536; 256 restores the general interval).
static constexpr uint32_t EXT2_STACKED_AUTO_SYNC_DEFAULT = 4096;
static uint32_t g_ext2StackedAutoSyncOps = EXT2_STACKED_AUTO_SYNC_DEFAULT;
#ifdef BROOK_HOST_TEST
static constexpr bool g_ext2Reclaimable = true;
#else
static bool g_ext2Reclaimable = false;
#endif
static uint32_t g_ext2WritebackMiB = 0; // opt-in until native acceptance
static uint32_t g_ext2SequentialReads = 2; // 0 off, 1 all, 2 opted-in direct USB

static uint32_t g_ext2WritebackMs = 1000;
static bool g_ext2QueueAvailable = true;
static bool g_ext2SynchronousFallback = false;
// Bounded experimental batching knob; zero never disables durability progress.
static uint32_t Ext2ParseAutoSyncOps(const char* value, uint32_t length) {
    if(!length || length>5)return 256;
    uint32_t result=0;
    for(uint32_t i=0;i<length;++i) {
        if(value[i]<'0' || value[i]>'9')return 256;
        result=result*10+static_cast<uint32_t>(value[i]-'0');
    }
    return result && result<=65536 ? result : 256;
}
enum class Ext2SyncReason { Mount, Auto, Fsync, Background, OSync, LogAppend };

struct Ext2OpenInode {
    Ext2Mount* mnt;
    uint32_t inode;
    uint32_t holders;
    bool orphan;
    Ext2OpenInode* next;
    FileObject file;
    Ext2OpenInode* previous = nullptr;
    Ext2OpenInode* hashNext = nullptr;
};

// Reporting provenance belongs to a directory entry, not the shared inode.
// In particular, two pre-existing hard links must retain different names.
struct Ext2EntryRecord {
    Ext2EntryRecord* next;
    VfsObject* object;
    Ext2OpenInode* parent;
    bool detached;
    bool invalid;
    char name[256];
};
struct Ext2RetainedObject {
    VfsObject object;
    Ext2EntryRecord* entry;
};

// Final vnode close can run in the timer's reaper. This lock protects only
// bookkeeping; it never nests filesystem I/O, allocation or the ext2 rwlock.
static IrqSpinLock g_ext2OpenLock;
static Ext2OpenInode* g_ext2OpenInodes;
static constexpr uint32_t EXT2_OPEN_BUCKETS = 1024;
static Ext2OpenInode* g_ext2OpenIndex[EXT2_OPEN_BUCKETS];
static Ext2EntryRecord* g_ext2Entries;
static int Ext2FileTruncate(Vnode* vn, uint64_t size);

// Both indexes are protected by g_ext2OpenLock. The list supports orphan and
// unmount scans; the hash serves exact identity lookup without allocating.
static uint32_t Ext2OpenBucket(Ext2Mount* mount,uint32_t inode)
{
    uint64_t key=(reinterpret_cast<uintptr_t>(mount)>>4)^uint64_t(inode)*0x9e3779b97f4a7c15ull;
    key^=key>>32;return static_cast<uint32_t>(key)&(EXT2_OPEN_BUCKETS-1);
}
static Ext2OpenInode* Ext2FindOpenLocked(Ext2Mount* mount,uint32_t inode)
{
    for(auto* p=g_ext2OpenIndex[Ext2OpenBucket(mount,inode)];p;p=p->hashNext)
        if(p->mnt==mount && p->inode==inode)return p;
    return nullptr;
}
static void Ext2InsertOpenLocked(Ext2OpenInode* inode)
{
    inode->previous=nullptr;inode->next=g_ext2OpenInodes;
    if(inode->next)inode->next->previous=inode;
    g_ext2OpenInodes=inode;
    auto& bucket=g_ext2OpenIndex[Ext2OpenBucket(inode->mnt,inode->inode)];
    inode->hashNext=bucket;bucket=inode;
}
static void Ext2RemoveOpenLocked(Ext2OpenInode* inode)
{
    if(inode->previous)inode->previous->next=inode->next;
    else g_ext2OpenInodes=inode->next;
    if(inode->next)inode->next->previous=inode->previous;
    auto** link=&g_ext2OpenIndex[Ext2OpenBucket(inode->mnt,inode->inode)];
    while(*link && *link!=inode)link=&(*link)->hashNext;
    if(!*link)__builtin_trap();
    *link=inode->hashNext;
    inode->previous=inode->next=inode->hashNext=nullptr;
}

static int Ext2FileReadKernel(Vnode* vn,void* buf,uint64_t len,uint64_t* offset,
                              uint64_t physical=0,bool* retain=nullptr,UsbReadSource source=UsbReadSource::File);

// Called with the filesystem lock held, before publishing a vnode.
static uint32_t Ext2AppendBlocks(const Ext2Mount* mnt);
static Ext2OpenInode* Ext2HoldInode(Ext2Mount* mnt, uint32_t inode)
{
    uint64_t flags=IrqSpinLockAcquire(&g_ext2OpenLock);
    if(auto* found=Ext2FindOpenLocked(mnt,inode)) {
        ++found->holders;IrqSpinLockRelease(&g_ext2OpenLock,flags);return found;
    }
    IrqSpinLockRelease(&g_ext2OpenLock,flags);
    auto* candidate = static_cast<Ext2OpenInode*>(kmalloc(sizeof(Ext2OpenInode)));
    if (!candidate) return nullptr;
    *candidate = {mnt, inode, 1, false, nullptr, {}};
    FileObjectInit(&candidate->file);
    if(mnt->readBurst>65536) {
        candidate->file.readBurst=mnt->readBurst;
        candidate->file.readOwned=Ext2FileReadKernel;
    }
    // Stage whole append transactions from user writes (1 MiB on cryptvol).
    if(Ext2AppendBlocks(mnt)<<mnt->blockShift > 65536)
        candidate->file.writeBurst=Ext2AppendBlocks(mnt)<<mnt->blockShift;
    // Strict growth never prunes blocks or touches bytes below old EOF,
    // including a failed inode write. Only an invalid old tail can be zeroed.
    candidate->file.growMappedBacking=Ext2FileTruncate;
    flags = IrqSpinLockAcquire(&g_ext2OpenLock);
    // Allocation happens outside the IRQ lock; another reader may publish
    // the same inode meanwhile. Keep one shared FileObject in that race.
    if(auto* found=Ext2FindOpenLocked(mnt,inode)) {
        ++found->holders;IrqSpinLockRelease(&g_ext2OpenLock,flags);
        FileObjectDispose(&candidate->file);kfree(candidate);return found;
    }
    Ext2InsertOpenLocked(candidate);
    IrqSpinLockRelease(&g_ext2OpenLock, flags);
    return candidate;
}

static void Ext2ReleaseInode(Ext2OpenInode* inode)
{
    if (!inode) return;
    bool dispose = false;
    uint64_t flags = IrqSpinLockAcquire(&g_ext2OpenLock);
    if (--inode->holders == 0 && !inode->orphan) {
        Ext2RemoveOpenLocked(inode);
        dispose = true;
    }
    // Zero-holder orphans remain queued until a filesystem writer/sync can
    // reclaim them. Closing from an IRQ never acquires a sleeping lock.
    IrqSpinLockRelease(&g_ext2OpenLock, flags);
    if (dispose) { FileObjectDispose(&inode->file);kfree(inode); }
}

// Namespace writers hold g_ext2Lock. The short registry lock only excludes
// final object destruction; no allocation, I/O or release callback nests it.
static void Ext2DetachEntries(Ext2Mount* mnt,uint32_t parent,const char* name,uint32_t ino,bool invalid=false)
{
    uint64_t flags=IrqSpinLockAcquire(&g_ext2OpenLock);
    for(auto* entry=g_ext2Entries;entry;entry=entry->next) {
        auto* hold=static_cast<Ext2OpenInode*>(entry->object->priv);
        if(!entry->detached && hold->mnt==mnt && hold->inode==ino &&
           entry->parent->inode==parent && !strcmp(entry->name,name)) {
            if(invalid)entry->invalid=true;else entry->detached=true;
        }
    }
    IrqSpinLockRelease(&g_ext2OpenLock,flags);
}
static void Ext2MoveEntries(Ext2Mount* mnt,uint32_t parent,const char* name,uint32_t ino,
                            Ext2OpenInode* newParent,const char* newName)
{
    Ext2OpenInode* oldParent=nullptr;uint32_t releases=0;
    uint64_t flags=IrqSpinLockAcquire(&g_ext2OpenLock);
    for(auto* entry=g_ext2Entries;entry;entry=entry->next) {
        auto* hold=static_cast<Ext2OpenInode*>(entry->object->priv);
        if(entry->detached || entry->invalid || hold->mnt!=mnt || hold->inode!=ino ||
           entry->parent->inode!=parent || strcmp(entry->name,name))continue;
        oldParent=entry->parent;++releases;++newParent->holders;
        entry->parent=newParent;
        uint32_t i=0;do {entry->name[i]=newName[i];}while(newName[i++]);
    }
    IrqSpinLockRelease(&g_ext2OpenLock,flags);
    while(releases--)Ext2ReleaseInode(oldParent);
}

static bool Ext2MarkOpenOrphan(Ext2Mount* mnt, uint32_t inode)
{
    uint64_t flags = IrqSpinLockAcquire(&g_ext2OpenLock);
    if(auto* p=Ext2FindOpenLocked(mnt,inode)) {
        p->orphan = true;
        IrqSpinLockRelease(&g_ext2OpenLock, flags);
        return true;
    }
    IrqSpinLockRelease(&g_ext2OpenLock, flags);
    return false;
}

// Per-open-file state
struct Ext2FilePriv {
    Ext2Mount* mnt;
    uint32_t   inode;
    Ext2Inode  inodeData;
    Ext2OpenInode* hold;
    Ext2SequentialRead sequential{};
};

// Per-open-dir state
struct Ext2DirPriv {
    Ext2Mount* mnt;
    uint32_t   inode;
    Ext2Inode  inodeData;
    uint32_t   readOffset; // byte offset into directory data
    Ext2OpenInode* hold;
};

static KRwLock g_ext2Lock;
static bool    g_ext2LockInit = false;

static void EnsureLock()
{
    if (!g_ext2LockInit) { KRwLockInit(&g_ext2Lock); g_ext2LockInit = true; }
}

void Ext2ForceUnlockForPid(uint32_t pid)
{
    // RwLock doesn't support force-unlock per PID; skip for now.
    // The old KMutex force-unlock was a safety net for process cleanup.
    (void)pid;
}

// ---------------------------------------------------------------------------
// Device I/O helpers
// ---------------------------------------------------------------------------

static bool Ext2DeviceWriteFenced(const Ext2Mount* mnt) {
#if defined(BROOK_GENERIC_INSTALL)
    if (mnt->checkedBacking) return mnt->unpublished || !DeviceCheckedGenericBackingWritable(mnt->dev, mnt);
#endif
    return mnt->hasWriteFence && mnt->dev->ops->ioctl(mnt->dev,DEVICE_IOCTL_WRITE_FENCED,nullptr)>0;
}

// This backend bypasses the queue: drains must never enqueue recursively.
struct Ext2RawBackend {
    Ext2Mount* mnt;
    UsbReadSource source=UsbReadSource::Other;
    bool Read(uint64_t offset,void* buffer,uint64_t length) {
        if(mnt->taggedReads) {
            UsbTaggedRead request{offset,buffer,length,source};
            const int result=mnt->dev->ops->ioctl(mnt->dev,DEVICE_IOCTL_USB_TAGGED_READ,&request);
            if(result!=-95)return result==static_cast<int>(length);
        }
        return mnt->dev->ops->read(mnt->dev,offset,buffer,length)==static_cast<int>(length);
    }
    bool Write(uint64_t offset,const void* buffer,uint64_t length) {
        if(mnt->writeRefusal || mnt->barrierFailed || Ext2DeviceWriteFenced(mnt))return false;
        if(length)mnt->backingDirty=true; // even a failed write can be partial
#if defined(BROOK_GENERIC_INSTALL)
        const int result = mnt->checkedBacking
            ? DeviceWriteCheckedGenericBacking(mnt->dev, mnt, offset, buffer, length)
            : DeviceWrite(mnt->dev, offset, buffer, length);
#else
        const int result = DeviceWrite(mnt->dev, offset, buffer, length);
#endif
        if (result == static_cast<int>(length)) return true;
        __atomic_store_n(&mnt->writeError,-5,__ATOMIC_RELEASE);return false;
    }
    bool Flush() {
        if(Ext2DeviceWriteFenced(mnt))return false;
#if defined(BROOK_GENERIC_INSTALL)
        const bool ok = (mnt->checkedBacking ? DeviceFlushCheckedGenericBacking(mnt->dev, mnt) : DeviceFlush(mnt->dev)) == 0;
#else
        const bool ok = DeviceFlush(mnt->dev) == 0;
#endif
        mnt->barrierFailed=!ok;
        if(!ok)mnt->deferredSyncError=-5;
        return ok;
    }
};
static bool Ext2DevRead(Ext2Mount* mnt,uint64_t offset,void* buffer,uint64_t length,
                        uint64_t physical=0,bool* retain=nullptr,UsbReadSource source=UsbReadSource::Other) {
    if(physical && !mnt->writeback.count && !mnt->writeback.retry && mnt->dev->ops->ioctl) {
        UsbDmaRead request{offset,physical,uint32_t(length),false,source};
        const int result=mnt->dev->ops->ioctl(mnt->dev,DEVICE_IOCTL_USB_READ_DMA,&request);
        if(retain && request.retain)*retain=true;
        if(result!=-95)return result==int(length);
    }
    Ext2RawBackend io{mnt,source};
    const bool ok=mnt->writeback.bytes?mnt->writeback.Read(io,offset,buffer,length):io.Read(offset,buffer,length);
    if(!ok)SerialPrintf("ext2: DevRead FAIL off=%lu len=%lu\n",offset,length);
    return ok;
}

// Forward declarations for block cache helpers (defined after dirent cache).
static bool Ext2BlockCacheLookup(Ext2Mount* mnt, uint32_t blockNum, void* buf);
static void Ext2BlockCachePut(Ext2Mount* mnt, uint32_t blockNum, const void* buf);

// Read a single block into buf. Checks the data block cache first.
static bool Ext2ReadBlock(Ext2Mount* mnt, uint32_t blockNum, void* buf,
                          UsbReadSource source=UsbReadSource::Other)
{
    if (blockNum == 0) return false;
    // Fast path: serve from cache
    if (Ext2BlockCacheLookup(mnt, blockNum, buf)) return true;
    // Cache miss: read from disk
    uint64_t off = static_cast<uint64_t>(blockNum) << mnt->blockShift;
    if (!Ext2DevRead(mnt,off,buf,mnt->blockSize,0,nullptr,source)) return false;
    // Populate cache with the freshly read block
    Ext2BlockCachePut(mnt, blockNum, buf);
    return true;
}

// Forward declarations for functions defined later but needed by write helpers
static bool Ext2ReadInode(Ext2Mount* mnt, uint32_t ino, Ext2Inode* out);
static uint64_t Ext2InodeSize(const Ext2Inode* ino);
// A successfully read zero pointer denotes a sparse hole. A failed
// metadata read must never be treated as zero-filled file data.
struct Ext2BlockLookup {
    uint32_t block = 0;
    bool failed = false;
};
static Ext2BlockLookup Ext2BlockMap(Ext2Mount* mnt, const Ext2Inode* ino, uint32_t fileBlock);
static int Ext2ReadInodeData(Ext2Mount* mnt, const Ext2Inode* ino,
                             void* buf, uint64_t len, uint64_t offset,
                             uint64_t physical=0,bool* retain=nullptr,UsbReadSource source=UsbReadSource::File);
static uint32_t Ext2DirLookup(Ext2Mount* mnt, uint32_t parentIno, const Ext2Inode* dirIno, const char* name, int* error=nullptr);
static uint32_t Ext2ResolvePath(Ext2Mount* mnt, uint32_t startIno,
                                const char* path, int symlinkDepth, int* error=nullptr);

static bool Ext2WriteFenced(void* privateMount) {
    const auto* mnt=static_cast<const Ext2Mount*>(privateMount);
    return mnt->writeRefusal || __atomic_load_n(&mnt->writeError,__ATOMIC_ACQUIRE)!=0 || Ext2DeviceWriteFenced(mnt);
}

// Write exactly `len` bytes to device at `byteOffset`.
static bool Ext2DevWrite(Ext2Mount* mnt, uint64_t byteOffset, const void* buf, uint64_t len,
                         WriteBehindQueue::Kind kind=WriteBehindQueue::Kind::Other,uint32_t file=0)
{
    if(mnt->writeRefusal || Ext2DeviceWriteFenced(mnt) || mnt->barrierFailed)return false;
    Ext2RawBackend io{mnt};
    if(!mnt->writeback.bytes)return io.Write(byteOffset,buf,len);
    if(!g_ext2QueueAvailable) {
        if((mnt->writeback.count || mnt->writeback.retry) &&
           !mnt->writeback.Submit(io)) {
            mnt->deferredSyncError=-5;return false;
        }
        return io.Write(byteOffset,buf,len);
    }
    const bool ok=mnt->writeback.Write(io,byteOffset,buf,len,
                                     mnt->writeback.count?mnt->writeback.oldestNs:RtcNowNs(),kind,file);
    if(!ok) {
        mnt->deferredSyncError=-5;
        if(mnt->writeback.retry && !mnt->writeback.oldestNs)mnt->writeback.oldestNs=RtcNowNs();
    }
    return ok;
}

// --- Inode read cache helpers ---
static inline Ext2InodeCacheEntry* Ext2InodeCacheSlot(Ext2Mount* mnt, uint32_t ino)
{
    if (!mnt->inodeCache) return nullptr;
    auto* table = static_cast<Ext2InodeCacheEntry*>(mnt->inodeCache);
    return &table[(ino - 1) & (EXT2_INODE_CACHE_SIZE - 1)];
}
static bool Ext2InodeCacheLookup(Ext2Mount* mnt, uint32_t ino, Ext2Inode* out)
{
    auto* slot = Ext2InodeCacheSlot(mnt, ino);
    if (!slot) return false;
    SpinLockAcquire(&mnt->inodeCacheLock);
    if (slot->ino != ino) { SpinLockRelease(&mnt->inodeCacheLock); return false; }
    *out = slot->data;
    SpinLockRelease(&mnt->inodeCacheLock);
    return true;
}
static void Ext2InodeCachePut(Ext2Mount* mnt, uint32_t ino, const Ext2Inode* data)
{
    auto* slot = Ext2InodeCacheSlot(mnt, ino);
    if (!slot) return;
    SpinLockAcquire(&mnt->inodeCacheLock);
    slot->ino = ino;
    slot->data = *data;
    SpinLockRelease(&mnt->inodeCacheLock);
}
static void Ext2InodeCacheInvalidate(Ext2Mount* mnt, uint32_t ino)
{
    auto* slot = Ext2InodeCacheSlot(mnt, ino);
    if (!slot) return;
    SpinLockAcquire(&mnt->inodeCacheLock);
    if (slot->ino == ino) slot->ino = 0;
    SpinLockRelease(&mnt->inodeCacheLock);
}

// --- Dirent cache helpers ---
static inline uint32_t Ext2DirentCacheHash(uint32_t parentIno, const char* name, uint32_t len)
{
    uint32_t h = parentIno * 2654435761u;
    for (uint32_t i = 0; i < len; ++i) h = h * 31u + static_cast<uint8_t>(name[i]);
    return h & (EXT2_DIRENT_CACHE_SIZE - 1);
}
static bool Ext2DirentCacheLookup(Ext2Mount* mnt, uint32_t parentIno,
                                  const char* name, uint32_t nameLen,
                                  uint32_t* outChild)
{
    if (!mnt->direntCache || nameLen == 0 || nameLen > EXT2_DIRENT_CACHE_NAMELEN) return false;
    auto* table = static_cast<Ext2DirentCacheEntry*>(mnt->direntCache);
    SpinLockAcquire(&mnt->direntCacheLock);
    auto& slot = table[Ext2DirentCacheHash(parentIno, name, nameLen)];
    if (slot.parentIno != parentIno || slot.nameLen != nameLen) {
        SpinLockRelease(&mnt->direntCacheLock);
        return false;
    }
    for (uint32_t i = 0; i < nameLen; ++i) {
        if (slot.name[i] != name[i]) {
            SpinLockRelease(&mnt->direntCacheLock);
            return false;
        }
    }
    *outChild = slot.childIno;
    SpinLockRelease(&mnt->direntCacheLock);
    return true;
}
static void Ext2DirentCachePut(Ext2Mount* mnt, uint32_t parentIno,
                               const char* name, uint32_t nameLen, uint32_t childIno)
{
    if (!mnt->direntCache || nameLen == 0 || nameLen > EXT2_DIRENT_CACHE_NAMELEN) return;
    auto* table = static_cast<Ext2DirentCacheEntry*>(mnt->direntCache);
    SpinLockAcquire(&mnt->direntCacheLock);
    auto& slot = table[Ext2DirentCacheHash(parentIno, name, nameLen)];
    slot.parentIno = parentIno;
    slot.childIno  = childIno;
    slot.nameLen   = static_cast<uint8_t>(nameLen);
    for (uint32_t i = 0; i < nameLen; ++i) slot.name[i] = name[i];
    SpinLockRelease(&mnt->direntCacheLock);
}
// Invalidate every cache entry referencing parentIno.  Called after add/remove.
static void Ext2DirentCacheInvalidateParent(Ext2Mount* mnt, uint32_t parentIno)
{
    if (!mnt->direntCache) return;
    auto* table = static_cast<Ext2DirentCacheEntry*>(mnt->direntCache);
    SpinLockAcquire(&mnt->direntCacheLock);
    for (uint32_t i = 0; i < EXT2_DIRENT_CACHE_SIZE; ++i)
        if (table[i].parentIno == parentIno) table[i].parentIno = 0;
    SpinLockRelease(&mnt->direntCacheLock);
}

// --- Data block read cache helpers ---
// Direct-mapped cache: slot = blockNum % BLOCK_CACHE_SLOTS.
// On collision, the new block replaces the old one (simple, no chaining).

// Cache hit/miss counters (atomic, lock-free) for diagnostics.
volatile uint64_t g_blockCacheHits;
volatile uint64_t g_blockCacheMisses;

static inline uint32_t Ext2BlockCacheSlot(const Ext2Mount* mnt, uint32_t blockNum)
{
    return blockNum & (mnt->blockCacheSlots - 1);
}

// Look up a cached data block. Returns true and copies into `buf` on hit.
static bool Ext2BlockCacheLookup(Ext2Mount* mnt, uint32_t blockNum, void* buf)
{
    if (!mnt->blockCacheBlockNum) return false;
    uint32_t slot = Ext2BlockCacheSlot(mnt, blockNum);
    SpinLockAcquire(&mnt->blockCacheLock);
    if (mnt->blockCacheBlockNum[slot] == blockNum && mnt->blockCacheData[slot]) {
        memcpy(buf, mnt->blockCacheData[slot], mnt->blockSize);
        SpinLockRelease(&mnt->blockCacheLock);
        __atomic_fetch_add(&g_blockCacheHits, 1, __ATOMIC_RELAXED);
        return true;
    }
    SpinLockRelease(&mnt->blockCacheLock);
    __atomic_fetch_add(&g_blockCacheMisses, 1, __ATOMIC_RELAXED);
    return false;
}

// Insert a data block into the cache. Replaces any existing entry in the slot.
static void Ext2BlockCachePut(Ext2Mount* mnt, uint32_t blockNum, const void* buf)
{
    if (!mnt->blockCacheBlockNum) return;
    uint32_t slot = Ext2BlockCacheSlot(mnt, blockNum);
    // Allocate outside the cache lock: allocation may reclaim or synchronize
    // memory and must never extend a cache critical section into a wait cycle.
    SpinLockAcquire(&mnt->blockCacheLock);
    if (mnt->blockCacheData[slot]) {
        mnt->blockCacheBlockNum[slot] = blockNum;
        memcpy(mnt->blockCacheData[slot], buf, mnt->blockSize);
        SpinLockRelease(&mnt->blockCacheLock);
        return;
    }
    SpinLockRelease(&mnt->blockCacheLock);
#ifndef BROOK_HOST_TEST
    if (mnt->blockCacheSlots > Ext2Mount::BLOCK_CACHE_SLOTS &&
        PmmGetFreePageCount() < 128 * 1024 * 1024 / 4096) return;
#endif
    uint8_t* candidate = nullptr;
    {
        if (mnt->blockSize <= 4096) {
            const auto owner = g_ext2Reclaimable ? PmmOwner::FsBlockCache : PmmOwner::FsBuffers;
            PhysicalAddress page = PmmAllocPageAccounted(MemTag::KernelData,KernelPid,owner);
            if (page) candidate = reinterpret_cast<uint8_t*>(PhysToVirt(page).raw());
        } else {
            candidate = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
        }
    }
    SpinLockAcquire(&mnt->blockCacheLock);
    // A concurrent reader may have populated the same slot while we allocated.
    if (!mnt->blockCacheData[slot] && candidate) {
        mnt->blockCacheData[slot] = candidate;
        candidate = nullptr;
    }
    if (mnt->blockCacheData[slot]) {
        mnt->blockCacheBlockNum[slot] = blockNum;
        memcpy(mnt->blockCacheData[slot], buf, mnt->blockSize);
    }
    SpinLockRelease(&mnt->blockCacheLock);
    if (candidate) {
        if (mnt->blockSize <= 4096)
            PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(candidate))));
        else kfree(candidate);
    }
}

// Invalidate a cached data block (e.g. after a write).
static void Ext2BlockCacheInvalidate(Ext2Mount* mnt, uint32_t blockNum)
{
    if (!mnt->blockCacheBlockNum) return;
    uint32_t slot = Ext2BlockCacheSlot(mnt, blockNum);
    SpinLockAcquire(&mnt->blockCacheLock);
    if (mnt->blockCacheBlockNum[slot] == blockNum)
        mnt->blockCacheBlockNum[slot] = 0;
    SpinLockRelease(&mnt->blockCacheLock);
}

static uint32_t Ext2IndCacheSet(uint32_t block) {
    constexpr uint32_t ways = Ext2Mount::IND_CACHE_WAYS;
    constexpr uint32_t sets = Ext2Mount::IND_CACHE_SLOTS / ways;
    return ((block ^ (block >> 8)) & (sets - 1)) * ways;
}

// Caller holds indCacheLock. On a miss, return the least recently used way.
static uint32_t Ext2IndCacheSlot(Ext2Mount* mnt, uint32_t block) {
    const uint32_t start = Ext2IndCacheSet(block);
    uint32_t victim = start;
    for (uint32_t slot = start; slot < start + Ext2Mount::IND_CACHE_WAYS; ++slot) {
        if (mnt->indCacheBlockNum[slot] == block) return slot;
        if (mnt->indCacheBlockNum[victim] &&
            (!mnt->indCacheBlockNum[slot] || mnt->indCacheUsed[slot] < mnt->indCacheUsed[victim]))
            victim = slot;
    }
    return victim;
}

// The coalesced write paths cap a run at 64 KiB, at most 64 ext2 blocks.
static void Ext2InvalidateIndirectRun(Ext2Mount* mnt, uint32_t first, uint32_t count) {
    SpinLockAcquire(&mnt->indCacheLock);
    for (uint32_t i = 0; i < count; ++i) {
        const auto block = first + i;
        const auto slot = Ext2IndCacheSlot(mnt, block);
        if (mnt->indCacheBlockNum[slot] == block) mnt->indCacheBlockNum[slot] = 0;
    }
    SpinLockRelease(&mnt->indCacheLock);
}

#ifndef NDEBUG
static void Ext2AssertWriteLocked() {
    if (!g_ext2Lock.writerActive)
        KernelPanic("ext2: metadata write without exclusive lock");
#ifndef BROOK_HOST_TEST
    const auto* current = SchedulerCurrentProcess();
    if (current && current->heldWriteLock != &g_ext2Lock)
        KernelPanic("ext2: metadata write by non-owner");
#endif
}
#endif

// Write a single block from buf.
static bool Ext2WriteBlock(Ext2Mount* mnt, uint32_t blockNum, const void* buf,uint32_t file=0)
{
#ifndef NDEBUG
    Ext2AssertWriteLocked();
#endif
    if (blockNum == 0) return false;
    // SerialPrintf("ext2: WriteBlock %u\n", blockNum);
    uint64_t off = static_cast<uint64_t>(blockNum) << mnt->blockShift;
    Ext2InvalidateIndirectRun(mnt, blockNum, 1);
    // Invalidate the data block cache.
    Ext2BlockCacheInvalidate(mnt, blockNum);
    return Ext2DevWrite(mnt, off, buf, mnt->blockSize,
        file?WriteBehindQueue::Kind::Data:WriteBehindQueue::Kind::Other,file);
}

// Write an inode back to disk.
static bool Ext2WriteInode(Ext2Mount* mnt, uint32_t ino, const Ext2Inode* data)
{
#ifndef NDEBUG
    Ext2AssertWriteLocked();
#endif
    if (ino == 0) return false;
    uint32_t group = (ino - 1) / mnt->inodesPerGroup;
    uint32_t index = (ino - 1) % mnt->inodesPerGroup;
    if (group >= mnt->groupCount) return false;

    uint64_t tableOff = static_cast<uint64_t>(mnt->bgdt[group].bg_inode_table)
                        << mnt->blockShift;
    uint64_t inodeOff = tableOff + static_cast<uint64_t>(index) * mnt->inodeSize;
    const auto first = uint32_t(inodeOff >> mnt->blockShift);
    const auto last = uint32_t((inodeOff + sizeof(*data) - 1) >> mnt->blockShift);
    Ext2BlockCacheInvalidate(mnt, first);
    if (last != first) Ext2BlockCacheInvalidate(mnt, last);
    const bool regular=(data->i_mode&EXT2_S_IFMT)==EXT2_S_IFREG;
    bool ok = Ext2DevWrite(mnt, inodeOff, data, sizeof(Ext2Inode),
        regular?WriteBehindQueue::Kind::Inode:WriteBehindQueue::Kind::Other,regular?ino:0);
    if (ok) Ext2InodeCachePut(mnt, ino, data);
    return ok;
}

// Flush the BGDT back to disk.
static void Ext2MarkGroupDirty(Ext2Mount* mnt, uint32_t group)
{
    const uint32_t from = group * uint32_t(sizeof(Ext2BlockGroupDesc));
    const uint32_t to = from + uint32_t(sizeof(Ext2BlockGroupDesc));
    if (mnt->bgdtDirtyFrom >= mnt->bgdtDirtyTo) {
        mnt->bgdtDirtyFrom = from;
        mnt->bgdtDirtyTo = to;
    } else {
        if (from < mnt->bgdtDirtyFrom) mnt->bgdtDirtyFrom = from;
        if (to > mnt->bgdtDirtyTo) mnt->bgdtDirtyTo = to;
    }
    mnt->bgdtDirty = true;
}

// Write the dirty descriptor blocks (12 Dec: the whole table was rewritten on
// every sync; on the 511 GB BRKVOL volume that is 128 KiB per MiB written).
// Whole filesystem blocks of the table are written, so the image on disk is
// exactly what a full-table write would leave. The range is cleared by
// Ext2Sync only after the write and its flush succeed.
static bool Ext2WriteBGDT(Ext2Mount* mnt)
{
    const uint32_t bgdtSize = mnt->groupCount * sizeof(Ext2BlockGroupDesc);
    uint32_t from = 0, to = bgdtSize;
    if (mnt->bgdtDirtyFrom < mnt->bgdtDirtyTo && mnt->bgdtDirtyTo <= bgdtSize) {
        from = mnt->bgdtDirtyFrom & ~(mnt->blockSize - 1);
        to = (mnt->bgdtDirtyTo + mnt->blockSize - 1) & ~(mnt->blockSize - 1);
        if (to > bgdtSize) to = bgdtSize;
    }
    return Ext2DevWrite(mnt, mnt->bgdtDiskOff + from, reinterpret_cast<const uint8_t*>(mnt->bgdt) + from,
                        to - from);
}

// ---------------------------------------------------------------------------
// Metadata write-back cache helpers
// ---------------------------------------------------------------------------

// Return a pointer to this group's cached block bitmap, loading from disk
// the first time it's accessed.  Returns nullptr on I/O failure.
static uint8_t* Ext2GetBlockBitmap(Ext2Mount* mnt, uint32_t group)
{
    if (group >= mnt->groupCount) return nullptr;
    if (mnt->blockBitmapCache[group]) return mnt->blockBitmapCache[group];

    auto* bm = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!bm) return nullptr;
    if (!Ext2ReadBlock(mnt, mnt->bgdt[group].bg_block_bitmap, bm,UsbReadSource::Bitmap)) {
        kfree(bm); return nullptr;
    }
    mnt->blockBitmapCache[group] = bm;
    mnt->blockBitmapDirty[group] = false;
    return bm;
}

static uint8_t* Ext2GetInodeBitmap(Ext2Mount* mnt, uint32_t group)
{
    if (group >= mnt->groupCount) return nullptr;
    if (mnt->inodeBitmapCache[group]) return mnt->inodeBitmapCache[group];

    auto* bm = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!bm) return nullptr;
    if (!Ext2ReadBlock(mnt, mnt->bgdt[group].bg_inode_bitmap, bm,UsbReadSource::Bitmap)) {
        kfree(bm); return nullptr;
    }
    mnt->inodeBitmapCache[group] = bm;
    mnt->inodeBitmapDirty[group] = false;
    return bm;
}

// Flush every dirty cached bitmap + the BGDT to disk.  Called from the
// VFS sync hook, on unmount, and after the configured allocation/free
// operation threshold. The threshold is not a wall-clock deadline.
static int Ext2Sync(Ext2Mount* mnt, Ext2SyncReason reason=Ext2SyncReason::Mount)
{
    if (!mnt) return -22;
    if (mnt->writeRefusal) return 0; // nothing was changed, so nothing is pending
    const uint64_t began=RtcNowNs();
    if(reason==Ext2SyncReason::Auto)++mnt->syncProbe.autoCount;
    else if(reason==Ext2SyncReason::Fsync)++mnt->syncProbe.fsyncCount;
    else if(reason==Ext2SyncReason::Background)++mnt->syncProbe.backgroundCount;
    else if(reason==Ext2SyncReason::OSync)++mnt->syncProbe.osyncCount;
    else if(reason==Ext2SyncReason::LogAppend)++mnt->syncProbe.logCount;
    else ++mnt->syncProbe.mountCount;
    Ext2RawBackend io{mnt};
    const bool bgdtWasDirty = mnt->bgdtDirty;
    const int result = [&] {
        if(Ext2DeviceWriteFenced(mnt))return -5;
        if(mnt->barrierFailed) {
            // A failed FLUSH lost the durability acknowledgement. Re-flush the
            // submitted bytes before writing or enqueuing any metadata at all.
            if(mnt->writeback.flushPending) {
                if(mnt->writeback.Drain(io)!=WriteBehindQueue::Result::Ok)return -5;
            } else if(!io.Flush())return -5;
            return mnt->writeError;
        }
        if(mnt->writeError) {
            // Replay already owned records on an unfenced device, then report
            // the permanent error. Never advance the dirty metadata checkpoint.
            if(mnt->writeback.retry) (void)mnt->writeback.Drain(io);
            return -5;
        }
        for (uint32_t g = 0; g < mnt->groupCount; ++g) {
            if (mnt->blockBitmapCache[g] && mnt->blockBitmapDirty[g]) {
                if (!Ext2WriteBlock(mnt, mnt->bgdt[g].bg_block_bitmap,
                                    mnt->blockBitmapCache[g])) return -5;
            }
            if (mnt->inodeBitmapCache[g] && mnt->inodeBitmapDirty[g]) {
                if (!Ext2WriteBlock(mnt, mnt->bgdt[g].bg_inode_bitmap,
                                    mnt->inodeBitmapCache[g])) return -5;
            }
        }
        if (bgdtWasDirty) {
            if (!Ext2WriteBGDT(mnt)) return -5;
            // The superblock totals must agree with the group descriptors after
            // guest allocations. Previously only the group counts were persisted.
            uint32_t totals[2] = {};
            for (uint32_t g = 0; g < mnt->groupCount; ++g) {
                totals[0] += mnt->bgdt[g].bg_free_blocks_count;
                totals[1] += mnt->bgdt[g].bg_free_inodes_count;
            }
            if (!Ext2DevWrite(mnt, 1024 + __builtin_offsetof(Ext2Superblock, s_free_blocks_count),
                             totals, sizeof(totals))) return -5;
        }
        if(mnt->writeback.bytes) {
            if(reason==Ext2SyncReason::Background)++mnt->writeback.backgroundDrains;
            else ++mnt->writeback.syncDrains;
            if(mnt->writeback.Drain(io)!=WriteBehindQueue::Result::Ok) {
                if(mnt->writeback.retry && !mnt->writeback.oldestNs)mnt->writeback.oldestNs=RtcNowNs();
                return -5;
            }
        } else if(!io.Flush())return -5;
        return 0;
    }();
    // Retain dirty metadata until the complete write+flush succeeds. A retry
    // acknowledges the already submitted bytes before releasing this state.
    mnt->bgdtDirty = result ? bgdtWasDirty : false;
    if (!result) {
        mnt->bgdtDirtyFrom = mnt->bgdtDirtyTo = 0;
        for (uint32_t g = 0; g < mnt->groupCount; ++g) {
            mnt->blockBitmapDirty[g] = false;
            mnt->inodeBitmapDirty[g] = false;
        }
        mnt->pendingMetaOps = 0;
        mnt->backingDirty = false;
    }
    if(result)++mnt->syncProbe.errors;
    const uint64_t ended=RtcNowNs();
    if(ended>=began) {
        const auto elapsed=ended-began;mnt->syncProbe.waitNs+=elapsed;
        if(reason==Ext2SyncReason::Auto)mnt->syncProbe.autoNs+=elapsed;
        else if(reason==Ext2SyncReason::Fsync)mnt->syncProbe.fsyncNs+=elapsed;
        else if(reason==Ext2SyncReason::Background)mnt->syncProbe.backgroundNs+=elapsed;
        else if(reason==Ext2SyncReason::OSync)mnt->syncProbe.osyncNs+=elapsed;
        else if(reason==Ext2SyncReason::LogAppend)mnt->syncProbe.logNs+=elapsed;
        else mnt->syncProbe.mountNs+=elapsed;
    }
    return result;
}

// Allocation helpers never perform a barrier in the middle of a mutation.
static inline void Ext2BumpMetaOps(Ext2Mount* mnt)
{
    if(mnt->pendingMetaOps!=~uint32_t{0})++mnt->pendingMetaOps;
}

// Called with the filesystem writer held, before changing any cached state.
static int Ext2PrepareMutation(Ext2Mount* mnt)
{
    if (Ext2WriteFenced(mnt)) return -30;
    return mnt->barrierFailed ? -5 : 0;
}

// Called at the completed VFS mutation boundary, while holding the writer.
static int Ext2FinishMutation(Ext2Mount* mnt,int result)
{
    if (result < 0) return result;
    if (Ext2WriteFenced(mnt) || mnt->barrierFailed) return -5;
    if (mnt->pendingMetaOps >= mnt->syncProbe.autoOps ||
        (g_ext2SynchronousFallback && (mnt->backingDirty || mnt->writeback.count))) {
        if(const int error=Ext2Sync(mnt,Ext2SyncReason::Auto)) {
            mnt->deferredSyncError=error;
            return error;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Block and inode allocation
// ---------------------------------------------------------------------------

// Bits the one-block bitmap of a group really holds. Ext2CheckGeometry already
// refuses larger groups; the bound here keeps any later mistake in the counts
// inside the buffer.
static uint32_t Ext2BoundedBitmapBits(const Ext2Mount* mnt, uint32_t bits)
{
    const uint32_t held = mnt->blockSize * 8;
    return bits < held ? bits : held;
}

// Allocate a free block from the bitmap. Returns block number or 0 on failure.
static uint32_t Ext2AllocBlock(Ext2Mount* mnt)
{
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    uint32_t firstGroup = 0;
    // The identity-gated disposable fixture deliberately starts allocation in
    // the second descriptor-table block. Production kernels keep first-fit.
    if (mnt->groupCount > 128 && mnt->dev && mnt->dev->name &&
        !strcmp(mnt->dev->name, "ahci-qemu-large")) firstGroup = 128;
    for (uint32_t step = 0; step < mnt->groupCount; ++step) {
        const uint32_t g = (firstGroup + step) % mnt->groupCount;
#else
    for (uint32_t g = 0; g < mnt->groupCount; ++g) {
#endif
        if (mnt->bgdt[g].bg_free_blocks_count == 0) continue;

        uint8_t* bitmap = Ext2GetBlockBitmap(mnt, g);
        if (!bitmap) continue;

        uint32_t blocksInGroup = mnt->blocksPerGroup;
        if (g == mnt->groupCount - 1)
            blocksInGroup = mnt->totalBlocks - mnt->firstDataBlock - g * mnt->blocksPerGroup;
        blocksInGroup = Ext2BoundedBitmapBits(mnt, blocksInGroup);

        uint32_t start = mnt->nextFreeBlockHint ? mnt->nextFreeBlockHint[g] : 0;
        if (start >= blocksInGroup) start = 0;
        for (uint32_t pass = 0; pass < 2; ++pass) {
            uint32_t end = (pass == 0) ? blocksInGroup : start;
            uint32_t bit = (pass == 0) ? start : 0;
            // 64-bit word-at-a-time scan: skip 64 bits at once when fully set.
            while (bit < end) {
                // Align to qword boundary for fast scanning
                if ((bit & 63) == 0 && bit + 64 <= end) {
                    uint32_t qwordIdx = bit / 64;
                    uint64_t word = reinterpret_cast<const uint64_t*>(bitmap)[qwordIdx];
                    if (word == ~uint64_t{0}) { bit += 64; continue; }
                }
                uint32_t byteIdx = bit / 8;
                uint8_t  byte    = bitmap[byteIdx];
                if (byte == 0xFF) { bit = (byteIdx + 1) * 8; continue; }
                uint32_t bitInByte = bit & 7;
                if (!(byte & (1u << bitInByte))) {
                    bitmap[byteIdx] = byte | (uint8_t)(1u << bitInByte);
                    mnt->blockBitmapDirty[g] = true;
                    mnt->bgdt[g].bg_free_blocks_count--;
                    Ext2MarkGroupDirty(mnt, g);
                    Ext2BumpMetaOps(mnt);
                    if (mnt->nextFreeBlockHint) mnt->nextFreeBlockHint[g] = bit + 1;
                    return g * mnt->blocksPerGroup + bit + mnt->firstDataBlock;
                }
                ++bit;
            }
            if (start == 0) break; // pass-0 covered everything
        }
        // Group claims free blocks but bitmap shows none — clear hint
        // and trust the next group.
        if (mnt->nextFreeBlockHint) mnt->nextFreeBlockHint[g] = blocksInGroup;
    }
    return 0;
}

// Free a block back to the bitmap.
static bool Ext2FreeBlock(Ext2Mount* mnt, uint32_t blockNum)
{
    if (blockNum < mnt->firstDataBlock) return false;
    uint32_t rel = blockNum - mnt->firstDataBlock;
    uint32_t g = rel / mnt->blocksPerGroup;
    uint32_t bit = rel % mnt->blocksPerGroup;
    if (g >= mnt->groupCount || bit >= Ext2BoundedBitmapBits(mnt, mnt->blocksPerGroup)) return false;

    uint8_t* bitmap = Ext2GetBlockBitmap(mnt, g);
    if (!bitmap) return false;
    if (!(bitmap[bit / 8] & (1 << (bit % 8)))) return true;
    bitmap[bit / 8] &= ~(1 << (bit % 8));
    mnt->blockBitmapDirty[g] = true;
    mnt->bgdt[g].bg_free_blocks_count++;
    Ext2MarkGroupDirty(mnt, g);
    Ext2BumpMetaOps(mnt);
    if (mnt->nextFreeBlockHint && bit < mnt->nextFreeBlockHint[g])
        mnt->nextFreeBlockHint[g] = bit;
    return true;
}

// Allocate a free inode. Returns inode number or 0 on failure.
// isDir: increment bg_used_dirs_count.
static uint32_t Ext2AllocInode(Ext2Mount* mnt, bool isDir)
{
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    uint32_t firstGroup = 0;
    if (mnt->groupCount > 128 && mnt->dev && mnt->dev->name &&
        !strcmp(mnt->dev->name, "ahci-qemu-large")) firstGroup = 128;
    for (uint32_t step = 0; step < mnt->groupCount; ++step) {
        const uint32_t g = (firstGroup + step) % mnt->groupCount;
#else
    for (uint32_t g = 0; g < mnt->groupCount; ++g) {
#endif
        if (mnt->bgdt[g].bg_free_inodes_count == 0) continue;

        uint8_t* bitmap = Ext2GetInodeBitmap(mnt, g);
        if (!bitmap) continue;

        const uint32_t inodesInGroup = Ext2BoundedBitmapBits(mnt, mnt->inodesPerGroup);
        uint32_t start = mnt->nextFreeInodeHint ? mnt->nextFreeInodeHint[g] : 0;
        if (start >= inodesInGroup) start = 0;
        for (uint32_t pass = 0; pass < 2; ++pass) {
            uint32_t end = (pass == 0) ? inodesInGroup : start;
            uint32_t bit = (pass == 0) ? start : 0;
            while (bit < end) {
                // 64-bit word scan: skip 64 bits at once when fully set
                if ((bit & 63) == 0 && bit + 64 <= end) {
                    uint32_t qwordIdx = bit / 64;
                    uint64_t word = reinterpret_cast<const uint64_t*>(bitmap)[qwordIdx];
                    if (word == ~uint64_t{0}) { bit += 64; continue; }
                }
                uint32_t byteIdx = bit / 8;
                uint8_t  byte    = bitmap[byteIdx];
                if (byte == 0xFF) { bit = (byteIdx + 1) * 8; continue; }
                uint32_t bitInByte = bit & 7;
                if (!(byte & (1u << bitInByte))) {
                    bitmap[byteIdx] = byte | (uint8_t)(1u << bitInByte);
                    mnt->inodeBitmapDirty[g] = true;
                    mnt->bgdt[g].bg_free_inodes_count--;
                    if (isDir) mnt->bgdt[g].bg_used_dirs_count++;
                    Ext2MarkGroupDirty(mnt, g);
                    Ext2BumpMetaOps(mnt);
                    if (mnt->nextFreeInodeHint) mnt->nextFreeInodeHint[g] = bit + 1;
                    return g * mnt->inodesPerGroup + bit + 1;
                }
                ++bit;
            }
            if (start == 0) break;
        }
        if (mnt->nextFreeInodeHint) mnt->nextFreeInodeHint[g] = inodesInGroup;
    }
    return 0;
}

// Free an inode back to the bitmap.
static bool Ext2FreeInode(Ext2Mount* mnt, uint32_t ino, bool isDir)
{
    if (ino == 0) return false;
    uint32_t g = (ino - 1) / mnt->inodesPerGroup;
    uint32_t bit = (ino - 1) % mnt->inodesPerGroup;
    if (g >= mnt->groupCount || bit >= Ext2BoundedBitmapBits(mnt, mnt->inodesPerGroup)) return false;

    uint8_t* bitmap = Ext2GetInodeBitmap(mnt, g);
    if (!bitmap) return false;
    if (!(bitmap[bit / 8] & (1 << (bit % 8)))) return true;
    bitmap[bit / 8] &= ~(1 << (bit % 8));
    mnt->inodeBitmapDirty[g] = true;
    mnt->bgdt[g].bg_free_inodes_count++;
    if (isDir) mnt->bgdt[g].bg_used_dirs_count--;
    Ext2MarkGroupDirty(mnt, g);
    Ext2BumpMetaOps(mnt);
    if (mnt->nextFreeInodeHint && bit < mnt->nextFreeInodeHint[g])
        mnt->nextFreeInodeHint[g] = bit;
    Ext2InodeCacheInvalidate(mnt, ino);
    Ext2DirentCacheInvalidateParent(mnt, ino);
    return true;
}

// ---------------------------------------------------------------------------
// Write helpers: inode data write, block assignment
// ---------------------------------------------------------------------------

// Ensure inode has a block mapped at `fileBlock`. Allocates if needed.
// Returns disk block number or 0 on failure.
// Forward declaration: defined further down with the read path.
static Ext2BlockLookup Ext2ReadIndPointer(Ext2Mount* mnt,uint32_t indBlock,uint32_t idx,
                                        uint32_t batch=1,uint32_t* children=nullptr);

// Legacy small writes and batched append/reclamation share indirect blocks
// through two caches. The caller holds g_ext2Lock exclusively, so no reader
// can observe the interval between the device write and the cache update.
static bool Ext2WriteIndPointer(Ext2Mount* mnt, uint32_t block, uint32_t index,
                                uint32_t value)
{
    // Batch.Get and reclamation use this full-block cache. Never leave an old
    // pointer image there, including after a failed/partial device write.
    Ext2BlockCacheInvalidate(mnt, block);
    uint64_t offset = (static_cast<uint64_t>(block) << mnt->blockShift) + index * 4;
    bool written = Ext2DevWrite(mnt, offset, &value, sizeof(value));
    SpinLockAcquire(&mnt->indCacheLock);
    const auto slot=Ext2IndCacheSlot(mnt,block);
    if(mnt->indCacheBlockNum[slot]==block) {
        if(written && mnt->indCacheData[slot])
            reinterpret_cast<uint32_t*>(mnt->indCacheData[slot])[index]=value;
        else mnt->indCacheBlockNum[slot]=0;
    }
    SpinLockRelease(&mnt->indCacheLock);
    return written;
}

static constexpr uint32_t EXT2_FEATURE_RO_COMPAT_LARGE_FILE = 0x0002;

static bool Ext2HasFreeBlock(const Ext2Mount* mnt)
{
    for (uint32_t g = 0; g < mnt->groupCount; ++g)
        if (mnt->bgdt[g].bg_free_blocks_count) return true;
    return false;
}

// Linux ext2_max_size() for a filesystem without HUGE_FILE: the triply
// indirect tree limit, reduced so that a dense file's data plus indirect
// blocks stay below 2^32 512-byte sectors in i_blocks.
static uint64_t Ext2MaxFileBytes(uint32_t blockShift)
{
    const uint64_t ppb = 1ULL << (blockShift - 2);
    uint64_t upper = ((1ULL << 32) - 1) >> (blockShift - 9);
    uint64_t res = 12 + ppb + ppb * ppb + ppb * ppb * ppb;
    uint64_t meta = 1 + (1 + ppb) + (1 + ppb + ppb * ppb);
    if (res + meta > upper) {
        res = upper;
        uint64_t left = upper - 12 - ppb;
        meta = 1;
        if (left < ppb * ppb) {
            meta += 1 + (left + ppb - 1) / ppb;
        } else {
            meta += 1 + ppb;
            left -= ppb * ppb;
            meta += 1 + (left + ppb - 1) / ppb + (left + ppb * ppb - 1) / (ppb * ppb);
        }
        res -= meta;
    }
    constexpr uint64_t hardCap = 0x7fffffffffffffffULL; // off_t
    return res > (hardCap >> blockShift) ? hardCap : res << blockShift;
}

// Files above 2 GiB need RO_COMPAT_LARGE_FILE. Like Linux, set it on first
// use instead of refusing; revision 0 filesystems are capped at 2 GiB - 1.
static bool Ext2EnsureLargeFile(Ext2Mount* mnt, uint64_t size)
{
    if (size <= 0x7fffffffULL || (mnt->roCompat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
        return true;
    if (mnt->revLevel < 1) return false;
    const uint32_t features = mnt->roCompat | EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
    const uint64_t offset = 1024 + __builtin_offsetof(Ext2Superblock, s_feature_ro_compat);
    Ext2BlockCacheInvalidate(mnt, static_cast<uint32_t>(offset >> mnt->blockShift));
    if (!Ext2DevWrite(mnt, offset, &features, sizeof(features))) return false;
    mnt->roCompat = features;
    return true;
}

static void Ext2SetInodeSize(Ext2Inode* ino, uint64_t size)
{
    ino->i_size = static_cast<uint32_t>(size);
    if ((ino->i_mode & EXT2_S_IFMT) == EXT2_S_IFREG)
        ino->i_dir_acl = static_cast<uint32_t>(size >> 32);
}

// Locate a file block in the inode's block tree: the i_block[] slot, the
// tree depth below it (0 direct, 1 single, 2 double, 3 triple) and the
// pointer index at each indirect level. False past the triply indirect range.
struct Ext2BlockPath {
    unsigned slot = 0;
    unsigned depth = 0;
    uint32_t index[3] = {};
};

static bool Ext2FindBlockPath(uint32_t blockSize, uint64_t fileBlock, Ext2BlockPath* path)
{
    const uint64_t pointers = blockSize / 4;
    if (fileBlock < 12) { path->slot = static_cast<unsigned>(fileBlock); path->depth = 0; return true; }
    fileBlock -= 12;
    uint64_t span = 1;
    for (unsigned depth = 1; depth <= 3; ++depth) {
        span *= pointers;
        if (fileBlock < span) {
            path->slot = 11 + depth;
            path->depth = depth;
            for (unsigned level = depth; level > 0; --level) {
                path->index[level - 1] = static_cast<uint32_t>(fileBlock % pointers);
                fileBlock /= pointers;
            }
            return true;
        }
        fileBlock -= span;
    }
    return false;
}

// Count one more filesystem block in i_blocks (512-byte units). The size
// limit keeps a dense file below 2^32 sectors; this refuses anything else
// (for example an external xattr block) rather than wrapping the count.
static bool Ext2ChargeBlock(const Ext2Mount* mnt, Ext2Inode* ino)
{
    const uint32_t sectors = mnt->blockSize / 512;
    if (ino->i_blocks > 0xffffffffu - sectors) return false;
    ino->i_blocks += sectors;
    return true;
}

static uint32_t Ext2AllocZeroedIndirect(Ext2Mount* mnt)
{
    uint32_t nb = Ext2AllocBlock(mnt);
    if (!nb) return 0;
    auto* zb = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!zb) { Ext2FreeBlock(mnt, nb); return 0; }
    memset(zb, 0, mnt->blockSize);
    bool ok = Ext2WriteBlock(mnt, nb, zb);
    kfree(zb);
    if (!ok) { Ext2FreeBlock(mnt, nb); return 0; }
    return nb;
}

// Ensure inode has a block mapped at `fileBlock`, allocating the data block
// and any missing direct, singly, doubly or triply indirect blocks.
// Returns disk block number or 0 on failure. The caller writes the inode.
static uint32_t Ext2EnsureBlock(Ext2Mount* mnt, Ext2Inode* ino,
                                uint32_t inoNum, uint32_t fileBlock, bool* allocated = nullptr)
{
    (void)inoNum;
    if (allocated) *allocated = false;
    Ext2BlockPath path;
    if (!Ext2FindBlockPath(mnt->blockSize, fileBlock, &path)) return 0;
    uint32_t* top = &ino->i_block[path.slot];
    if (!path.depth) {
        if (*top) return *top;
        if (ino->i_blocks > 0xffffffffu - mnt->blockSize / 512) return 0;
        uint32_t nb = Ext2AllocBlock(mnt);
        if (!nb) return 0;
        *top = nb;
        Ext2ChargeBlock(mnt, ino);
        if (allocated) *allocated = true;
        return nb;
    }
    if (!*top) {
        if (ino->i_blocks > 0xffffffffu - mnt->blockSize / 512) return 0;
        uint32_t nb = Ext2AllocZeroedIndirect(mnt);
        if (!nb) return 0;
        *top = nb;
        Ext2ChargeBlock(mnt, ino);
    }
    uint32_t parent = *top;
    for (unsigned level = 0; level < path.depth; ++level) {
        const bool leaf = level + 1 == path.depth;
        // Use the indirect-block read cache (fed by Ext2ReadIndPointer and
        // kept coherent by Ext2WriteIndPointer/Ext2WriteBlock). A raw 4-byte
        // read here cost one device command per written block.
        const auto entry = Ext2ReadIndPointer(mnt, parent, path.index[level]);
        if (entry.failed) return 0;
        if (entry.block) { parent = entry.block; continue; }
        if (ino->i_blocks > 0xffffffffu - mnt->blockSize / 512) return 0;
        uint32_t nb = leaf ? Ext2AllocBlock(mnt) : Ext2AllocZeroedIndirect(mnt);
        if (!nb) return 0;
        // A failed pointer write may still have reached the disk: keep the
        // block allocated (at worst leaked) rather than reusable.
        if (!Ext2WriteIndPointer(mnt, parent, path.index[level], nb)) return 0;
        Ext2ChargeBlock(mnt, ino);
        if (leaf && allocated) *allocated = true;
        parent = nb;
    }
    return parent;
}

static constexpr uint32_t EXT2_APPEND_MAX_BLOCKS = 256;
// 64 KiB unless the mount chose larger transactions; never more than one
// indirect block's worth of pointers (see Ext2AppendBatch).
static uint32_t Ext2AppendBlocks(const Ext2Mount* mnt)
{
    uint32_t blocks = mnt->appendBlocks ? mnt->appendBlocks : (64u * 1024) >> mnt->blockShift;
    if (blocks > EXT2_APPEND_MAX_BLOCKS) blocks = EXT2_APPEND_MAX_BLOCKS;
    if (blocks > mnt->blockSize / 4) blocks = mnt->blockSize / 4;
    return blocks ? blocks : 1;
}

// Private metadata for one append chunk of at most mnt->appendBlocks file
// blocks: 16 (64 KiB at 4 KiB) by default, up to EXT2_APPEND_MAX_BLOCKS on a
// stacked stream device. appendBlocks never exceeds the pointers per indirect
// block (at least 256 with 1--4 KiB blocks), so a chunk crosses at most one
// indirect boundary and touches at most five indirect pages: the doubly
// indirect root and leaf followed by a new triply indirect root, middle and
// leaf, or a triply indirect root with two middle/leaf pairs.
// The caller holds g_ext2Lock for writing throughout the transaction.
struct Ext2AppendBatch {
    Ext2Mount* mnt;
    struct Page {
        PhysicalAddress phys;
        uint32_t block = 0;
        bool dirty = false;
    } pages[5];
    PhysicalAddress tailPage;
    uint32_t count = 0;
    uint32_t allocated[EXT2_APPEND_MAX_BLOCKS + 5]; // data blocks plus at most five indirect blocks
    uint32_t allocatedCount = 0;
    int error = -5;

    explicit Ext2AppendBatch(Ext2Mount* mount) : mnt(mount) {}
    ~Ext2AppendBatch() {
        for (auto& page : pages) PmmFreePage(page.phys);
        PmmFreePage(tailPage);
    }
    void Reset() { count = allocatedCount = 0; error = -5; }
    uint32_t Allocate() {
        if (allocatedCount == EXT2_APPEND_MAX_BLOCKS + 5) return 0;
        uint32_t block = Ext2AllocBlock(mnt);
        if (!block) { error = -28; return 0; }
        allocated[allocatedCount++] = block;
        return block;
    }
    bool Rollback() {
        // Before publishing any pointers, all these blocks remain private.
        // Their bitmap buffers were loaded by Allocate, so freeing needs no
        // new bitmap allocation or read.
        bool ok = true;
        while (allocatedCount)
            if (!Ext2FreeBlock(mnt, allocated[--allocatedCount])) ok = false;
        return ok;
    }
    uint32_t* Get(uint32_t block, bool fresh = false) {
        for (uint32_t i = 0; i < count; ++i)
            if (pages[i].block == block)
                return reinterpret_cast<uint32_t*>(PhysToVirt(pages[i].phys).raw());
        if (count == 5) return nullptr;
        auto& page = pages[count];
        if (!page.phys) page.phys = PmmAllocPageAccounted(MemTag::KernelData,KernelPid,PmmOwner::FsBuffers);
        if (!page.phys) { error = -12; return nullptr; }
        auto* data = reinterpret_cast<uint32_t*>(PhysToVirt(page.phys).raw());
        if (fresh) memset(data, 0, mnt->blockSize);
        else if (!Ext2ReadBlock(mnt, block, data)) return nullptr;
        page.block = block;
        page.dirty = fresh;
        ++count;
        return data;
    }
    void Dirty(uint32_t block) {
        for (uint32_t i = 0; i < count; ++i)
            if (pages[i].block == block) pages[i].dirty = true;
    }
    uint8_t* Tail() {
        if (!tailPage) tailPage = PmmAllocPageAccounted(MemTag::KernelData,KernelPid,PmmOwner::FsBuffers);
        if (!tailPage) { error = -12; return nullptr; }
        return reinterpret_cast<uint8_t*>(PhysToVirt(tailPage).raw());
    }
    bool Flush() {
        for (uint32_t i = count; i > 0; --i) {
            auto& page = pages[i - 1];
            if (!page.dirty) continue;
            const void* data = reinterpret_cast<void*>(PhysToVirt(page.phys).raw());
            // Retry the identical image after a recovered device error. Never
            // reload older pointers/counts midway through this append.
            if (!Ext2WriteBlock(mnt, page.block, data) &&
                !Ext2WriteBlock(mnt, page.block, data)) return false;
            Ext2BlockCachePut(mnt, page.block, data);
        }
        return true;
    }
};

static uint32_t Ext2AppendEnsureBlock(Ext2AppendBatch& batch, Ext2Inode* ino,
                                      uint32_t fileBlock, bool* fresh = nullptr)
{
    if (fresh) *fresh = false;
    Ext2BlockPath path;
    if (!Ext2FindBlockPath(batch.mnt->blockSize, fileBlock, &path)) return 0;
    uint32_t* top = &ino->i_block[path.slot];
    if (!*top) {
        if (ino->i_blocks > 0xffffffffu - batch.mnt->blockSize / 512) return 0;
        uint32_t block = batch.Allocate();
        if (!block || (path.depth && !batch.Get(block, true))) return 0;
        *top = block;
        Ext2ChargeBlock(batch.mnt, ino);
        if (!path.depth && fresh) *fresh = true;
    }
    uint32_t parent = *top;
    for (unsigned level = 0; level < path.depth; ++level) {
        const bool leaf = level + 1 == path.depth;
        auto* entries = batch.Get(parent);
        if (!entries) return 0;
        uint32_t& entry = entries[path.index[level]];
        if (!entry) {
            if (ino->i_blocks > 0xffffffffu - batch.mnt->blockSize / 512) return 0;
            uint32_t block = batch.Allocate();
            if (!block || (!leaf && !batch.Get(block, true))) return 0;
            entry = block;
            batch.Dirty(parent);
            Ext2ChargeBlock(batch.mnt, ino);
            if (leaf && fresh) *fresh = true;
        }
        parent = entry;
    }
    return parent;
}

// Append in bounded batches, publishing data before new indirect pointers
// and the inode size. The write-behind path also batches unaligned appends.
// Scratch frames are kernel-owned and never mapped to users.
static int Ext2AppendInodeData(Ext2Mount* mnt, Ext2Inode* ino, uint32_t inoNum,
                               const void* buf, uint64_t len, uint64_t offset)
{
    Ext2AppendBatch batch(mnt);
    auto* src = static_cast<const uint8_t*>(buf);
    uint64_t done = 0;
    while (done < len) {
        batch.Reset();
        Ext2Inode staged = *ino;
        const uint32_t headOffset=uint32_t(offset+done)&(mnt->blockSize-1);
        const uint64_t capacity=(uint64_t(Ext2AppendBlocks(mnt))<<mnt->blockShift)-headOffset;
        const uint64_t chunk=len-done<capacity?len-done:capacity;
        const uint32_t blocks=static_cast<uint32_t>((headOffset+chunk+mnt->blockSize-1)
                                                    >>mnt->blockShift);
        uint32_t diskBlocks[EXT2_APPEND_MAX_BLOCKS];
        const uint32_t first=static_cast<uint32_t>((offset+done)>>mnt->blockShift);
        bool headFresh=false;
        for (uint32_t i=0;i<blocks;++i) {
            diskBlocks[i]=Ext2AppendEnsureBlock(batch,&staged,first+i,i?nullptr:&headFresh);
            if (!diskBlocks[i]) {
                // Earlier chunks are committed: report them like a short write.
                const int error=batch.Rollback()?batch.error:-5;
                return done?static_cast<int>(done):error;
            }
        }

        uint32_t index=0;
        uint64_t written=0;
        if (headOffset) {
            uint8_t* data=batch.Tail();
            if (!data || (!headFresh && !Ext2ReadBlock(mnt,diskBlocks[0],data))) {
                const int error=batch.Rollback()?batch.error:-5;
                return done?static_cast<int>(done):error;
            }
            if (headFresh) memset(data,0,headOffset);
            const uint64_t room=mnt->blockSize-headOffset;
            written=chunk<room?chunk:room;
            memcpy(data+headOffset,src+done,written);
            if (written<room) memset(data+headOffset+written,0,room-written);
            if (!Ext2WriteBlock(mnt,diskBlocks[index++],data,inoNum)) {
                batch.Rollback();
                return -5;
            }
        }

        while (chunk-written>=mnt->blockSize) {
            const uint32_t full=static_cast<uint32_t>((chunk-written)>>mnt->blockShift);
            uint32_t run=1;
            while (run<full && diskBlocks[index+run]==diskBlocks[index]+run) ++run;
            for (uint32_t b=0;b<run;++b)
                Ext2BlockCacheInvalidate(mnt,diskBlocks[index+b]);
            Ext2InvalidateIndirectRun(mnt,diskBlocks[index],run);
            const uint64_t bytes=uint64_t(run)<<mnt->blockShift;
            if (!Ext2DevWrite(mnt,uint64_t(diskBlocks[index])<<mnt->blockShift,
                              src+done+written,bytes,WriteBehindQueue::Kind::Data,inoNum)) {
                batch.Rollback();
                return -5;
            }
            index+=run;
            written+=bytes;
        }
        if (written<chunk) {
            uint8_t* data=batch.Tail();
            if (!data) {
                const int error=batch.Rollback()?batch.error:-5;
                return done?static_cast<int>(done):error;
            }
            // Beyond the old EOF, bytes outside the write must read as zero.
            memset(data,0,mnt->blockSize);
            memcpy(data,src+done+written,chunk-written);
            if (!Ext2WriteBlock(mnt,diskBlocks[index],data,inoNum)) {
                batch.Rollback();
                return -5;
            }
        }
        // Data first, then leaf-before-parent pointers, then a single inode
        // update for the whole logical chunk, even if physically fragmented.
        // Once metadata I/O starts, never free the new blocks on an error:
        // some pointers may already be persisted. This is not a journal;
        // report EIO rather than claiming success or freeing referenced data.
        if (!batch.Flush()) return -5;
        Ext2SetInodeSize(&staged, offset + done + chunk);
        Ext2Touch(&staged);
        if (!Ext2WriteInode(mnt, inoNum, &staged) &&
            !Ext2WriteInode(mnt, inoNum, &staged)) return -5;
        *ino = staged;
        done += chunk;
    }
    return static_cast<int>(done);
}

// Write `len` bytes to inode data at `offset`. Returns bytes written.
//
// Performance: coalesces runs of contiguous full-block writes into a
// single Ext2DevWrite, bypassing per-block cache invalidation overhead.
// For typical sequential writes (nix-install extracting large files),
// ext2 allocates blocks contiguously, so the run often spans the whole
// request — collapsing many per-block virtio round-trips into one.
static int Ext2WriteInodeData(Ext2Mount* mnt, Ext2Inode* ino, uint32_t inoNum,
                              const void* buf, uint64_t len, uint64_t offset)
{
    // Regular files end at the mount's size limit (i_size + i_size_high,
    // mapped through triply indirect blocks). Like Linux at s_maxbytes, write
    // the part below the limit and return EFBIG at or past it.
    const bool regular = (ino->i_mode & EXT2_S_IFMT) == EXT2_S_IFREG;
    const uint64_t maxFileBytes = regular ? mnt->maxFileBytes : 0xffffffffULL;
    if (len > 0x7fffffffULL) len = 0x7fffffffULL; // the result is an int
    if (offset >= maxFileBytes) return len ? -27 : 0;
    if (len > maxFileBytes - offset) len = maxFileBytes - offset;
    if (!len) return 0;
    if (regular && !Ext2EnsureLargeFile(mnt, offset + len)) return -5;
    const uint64_t oldSize = Ext2InodeSize(ino);
    const uint32_t minimumAppend=mnt->writeback.bytes?mnt->blockSize:64*1024;
    if (regular && mnt->blockSize <= 4096 && len >= minimumAppend &&
        offset == oldSize && (mnt->writeback.bytes || (offset & (mnt->blockSize - 1)) == 0)) {
        // A batch allocates a whole chunk or nothing. When none fits,
        // fall back to block-at-a-time so a nearly full filesystem still
        // takes the bytes that fit before ENOSPC.
        const int appended = Ext2AppendInodeData(mnt, ino, inoNum, buf, len, offset);
        if (appended != -28) return appended;
    }

    auto* src = static_cast<const uint8_t*>(buf);
    uint64_t bytesWritten = 0;
    const auto original=*ino;
    const auto kind=regular?WriteBehindQueue::Kind::Data:WriteBehindQueue::Kind::Other;
    const uint32_t file=regular?inoNum:0;

    // Cap run-coalesce length to match read path / virtio DMA buffer.
    static constexpr uint64_t MAX_RUN_BYTES = 64 * 1024;

    auto* blockBuf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!blockBuf) return -12;

    // Returned only when nothing was written: a short count otherwise, so a
    // caller never sees 0 (and retries forever) for a full filesystem.
    int error = -5;
    while (bytesWritten < len) {
        uint32_t fileBlock = static_cast<uint32_t>((offset + bytesWritten) >> mnt->blockShift);
        uint32_t blockOff  = static_cast<uint32_t>((offset + bytesWritten) & (mnt->blockSize - 1));
        bool fresh = false;
        uint32_t diskBlock = Ext2EnsureBlock(mnt, ino, inoNum, fileBlock, &fresh);
        if (!diskBlock) {
            error = Ext2HasFreeBlock(mnt) ? -5 : -28;
            break;
        }

        uint32_t avail = mnt->blockSize - blockOff;
        uint64_t remaining = len - bytesWritten;

        // Full-block write: try to coalesce a run of contiguous blocks
        if (blockOff == 0 && remaining >= mnt->blockSize) {
            uint32_t runBlocks = 1;
            uint32_t maxRun = static_cast<uint32_t>(remaining >> mnt->blockShift);
            if (maxRun > (MAX_RUN_BYTES >> mnt->blockShift))
                maxRun = MAX_RUN_BYTES >> mnt->blockShift;

            while (runBlocks < maxRun) {
                uint32_t nextDb = Ext2EnsureBlock(mnt, ino, inoNum, fileBlock + runBlocks);
                if (nextDb != diskBlock + runBlocks) break;
                ++runBlocks;
            }

            uint64_t runBytes = static_cast<uint64_t>(runBlocks) << mnt->blockShift;
            uint64_t runOff   = static_cast<uint64_t>(diskBlock) << mnt->blockShift;

            // Invalidate caches for all blocks in the run
            for (uint32_t b = 0; b < runBlocks; ++b)
                Ext2BlockCacheInvalidate(mnt, diskBlock + b);

            Ext2InvalidateIndirectRun(mnt, diskBlock, runBlocks);

            if (!Ext2DevWrite(mnt, runOff, src + bytesWritten, runBytes,kind,file)) break;
            bytesWritten += runBytes;
        } else {
            // Partial block: read-modify-write via bounce buffer.
            uint64_t toCopy = remaining;
            if (toCopy > avail) toCopy = avail;

            if (blockOff == 0 && toCopy == mnt->blockSize) {
                // Full block but couldn't coalesce (shouldn't normally happen)
                Ext2BlockCacheInvalidate(mnt, diskBlock);
                if (!Ext2DevWrite(mnt, static_cast<uint64_t>(diskBlock) << mnt->blockShift,
                                  src + bytesWritten, mnt->blockSize,kind,file))
                    break;
            } else {
                // A newly allocated block holds whatever a previous owner
                // left on disk: never expose that around a partial write.
                if (fresh) memset(blockBuf, 0, mnt->blockSize);
                else if (!Ext2ReadBlock(mnt, diskBlock, blockBuf)) break;
                memcpy(blockBuf + blockOff, src + bytesWritten, toCopy);
                if (!Ext2WriteBlock(mnt, diskBlock, blockBuf,file)) break;
            }
            bytesWritten += toCopy;
        }
    }

    kfree(blockBuf);

    // An overwrite within one timestamp tick may leave the inode unchanged.
    // Skip that record so adjacent data can coalesce. Preserve any changed
    // block mappings even when a later allocation or write was short.
    if (bytesWritten) {
        const uint64_t newEnd=offset+bytesWritten;
        if (newEnd>oldSize) Ext2SetInodeSize(ino,newEnd);
        Ext2Touch(ino);
    }
    if ((!mnt->writeback.bytes || memcmp(&original,ino,sizeof(original))) &&
        !Ext2WriteInode(mnt,inoNum,ino)) return -5;

    return bytesWritten ? static_cast<int>(bytesWritten) : error;
}

// Free all data blocks of an inode (direct + indirect).
struct Ext2FreeBatch {
    Ext2FreeBatch* next;
    uint32_t count;
    uint32_t blocks[256];
};

static void Ext2DisposeFreeBatch(Ext2FreeBatch* batch)
{
    while (batch) { auto* next = batch->next; kfree(batch); batch = next; }
}

static bool Ext2CollectFreeTree(Ext2Mount* mnt, uint32_t block, unsigned depth,
                                Ext2FreeBatch** batch)
{
    if (!block) return true;
    if (block < mnt->firstDataBlock || block >= mnt->totalBlocks) return false;
    uint32_t rel = block - mnt->firstDataBlock;
    uint8_t* bitmap = Ext2GetBlockBitmap(mnt, rel / mnt->blocksPerGroup);
    uint32_t bit = rel % mnt->blocksPerGroup;
    if (!bitmap || bit >= Ext2BoundedBitmapBits(mnt, mnt->blocksPerGroup) ||
        !(bitmap[bit / 8] & (1 << (bit % 8)))) return false;
    if (depth) {
        auto* entries = static_cast<uint32_t*>(kmalloc(mnt->blockSize));
        if (!entries) return false;
        if (!Ext2ReadBlock(mnt, block, entries)) { kfree(entries); return false; }
        for (uint32_t i = 0; i < mnt->blockSize / sizeof(uint32_t); ++i) {
            if (!Ext2CollectFreeTree(mnt, entries[i], depth - 1, batch)) {
                kfree(entries);
                return false;
            }
        }
        kfree(entries);
    }
    if (!*batch || (*batch)->count == 256) {
        auto* chunk = static_cast<Ext2FreeBatch*>(kmalloc(sizeof(Ext2FreeBatch)));
        if (!chunk) return false;
        chunk->next = *batch;
        chunk->count = 0;
        *batch = chunk;
    }
    (*batch)->blocks[(*batch)->count++] = block;
    return true;
}

static bool Ext2FreeInodeBlocks(Ext2Mount* mnt, uint32_t number, Ext2Inode* inode)
{
    Ext2FreeBatch* batch = nullptr;
    // Fast symlinks store bytes, not disk block numbers, in i_block[].
    bool fastSymlink = (inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK && inode->i_blocks == 0;
    if (fastSymlink) {
        if (Ext2InodeSize(inode) > sizeof(inode->i_block)) return false;
    } else {
        for (unsigned i = 0; i < 15; ++i) {
            if (!Ext2CollectFreeTree(mnt, inode->i_block[i], i < 12 ? 0 : i - 11, &batch)) {
                Ext2DisposeFreeBatch(batch);
                return false;
            }
        }
    }
    // Preload the inode bitmap too: bitmap release below needs no allocation
    // or reads. Persist detached pointers BEFORE any block becomes reusable.
    if (!Ext2GetInodeBitmap(mnt, (number - 1) / mnt->inodesPerGroup)) {
        Ext2DisposeFreeBatch(batch);
        return false;
    }
    Ext2Inode cleared = *inode;
    memset(cleared.i_block, 0, sizeof(cleared.i_block));
    cleared.i_blocks = 0;
    cleared.i_size = 0;
    if ((cleared.i_mode & EXT2_S_IFMT) == EXT2_S_IFREG) cleared.i_dir_acl = 0;
    if (!Ext2WriteInode(mnt, number, &cleared)) {
        Ext2DisposeFreeBatch(batch);
        return false;
    }
    *inode = cleared;
    for (auto* chunk = batch; chunk; chunk = chunk->next)
        for (uint32_t i = 0; i < chunk->count; ++i)
            Ext2FreeBlock(mnt, chunk->blocks[i]);
    Ext2DisposeFreeBatch(batch);
    return true;
}

static bool Ext2ReclaimInode(Ext2Mount* mnt, uint32_t ino, Ext2Inode* data)
{
    if (!Ext2FreeInodeBlocks(mnt, ino, data)) return false;
    data->i_dtime = Ext2Now();
    if (!data->i_dtime) data->i_dtime = 1;
    // Deleted/reused inodes must not retain stale upper owner bits. Open
    // unlinked inodes reach this point only after their final hold is gone.
    memset(data->i_osd2 + 4, 0, 4);
    if (!Ext2WriteInode(mnt, ino, data)) return false;
    return Ext2FreeInode(mnt, ino, (data->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
}

// Called only at top-level filesystem write/sync boundaries, never from
// bitmap auto-sync or an IRQ close. Each queued inode remains allocated.
static int Ext2DrainOrphans(Ext2Mount* mnt)
{
    if (int error = Ext2PrepareMutation(mnt)) return error;
    for (;;) {
        uint64_t flags = IrqSpinLockAcquire(&g_ext2OpenLock);
        auto** link = &g_ext2OpenInodes;
        while (*link && !((*link)->mnt == mnt && (*link)->orphan && (*link)->holders == 0))
            link = &(*link)->next;
        auto* orphan = *link;
        if (orphan) Ext2RemoveOpenLocked(orphan);
        IrqSpinLockRelease(&g_ext2OpenLock, flags);
        if (!orphan) return 0;
        Ext2Inode data;
        bool read = Ext2ReadInode(mnt, orphan->inode, &data);
        if (read && data.i_links_count) {
            // Namespace removal committed but its metadata write failed.
            // The queued orphan records the intended final link count.
            data.i_links_count = 0;
            data.i_ctime = Ext2Now();
            read = Ext2WriteInode(mnt, orphan->inode, &data);
        }
        if (!read || !Ext2ReclaimInode(mnt, orphan->inode, &data)) {
            flags = IrqSpinLockAcquire(&g_ext2OpenLock);
            Ext2InsertOpenLocked(orphan);
            IrqSpinLockRelease(&g_ext2OpenLock, flags);
            SerialPrintf("ext2: failed reclaiming orphan inode %u\n", orphan->inode);
            return -5;
        }
        FileObjectDispose(&orphan->file);
        kfree(orphan);
    }
}

static int Ext2DropLink(Ext2Mount* mnt, uint32_t ino, Ext2Inode* data, bool directory)
{
    if (!data->i_links_count) return -5;
    if (directory) data->i_links_count = 0; // removed parent entry and '.'
    else --data->i_links_count;
    data->i_ctime = Ext2Now();
    bool deferred = !data->i_links_count && Ext2MarkOpenOrphan(mnt, ino);
    if (!Ext2WriteInode(mnt, ino, data)) return -5;
    if (data->i_links_count || deferred) return 0;
    return Ext2ReclaimInode(mnt, ino, data) ? 0 : -5;
}

// ---------------------------------------------------------------------------
// Directory manipulation
// ---------------------------------------------------------------------------

// Add a directory entry to a directory inode.
static bool Ext2PrepareDirectoryWrite(Ext2Mount* mnt, uint32_t dirIno, Ext2Inode* dirData)
{
    // Reads scan every directory block. Before a linear mutation, retire any
    // host-created HTree index: its root/node payload is hidden by directory
    // record lengths, and all leaf entries remain valid for linear scanning.
    // Otherwise adding an entry to root slack destroys the still-advertised
    // index and the next e2fsck reports a corrupt HTree root.
    constexpr uint32_t EXT2_INDEX_FL = 0x1000;
    if (!(dirData->i_flags & EXT2_INDEX_FL)) return true;
    dirData->i_flags &= ~EXT2_INDEX_FL;
    return Ext2WriteInode(mnt, dirIno, dirData);
}

static bool Ext2DirAdd(Ext2Mount* mnt, uint32_t dirIno, Ext2Inode* dirData,
                       uint32_t childIno, const char* name, uint8_t fileType, bool* committed = nullptr,
                       bool* publicationAttempted = nullptr)
{
    if (committed) *committed = false;
    if (publicationAttempted) *publicationAttempted = false;
    uint32_t nameLen = 0;
    for (const char* p = name; *p; ++p) ++nameLen;
    if (nameLen == 0 || nameLen > 255) return false;
    if (!Ext2PrepareDirectoryWrite(mnt, dirIno, dirData)) return false;

    // SerialPrintf("ext2: DirAdd '%s' (ino %u) into dir ino %u\n", name, childIno, dirIno);

    // Required size for new entry (8 bytes header + name, 4-byte aligned)
    uint32_t neededLen = ((8 + nameLen + 3) / 4) * 4;

    uint64_t dirSize = Ext2InodeSize(dirData);
    auto* blockBuf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!blockBuf) return false;

    // Scan existing entries for space (look for slack in last entry's rec_len)
    uint64_t off = 0;
    while (off < dirSize) {
        uint32_t fileBlock = static_cast<uint32_t>(off >> mnt->blockShift);
        uint32_t diskBlock = Ext2BlockMap(mnt, dirData, fileBlock).block;
        if (!diskBlock || !Ext2ReadBlock(mnt, diskBlock, blockBuf)) { kfree(blockBuf); return false; }

        uint32_t pos = 0;
        while (pos < mnt->blockSize) {
            auto* de = reinterpret_cast<Ext2DirEntry2*>(blockBuf + pos);
            if (!Ext2DirEntryValid(de, pos, mnt->blockSize)) { kfree(blockBuf); return false; }

            // Calculate actual size of this entry
            uint32_t actualLen = ((8 + de->name_len + 3) / 4) * 4;
            if (de->inode == 0) actualLen = 0; // deleted entry uses no real space

            uint32_t slack = de->rec_len - actualLen;
            if (slack >= neededLen) {
                // Split this entry
                if (de->inode != 0) {
                    de->rec_len = static_cast<uint16_t>(actualLen);
                    pos += actualLen;
                }
                auto* newDe = reinterpret_cast<Ext2DirEntry2*>(blockBuf + pos);
                newDe->inode = childIno;
                newDe->rec_len = static_cast<uint16_t>(
                    de->inode != 0 ? slack : de->rec_len);
                newDe->name_len = static_cast<uint8_t>(nameLen);
                newDe->file_type = fileType;
                for (uint32_t i = 0; i < nameLen; ++i) newDe->name[i] = name[i];

                if(publicationAttempted)*publicationAttempted=true;
                bool written = Ext2WriteBlock(mnt, diskBlock, blockBuf);
                kfree(blockBuf);
                if (!written) return false;
                if (committed) *committed = true;
                Ext2Touch(dirData);
                bool metadataWritten = Ext2WriteInode(mnt, dirIno, dirData);
                Ext2DirentCacheInvalidateParent(mnt, dirIno);
                return metadataWritten;
            }

            pos += de->rec_len;
        }
        off += mnt->blockSize;
    }

    // No space found — allocate a new block for the directory
    uint32_t newBlock = Ext2EnsureBlock(mnt, dirData, dirIno,
                                        static_cast<uint32_t>(dirSize >> mnt->blockShift));
    if (!newBlock) { kfree(blockBuf); return false; }

    // Fill the new block with our entry
    memset(blockBuf, 0, mnt->blockSize);
    auto* newDe = reinterpret_cast<Ext2DirEntry2*>(blockBuf);
    newDe->inode = childIno;
    newDe->rec_len = static_cast<uint16_t>(mnt->blockSize); // spans entire block
    newDe->name_len = static_cast<uint8_t>(nameLen);
    newDe->file_type = fileType;
    for (uint32_t i = 0; i < nameLen; ++i) newDe->name[i] = name[i];

    if(publicationAttempted)*publicationAttempted=true;
    bool written = Ext2WriteBlock(mnt, newBlock, blockBuf);
    kfree(blockBuf);
    if (!written) return false;
    if (committed) *committed = true;

    // Update directory size
    dirData->i_size = static_cast<uint32_t>(dirSize + mnt->blockSize);
    Ext2Touch(dirData);
    bool metadataWritten = Ext2WriteInode(mnt, dirIno, dirData);
    Ext2DirentCacheInvalidateParent(mnt, dirIno);
    return metadataWritten;
}

// Remove a directory entry by name. Returns the removed inode number or 0.
static uint32_t Ext2DirRemove(Ext2Mount* mnt, Ext2Inode* dirData,
                              uint32_t dirIno, const char* name, bool* committed = nullptr)
{
    if (committed) *committed = false;
    if (!Ext2PrepareDirectoryWrite(mnt, dirIno, dirData)) return 0;
    uint32_t nameLen = 0;
    for (const char* p = name; *p; ++p) ++nameLen;

    uint64_t dirSize = Ext2InodeSize(dirData);
    auto* blockBuf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!blockBuf) return 0;

    uint64_t off = 0;
    while (off < dirSize) {
        uint32_t fileBlock = static_cast<uint32_t>(off >> mnt->blockShift);
        uint32_t diskBlock = Ext2BlockMap(mnt, dirData, fileBlock).block;
        if (!diskBlock || !Ext2ReadBlock(mnt, diskBlock, blockBuf)) break;

        uint32_t pos = 0;
        Ext2DirEntry2* prevDe = nullptr;
        while (pos < mnt->blockSize) {
            auto* de = reinterpret_cast<Ext2DirEntry2*>(blockBuf + pos);
            if (!Ext2DirEntryValid(de, pos, mnt->blockSize)) break;

            if (de->inode != 0 && de->name_len == nameLen) {
                bool match = true;
                for (uint32_t i = 0; i < nameLen; ++i)
                    if (de->name[i] != name[i]) { match = false; break; }
                if (match) {
                    uint32_t removedIno = de->inode;
                    if (prevDe) {
                        // Merge with previous entry
                        prevDe->rec_len += de->rec_len;
                    } else {
                        // First entry in block — zero the inode
                        de->inode = 0;
                    }
                    bool written = Ext2WriteBlock(mnt, diskBlock, blockBuf);
                    kfree(blockBuf);
                    if (!written) return 0;
                    if (committed) *committed = true;
                    Ext2Touch(dirData);
                    bool metadataWritten = Ext2WriteInode(mnt, dirIno, dirData);
                    Ext2DirentCacheInvalidateParent(mnt, dirIno);
                    return metadataWritten ? removedIno : 0;
                }
            }
            prevDe = de;
            pos += de->rec_len;
        }
        off += mnt->blockSize;
    }
    kfree(blockBuf);
    return 0;
}

// Resolve parent directory and extract final component from a path.
// Returns parent inode number. Writes component name into `nameOut`.
static uint32_t Ext2ResolveParent(Ext2Mount* mnt, const char* relPath,
                                  char* nameOut, uint32_t nameOutSize,
                                  uint32_t startInode=EXT2_ROOT_INO,int* error=nullptr)
{
    if(error)*error=0;
    if(relPath[0]=='/')startInode=EXT2_ROOT_INO;
    const char* p = relPath;
    while (*p == '/') ++p; // skip leading slashes

    // Compute the effective end of the path, ignoring any trailing slashes.
    // POSIX treats mkdir("foo/") / rename("foo/") as operating on "foo"; without
    // this the leaf component parses as empty and every create op on a
    // trailing-slash path fails (BRO-195: SuperTuxKart's cache-dir mkdir loop).
    const char* end = p;
    while (*end) ++end;
    while (end > p && end[-1] == '/') --end;

    // Find the last slash within [p, end).
    const char* lastSlash = nullptr;
    for (const char* q = p; q < end; ++q)
        if (*q == '/') lastSlash = q;

    if (!lastSlash) {
        if (end-p >= nameOutSize) { if(error)*error=-36; return 0; }
        // No slash — parent is root, name is the entire (trimmed) path
        uint32_t i = 0;
        while (p + i < end && i < nameOutSize - 1) { nameOut[i] = p[i]; ++i; }
        nameOut[i] = '\0';
        return startInode;
    }

    // Copy parent path (everything before the last slash)
    uint32_t parentLen = static_cast<uint32_t>(lastSlash - p);
    if (parentLen >= PathMax) { if(error)*error=-36; return 0; }
    PathBuffer parentPath(parentLen+1);
    if (!parentPath.allocate()) { if(error)*error=-12; return 0; }
    for (uint32_t i = 0; i < parentLen; ++i) parentPath[i] = p[i];
    parentPath[parentLen] = '\0';

    // Copy name (after last slash, up to the trimmed end)
    const char* name = lastSlash + 1;
    while (name < end && *name == '/') ++name;
    if (end-name >= nameOutSize) { if(error)*error=-36; return 0; }
    uint32_t ni = 0;
    while (name + ni < end && name[ni] && ni < nameOutSize - 1) { nameOut[ni] = name[ni]; ++ni; }
    nameOut[ni] = '\0';

    return Ext2ResolvePath(mnt, startInode, parentPath, 0, error);
}

// ---------------------------------------------------------------------------
// Inode operations
// ---------------------------------------------------------------------------

static bool Ext2ReadInode(Ext2Mount* mnt, uint32_t ino, Ext2Inode* out)
{
    if (ino == 0) return false;
    if (Ext2InodeCacheLookup(mnt, ino, out)) return true;
    uint32_t group = (ino - 1) / mnt->inodesPerGroup;
    uint32_t index = (ino - 1) % mnt->inodesPerGroup;
    if (group >= mnt->groupCount) return false;

    uint64_t tableOff = static_cast<uint64_t>(mnt->bgdt[group].bg_inode_table)
                        << mnt->blockShift;
    uint64_t inodeOff = tableOff + static_cast<uint64_t>(index) * mnt->inodeSize;
    const uint32_t block=uint32_t(inodeOff>>mnt->blockShift);
    const uint32_t within=inodeOff&(mnt->blockSize-1);
    if(mnt->taggedReads && within+sizeof(*out)<=mnt->blockSize) {
        // The caller holds g_ext2Lock for reading or writing throughout
        // the fill. Exclusive writers invalidate these table blocks before
        // sending or queuing an inode write, so a stale fill cannot race it.
        const uint64_t tableEnd=tableOff+uint64_t(mnt->inodesPerGroup)*mnt->inodeSize;
        uint32_t run=uint32_t((tableEnd-(uint64_t(block)<<mnt->blockShift)+mnt->blockSize-1)>>mnt->blockShift);
        if(run>4)run=4;
        if(block>=mnt->totalBlocks)return false;
        if(run>mnt->totalBlocks-block)run=mnt->totalBlocks-block;
        auto* buf=static_cast<uint8_t*>(kmalloc(run*mnt->blockSize));
        if (!buf) {
            if (!Ext2DevRead(mnt, inodeOff, out, sizeof(*out), 0, nullptr, UsbReadSource::Inode))
                return false;
            Ext2InodeCachePut(mnt, ino, out);
            return true;
        }
        bool ok=Ext2BlockCacheLookup(mnt,block,buf);
        if(!ok) {
            const uint64_t offset = uint64_t(block) << mnt->blockShift;
            ok=Ext2DevRead(mnt,offset,buf,run*mnt->blockSize,0,nullptr,UsbReadSource::Inode);
            if (!ok && run > 1) {
                run = 1;
                ok=Ext2DevRead(mnt,offset,buf,mnt->blockSize,0,nullptr,UsbReadSource::Inode);
            }
            if(ok)for(uint32_t i=0;i<run;++i)Ext2BlockCachePut(mnt,block+i,buf+i*mnt->blockSize);
        }
        if(ok)memcpy(out,buf+within,sizeof(*out));
        kfree(buf);
        if(!ok)return false;
    } else if(!Ext2DevRead(mnt,inodeOff,out,sizeof(*out),0,nullptr,UsbReadSource::Inode))return false;
    Ext2InodeCachePut(mnt, ino, out);
    return true;
}

static uint64_t Ext2InodeSize(const Ext2Inode* ino)
{
    // Linux ext2 keeps the upper half of a regular file's size in i_size_high
    // (i_dir_acl) on every revision; other inode types use only i_size.
    if ((ino->i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) return ino->i_size;
    return ino->i_size | (static_cast<uint64_t>(ino->i_dir_acl) << 32);
}

// Read a 4-byte block-pointer from an indirect block, using a per-mount
// multi-slot cache to avoid re-reading the same indirect block during
// sequential file scans (BlockMap is called per file-block).
static Ext2BlockLookup Ext2ReadIndPointer(Ext2Mount* mnt,uint32_t indBlock,uint32_t idx,
                                        uint32_t batch,uint32_t* children)
{
    if(children)*children=1;
    if(!indBlock)return {};
    const uint32_t pointers=mnt->blockSize/4;
    if(indBlock>=mnt->totalBlocks || idx>=pointers)return {0,true};
    const auto extract=[&](const uint8_t* data) {
        const auto* entries=reinterpret_cast<const uint32_t*>(data);
        const uint32_t first=entries[idx];
        if(children && mnt->taggedReads && first && first<mnt->totalBlocks) {
            while(*children<4 && *children<pointers-idx && *children<mnt->totalBlocks-first &&
                  entries[idx+*children]==first+*children)++*children;
        }
        return Ext2BlockLookup{first};
    };
    SpinLockAcquire(&mnt->indCacheLock);
    const auto slot=Ext2IndCacheSlot(mnt,indBlock);
    if(mnt->indCacheBlockNum[slot]==indBlock && mnt->indCacheData[slot]) {
        mnt->indCacheUsed[slot]=++mnt->indCacheClock;
        const auto result=extract(mnt->indCacheData[slot]);
        SpinLockRelease(&mnt->indCacheLock);
        return result;
    }
    // Avoid re-reading already resident adjacent metadata.
    for(uint32_t i=1;i<batch;++i) {
        if(mnt->indCacheBlockNum[Ext2IndCacheSlot(mnt,indBlock+i)]==indBlock+i) {
            batch=i;
            break;
        }
    }
    SpinLockRelease(&mnt->indCacheLock);
    const auto offset=uint64_t(indBlock)<<mnt->blockShift;
    auto* buf=static_cast<uint8_t*>(kmalloc(batch*mnt->blockSize));
    if(!buf) {
        uint32_t entry=0;
        if(!Ext2DevRead(mnt,offset+idx*4,&entry,4,0,nullptr,UsbReadSource::Indirect))return {0,true};
        return {entry};
    }
    if(!Ext2DevRead(mnt,offset,buf,batch*mnt->blockSize,0,nullptr,UsbReadSource::Indirect)) {
        if (batch == 1 || !Ext2DevRead(mnt,offset,buf,mnt->blockSize,0,nullptr,UsbReadSource::Indirect)) {
            kfree(buf);
            return {0,true};
        }
        batch = 1;
    }
    const auto result=extract(buf);
    for(uint32_t i=0;i<batch;++i) {
        auto* page=batch==1?buf:static_cast<uint8_t*>(kmalloc(mnt->blockSize));
        if(!page)continue;
        if(batch!=1)memcpy(page,buf+i*mnt->blockSize,mnt->blockSize);
        SpinLockAcquire(&mnt->indCacheLock);
        const auto at=Ext2IndCacheSlot(mnt,indBlock+i);
        auto* evicted=page;
        if(mnt->indCacheBlockNum[at]!=indBlock+i) {
            evicted=mnt->indCacheData[at];
            mnt->indCacheData[at]=page;
            mnt->indCacheBlockNum[at]=indBlock+i;
        }
        mnt->indCacheUsed[at]=++mnt->indCacheClock;
        SpinLockRelease(&mnt->indCacheLock);
        if(evicted)kfree(evicted);
    }
    if(batch!=1)kfree(buf);
    return result;
}

// Resolve a file-relative block index to a disk block number.
// Handles direct, indirect, doubly-indirect, and triply-indirect blocks.
static Ext2BlockLookup Ext2BlockMap(Ext2Mount* mnt, const Ext2Inode* ino, uint32_t fileBlock)
{
    const uint32_t ptrsPerBlock = mnt->blockSize / sizeof(uint32_t);

    if (fileBlock < 12) return {ino->i_block[fileBlock]};
    fileBlock -= 12;
    if (fileBlock < ptrsPerBlock)
        return Ext2ReadIndPointer(mnt, ino->i_block[12], fileBlock);
    fileBlock -= ptrsPerBlock;

    const uint32_t doubleSpan = ptrsPerBlock * ptrsPerBlock;
    if (fileBlock < doubleSpan) {
        uint32_t batch=1;
        const auto leaf=Ext2ReadIndPointer(mnt,ino->i_block[13],fileBlock/ptrsPerBlock,1,&batch);
        if (!leaf.block) return leaf;
        return Ext2ReadIndPointer(mnt,leaf.block,fileBlock%ptrsPerBlock,batch);
    }
    fileBlock -= doubleSpan;
    const auto middle = Ext2ReadIndPointer(mnt, ino->i_block[14], fileBlock / doubleSpan);
    if (!middle.block) return middle;
    const uint32_t remainder = fileBlock % doubleSpan;
    uint32_t batch=1;
    const auto leaf=Ext2ReadIndPointer(mnt,middle.block,remainder/ptrsPerBlock,1,&batch);
    if (!leaf.block) return leaf;
    return Ext2ReadIndPointer(mnt,leaf.block,remainder%ptrsPerBlock,batch);
}

// Read `len` bytes at `offset`. Return an error if nothing could be read.
//
// Performance: coalesces runs of contiguous full file-blocks into a
// single Ext2DevRead, reading directly into the caller's buffer
// (skipping the bounce buffer). For typical large files (libgtk-4.so
// etc.) the underlying ext2 allocator places blocks contiguously, so
// the run usually spans the whole request — collapsing dozens of
// per-block virtio round-trips into a single 64KB transfer.
static int Ext2ReadInodeData(Ext2Mount* mnt, const Ext2Inode* ino,
                             void* buf, uint64_t len, uint64_t offset,
                             uint64_t physical,bool* retain,UsbReadSource source)
{
    if((ino->i_mode&EXT2_S_IFMT)==EXT2_S_IFDIR)source=UsbReadSource::Directory;
    uint64_t fileSize = Ext2InodeSize(ino);
    // Never map past the block tree (a corrupt i_size_high would otherwise
    // wrap the 32-bit file block index).
    if (fileSize > mnt->maxFileBytes) fileSize = mnt->maxFileBytes;
    if (len > 0x7fffffffULL) len = 0x7fffffffULL; // the result is an int
    if (offset >= fileSize) {
        return 0;
    }
    if (offset + len > fileSize) len = fileSize - offset;
    if (len == 0) return 0;

    auto* dst = static_cast<uint8_t*>(buf);
    uint64_t bytesRead = 0;
    int error = 0;

    // Bounce buffer used only for unaligned head/tail partial blocks.
    uint8_t* blockBuf = nullptr;
    auto getBounce = [&]() -> uint8_t* {
        if (!blockBuf) blockBuf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
        return blockBuf;
    };

    while (bytesRead < len && !error) {
        uint32_t fileBlock = static_cast<uint32_t>((offset + bytesRead) >> mnt->blockShift);
        uint32_t blockOff  = static_cast<uint32_t>((offset + bytesRead) & (mnt->blockSize - 1));
        const auto lookup = Ext2BlockMap(mnt, ino, fileBlock);
        if (lookup.failed) {
            error = -5;
            break;
        }
        const uint32_t diskBlock = lookup.block;

        uint64_t avail = mnt->blockSize - blockOff;
        uint64_t remaining = len - bytesRead;

        // Sparse hole: read returns zeros (POSIX semantics; essential
        // for ELF shared libraries where fuse2fs preserves zero
        // alignment padding as sparse blocks on disk).
        if (!diskBlock) {
            uint64_t toCopy = avail < remaining ? avail : remaining;
            memset(dst + bytesRead, 0, toCopy);
            bytesRead += toCopy;
            continue;
        }

        // Unaligned head OR final partial block: use bounce buffer for
        // one block, copy the slice we need.
        if (blockOff != 0 || remaining < mnt->blockSize) {
            uint8_t* bb = getBounce();
            if (!bb) {
                error = -12;
                break;
            }
            if (!Ext2ReadBlock(mnt,diskBlock,bb,source)) {
                SerialPrintf("ext2: ReadBlock failed for diskBlock=%u (fileBlock=%u)\n",
                             diskBlock, fileBlock);
                error = -5;
                break;
            }
            uint64_t toCopy = avail < remaining ? avail : remaining;
            memcpy(dst + bytesRead, bb + blockOff, toCopy);
            bytesRead += toCopy;
            continue;
        }

        // Aligned to a block boundary AND caller wants at least one
        // full block. Find the longest run of contiguous file-blocks
        // mapping to contiguous disk-blocks (capped at the device read burst
        // and at the data still requested).
        //
        // Before hitting disk, check if the first block is cached.
        // If so, serve it from cache (breaks the run, but avoids I/O).
        if (Ext2BlockCacheLookup(mnt, diskBlock, dst + bytesRead)) {
            bytesRead += mnt->blockSize;
            continue;
        }

        uint32_t runBlocks = 1;
        uint32_t maxRun = static_cast<uint32_t>(remaining >> mnt->blockShift);
        if (maxRun > (mnt->readBurst >> mnt->blockShift))
            maxRun = mnt->readBurst >> mnt->blockShift;
        while (runBlocks < maxRun) {
            const auto next = Ext2BlockMap(mnt, ino, fileBlock + runBlocks);
            if (next.failed) {
                error = -5;
                break;
            }
            if (next.block != diskBlock + runBlocks) break; // sparse hole or non-contiguous
            ++runBlocks;
        }

        uint64_t runBytes = static_cast<uint64_t>(runBlocks) << mnt->blockShift;
        uint64_t runOff   = static_cast<uint64_t>(diskBlock) << mnt->blockShift;
        if (!Ext2DevRead(mnt,runOff,dst+bytesRead,runBytes,physical?physical+bytesRead:0,retain,source)) {
            SerialPrintf("ext2: coalesced read failed off=%lu len=%lu\n",
                         runOff, runBytes);
            error = -5;
            break;
        }
        // Populate the block cache with each block from the coalesced read.
        for (uint32_t b = 0; b < runBlocks; ++b) {
            Ext2BlockCachePut(mnt, diskBlock + b,
                              dst + bytesRead + (static_cast<uint64_t>(b) << mnt->blockShift));
        }
        bytesRead += runBytes;
    }

    if (blockBuf) kfree(blockBuf);
    return bytesRead ? static_cast<int>(bytesRead) : error;
}

// ---------------------------------------------------------------------------
// Path resolution (with symlink following)
// ---------------------------------------------------------------------------

// Look up a name in a directory inode. Returns the inode number or 0 on failure.
static uint32_t Ext2DirLookup(Ext2Mount* mnt, uint32_t parentIno, const Ext2Inode* dirIno, const char* name, int* error)
{
    if(error)*error=-2;
    uint64_t dirSize = Ext2InodeSize(dirIno);
    if (dirSize == 0) return 0;

    uint32_t nameLen = 0;
    for (const char* p = name; *p; ++p) ++nameLen;

    uint32_t cached = 0;
    if (parentIno && Ext2DirentCacheLookup(mnt, parentIno, name, nameLen, &cached)) {
        if(error)*error=0;
        return cached;
    }

    auto* buf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!buf) { if(error)*error=-12; return 0; }

    uint64_t off = 0;
    while (off < dirSize) {
        uint32_t fileBlock = static_cast<uint32_t>(off >> mnt->blockShift);
        uint32_t diskBlock = Ext2BlockMap(mnt, dirIno, fileBlock).block;
        if (!diskBlock || !Ext2ReadBlock(mnt,diskBlock,buf,UsbReadSource::Directory)) {
            if(error)*error=-5;
            break;
        }

        uint32_t pos = 0;
        while (pos < mnt->blockSize && off + pos < dirSize) {
            auto* de = reinterpret_cast<Ext2DirEntry2*>(buf + pos);
            if (!Ext2DirEntryValid(de, pos, mnt->blockSize)) {
                if(error)*error=-5;
                kfree(buf);return 0;
            }
            if (de->inode != 0 && de->name_len == nameLen) {
                bool match = true;
                for (uint32_t i = 0; i < nameLen; ++i) {
                    if (de->name[i] != name[i]) { match = false; break; }
                }
                if (match) {
                    uint32_t result = de->inode;
                    kfree(buf);
                    if (parentIno) Ext2DirentCachePut(mnt, parentIno, name, nameLen, result);
                    if(error)*error=0;
                    return result;
                }
            }
            pos += de->rec_len;
        }
        off += mnt->blockSize;
    }
    kfree(buf);
    return 0;
}

// Read symlink target. Returns heap-allocated string or nullptr.
static char* Ext2ReadSymlink(Ext2Mount* mnt, const Ext2Inode* ino)
{
    uint64_t size = Ext2InodeSize(ino);
    if (size == 0 || size > 4096) return nullptr;

    auto* target = static_cast<char*>(kmalloc(size + 1));
    if (!target) return nullptr;

    // Fast symlinks: if size <= 60 and no data blocks allocated, target is in i_block[]
    if (size <= 60 && ino->i_blocks == 0) {
        auto* src = reinterpret_cast<const char*>(ino->i_block);
        memcpy(target, src, size);
        target[size] = '\0';
        return target;
    }

    // Slow symlink: target stored in data blocks
    int r = Ext2ReadInodeData(mnt, ino, target, size, 0);
    if (r != static_cast<int>(size)) { kfree(target); return nullptr; }
    target[size] = '\0';
    return target;
}

// Resolve a path to an inode number, following symlinks (up to depth limit).
// path must be relative (no leading slash); resolution starts from startIno.
static uint32_t Ext2ResolvePathInternal(Ext2Mount* mnt, uint32_t startIno,
                                        const char* path, int symlinkDepth, int* error)
{
    if (symlinkDepth > 8) { if(error)*error=-40; return 0; }

    uint32_t curIno = startIno;
    for (;;) {

        // Skip leading slashes (absolute path restarts from root)
        while (*path == '/') { ++path; curIno = EXT2_ROOT_INO; }
        if (*path == '\0') return curIno;

        // Extract next path component
        char component[256];
        uint32_t ci = 0;
        while (*path && *path != '/' && ci < sizeof(component) - 1)
            component[ci++] = *path++;
        if (*path && *path != '/') { if(error)*error=-36; return 0; }
        component[ci] = '\0';
        while (*path == '/') ++path; // skip trailing slashes

        // Look up component in current directory
        Ext2Inode dirIno;
        if (!Ext2ReadInode(mnt, curIno, &dirIno)) {
            if(error)*error=-5;
            SerialPrintf("ext2: ReadInode %u FAILED for component '%s'\n", curIno, component);
            return 0;
        }
        if ((dirIno.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
            if(error)*error=-20;
            return 0;
        }

        uint32_t childIno = Ext2DirLookup(mnt, curIno, &dirIno, component, error);
        if (!childIno) return 0;

        // Check if child is a symlink — follow it
        Ext2Inode childData;
        if (!Ext2ReadInode(mnt, childIno, &childData)) { if(error)*error=-5; return 0; }

        if ((childData.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK) {
            char* target = Ext2ReadSymlink(mnt, &childData);
            if (!target) { if(error)*error=-5; return 0; }

            // Resolve symlink target
            uint32_t base = curIno;
            if (target[0] == '/') base = EXT2_ROOT_INO;

            // Build combined path: target + remaining path
            uint32_t targetLen = 0;
            for (const char* p = target; *p; ++p) ++targetLen;
            uint32_t remainLen = 0;
            for (const char* p = path; *p; ++p) ++remainLen;

            char* combined = nullptr;
            if (remainLen > 0) {
                if (targetLen+1+remainLen>=PathMax) { kfree(target); if(error)*error=-36; return 0; }
                combined = static_cast<char*>(kmalloc(targetLen + 1 + remainLen + 1));
                if (!combined) { kfree(target); if(error)*error=-12; return 0; }
                uint32_t wi = 0;
                for (uint32_t i = 0; i < targetLen; ++i) combined[wi++] = target[i];
                combined[wi++] = '/';
                for (uint32_t i = 0; i < remainLen; ++i) combined[wi++] = path[i];
                combined[wi] = '\0';
                kfree(target);
                uint32_t result = Ext2ResolvePathInternal(mnt, base, combined, symlinkDepth + 1, error);
                kfree(combined);
                return result;
            } else {
                uint32_t result = Ext2ResolvePathInternal(mnt, base, target, symlinkDepth + 1, error);
                kfree(target);
                return result;
            }
        }

        if (!*path) return childIno;
        curIno = childIno;
    }
}

static uint32_t Ext2ResolvePath(Ext2Mount* mnt, uint32_t startIno,
                                const char* path, int symlinkDepth, int* error)
{
    if(error)*error=0;
    if(PathLength(path)>=PathMax) { if(error)*error=-36; return 0; }
    return Ext2ResolvePathInternal(mnt, startIno, path, symlinkDepth, error);
}

// ---------------------------------------------------------------------------
// Vnode operations
// ---------------------------------------------------------------------------

static int Ext2FileOpen(Vnode* vn, int flags) { (void)vn; (void)flags; return 0; }

static int Ext2FileRead(Vnode* vn, void* buf, uint64_t len, uint64_t* offset)
{
    // User memory can fault even after syscall validation (notably a fork's
    // read-only CoW pages). Never copy to it while holding filesystem/cache
    // locks: a fault can wait for TLB acknowledgements from another CPU which
    // is itself waiting for those locks with interrupts disabled.
#if !defined(BROOK_HOST_TEST) || defined(BROOK_STANDALONE_TEST)
    if (len && reinterpret_cast<uint64_t>(buf) < 0x0000800000000000ULL) {
        constexpr uint64_t MAX_BOUNCE = 64 * 1024;
        uint64_t capacity = len < MAX_BOUNCE ? len : MAX_BOUNCE;
        auto* bounce = static_cast<uint8_t*>(kmalloc(capacity));
        if (!bounce) return -12;
        uint64_t done = 0;
        int error = 0;
        while (done < len) {
            uint64_t chunk = len - done;
            if (chunk > capacity) chunk = capacity;
            int n = Ext2FileRead(vn, bounce, chunk, offset);
            if (n <= 0) { error = n; break; }
            // The recursive kernel-buffer read has released all FS locks.
            memcpy(static_cast<uint8_t*>(buf) + done, bounce, static_cast<uint64_t>(n));
            done += static_cast<uint64_t>(n);
            if (static_cast<uint64_t>(n) < chunk) break;
        }
        kfree(bounce);
        return done ? static_cast<int>(done) : error;
    }
#endif
    return Ext2FileReadKernel(vn,buf,len,offset);
}

// Read only the mapped extent containing the demand block. All cache
// publication is under the filesystem read lock, excluding block reuse.
static bool Ext2Prefetch(Ext2Mount* mnt,const Ext2Inode& inode,uint64_t offset,
                         uint64_t requested,uint32_t window)
{
    const auto size=Ext2InodeSize(&inode);
    if (!window || offset>=size || !mnt->blockCacheData) return false;
#ifndef BROOK_HOST_TEST
    if (PmmGetFreePageCount()<128*1024*1024/4096) return false;
#endif
    // Requests often start in the cached tail of the preceding request.
    // Look for the first miss in this demand span instead of waiting for a
    // syscall to start exactly on the next cold block.
    if (requested>64*1024) requested=64*1024;
    if (requested>size-offset) requested=size-offset;
    const uint32_t last=static_cast<uint32_t>((offset+requested-1)>>mnt->blockShift);
    uint32_t first=static_cast<uint32_t>(offset>>mnt->blockShift);
    uint32_t diskBlock=0;
    for (;;) {
        const auto mapped=Ext2BlockMap(mnt,&inode,first);
        if (mapped.failed) return false;
        if (mapped.block) {
            const uint32_t slot=Ext2BlockCacheSlot(mnt,mapped.block);
            SpinLockAcquire(&mnt->blockCacheLock);
            const bool cached=mnt->blockCacheBlockNum[slot]==mapped.block;
            SpinLockRelease(&mnt->blockCacheLock);
            if (!cached) {
                diskBlock=mapped.block;
                break;
            }
        }
        if (first==last) return false;
        ++first;
    }

    uint32_t limit=(window<mnt->readBurst?window:mnt->readBurst)>>mnt->blockShift;
    const uint64_t available=((size-1)>>mnt->blockShift)-first+1;
    if (limit>available) limit=static_cast<uint32_t>(available);
    uint32_t count=1;
    while (count<limit) {
        const auto next=Ext2BlockMap(mnt,&inode,first+count);
        if (next.failed || next.block!=diskBlock+count) break;
        ++count;
    }
    if (count<2) return false;
    const uint32_t bytes=count<<mnt->blockShift;
    auto* data=static_cast<uint8_t*>(kmalloc(bytes));
    if (!data) return false;
    const bool read=Ext2DevRead(mnt,uint64_t(diskBlock)<<mnt->blockShift,data,bytes,
                              0,nullptr,UsbReadSource::File);
    if (read) {
        for (uint32_t i=0;i<count;++i)
            Ext2BlockCachePut(mnt,diskBlock+i,data+(i<<mnt->blockShift));
    }
    kfree(data);
    return read;
}

static int Ext2FileReadKernel(Vnode* vn,void* buf,uint64_t len,uint64_t* offset,
                              uint64_t physical,bool* retain,UsbReadSource source)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    KRwLockReadLock(&g_ext2Lock);
    Ext2Inode data;
    if (!Ext2ReadInode(fp->mnt, fp->inode, &data)) {
        KRwLockReadUnlock(&g_ext2Lock); return -5;
    }
    auto* mount=fp->mnt;
    const bool sequential=mount->sequentialReads && source==UsbReadSource::File &&
        len && len<=Ext2SequentialRead::Maximum;
    const uint64_t begin=*offset;
    uint32_t window=0;
    if (sequential) {
        SpinLockAcquire(&mount->blockCacheLock);
        window=fp->sequential.Observe(begin,static_cast<uint32_t>(len));
        SpinLockRelease(&mount->blockCacheLock);
    }
    const bool filled=Ext2Prefetch(mount,data,begin,len,window);
    int r = Ext2ReadInodeData(mount,&data,buf,len,begin,physical,retain,source);
    if (sequential) {
        SpinLockAcquire(&mount->blockCacheLock);
        fp->sequential.Complete(begin,r>0?static_cast<uint32_t>(r):0);
        if (filled) fp->sequential.Filled();
        SpinLockRelease(&mount->blockCacheLock);
    }
    if (r > 0) *offset += r;
    KRwLockReadUnlock(&g_ext2Lock);
    // Relatime: avoid a metadata write for every read. Re-read under the
    // exclusive lock so a concurrent write/utimens cannot be overwritten.
    uint32_t now = Ext2Now();
    if (r > 0 && !mount->noAtime && !VfsMountReadOnly(vn) && data.i_atime != now &&
        (data.i_atime <= data.i_mtime || data.i_atime <= data.i_ctime ||
         (now > data.i_atime && now - data.i_atime >= 86400))) {
        KRwLockWriteLock(&g_ext2Lock);
        if (!Ext2PrepareMutation(mount) && Ext2ReadInode(mount, fp->inode, &data) &&
            data.i_atime != now &&
            (data.i_atime <= data.i_mtime || data.i_atime <= data.i_ctime ||
             (now > data.i_atime && now - data.i_atime >= 86400))) {
            data.i_atime = now;
            if (Ext2WriteInode(mount, fp->inode, &data))
                (void)Ext2FinishMutation(mount, 0);
        }
        KRwLockWriteUnlock(&g_ext2Lock);
    }
    return r;
}

static int Ext2FileWrite(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(fp->mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    if (!Ext2ReadInode(fp->mnt, fp->inode, &fp->inodeData)) {
        KRwLockWriteUnlock(&g_ext2Lock); return -5;
    }
    int r = Ext2WriteInodeData(fp->mnt, &fp->inodeData, fp->inode, buf, len, *offset);
    r = Ext2FinishMutation(fp->mnt, r);
    if (r > 0) *offset += r;
    KRwLockWriteUnlock(&g_ext2Lock);
    return r;
}

// Stage indirect pointer changes before releasing any allocation. A failed
// metadata write may leave detached blocks allocated, but never reusable blocks
// still referenced by the inode. This filesystem has no metadata journal.
struct Ext2TruncateEdit {
    Ext2TruncateEdit* next;
    uint32_t block;
    uint32_t data[1];
};

static bool Ext2PruneTree(Ext2Mount* mnt, uint32_t* block, unsigned depth,
                         uint64_t first, uint64_t span, uint64_t keep,
                         Ext2FreeBatch** freed, Ext2TruncateEdit** edits)
{
    if (!*block || first + span <= keep) return true;
    if (first >= keep) {
        if (!Ext2CollectFreeTree(mnt, *block, depth, freed)) return false;
        *block = 0;
        return true;
    }
    if (!depth) return true;
    auto* edit = static_cast<Ext2TruncateEdit*>(kmalloc(sizeof(Ext2TruncateEdit) + mnt->blockSize));
    if (!edit) return false;
    edit->block = *block;
    if (!Ext2ReadBlock(mnt, *block, edit->data)) { kfree(edit); return false; }
    uint32_t n = mnt->blockSize / 4;
    for (uint32_t i = 0; i < n; ++i) {
        if (!Ext2PruneTree(mnt, &edit->data[i], depth - 1,
                          first + i * (span / n), span / n, keep, freed, edits)) {
            kfree(edit); return false;
        }
    }
    bool empty = true;
    for (uint32_t i = 0; i < n; ++i) if (edit->data[i]) { empty = false; break; }
    if (empty) {
        bool ok = Ext2CollectFreeTree(mnt, *block, 0, freed);
        if (ok) *block = 0;
        kfree(edit);
        return ok;
    }
    edit->next = *edits;
    *edits = edit;
    return true;
}

static bool Ext2TruncateBlock(Ext2Mount* mnt, const Ext2Inode& inode,
                              uint64_t index, uint32_t* result)
{
    uint64_t span = 1;
    unsigned slot = 0, depth = 0;
    for (; slot < 15; ++slot) {
        if (slot >= 12) { span *= mnt->blockSize / 4; depth = slot - 11; }
        if (index < span) break;
        index -= span;
    }
    if (slot == 15) return false;
    uint32_t block = inode.i_block[slot];
    while (block && depth) {
        if (block < mnt->firstDataBlock || block >= mnt->totalBlocks) return false;
        span /= mnt->blockSize / 4;
        uint32_t entry = 0;
        // Use the coherent block cache; unlike Ext2BlockMap, preserve I/O errors.
        auto* buf = static_cast<uint32_t*>(kmalloc(mnt->blockSize));
        if (!buf) return false;
        bool ok = Ext2ReadBlock(mnt, block, buf);
        if (ok) entry = buf[index / span];
        kfree(buf);
        if (!ok) return false;
        block = entry; index %= span; --depth;
    }
    if (block && (block < mnt->firstDataBlock || block >= mnt->totalBlocks)) return false;
    *result = block;
    return true;
}

static int Ext2FileTruncate(Vnode* vn, uint64_t size)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    auto* mnt = fp->mnt;
    if (size > mnt->maxFileBytes) return -27; // EFBIG, as at Linux s_maxbytes
    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    Ext2Inode inode;
    int result = -5;
    Ext2FreeBatch* freed = nullptr;
    Ext2TruncateEdit* edits = nullptr;
    uint8_t* tail = nullptr;
    do {
        if (!Ext2ReadInode(mnt, fp->inode, &inode)) break;
        if ((inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) { result = -22; break; }
        uint64_t oldSize = Ext2InodeSize(&inode);
        if (!Ext2EnsureLargeFile(mnt, size)) break;
        uint64_t keep = (size + mnt->blockSize - 1) / mnt->blockSize;
        if (size < oldSize) {
            bool ok = true;
            uint64_t first = 0, span = 1;
            for (unsigned i = 0; i < 15; ++i) {
                if (i >= 12) span *= mnt->blockSize / 4;
                if (!Ext2PruneTree(mnt, &inode.i_block[i], i < 12 ? 0 : i - 11,
                                  first, span, keep, &freed, &edits)) { ok = false; break; }
                first += span;
            }
            if (!ok) break;
        }
        // Clear the surviving partial block. Sparse growth must never expose
        // bytes previously beyond EOF, including bytes discarded by shrink.
        uint64_t boundary = size < oldSize ? size : oldSize;
        if (boundary % mnt->blockSize) {
            uint32_t disk = 0;
            if (!Ext2TruncateBlock(mnt, inode, boundary / mnt->blockSize, &disk)) break;
            if (disk) {
                tail = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
                if (!tail) { result = -12; break; }
                if (!Ext2ReadBlock(mnt, disk, tail)) break;
                uint32_t off = boundary % mnt->blockSize;
                memset(tail + off, 0, mnt->blockSize - off);
                if (!Ext2WriteBlock(mnt, disk, tail)) break;
            }
        }
        bool ok = true;
        for (auto* edit = edits; edit; edit = edit->next)
            if (!Ext2WriteBlock(mnt, edit->block, edit->data)) { ok = false; break; }
        if (!ok) break;
        uint64_t sectors = 0;
        for (auto* batch = freed; batch; batch = batch->next)
            sectors += uint64_t(batch->count) * (mnt->blockSize / 512);
        if (sectors > inode.i_blocks) break;
        inode.i_blocks -= sectors;
        Ext2SetInodeSize(&inode, size);
        Ext2Touch(&inode);
        if (!Ext2WriteInode(mnt, fp->inode, &inode)) break;
        fp->inodeData = inode;
        result = 0;
        for (auto* batch = freed; batch; batch = batch->next)
            for (uint32_t i = 0; i < batch->count; ++i)
                if (!Ext2FreeBlock(mnt, batch->blocks[i])) result = -5;
    } while (false);
    kfree(tail);
    while (edits) { auto* next = edits->next; kfree(edits); edits = next; }
    Ext2DisposeFreeBatch(freed);
    result = Ext2FinishMutation(mnt, result);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

// Allocate and zero the holes of [offset, offset + length) inside the current
// size. ext2 has no unwritten extents, and e2fsck rejects blocks past i_size,
// so VfsFallocate grows the size first and KEEP_SIZE reserves nothing past
// EOF. Works in 64-block batches: private allocation, one coalesced zero
// write per contiguous run, leaf-before-parent pointers, then one inode
// update. *reached is the end of the committed prefix; on ENOSPC, the
// failing batch is rolled back and earlier batches stay allocated, as ext4
// keeps the extents it allocated.
static int Ext2FileFallocate(Vnode* vn, uint64_t offset, uint64_t length, uint64_t* reached)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    auto* mnt = fp->mnt;
    *reached = offset;
    if (mnt->blockSize > 4096) return -95; // the batch uses one page per indirect block
    constexpr uint32_t ZERO_BYTES = 64 * 1024;
    auto* zero = static_cast<uint8_t*>(kmalloc(ZERO_BYTES));
    if (!zero) return -12;
    memset(zero, 0, ZERO_BYTES);
    KRwLockWriteLock(&g_ext2Lock);
    int result = Ext2PrepareMutation(mnt);
    Ext2Inode inode;
    if (!result) do {
        if (!Ext2ReadInode(mnt, fp->inode, &inode)) { result = -5; break; }
        if ((inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) { result = -19; break; }
        const uint64_t size = Ext2InodeSize(&inode);
        const uint64_t end = length > size || offset > size - length ? size : offset + length;
        if (offset >= end) { *reached = end > offset ? end : offset; break; }
        const uint64_t last = (end - 1) >> mnt->blockShift;
        uint64_t next = offset >> mnt->blockShift;
        Ext2AppendBatch batch(mnt);
        bool changed = false;
        while (next <= last) {
            batch.Reset();
            Ext2Inode staged = inode;
            const uint32_t count = last - next + 1 < 64 ? uint32_t(last - next + 1) : 64;
            uint32_t disk[64];
            bool fresh[64];
            bool any = false;
            uint32_t i = 0;
            for (; i < count; ++i) {
                disk[i] = Ext2AppendEnsureBlock(batch, &staged, uint32_t(next + i), &fresh[i]);
                if (!disk[i]) break;
                any |= fresh[i];
            }
            if (i < count) {
                result = batch.error == -28 || !Ext2HasFreeBlock(mnt) ? -28 : batch.error;
                if (!batch.Rollback()) result = -5;
                break;
            }
            if (any) {
                for (i = 0; i < count && !result;) {
                    if (!fresh[i]) { ++i; continue; }
                    uint32_t run = 1;
                    while (i + run < count && fresh[i + run] && disk[i + run] == disk[i] + run &&
                           (uint64_t(run + 1) << mnt->blockShift) <= ZERO_BYTES) ++run;
                    for (uint32_t b = 0; b < run; ++b) Ext2BlockCacheInvalidate(mnt, disk[i] + b);
                    Ext2InvalidateIndirectRun(mnt, disk[i], run);
                    if (!Ext2DevWrite(mnt, uint64_t(disk[i]) << mnt->blockShift, zero,
                                      uint64_t(run) << mnt->blockShift)) result = -5;
                    i += run;
                }
                if (result) { batch.Rollback(); break; }
                // As in the append path, never free blocks once pointer or
                // inode I/O has started: some of it may be on disk.
                if (!batch.Flush()) { result = -5; break; }
                if (!Ext2WriteInode(mnt, fp->inode, &staged) &&
                    !Ext2WriteInode(mnt, fp->inode, &staged)) { result = -5; break; }
                inode = staged;
                changed = true;
            }
            next += count;
            const uint64_t done = next << mnt->blockShift;
            *reached = done < end ? done : end;
        }
        if (changed) {
            Ext2Touch(&inode);
            if (Ext2WriteInode(mnt, fp->inode, &inode)) fp->inodeData = inode;
            else if (!result) result = -5;
        }
    } while (false);
    result = Ext2FinishMutation(mnt, result);
    KRwLockWriteUnlock(&g_ext2Lock);
    kfree(zero);
    return result;
}

static void Ext2FileClose(Vnode* vn)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    Ext2ReleaseInode(fp->hold);
    kfree(fp);
}

static void Ext2FillStat(VnodeStat* st, Ext2Mount* mnt, uint32_t ino, const Ext2Inode& data)
{
    st->isDir = (data.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    st->isSymlink = (data.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK;
    st->size = st->isDir ? 0 : Ext2InodeSize(&data);
    st->ino = ino;
    st->uid = Ext2Uid(data);
    st->gid = Ext2Gid(data);
    st->mode = data.i_mode;
    st->nlink = data.i_links_count;
    // A virtual major reserved for ext2, with a unique minor per mount.
    // Equal inode numbers on /data and /nix must never identify the same file.
    uint64_t minor = mnt->cacheNamespace;
    st->dev = (254ULL << 8) | (minor & 0xff) | ((minor & ~0xffULL) << 12);
    st->atime = {data.i_atime, 0};
    st->mtime = {data.i_mtime, 0};
    st->ctime = {data.i_ctime, 0};
}

static int Ext2FileStat(Vnode* vn, VnodeStat* st)
{
    auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
    Ext2Inode data;
    KRwLockReadLock(&g_ext2Lock);
    bool ok = Ext2ReadInode(fp->mnt, fp->inode, &data);
    KRwLockReadUnlock(&g_ext2Lock);
    if (!ok) return -5;
    Ext2FillStat(st, fp->mnt, fp->inode, data);
    return 0;
}

static int Ext2DirReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
    uint64_t dirSize = Ext2InodeSize(&dp->inodeData);
    // The caller only commits the cookie once a Linux dirent fits its buffer.
    // Resume from that cookie so a buffer boundary cannot consume an entry.
    if (cookie) dp->readOffset = *cookie;

    KRwLockReadLock(&g_ext2Lock);

    while (dp->readOffset < dirSize) {
        // Read directory entry at current offset
        uint8_t entBuf[264]; // max dir entry: 8 + 255 name
        int r = Ext2ReadInodeData(dp->mnt, &dp->inodeData, entBuf,
                                  sizeof(entBuf), dp->readOffset);
        if (r < 8) { KRwLockReadUnlock(&g_ext2Lock); return 0; } // end or error

        auto* de = reinterpret_cast<Ext2DirEntry2*>(entBuf);
        if (de->rec_len < 8 || (de->rec_len & 3) != 0) {
            KRwLockReadUnlock(&g_ext2Lock); return 0;
        }
        if (de->inode != 0 && de->name_len > de->rec_len - 8) {
            KRwLockReadUnlock(&g_ext2Lock); return 0;
        }

        dp->readOffset += de->rec_len;

        if (de->inode == 0) continue; // deleted entry
        // Skip . and ..
        if (de->name_len == 1 && de->name[0] == '.') continue;
        if (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.') continue;

        // Fill output
        uint32_t copyLen = de->name_len;
        if (copyLen >= sizeof(out->name)) copyLen = sizeof(out->name) - 1;
        for (uint32_t i = 0; i < copyLen; ++i) out->name[i] = de->name[i];
        out->name[copyLen] = '\0';

        out->isDir = (de->file_type == EXT2_FT_DIR);

        // Get file size from inode
        if (de->file_type == EXT2_FT_DIR) {
            out->size = 0;
        } else {
            Ext2Inode childIno;
            if (Ext2ReadInode(dp->mnt, de->inode, &childIno))
                out->size = Ext2InodeSize(&childIno);
            else
                out->size = 0;
        }

        if (cookie) *cookie = dp->readOffset;
        KRwLockReadUnlock(&g_ext2Lock);
        return 1;
    }

    KRwLockReadUnlock(&g_ext2Lock);
    return 0;
}

static void Ext2DirClose(Vnode* vn)
{
    auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
    Ext2ReleaseInode(dp->hold);
    kfree(dp);
}

static int Ext2DirStat(Vnode* vn, VnodeStat* st)
{
    auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
    Ext2Inode data;
    KRwLockReadLock(&g_ext2Lock);
    bool ok = Ext2ReadInode(dp->mnt, dp->inode, &data);
    KRwLockReadUnlock(&g_ext2Lock);
    if (!ok) return -5;
    Ext2FillStat(st, dp->mnt, dp->inode, data);
    return 0;
}

// Search is required even for an existence inquiry through a held parent.
// Call under the backend lock before observing a named entry.
static int Ext2CheckParentSearch(Ext2Mount* mnt,const Ext2Inode& parent)
{
    if((parent.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return -20;
    if(mnt->skipPermChecks)return 0;
    return ProcessCheckFileAccess(ProcessCurrent(),Ext2Uid(parent),Ext2Gid(parent),parent.i_mode,1,false);
}

// Call only while holding the filesystem write lock, before changing entries.
// This checks the actual parent inode; ancestor traversal remains a VFS concern.
static int Ext2CheckParentMutation(Ext2Mount* mnt, const Ext2Inode& parent)
{
    if ((parent.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -20;
    if (!parent.i_links_count) return -2; // A held removed directory cannot accept new entries.
    if (mnt->skipPermChecks) return 0;
    uint8_t permissions = ProcessFilePermissions(ProcessCurrent(), Ext2Uid(parent), Ext2Gid(parent), parent.i_mode);
    return (permissions & 3) == 3 ? 0 : -13; // Write AND search.
}

static int Ext2CheckStickyRemoval(Ext2Mount* mnt, const Ext2Inode& parent, const Ext2Inode& entry)
{
    Process* cur = ProcessCurrent();
    if (mnt->skipPermChecks || !(parent.i_mode & 01000) || !cur) return 0;
    uint32_t uid = ProcessReadIds(cur, false).effective;
    return ProcessCapable(cur,nullptr,CapFowner) || uid == Ext2Uid(parent) || uid == Ext2Uid(entry) ? 0 : -1;
}

// Caller holds g_ext2Lock for writing. Ext2's base inode stores whole seconds;
// explicit subsecond values are rounded down to that on-disk precision.
static int Ext2SetInodeTimes(Ext2Mount* mnt, uint32_t ino, const VnodeTime* times)
{
    if (int error = Ext2PrepareMutation(mnt)) return error;
    Ext2Inode data;
    if (!Ext2ReadInode(mnt, ino, &data)) return -5;
    if (times[0].nsec == VFS_UTIME_OMIT && times[1].nsec == VFS_UTIME_OMIT) return 0;
    auto access = ProcessFileAccess(ProcessCurrent(), Ext2Uid(data), Ext2Gid(data), data.i_mode);
    if (!access.privileged && !access.owner && !mnt->skipPermChecks) {
        bool bothNow = times[0].nsec == VFS_UTIME_NOW && times[1].nsec == VFS_UTIME_NOW;
        if (!bothNow) return -1; // EPERM: explicit or mixed timestamps require ownership.
        if (!(access.permissions & 2)) return -13; // EACCES: both-now requires write access.
    }
    uint32_t now = Ext2Now();
    for (int i = 0; i < 2; ++i) {
        if (times[i].nsec != VFS_UTIME_NOW && times[i].nsec != VFS_UTIME_OMIT &&
            (times[i].sec < 0 || times[i].sec > EXT2_MAX_TIMESTAMP ||
             times[i].nsec < 0 || times[i].nsec >= 1000000000)) return -22;
    }
    if (times[0].nsec != VFS_UTIME_OMIT)
        data.i_atime = times[0].nsec == VFS_UTIME_NOW ? now : static_cast<uint32_t>(times[0].sec);
    if (times[1].nsec != VFS_UTIME_OMIT)
        data.i_mtime = times[1].nsec == VFS_UTIME_NOW ? now : static_cast<uint32_t>(times[1].sec);
    data.i_ctime = now;
    return Ext2FinishMutation(mnt, Ext2WriteInode(mnt, ino, &data) ? 0 : -5);
}

static int Ext2VnodeSetTimes(Vnode* vn, const VnodeTime* times)
{
    Ext2Mount* mnt;
    uint32_t ino;
    if (vn->type == VnodeType::Dir) {
        auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
        mnt = dp->mnt; ino = dp->inode;
    } else {
        auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
        mnt = fp->mnt; ino = fp->inode;
    }
    KRwLockWriteLock(&g_ext2Lock);
    int result = Ext2SetInodeTimes(mnt, ino, times);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

// Caller holds the filesystem write lock.
static int Ext2SetInodeMode(Ext2Mount* mnt, uint32_t ino, uint16_t mode)
{
    if (int error = Ext2PrepareMutation(mnt)) return error;
    Ext2Inode data;
    if (!Ext2ReadInode(mnt, ino, &data)) return -5;
    auto access = ProcessFileAccess(ProcessCurrent(), Ext2Uid(data), Ext2Gid(data), data.i_mode);
    if (!access.privileged) {
        if (!access.owner) return -1;
        if (!access.group) mode &= ~02000;
    }
    data.i_mode = (data.i_mode & EXT2_S_IFMT) | (mode & 07777);
    data.i_ctime = Ext2Now();
    return Ext2FinishMutation(mnt, Ext2WriteInode(mnt, ino, &data) ? 0 : -5);
}

static int Ext2VnodeChmod(Vnode* vn, uint16_t mode)
{
    Ext2Mount* mnt;
    uint32_t ino;
    if (vn->type == VnodeType::Dir) {
        auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
        mnt = dp->mnt; ino = dp->inode;
    } else {
        auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
        mnt = fp->mnt; ino = fp->inode;
    }
    KRwLockWriteLock(&g_ext2Lock);
    int result = Ext2SetInodeMode(mnt, ino, mode);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

// Caller holds the filesystem write lock. UINT32_MAX retains the old ID.
static int Ext2SetInodeOwner(Ext2Mount* mnt, uint32_t ino, uint32_t uid, uint32_t gid)
{
    Process* cur = ProcessCurrent();
    if (int error = Ext2PrepareMutation(mnt)) return error;
    Ext2Inode data;
    if (!Ext2ReadInode(mnt, ino, &data)) return -5;
    if (cur && !ProcessCapable(cur, nullptr, CapChown)) {
        const uint32_t owner = Ext2Uid(data);
        const uint32_t group = Ext2Gid(data);
        const auto access = ProcessFileAccess(cur, owner, gid, data.i_mode);
        if (!access.owner || (uid != 0xffffffffu && uid != owner) ||
            (gid != 0xffffffffu && gid != group && !access.group)) return -1;
    }
    if (uid != 0xffffffffu) Ext2SetUid(data, uid);
    if (gid != 0xffffffffu) Ext2SetGid(data, gid);
    if ((data.i_mode & EXT2_S_IFMT) == EXT2_S_IFREG) {
        data.i_mode &= ~04000;
        if (data.i_mode & 0010) data.i_mode &= ~02000;
    }
    data.i_ctime = Ext2Now();
    return Ext2FinishMutation(mnt, Ext2WriteInode(mnt, ino, &data) ? 0 : -5);
}

static int Ext2VnodeChown(Vnode* vn, uint32_t uid, uint32_t gid)
{
    Ext2Mount* mnt;
    uint32_t ino;
    if (vn->type == VnodeType::Dir) {
        auto* dp = static_cast<Ext2DirPriv*>(vn->priv);
        mnt = dp->mnt; ino = dp->inode;
    } else {
        auto* fp = static_cast<Ext2FilePriv*>(vn->priv);
        mnt = fp->mnt; ino = fp->inode;
    }
    KRwLockWriteLock(&g_ext2Lock);
    int result = Ext2SetInodeOwner(mnt, ino, uid, gid);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

static int Ext2FsSync(void* mountPriv);
static int Ext2FsSyncReason(void* mountPriv,Ext2SyncReason reason);

static int Ext2VnodeFsync(Vnode* vn)
{
    auto* mnt = vn->type == VnodeType::Dir
        ? static_cast<Ext2DirPriv*>(vn->priv)->mnt
        : static_cast<Ext2FilePriv*>(vn->priv)->mnt;
    return Ext2FsSyncReason(mnt,Ext2SyncReason::Fsync);
}

// O_SYNC/O_DSYNC: ext2 writes reach the device inside the write call, so a
// full mount sync (bitmaps, descriptors, queued writes, FLUSH) makes the
// data and the metadata needed to reach it durable. O_APPEND on a mount
// with logAppendSync does the same once per write call; elsewhere it is a
// no-op and the mount's automatic cadence applies.
static int Ext2VnodeWriteSync(Vnode* vn, VfsWriteSyncMode mode)
{
    auto* mnt = static_cast<Ext2FilePriv*>(vn->priv)->mnt;
    if (mode == VfsWriteSyncMode::Sync) return Ext2FsSyncReason(mnt, Ext2SyncReason::OSync);
    if (!mnt->logAppendSync) return 0;
    return Ext2FsSyncReason(mnt, Ext2SyncReason::LogAppend);
}

static FileObject* Ext2FileObject(Vnode* vn) {
    return &static_cast<Ext2FilePriv*>(vn->priv)->hold->file;
}

static int Ext2Space(Vnode* vn, VfsSpace* out)
{
    auto* mnt = vn->type == VnodeType::Dir
        ? static_cast<Ext2DirPriv*>(vn->priv)->mnt
        : static_cast<Ext2FilePriv*>(vn->priv)->mnt;
    KRwLockReadLock(&g_ext2Lock);
    uint64_t blocks = 0, inodes = 0;
    // Dirty cached group descriptors include allocations not yet synced to
    // the on-disk superblock. Snapshot under the same metadata lock.
    for (uint32_t g = 0; g < mnt->groupCount; ++g) {
        blocks += mnt->bgdt[g].bg_free_blocks_count;
        inodes += mnt->bgdt[g].bg_free_inodes_count;
    }
    if (blocks > mnt->totalBlocks || inodes > mnt->totalInodes) {
        KRwLockReadUnlock(&g_ext2Lock);
        return -5;
    }
    *out = {0xef53, mnt->blockSize, mnt->totalBlocks, blocks,
            blocks > mnt->reservedBlocks ? blocks - mnt->reservedBlocks : 0,
            mnt->totalInodes, inodes, (254ULL << 32) | mnt->cacheNamespace,
            255, mnt->blockSize, 0};
    KRwLockReadUnlock(&g_ext2Lock);
    return 0;
}

static int Ext2AccessMetadata(Ext2Mount* mount,const VnodeStat* st,uint8_t required,bool realIds)
{
    if (mount->skipPermChecks) return 0;
    return ProcessCheckFileAccess(ProcessCurrent(),st->uid,st->gid,st->mode,required,realIds);
}

static int Ext2VnodeAccess(Vnode* vn,uint8_t required,bool realIds)
{
    VnodeStat st{};
    int error=vn->type==VnodeType::Dir ? Ext2DirStat(vn,&st) : Ext2FileStat(vn,&st);
    if (error) return error;
    Ext2Mount* mount=vn->type==VnodeType::Dir ? static_cast<Ext2DirPriv*>(vn->priv)->mnt
                                           : static_cast<Ext2FilePriv*>(vn->priv)->mnt;
    return Ext2AccessMetadata(mount,&st,required,realIds);
}

// Reconstruct the current name from the retained inode, never the opening
// spelling. Directory hard links are unsupported; '..' gives the parent and
// its live entry gives this inode's component. The VFS namespace read lock
// excludes rename/remove across the complete reconstruction.
static int Ext2DirectoryPathLocked(Ext2Mount* mnt,uint32_t current,char* out,uint32_t capacity,uint8_t* buffer)
{
    if(!out || capacity<2)return -36;
    uint32_t position=capacity-1;
    out[position]=0;
    for(uint32_t depth=0;current!=EXT2_ROOT_INO;++depth) {
        if(depth>=PathMax/2)return -40;
        Ext2Inode child,parent;
        if(!Ext2ReadInode(mnt,current,&child))return -5;
        if((child.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR || !child.i_links_count)return -2;
        uint32_t parentIno=Ext2DirLookup(mnt,current,&child,"..");
        if(!parentIno || parentIno==current)return -2;
        if(!Ext2ReadInode(mnt,parentIno,&parent))return -5;
        bool found=false;
        for(uint64_t offset=0;offset<Ext2InodeSize(&parent) && !found;offset+=mnt->blockSize) {
            uint32_t block=Ext2BlockMap(mnt,&parent,offset>>mnt->blockShift).block;
            if(!block || !Ext2ReadBlock(mnt,block,buffer))return -5;
            for(uint32_t pos=0;pos<mnt->blockSize;) {
                auto* entry=reinterpret_cast<Ext2DirEntry2*>(buffer+pos);
                if(!Ext2DirEntryValid(entry,pos,mnt->blockSize))return -5;
                const bool dot=entry->name_len==1 && entry->name[0]=='.';
                const bool dotdot=entry->name_len==2 && entry->name[0]=='.' && entry->name[1]=='.';
                if(entry->inode==current && !dot && !dotdot) {
                    if(!entry->name_len || position<uint32_t(entry->name_len)+1)return -36;
                    position-=entry->name_len;
                    for(uint32_t i=0;i<entry->name_len;++i)out[position+i]=entry->name[i];
                    out[--position]='/';found=true;break;
                }
                pos+=entry->rec_len;
            }
        }
        if(!found)return -2;
        current=parentIno;
    }
    if(position==capacity-1)out[--position]='/';
    for(uint32_t i=0;i<capacity-position;++i)out[i]=out[position+i];
    return 0;
}

static int Ext2DirectoryPath(Vnode* vn,char* out,uint32_t capacity)
{
    if(!out || capacity<2)return -36;
    auto* dp=static_cast<Ext2DirPriv*>(vn->priv);
    auto* buffer=static_cast<uint8_t*>(kmalloc(dp->mnt->blockSize));
    if(!buffer)return -12;
    KRwLockReadLock(&g_ext2Lock);
    int error=Ext2DirectoryPathLocked(dp->mnt,dp->inode,out,capacity,buffer);
    KRwLockReadUnlock(&g_ext2Lock);kfree(buffer);return error;
}

static const VnodeOps g_ext2FileOps = {
    .open    = Ext2FileOpen,
    .read    = Ext2FileRead,
    .write   = Ext2FileWrite,
    .readdir = nullptr,
    .close   = Ext2FileClose,
    .stat    = Ext2FileStat,
    .fsync   = Ext2VnodeFsync,
    .set_times = Ext2VnodeSetTimes,
    .chmod   = Ext2VnodeChmod,
    .truncate = Ext2FileTruncate,
    .file_object = Ext2FileObject,
    .chown   = Ext2VnodeChown,
    .space   = Ext2Space,
    .access  = Ext2VnodeAccess,
    .fallocate = Ext2FileFallocate,
    .write_sync = Ext2VnodeWriteSync,
};

// Socket pins expose metadata and permissions, never file data or mappings.
static const VnodeOps g_ext2SocketOps = {
    .open = nullptr, .read = nullptr, .write = nullptr, .readdir = nullptr,
    .close = Ext2FileClose, .stat = Ext2FileStat, .fsync = nullptr,
    .set_times = Ext2VnodeSetTimes, .chmod = Ext2VnodeChmod,
    .chown = Ext2VnodeChown, .space = Ext2Space, .access = Ext2VnodeAccess,
};

static const VnodeOps g_ext2DirOps = {
    .open    = Ext2FileOpen,
    .read    = nullptr,
    .write   = nullptr,
    .readdir = Ext2DirReaddir,
    .close   = Ext2DirClose,
    .stat    = Ext2DirStat,
    .fsync   = Ext2VnodeFsync,
    .set_times = Ext2VnodeSetTimes,
    .chmod   = Ext2VnodeChmod,
    .chown   = Ext2VnodeChown,
    .space   = Ext2Space,
    .access  = Ext2VnodeAccess,
    .directory_path = Ext2DirectoryPath,
};

// ---------------------------------------------------------------------------
// VfsFsOps callbacks
// ---------------------------------------------------------------------------

// Device binding table (similar to FatFS pdrv concept)
static constexpr uint8_t EXT2_MAX_MOUNTS = 16;
static Device* g_ext2Devices[EXT2_MAX_MOUNTS] = {};
static Ext2Mount* g_ext2Mounts[EXT2_MAX_MOUNTS] = {};
// Ext2SetDriveNoAtime: applied to the next mount of the drive.
static bool g_ext2NoAtime[EXT2_MAX_MOUNTS] = {};
// The global mmap page cache outlives an individual mount. Never reuse its
// namespace on remount; physical drive numbers and raw inode numbers alone
// would let cached pages from another filesystem satisfy this file's faults.

static uint64_t Ext2CacheId(const Ext2Mount* mnt, uint32_t ino)
{
    return (static_cast<uint64_t>(mnt->cacheNamespace) << 32) | ino;
}

// Sizes derived from a superblock that Ext2CheckGeometry accepted.
struct Ext2Geometry {
    uint32_t blockSize, blockShift, inodeSize, groupCount, descriptorBytes;
    uint64_t descriptorOffset;
};

// Everything the driver computes from the superblock before it trusts the
// volume. The superblock may come from any USB stick, so each value is checked
// before it is used for a division, an allocation, a read or a bitmap index.
// Returns the problem, or nullptr when the volume can be mounted.
static const char* Ext2CheckGeometry(const Ext2Superblock& sb, Ext2Geometry& out)
{
    constexpr uint32_t MaxLogBlockSize = 6; // 64 KiB blocks
    constexpr uint32_t MinInodeSize = 128;  // also the fixed size of revision 0
    constexpr uint32_t BitsPerByte = 8;
    constexpr uint64_t MaxDeviceRead = 0x7fffffff; // device reads return the length as an int
    if (sb.s_log_block_size > MaxLogBlockSize) return "unsupported block size";
    const uint32_t blockSize = 1024u << sb.s_log_block_size;

    const uint32_t inodeSize = sb.s_rev_level >= 1 ? sb.s_inode_size : MinInodeSize;
    if (inodeSize < MinInodeSize || inodeSize > blockSize || (inodeSize & (inodeSize - 1)))
        return "invalid inode size";

    // Bytes 0-1023 are left for a boot loader, so with 1 KiB blocks the
    // superblock is block 1 and the first group starts there.
    const uint32_t firstBlock = blockSize == 1024 ? 1 : 0;
    if (sb.s_first_data_block != firstBlock) return "invalid first data block";
    if (sb.s_blocks_count <= firstBlock) return "no blocks";

    // Each group's bitmaps are one block, so a group holds at most that many bits.
    const uint32_t bitmapBits = blockSize * BitsPerByte;
    if (!sb.s_blocks_per_group || sb.s_blocks_per_group > bitmapBits) return "blocks per group do not fit the bitmap";
    if (!sb.s_inodes_per_group || sb.s_inodes_per_group > bitmapBits) return "inodes per group do not fit the bitmap";

    // Rounded up without adding first, which could wrap.
    const uint32_t groupCount = (sb.s_blocks_count - firstBlock - 1) / sb.s_blocks_per_group + 1;
    if (uint64_t(groupCount) * sb.s_inodes_per_group != sb.s_inodes_count) return "inode count does not match the groups";

    // The descriptor table follows the superblock and lies inside the first group.
    const uint64_t descriptorOffset = uint64_t(firstBlock + 1) * blockSize;
    const uint64_t descriptorBytes = uint64_t(groupCount) * sizeof(Ext2BlockGroupDesc);
    const uint64_t blocksLeft = sb.s_blocks_count - firstBlock;
    const uint64_t firstGroupBlocks = blocksLeft < sb.s_blocks_per_group ? blocksLeft : sb.s_blocks_per_group;
    if (descriptorBytes > MaxDeviceRead ||
        descriptorOffset + descriptorBytes > (firstBlock + firstGroupBlocks) * blockSize)
        return "group descriptors do not fit the first group";

    out = {blockSize, 10 + sb.s_log_block_size, inodeSize, groupCount, uint32_t(descriptorBytes), descriptorOffset};
    return nullptr;
}

// Features of the volume that this driver implements. An unknown incompatible
// feature means that even reading gives wrong results; an unknown read-only
// compatible one means that writing damages structures the driver ignores.
static constexpr uint32_t EXT2_KNOWN_INCOMPAT = 0x2;        // filetype
static constexpr uint32_t EXT2_KNOWN_RO_COMPAT = 0x1 | 0x2; // sparse_super, large_file

static bool Ext2OpenBacking(uint8_t pdrv, void** mountPriv, bool publish)
{
    EnsureLock();
    if (pdrv >= EXT2_MAX_MOUNTS || !g_ext2Devices[pdrv]) {
        SerialPrintf("ext2: no device bound for pdrv %u\n", pdrv);
        return false;
    }

    Device* dev = g_ext2Devices[pdrv];

    // Read superblock at byte offset 1024
    Ext2Superblock sb;
    KRwLockReadLock(&g_ext2Lock);
    int r = dev->ops->read(dev, 1024, &sb, sizeof(sb));
    KRwLockReadUnlock(&g_ext2Lock);
    if (r != sizeof(sb)) {
        SerialPrintf("ext2: failed to read superblock from %s\n", dev->name);
        return false;
    }

    if (sb.s_magic != EXT2_SUPER_MAGIC) {
        SerialPrintf("ext2: bad magic 0x%x (expected 0xEF53) on %s\n",
                     sb.s_magic, dev->name);
        return false;
    }

    Ext2Geometry geometry;
    if (const char* problem = Ext2CheckGeometry(sb, geometry)) {
        KPrintf("ext2: %s not mounted: %s\n", dev->name, problem);
        return false;
    }
    if (const uint32_t unknown = sb.s_feature_incompat & ~EXT2_KNOWN_INCOMPAT) {
        KPrintf("ext2: %s not mounted: unsupported incompatible features 0x%x\n", dev->name, unknown);
        return false;
    }
    const char* writeRefusal = nullptr;
    if (const uint32_t unknown = sb.s_feature_ro_compat & ~EXT2_KNOWN_RO_COMPAT) {
        writeRefusal = "features the ext2 driver cannot maintain";
        KPrintf("ext2: %s is read-only: unsupported read-only-compatible features 0x%x\n", dev->name, unknown);
    }
    const uint32_t blockSize = geometry.blockSize;
    const uint32_t blockShift = geometry.blockShift;
    const uint32_t groupCount = geometry.groupCount;
    const uint32_t inodeSize = geometry.inodeSize;

    SerialPrintf("ext2: %s — %u blocks, %u inodes, %u block size, %u groups\n",
                 dev->name, sb.s_blocks_count, sb.s_inodes_count, blockSize, groupCount);

    // Read block group descriptor table
    const uint64_t bgdtOff = geometry.descriptorOffset;
    const uint32_t bgdtSize = geometry.descriptorBytes;
    auto* bgdt = static_cast<Ext2BlockGroupDesc*>(kmalloc(bgdtSize));
    if (!bgdt) { SerialPuts("ext2: BGDT alloc failed\n"); return false; }

    KRwLockReadLock(&g_ext2Lock);
    r = dev->ops->read(dev, bgdtOff, bgdt, bgdtSize);
    KRwLockReadUnlock(&g_ext2Lock);
    if (r != static_cast<int>(bgdtSize)) {
        SerialPuts("ext2: failed to read BGDT\n");
        kfree(bgdt);
        return false;
    }

    auto* mnt = static_cast<Ext2Mount*>(kmalloc(sizeof(Ext2Mount)));
    if (!mnt) { kfree(bgdt); return false; }
    // kmalloc does not value-initialize aggregates. In particular, stale
    // write/deferred-sync errors must not poison a newly mounted filesystem.
    *mnt = {};

    uint64_t cacheNamespace = FilePageCacheAllocateNamespace();
    if (!cacheNamespace) {
        kfree(mnt); kfree(bgdt);
        SerialPuts("ext2: page-cache namespace exhausted\n");
        return false;
    }
    mnt->syncProbe.autoOps = g_ext2AutoSyncOps;
    mnt->cacheNamespace = static_cast<uint32_t>(cacheNamespace);
    mnt->dev            = dev;
    mnt->hasWriteFence=dev->ops->ioctl && dev->ops->ioctl(dev,DEVICE_IOCTL_WRITE_FENCED,nullptr)>=0;
    const int preferred=dev->ops->ioctl?dev->ops->ioctl(dev,DEVICE_IOCTL_PREFERRED_READ_BYTES,nullptr):0;
    mnt->taggedReads=dev->ops->ioctl &&
        dev->ops->ioctl(dev,DEVICE_IOCTL_USB_TAGGED_READ,nullptr)==1;
    const bool directUsb=mnt->hasWriteFence && mnt->taggedReads;
    const bool streamIo=dev->ops->ioctl &&
        dev->ops->ioctl(dev,DEVICE_IOCTL_EXT2_STREAM_IO,nullptr)==1;
    // Opt-in readahead: the direct USB system device, or a stacked device that
    // is not itself USB-tagged (cryptvol over the BRKVOL extent, 12 Dec).
    mnt->sequentialReads=g_ext2SequentialReads==1 ||
        (g_ext2SequentialReads==2 && streamIo && (directUsb || !mnt->taggedReads));
    mnt->readBurst=preferred>=int(blockSize) && preferred<=(1<<20)?uint32_t(preferred):
        (mnt->sequentialReads?256*1024:65536);
    // Each append transaction ends with a pointer and inode write. A stacked
    // stream device (cryptvol, 12 Dec) takes up to 1 MiB per transaction so a
    // sequential writer pays that metadata once per MiB rather than per
    // 64 KiB. Other devices, including BROOK_SYSTEM, keep 64 KiB for now.
    mnt->appendBlocks=(streamIo && !mnt->taggedReads && preferred>=(1<<20))?(1u<<20)>>blockShift:
        (64u*1024)>>blockShift;
    // Stacked stream mounts (cryptvol): own sync cadence and log policy.
    const bool stacked = mnt->appendBlocks > (64u*1024)>>blockShift;
    mnt->logAppendSync = stacked;
    if(stacked && g_ext2StackedAutoSyncOps && !g_ext2SynchronousFallback)
        mnt->syncProbe.autoOps=g_ext2StackedAutoSyncOps;
    mnt->blockCacheSlots=Ext2Mount::BLOCK_CACHE_SLOTS;
#ifndef BROOK_HOST_TEST
    if (mnt->sequentialReads && blockSize==4096) {
        const uint64_t budget=PmmGetFreePageCount()/4;
        while (mnt->blockCacheSlots<Ext2Mount::MAX_BLOCK_CACHE_SLOTS &&
               uint64_t(mnt->blockCacheSlots)*2<=budget)
            mnt->blockCacheSlots*=2;
    }
#endif
    mnt->blockSize      = blockSize;
    mnt->blockShift     = blockShift;
    mnt->inodeSize      = inodeSize;
    mnt->inodesPerGroup = sb.s_inodes_per_group;
    mnt->blocksPerGroup = sb.s_blocks_per_group;
    mnt->groupCount     = groupCount;
    mnt->firstDataBlock = sb.s_first_data_block;
    mnt->totalInodes    = sb.s_inodes_count;
    mnt->totalBlocks    = sb.s_blocks_count;
    mnt->reservedBlocks = sb.s_r_blocks_count;
    mnt->revLevel       = sb.s_rev_level;
    mnt->roCompat       = sb.s_rev_level >= 1 ? sb.s_feature_ro_compat : 0;
    mnt->maxFileBytes   = sb.s_rev_level >= 1 ? Ext2MaxFileBytes(blockShift) : 0x7fffffffULL;
    mnt->bgdtDiskOff    = bgdtOff;
    mnt->bgdt           = bgdt;

    // Metadata cache arrays — lazy-populated on first use.
    mnt->bgdtDirty         = false;
    mnt->pendingMetaOps    = 0;
    mnt->indCacheLock      = SpinLock{};
    mnt->indCacheClock     = 0;
    for (uint32_t s = 0; s < Ext2Mount::IND_CACHE_SLOTS; ++s) {
        mnt->indCacheBlockNum[s] = 0;
        mnt->indCacheData[s]     = nullptr;
        mnt->indCacheUsed[s]     = 0;
    }
    mnt->blockBitmapCache  = static_cast<uint8_t**>(kmalloc(groupCount * sizeof(uint8_t*)));
    mnt->blockBitmapDirty  = static_cast<bool*>(kmalloc(groupCount * sizeof(bool)));
    mnt->inodeBitmapCache  = static_cast<uint8_t**>(kmalloc(groupCount * sizeof(uint8_t*)));
    mnt->inodeBitmapDirty  = static_cast<bool*>(kmalloc(groupCount * sizeof(bool)));
    mnt->nextFreeBlockHint = static_cast<uint32_t*>(kmalloc(groupCount * sizeof(uint32_t)));
    mnt->nextFreeInodeHint = static_cast<uint32_t*>(kmalloc(groupCount * sizeof(uint32_t)));
    if (!mnt->blockBitmapCache || !mnt->blockBitmapDirty ||
        !mnt->inodeBitmapCache || !mnt->inodeBitmapDirty ||
        !mnt->nextFreeBlockHint || !mnt->nextFreeInodeHint) {
        if (mnt->blockBitmapCache) kfree(mnt->blockBitmapCache);
        if (mnt->blockBitmapDirty) kfree(mnt->blockBitmapDirty);
        if (mnt->inodeBitmapCache) kfree(mnt->inodeBitmapCache);
        if (mnt->inodeBitmapDirty) kfree(mnt->inodeBitmapDirty);
        if (mnt->nextFreeBlockHint) kfree(mnt->nextFreeBlockHint);
        if (mnt->nextFreeInodeHint) kfree(mnt->nextFreeInodeHint);
        kfree(bgdt); kfree(mnt);
        return false;
    }
    for (uint32_t i = 0; i < groupCount; ++i) {
        mnt->blockBitmapCache[i] = nullptr;
        mnt->blockBitmapDirty[i] = false;
        mnt->inodeBitmapCache[i] = nullptr;
        mnt->inodeBitmapDirty[i] = false;
        mnt->nextFreeBlockHint[i] = 0;
        mnt->nextFreeInodeHint[i] = 0;
    }

    // Inode read cache: 1024 direct-mapped slots. ~256 KB per mount.
    mnt->inodeCacheLock = SpinLock{};
    mnt->inodeCache = kmalloc(EXT2_INODE_CACHE_SIZE * sizeof(Ext2InodeCacheEntry));
    if (mnt->inodeCache) {
        memset(mnt->inodeCache, 0, EXT2_INODE_CACHE_SIZE * sizeof(Ext2InodeCacheEntry));
    }

    // Dirent name cache: 1024 direct-mapped slots. ~108 KB per mount.
    mnt->direntCacheLock = SpinLock{};
    mnt->direntCache = kmalloc(EXT2_DIRENT_CACHE_SIZE * sizeof(Ext2DirentCacheEntry));
    if (mnt->direntCache) {
        memset(mnt->direntCache, 0, EXT2_DIRENT_CACHE_SIZE * sizeof(Ext2DirentCacheEntry));
    }

    // Block buffers are allocated on first use. On allocation failure,
    // fall back to the original smaller table before giving up caching.
    mnt->blockCacheLock = SpinLock{};
    for (;;) {
        const uint32_t slots=mnt->blockCacheSlots;
        mnt->blockCacheBlockNum=static_cast<uint32_t*>(kmalloc(slots*sizeof(uint32_t)));
        mnt->blockCacheData=static_cast<uint8_t**>(kmalloc(slots*sizeof(uint8_t*)));
        if (mnt->blockCacheBlockNum && mnt->blockCacheData) {
            memset(mnt->blockCacheBlockNum,0,slots*sizeof(uint32_t));
            memset(mnt->blockCacheData,0,slots*sizeof(uint8_t*));
            break;
        }
        if (mnt->blockCacheBlockNum) kfree(mnt->blockCacheBlockNum);
        if (mnt->blockCacheData) kfree(mnt->blockCacheData);
        mnt->blockCacheBlockNum=nullptr;
        mnt->blockCacheData=nullptr;
        if (slots==Ext2Mount::BLOCK_CACHE_SLOTS) break;
        mnt->blockCacheSlots=Ext2Mount::BLOCK_CACHE_SLOTS;
    }

    if(g_ext2WritebackMiB) {
        constexpr uint32_t slots=4096;
        auto* rows=static_cast<WriteBehindQueue::Record*>(kmalloc(slots*sizeof(WriteBehindQueue::Record)));
        const uint32_t size=g_ext2WritebackMiB*1024*1024;
        auto* data=static_cast<uint8_t*>(kmalloc(size));
        if(rows && data)mnt->writeback.Init(rows,slots,data,size);
        else {if(rows)kfree(rows);if(data)kfree(data);}
        SerialPrintf("ext2: pdrv %u write-behind %u bytes (requested %u MiB)\n",pdrv,mnt->writeback.byteCapacity,g_ext2WritebackMiB);
    }
    *mountPriv = mnt;
    if (publish) {
        KRwLockWriteLock(&g_ext2Lock);
        g_ext2Mounts[pdrv] = mnt;
        KRwLockWriteUnlock(&g_ext2Lock);
    }
#if defined(BROOK_GENERIC_INSTALL)
    mnt->unpublished = !publish;
    mnt->checkedBacking = !publish;
#endif
    mnt->skipPermChecks = false;  // Caller can override for nix mount
    mnt->noAtime = __atomic_load_n(&g_ext2NoAtime[pdrv], __ATOMIC_ACQUIRE);
    mnt->writeRefusal = writeRefusal;
    SerialPrintf("ext2: pdrv %u page-cache namespace %u (writable files uncached)\n",
                 pdrv, mnt->cacheNamespace);
    if (publish) DbgPrintf("ext2: mounted successfully\n");
    return true;
}

static bool Ext2FsMount(uint8_t pdrv, void** mountPriv)
{
    return Ext2OpenBacking(pdrv, mountPriv, true);
}

static bool Ext2FsCanUnmount(void* mountPriv)
{
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    Ext2DrainOrphans(mnt);
    uint64_t flags = IrqSpinLockAcquire(&g_ext2OpenLock);
    bool busy = false;
    for (auto* p = g_ext2OpenInodes; p; p = p->next)
        if (p->mnt == mnt) { busy = true; break; }
    IrqSpinLockRelease(&g_ext2OpenLock, flags);
    KRwLockWriteUnlock(&g_ext2Lock);
    return !busy;
}

static void Ext2FreeBacking(Ext2Mount* mnt)
{
    if (mnt->blockBitmapCache) {
        for (uint32_t g = 0; g < mnt->groupCount; ++g)
            if (mnt->blockBitmapCache[g]) kfree(mnt->blockBitmapCache[g]);
        kfree(mnt->blockBitmapCache);
    }
    if (mnt->inodeBitmapCache) {
        for (uint32_t g = 0; g < mnt->groupCount; ++g)
            if (mnt->inodeBitmapCache[g]) kfree(mnt->inodeBitmapCache[g]);
        kfree(mnt->inodeBitmapCache);
    }
    if (mnt->blockBitmapDirty) kfree(mnt->blockBitmapDirty);
    if (mnt->inodeBitmapDirty) kfree(mnt->inodeBitmapDirty);
    if (mnt->nextFreeBlockHint) kfree(mnt->nextFreeBlockHint);
    if (mnt->nextFreeInodeHint) kfree(mnt->nextFreeInodeHint);
    if (mnt->blockCacheData) {
        for (uint32_t slot = 0; slot < mnt->blockCacheSlots; ++slot) {
            auto* data = mnt->blockCacheData[slot];
            if (!data) continue;
            if (mnt->blockSize <= 4096)
                PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(data))));
            else kfree(data);
        }
        kfree(mnt->blockCacheData);
    }
    if (mnt->blockCacheBlockNum) kfree(mnt->blockCacheBlockNum);
    for (auto* data : mnt->indCacheData) if (data) kfree(data);
    if (mnt->inodeCache) kfree(mnt->inodeCache);
    if (mnt->direntCache) kfree(mnt->direntCache);
    if (mnt->bgdt) kfree(mnt->bgdt);
    if(mnt->writeback.bytes)kfree(mnt->writeback.bytes);
    if(mnt->writeback.records)kfree(mnt->writeback.records);
    kfree(mnt);
}

static int Ext2FsUnmount(void* mountPriv)
{
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    if (!mnt) return -22;
    // Flush any dirty metadata before releasing cache buffers.
    int error = Ext2FsSync(mnt);
    if (error) return error;
    // Retire from diagnostic lookup before freeing. The write lock also
    // drains any reader that already acquired this mount's snapshot.
    KRwLockWriteLock(&g_ext2Lock);
    for (uint32_t i=0;i<EXT2_MAX_MOUNTS;++i)
        if(g_ext2Mounts[i]==mnt)g_ext2Mounts[i]=nullptr;
    KRwLockWriteUnlock(&g_ext2Lock);
    Ext2FreeBacking(mnt);
    return 0;
}

// VFS sync hook — flush all dirty metadata to disk.
static int Ext2FsSyncReason(void* mountPriv,Ext2SyncReason reason)
{
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    if (!mnt) return -22;
    KRwLockWriteLock(&g_ext2Lock);
    int result = mnt->writeError ? mnt->writeError : mnt->deferredSyncError;
    mnt->deferredSyncError = 0;
    const int orphanError = Ext2PrepareMutation(mnt) ? 0 : Ext2DrainOrphans(mnt);
    int syncError = Ext2Sync(mnt,reason);
    if (!result) result = mnt->writeError ? mnt->writeError :
                         (orphanError ? orphanError : syncError);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

static int Ext2FsSync(void* mountPriv) {
    return Ext2FsSyncReason(mountPriv,Ext2SyncReason::Mount);
}

bool Ext2SetAutoSyncOps(uint8_t pdrv, uint32_t ops) {
    if (pdrv >= EXT2_MAX_MOUNTS || !ops) return false;
    KRwLockWriteLock(&g_ext2Lock);
    auto* mnt = g_ext2Mounts[pdrv];
    if (mnt && !g_ext2SynchronousFallback) mnt->syncProbe.autoOps = ops;
    KRwLockWriteUnlock(&g_ext2Lock);
    return mnt != nullptr;
}

bool Ext2GetSyncProbe(uint8_t pdrv,Ext2SyncProbe& out) {
    if(pdrv>=EXT2_MAX_MOUNTS)return false;
    KRwLockReadLock(&g_ext2Lock);
    auto* mnt=g_ext2Mounts[pdrv];
    if(mnt) {
        out=mnt->syncProbe;out.pendingOps=mnt->pendingMetaOps;out.backingDirty=mnt->backingDirty;
        out.writeFailed=mnt->writeError!=0;out.syncErrorPending=mnt->deferredSyncError!=0;
    }
    KRwLockReadUnlock(&g_ext2Lock);
    return mnt!=nullptr;
}

bool Ext2GetWritebackProbe(uint8_t pdrv,Ext2WritebackProbe& out) {
    if(pdrv>=EXT2_MAX_MOUNTS)return false;
    KRwLockReadLock(&g_ext2Lock);auto* mnt=g_ext2Mounts[pdrv];
    if(mnt) {
        const auto& q=mnt->writeback;
        out={q.byteCapacity,q.used,q.count,q.inputs,q.merges,q.backendWrites,q.backendBytes,
             q.drains,q.capacityDrains,q.syncDrains,q.backgroundDrains,q.errors};
    }
    KRwLockReadUnlock(&g_ext2Lock);return mnt!=nullptr;
}

// Consumes hold on every path; no filesystem lock is held during allocation.
// Each opened directory has independent iteration state.
static Vnode* Ext2VnodeFromHold(Ext2Mount* mnt,uint32_t ino,
                               const Ext2Inode& inodeData,Ext2OpenInode* hold)
{
    uint16_t mode=inodeData.i_mode & EXT2_S_IFMT;
    if (mode == EXT2_S_IFDIR) {
        auto* dp = static_cast<Ext2DirPriv*>(kmalloc(sizeof(Ext2DirPriv)));
        if (!dp) { Ext2ReleaseInode(hold); return nullptr; }
        dp->mnt = mnt;
        dp->inode = ino;
        dp->inodeData = inodeData;
        dp->readOffset = 0;
        dp->hold = hold;

        auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
        if (!vn) { kfree(dp); Ext2ReleaseInode(hold); return nullptr; }
        vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
        vn->mountOwner = nullptr;
        vn->backendObject = nullptr;
        vn->ops = &g_ext2DirOps;
        vn->type = VnodeType::Dir;
        vn->priv = dp;
        vn->refCount = 1;
        vn->cacheId = Ext2CacheId(mnt, ino);
        return vn;
    }

    if (mode == EXT2_S_IFREG || mode == EXT2_S_IFSOCK || mode == EXT2_S_IFIFO || mode == EXT2_S_IFLNK) {
        auto* fp = static_cast<Ext2FilePriv*>(kmalloc(sizeof(Ext2FilePriv)));
        if (!fp) { Ext2ReleaseInode(hold); return nullptr; }
        fp->mnt = mnt;
        fp->inode = ino;
        fp->inodeData = inodeData;
        fp->hold = hold;
        fp->sequential = {};

        auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
        if (!vn) { kfree(fp); Ext2ReleaseInode(hold); return nullptr; }
        vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
        vn->mountOwner = nullptr;
        vn->backendObject = nullptr;
        vn->ops = mode == EXT2_S_IFREG ? &g_ext2FileOps : &g_ext2SocketOps;
        vn->type = mode==EXT2_S_IFIFO ? VnodeType::Device : VnodeType::File;
        vn->priv = fp;
        vn->refCount = 1;
        // Every ext2 mount is currently writable, including /nix. The global
        // mmap cache has no write/truncate/inode-reuse invalidation protocol,
        // so caching these pages can return old source or library bytes.
        // Keep demand paging and the coherent ext2 block cache, but bypass
        // shared mmap-page caching until mutation synchronization is available.
        // Ext2CacheId remains the namespace-safe identity for future caching;
        // stat uses the real inode independently of this opt-out value.
        vn->cacheId = 0;
        return vn;
    }

    Ext2ReleaseInode(hold);
    return nullptr;
}

static Vnode* Ext2FsOpenModeAt(void* mountPriv,uint8_t pdrv,const char* relPath,
                              int flags,uint16_t createMode,int* error,uint32_t startInode,uint16_t mask)
{
    if (error) *error = 0;
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    // Determine whether this open may mutate the filesystem.
    bool needsWrite = (flags & VFS_O_CREATE) || (flags & VFS_O_TRUNC);

    // Handle root directory
    bool isRoot = (!relPath[0] || (relPath[0] == '/' && !relPath[1]));
    uint32_t ino = 0;
    bool created = false;
    Ext2Inode inodeData;

    if (needsWrite) {
        // Take write lock up front — create and truncate mutate metadata.
        KRwLockWriteLock(&g_ext2Lock);
        if (int denied = Ext2PrepareMutation(mnt)) {
            if (error) *error = denied;
            KRwLockWriteUnlock(&g_ext2Lock);
            return nullptr;
        }
        Ext2DrainOrphans(mnt);
    } else {
        KRwLockReadLock(&g_ext2Lock);
    }

    int lookupError=0;
    const bool exclusive=(flags&(VFS_O_CREATE|VFS_O_EXCL))==(VFS_O_CREATE|VFS_O_EXCL);
    if (isRoot) {
        ino = EXT2_ROOT_INO;
    } else if(exclusive) {
        // Exclusive publication checks the directory entry itself, including
        // dangling symlinks, under the same backend write lock as creation.
        char name[256];Ext2Inode parent{};
        uint32_t parentIno=Ext2ResolveParent(mnt,relPath,name,sizeof(name),startInode,&lookupError);
        if(!parentIno || !name[0]) { if(!lookupError)lookupError=-2; }
        else if(!Ext2ReadInode(mnt,parentIno,&parent))lookupError=-5;
        else if((lookupError=Ext2CheckParentSearch(mnt,parent))) {}
        else ino=Ext2DirLookup(mnt,parentIno,&parent,name,&lookupError);
    } else {
        const char* p = relPath;
        while (*p == '/') ++p;
        ino = Ext2ResolvePath(mnt, startInode, p, 0, &lookupError);
    }

    if (!ino && lookupError && lookupError != -2) {
        if (error) *error = lookupError;
        if (needsWrite) KRwLockWriteUnlock(&g_ext2Lock);
        else KRwLockReadUnlock(&g_ext2Lock);
        return nullptr;
    }

    if(ino && exclusive) {
        if(error)*error=-17;
        KRwLockWriteUnlock(&g_ext2Lock);return nullptr;
    }

    // File not found — create if requested
    if (!ino && (flags & VFS_O_CREATE)) {
        // Throttled: first 20 then every 100. NAR unpack creates thousands of
        // files; logging every one is pure noise.
        static uint32_t s_createCount = 0;
        s_createCount++;
        if (s_createCount <= 20 || (s_createCount % 100) == 0)
            SerialPrintf("ext2: CREATE file '%s' [#%u]\n", relPath, s_createCount);
        char name[256];
        uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name),startInode,&lookupError);
        if (!parentIno || !name[0]) {
            if (error) *error = lookupError ? lookupError : -2;
            KRwLockWriteUnlock(&g_ext2Lock); return nullptr;
        }

        Ext2Inode parentData;
        if (!Ext2ReadInode(mnt, parentIno, &parentData)) {
            if (error) *error = -5;
            KRwLockWriteUnlock(&g_ext2Lock); return nullptr;
        }
        if (int denied = Ext2CheckParentMutation(mnt, parentData)) {
            if (error) *error = denied;
            KRwLockWriteUnlock(&g_ext2Lock); return nullptr;
        }

        // Allocate new inode
        ino = Ext2AllocInode(mnt, false);
        if (!ino) { KRwLockWriteUnlock(&g_ext2Lock); return nullptr; }

        // Initialize inode
        memset(&inodeData, 0, sizeof(inodeData));
        {
            Process* cur = ProcessCurrent();
            inodeData.i_mode = EXT2_S_IFREG | (createMode & 07777 & ~mask);
            Ext2SetUid(inodeData, cur ? cur->euid : 0);
            Ext2SetGid(inodeData, cur ? cur->egid : 0);
        }
        inodeData.i_links_count = 1;
        Ext2Touch(&inodeData, true);
        Ext2WriteInode(mnt, ino, &inodeData);

        // Add directory entry
        bool entryCommitted;
        if (!Ext2DirAdd(mnt, parentIno, &parentData, ino, name, 1 /*EXT2_FT_REG_FILE*/, &entryCommitted)) {
            if (!entryCommitted) Ext2FreeInode(mnt, ino, false);
            if (error) *error = -5;
            KRwLockWriteUnlock(&g_ext2Lock);
            return nullptr;
        }
        created = true;
    }

    if (!ino) {
        if (needsWrite)
            KRwLockWriteUnlock(&g_ext2Lock);
        else
            KRwLockReadUnlock(&g_ext2Lock);
        if (g_kdebugTrace)
            SerialPrintf("ext2: open '%s' → not found\n", relPath);
        return nullptr;
    }

    if (!Ext2ReadInode(mnt, ino, &inodeData)) {
        if (error) *error = -5;
        if (needsWrite) KRwLockWriteUnlock(&g_ext2Lock);
        else            KRwLockReadUnlock(&g_ext2Lock);
        return nullptr;
    }

    // Permission check (skipped for root or mounts with skipPermChecks set).
    // Only applies to existing files — newly created files skip this.
    if (!created && !(flags & VFS_O_METADATA)) {
        Process* cur = ProcessCurrent();
        if (!mnt->skipPermChecks) {
            uint8_t required=(flags&VFS_O_EXEC)?1:((flags&VFS_O_WRITE)?2:4);
            if(flags&VFS_O_READWRITE)required|=4;
            const int denied=(flags&VFS_O_EXEC) &&
                (inodeData.i_mode&EXT2_S_IFMT)!=EXT2_S_IFREG ? -13 :
                ProcessCheckFileAccess(cur,Ext2Uid(inodeData),Ext2Gid(inodeData),
                                       inodeData.i_mode,required,false);
            if (denied) {
                if (needsWrite) KRwLockWriteUnlock(&g_ext2Lock);
                else            KRwLockReadUnlock(&g_ext2Lock);
                if (error) *error = -13; // EACCES; prevent alias fallback on denial.
                return nullptr;
            }
        }
    }

    // Truncate if requested
    if ((flags & VFS_O_TRUNC) && (inodeData.i_mode & EXT2_S_IFMT) == EXT2_S_IFREG) {
        if (!Ext2FreeInodeBlocks(mnt, ino, &inodeData)) {
            Ext2WriteInode(mnt, ino, &inodeData);
            KRwLockWriteUnlock(&g_ext2Lock);
            return nullptr;
        }
        Ext2Touch(&inodeData);
        Ext2WriteInode(mnt, ino, &inodeData);
    }

    uint16_t mode = inodeData.i_mode & EXT2_S_IFMT;
    if (mode == EXT2_S_IFSOCK && !(flags & VFS_O_METADATA)) {
        if (error) *error = -6; // ENXIO: a socket inode is not an openable file.
        if (needsWrite) KRwLockWriteUnlock(&g_ext2Lock);
        else KRwLockReadUnlock(&g_ext2Lock);
        return nullptr;
    }
    if (needsWrite) {
        if (int failure = Ext2FinishMutation(mnt, 0)) {
            if (error) *error = failure;
            KRwLockWriteUnlock(&g_ext2Lock);
            return nullptr;
        }
    }
    Ext2OpenInode* hold = nullptr;
    if (mode == EXT2_S_IFDIR || mode == EXT2_S_IFREG || mode == EXT2_S_IFSOCK)
        hold = Ext2HoldInode(mnt, ino);
    if (needsWrite) KRwLockWriteUnlock(&g_ext2Lock);
    else KRwLockReadUnlock(&g_ext2Lock);
    if (!hold) return nullptr;

    return Ext2VnodeFromHold(mnt,ino,inodeData,hold);
}


static Vnode* Ext2FsOpenModeChecked(void* mountPriv,uint8_t pdrv,const char* relPath,
                                   int flags,uint16_t mode,int* error)
{
    Process* current=ProcessCurrent();const int currentMask=ProcessFsMask(current);const uint16_t mask=currentMask<0?0:currentMask;
    if(currentMask<0) { if(error)*error=currentMask;return nullptr; }
    return Ext2FsOpenModeAt(mountPriv,pdrv,relPath,flags,mode,error,EXT2_ROOT_INO,mask);
}

static Vnode* Ext2FsOpenMode(void* mountPriv, uint8_t pdrv,
                            const char* relPath, int flags, uint16_t mode)
{
    return Ext2FsOpenModeChecked(mountPriv, pdrv, relPath, flags, mode, nullptr);
}

static Vnode* Ext2FsOpen(void* mountPriv, uint8_t pdrv, const char* relPath, int flags)
{
    return Ext2FsOpenMode(mountPriv, pdrv, relPath, flags, 0666);
}

static int Ext2FsStatPath(void* mountPriv, uint8_t pdrv,
                          const char* relPath, VnodeStat* st)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    bool isRoot = (!relPath[0] || (relPath[0] == '/' && !relPath[1]));

    KRwLockReadLock(&g_ext2Lock);

    uint32_t ino;
    if (isRoot) {
        ino = EXT2_ROOT_INO;
    } else {
        const char* p = relPath;
        while (*p == '/') ++p;
        ino = Ext2ResolvePath(mnt, EXT2_ROOT_INO, p, 0);
    }

    if (!ino) {
        DbgPrintf("ext2: stat '%s' → not found\n", relPath);
        KRwLockReadUnlock(&g_ext2Lock);
        return -1;
    }

    Ext2Inode inodeData;
    if (!Ext2ReadInode(mnt, ino, &inodeData)) {
        SerialPrintf("ext2: stat '%s' ino=%u → read failed\n", relPath, ino);
        KRwLockReadUnlock(&g_ext2Lock);
        return -1;
    }

    KRwLockReadUnlock(&g_ext2Lock);

    Ext2FillStat(st, mnt, ino, inodeData);
    return 0;
}

// lstat: like stat but does NOT follow the final symlink
static int Ext2FsLstatPath(void* mountPriv, uint8_t pdrv,
                            const char* relPath, VnodeStat* st)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    bool isRoot = (!relPath[0] || (relPath[0] == '/' && !relPath[1]));

    KRwLockReadLock(&g_ext2Lock);

    if (isRoot) {
        Ext2Inode inodeData;
        if (!Ext2ReadInode(mnt, EXT2_ROOT_INO, &inodeData)) {
            KRwLockReadUnlock(&g_ext2Lock);
            return -1;
        }
        KRwLockReadUnlock(&g_ext2Lock);
        Ext2FillStat(st, mnt, EXT2_ROOT_INO, inodeData);
        return 0;
    }

    // Resolve parent directory (following symlinks in the path), then
    // look up the final component directly without following it.
    char name[256];
    uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name));
    if (!parentIno || !name[0]) { KRwLockReadUnlock(&g_ext2Lock); return -1; }

    Ext2Inode parentData;
    if (!Ext2ReadInode(mnt, parentIno, &parentData)) { KRwLockReadUnlock(&g_ext2Lock); return -1; }

    uint32_t ino = Ext2DirLookup(mnt, parentIno, &parentData, name);
    if (!ino) { KRwLockReadUnlock(&g_ext2Lock); return -1; }

    Ext2Inode inodeData;
    if (!Ext2ReadInode(mnt, ino, &inodeData)) { KRwLockReadUnlock(&g_ext2Lock); return -1; }

    KRwLockReadUnlock(&g_ext2Lock);

    Ext2FillStat(st, mnt, ino, inodeData);
    return 0;
}

// ---------------------------------------------------------------------------
// VfsFsOps write operations
// ---------------------------------------------------------------------------

// 1 = empty, 0 = contains children, negative = read/corruption error.
static int Ext2DirectoryEmpty(Ext2Mount* mnt, const Ext2Inode* data)
{
    auto* buf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!buf) return -12;
    for (uint64_t off = 0; off < Ext2InodeSize(data); off += mnt->blockSize) {
        uint32_t block = Ext2BlockMap(mnt, data, off >> mnt->blockShift).block;
        if (!block || !Ext2ReadBlock(mnt, block, buf)) { kfree(buf); return -5; }
        for (uint32_t pos = 0; pos < mnt->blockSize;) {
            auto* entry = reinterpret_cast<Ext2DirEntry2*>(buf + pos);
            if (!Ext2DirEntryValid(entry, pos, mnt->blockSize)) { kfree(buf); return -5; }
            bool dot = entry->name_len == 1 && entry->name[0] == '.';
            bool dotdot = entry->name_len == 2 && entry->name[0] == '.' && entry->name[1] == '.';
            if (entry->inode && !dot && !dotdot) { kfree(buf); return 0; }
            pos += entry->rec_len;
        }
    }
    kfree(buf);
    return 1;
}

static int Ext2FsRemoveAt(void* mountPriv,uint8_t pdrv,const char* relPath,bool removeDirectory,uint32_t startInode)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    Ext2DrainOrphans(mnt);
    Ext2OpenInode* deletionHold = nullptr;
    auto finish = [&](int result) {
        Ext2ReleaseInode(deletionHold);
        result = Ext2FinishMutation(mnt, result);
        KRwLockWriteUnlock(&g_ext2Lock);
        return result;
    };
    char name[256];
    int lookupError=0;
    uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name),startInode,&lookupError);
    if (!parentIno || !name[0]) return finish(lookupError ? lookupError : -2);
    if (!strcmp(name, ".") || !strcmp(name, "..")) return finish(-22);
    Ext2Inode parent, target;
    if (!Ext2ReadInode(mnt, parentIno, &parent)) return finish(-5);
    if (int denied = Ext2CheckParentMutation(mnt, parent)) return finish(denied);
    uint32_t ino = Ext2DirLookup(mnt, parentIno, &parent, name, &lookupError);
    if (!ino) return finish(lookupError);
    if (ino == EXT2_ROOT_INO) return finish(-16);
    if (!Ext2ReadInode(mnt, ino, &target)) return finish(-5);
    if (int denied = Ext2CheckStickyRemoval(mnt, parent, target)) return finish(denied);
    bool directory = (target.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (directory != removeDirectory) return finish(removeDirectory ? -20 : -21);
    if (directory) {
        int empty = Ext2DirectoryEmpty(mnt, &target);
        if (empty != 1) return finish(empty < 0 ? empty : -39);
        if (!parent.i_links_count) return finish(-5);
    }
    deletionHold = Ext2HoldInode(mnt, ino);
    if (!deletionHold) return finish(-12);
    bool entryRemoved;
    int error = Ext2DirRemove(mnt, &parent, parentIno, name, &entryRemoved) == ino ? 0 : -5;
    if (!entryRemoved) return finish(-5);
    Ext2DetachEntries(mnt,parentIno,name,ino);
    if (directory) {
        --parent.i_links_count;
        if (!Ext2WriteInode(mnt, parentIno, &parent)) error = -5;
    }
    int dropped = Ext2DropLink(mnt, ino, &target, directory);
    return finish(error ? error : dropped);
}


static int Ext2FsRemovePath(void* mountPriv,uint8_t pdrv,const char* path,bool directory)
{ return Ext2FsRemoveAt(mountPriv,pdrv,path,directory,EXT2_ROOT_INO); }

static int Ext2FsUnlink(void* mountPriv, uint8_t pdrv, const char* relPath)
{
    return Ext2FsRemovePath(mountPriv, pdrv, relPath, false);
}

static Vnode* Ext2FsCreateSocketAt(void* mountPriv,uint8_t pdrv,const char* path,
                                  uint16_t mode,int* error,uint32_t startInode,uint16_t mask,uint16_t type=EXT2_S_IFSOCK)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    auto* fp = static_cast<Ext2FilePriv*>(kmalloc(sizeof(Ext2FilePriv)));
    if (!vn || !fp) {
        kfree(vn); kfree(fp); if (error) *error = -12; return nullptr;
    }
    *vn = {};
    KRwLockWriteLock(&g_ext2Lock);
    uint32_t ino = 0;
    Ext2OpenInode* hold = nullptr;
    bool published = false;
    auto fail = [&](int code) -> Vnode* {
        Ext2ReleaseInode(hold);
        if (ino && !published) Ext2FreeInode(mnt, ino, false);
        KRwLockWriteUnlock(&g_ext2Lock);
        kfree(fp); kfree(vn);
        if (error) *error = code;
        return nullptr;
    };
    if (int denied = Ext2PrepareMutation(mnt)) return fail(denied);
    Ext2DrainOrphans(mnt);
    char name[256];
    int lookupError=0;
    uint32_t parent = Ext2ResolveParent(mnt, path, name, sizeof(name),startInode,&lookupError);
    if (!parent || !name[0]) return fail(lookupError ? lookupError : -2);
    Ext2Inode directory{};
    if (!Ext2ReadInode(mnt, parent, &directory)) return fail(-5);
    if (int denied=Ext2CheckParentSearch(mnt,directory))return fail(denied);
    if (Ext2DirLookup(mnt, parent, &directory, name, &lookupError)) return fail(-17);
    if (lookupError != -2) return fail(lookupError);
    if (int denied = Ext2CheckParentMutation(mnt, directory)) return fail(denied);
    ino = Ext2AllocInode(mnt, false);
    if (!ino) return fail(-28);
    hold = Ext2HoldInode(mnt, ino);
    if (!hold) return fail(-12);
    Ext2Inode data{};
    Process* current = ProcessCurrent();
    data.i_mode = type | (mode & 07777 & ~mask);
    Ext2SetUid(data, current ? current->euid : 0);
    Ext2SetGid(data, (directory.i_mode & 02000) ? Ext2Gid(directory) :
                      (current ? current->egid : 0));
    data.i_links_count = 1;
    Ext2Touch(&data, true);
    if (!Ext2WriteInode(mnt, ino, &data)) return fail(-5);
    if (!Ext2DirAdd(mnt, parent, &directory, ino, name, type==EXT2_S_IFIFO?5:6 /* FIFO/SOCK */, &published))
        return fail(-5); // An uncertain published entry retains its allocated inode.
    if (int failure = Ext2FinishMutation(mnt, 0)) return fail(failure);
    *fp = {mnt, ino, data, hold};
    vn->ops = &g_ext2SocketOps;
    vn->type = type==EXT2_S_IFIFO ? VnodeType::Device : VnodeType::File;
    vn->priv = fp;
    vn->refCount = 1;
    vn->cacheId = 0;
    KRwLockWriteUnlock(&g_ext2Lock);
    if (error) *error = 0;
    return vn;
}


static Vnode* Ext2FsCreateSocket(void* mountPriv,uint8_t pdrv,const char* path,uint16_t mode,int* error)
{
    Process* current=ProcessCurrent();const int currentMask=ProcessFsMask(current);const uint16_t mask=currentMask<0?0:currentMask;
    if(currentMask<0) { if(error)*error=currentMask;return nullptr; }
    return Ext2FsCreateSocketAt(mountPriv,pdrv,path,mode,error,EXT2_ROOT_INO,mask);
}

static int Ext2FsMkdirAt(void* mountPriv,uint8_t pdrv,const char* relPath,uint16_t mode,uint32_t startInode,uint16_t mask)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    DbgPrintf("ext2: MKDIR '%s'\n", relPath);

    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    Ext2DrainOrphans(mnt);

    char name[256];
    int lookupError=0;
    uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name),startInode,&lookupError);
    if (!parentIno || !name[0]) {
        KRwLockWriteUnlock(&g_ext2Lock); return lookupError && lookupError != -2 ? lookupError : -1;
    }

    Ext2Inode parentData;
    if (!Ext2ReadInode(mnt, parentIno, &parentData)) { KRwLockWriteUnlock(&g_ext2Lock); return -1; }

    if(int denied=Ext2CheckParentSearch(mnt,parentData)) {
        KRwLockWriteUnlock(&g_ext2Lock);return denied;
    }
    // VFS already checked ancestor search permission. Like Linux, report an
    // existing name before requiring write permission to create a new entry.
    // Keep lookup and creation under the same exclusive filesystem lock.
    if (Ext2DirLookup(mnt, parentIno, &parentData, name, &lookupError)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return -17; // EEXIST; never claim to have created an existing name.
    }
    if (lookupError != -2) { KRwLockWriteUnlock(&g_ext2Lock); return lookupError; }

    if (int denied = Ext2CheckParentMutation(mnt, parentData)) {
        KRwLockWriteUnlock(&g_ext2Lock); return denied;
    }

    // Allocate inode
    uint32_t newIno = Ext2AllocInode(mnt, true);
    if (!newIno) { KRwLockWriteUnlock(&g_ext2Lock); return -1; }

    // Initialize directory inode
    Ext2Inode newData;
    memset(&newData, 0, sizeof(newData));
    {
        Process* cur = ProcessCurrent();
        newData.i_mode = EXT2_S_IFDIR | (mode & 01777 & ~mask);
        Ext2SetUid(newData, cur ? cur->euid : 0);
        Ext2SetGid(newData, cur ? cur->egid : 0);
    }
    newData.i_links_count = 2; // . and parent's entry
    Ext2Touch(&newData, true);

    // Allocate first data block for . and .. entries
    uint32_t dataBlock = Ext2AllocBlock(mnt);
    if (!dataBlock) {
        Ext2FreeInode(mnt, newIno, true);
        KRwLockWriteUnlock(&g_ext2Lock);
        return -1;
    }

    newData.i_block[0] = dataBlock;
    newData.i_size = mnt->blockSize;
    newData.i_blocks = mnt->blockSize / 512;

    // Build . and .. entries
    auto* blockBuf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!blockBuf) {
        Ext2FreeBlock(mnt, dataBlock);
        Ext2FreeInode(mnt, newIno, true);
        KRwLockWriteUnlock(&g_ext2Lock);
        return -1;
    }
    memset(blockBuf, 0, mnt->blockSize);

    // . entry
    auto* dot = reinterpret_cast<Ext2DirEntry2*>(blockBuf);
    dot->inode = newIno;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = 2; // EXT2_FT_DIR
    dot->name[0] = '.';

    // .. entry (fills rest of block)
    auto* dotdot = reinterpret_cast<Ext2DirEntry2*>(blockBuf + 12);
    dotdot->inode = parentIno;
    dotdot->rec_len = static_cast<uint16_t>(mnt->blockSize - 12);
    dotdot->name_len = 2;
    dotdot->file_type = 2;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';

    Ext2WriteBlock(mnt, dataBlock, blockBuf);
    kfree(blockBuf);

    Ext2WriteInode(mnt, newIno, &newData);

    // Add entry to parent
    bool entryCommitted;
    if (!Ext2DirAdd(mnt, parentIno, &parentData, newIno, name, 2 /*EXT2_FT_DIR*/, &entryCommitted)) {
        if (!entryCommitted) {
            Ext2FreeBlock(mnt, dataBlock);
            Ext2FreeInode(mnt, newIno, true);
        }
        KRwLockWriteUnlock(&g_ext2Lock);
        return -1;
    }

    // Increment parent link count (for ..)
    parentData.i_links_count++;
    Ext2WriteInode(mnt, parentIno, &parentData);

    const int result = Ext2FinishMutation(mnt, 0);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}


static int Ext2FsMkdir(void* mountPriv,uint8_t pdrv,const char* path,uint16_t mode)
{
    Process* current=ProcessCurrent();const int currentMask=ProcessFsMask(current);const uint16_t mask=currentMask<0?0:currentMask;
    if(currentMask<0)return currentMask;
    return Ext2FsMkdirAt(mountPriv,pdrv,path,mode,EXT2_ROOT_INO,mask);
}

static bool Ext2DirReplace(Ext2Mount* mnt, uint32_t dirIno, Ext2Inode* directory,
                            const char* name, uint32_t inode, uint8_t type,
                            bool* committed = nullptr, bool updateTimes = true)
{
    if (committed) *committed = false;
    if (!Ext2PrepareDirectoryWrite(mnt, dirIno, directory)) return false;
    auto* buf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
    if (!buf) return false;
    size_t length = strlen(name);
    for (uint64_t off = 0; off < Ext2InodeSize(directory); off += mnt->blockSize) {
        uint32_t block = Ext2BlockMap(mnt, directory, off >> mnt->blockShift).block;
        if (!block || !Ext2ReadBlock(mnt, block, buf)) break;
        for (uint32_t pos = 0; pos < mnt->blockSize;) {
            auto* entry = reinterpret_cast<Ext2DirEntry2*>(buf + pos);
            if (!Ext2DirEntryValid(entry, pos, mnt->blockSize)) break;
            if (entry->inode && entry->name_len == length && !memcmp(entry->name, name, length)) {
                entry->inode = inode;
                entry->file_type = type;
                bool ok = Ext2WriteBlock(mnt, block, buf);
                kfree(buf);
                if (ok && committed) *committed = true;
                Ext2DirentCacheInvalidateParent(mnt, dirIno);
                if (updateTimes) Ext2Touch(directory);
                return ok && Ext2WriteInode(mnt, dirIno, directory);
            }
            pos += entry->rec_len;
        }
    }
    kfree(buf);
    return false;
}

static int Ext2FsRenameAt(void* mountPriv,uint8_t pdrv,const char* oldRelPath,const char* newRelPath,
                           uint32_t oldStart,uint32_t newStart)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    Ext2DrainOrphans(mnt);
    Ext2OpenInode* deletionHold = nullptr;
    Ext2OpenInode* entryParentHold = nullptr;
    auto finish = [&](int result) {
        Ext2ReleaseInode(entryParentHold);
        Ext2ReleaseInode(deletionHold);
        result = Ext2FinishMutation(mnt, result);
        KRwLockWriteUnlock(&g_ext2Lock);
        return result;
    };
    char oldName[256], newName[256];
    int lookupError=0;
    uint32_t oldParent = Ext2ResolveParent(mnt, oldRelPath, oldName, sizeof(oldName),oldStart,&lookupError);
    if (!oldParent) return finish(lookupError ? lookupError : -2);
    uint32_t newParent = Ext2ResolveParent(mnt, newRelPath, newName, sizeof(newName),newStart,&lookupError);
    if (!newParent) return finish(lookupError ? lookupError : -2);
    if (!oldName[0] || !newName[0]) return finish(-16);
    if (!strcmp(oldName, ".") || !strcmp(oldName, "..") ||
        !strcmp(newName, ".") || !strcmp(newName, "..")) return finish(-22);
    Ext2Inode oldDir, newDir, target, victim;
    if (!Ext2ReadInode(mnt, oldParent, &oldDir) || !Ext2ReadInode(mnt, newParent, &newDir))
        return finish(-5);
    if (int denied = Ext2CheckParentMutation(mnt, oldDir)) return finish(denied);
    if (int denied = Ext2CheckParentMutation(mnt, newDir)) return finish(denied);
    uint32_t ino = Ext2DirLookup(mnt, oldParent, &oldDir, oldName, &lookupError);
    if (!ino) return finish(lookupError);
    uint32_t existing = Ext2DirLookup(mnt, newParent, &newDir, newName, &lookupError);
    if (!existing && lookupError != -2) return finish(lookupError);
    if (existing == ino) return finish(0);
    if (ino == EXT2_ROOT_INO) return finish(-16);
    if (!Ext2ReadInode(mnt, ino, &target)) return finish(-5);
    if (int denied = Ext2CheckStickyRemoval(mnt, oldDir, target)) return finish(denied);
    bool directory = (target.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    uint8_t type = directory ? 2 : (target.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK ? 7 : 1;
    bool victimDirectory = false;
    uint8_t victimType = 1;
    if (existing) {
        if (!Ext2ReadInode(mnt, existing, &victim)) return finish(-5);
        if (int denied = Ext2CheckStickyRemoval(mnt, newDir, victim)) return finish(denied);
        victimDirectory = (victim.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        if (directory != victimDirectory) return finish(directory ? -20 : -21);
        victimType = victimDirectory ? 2 : (victim.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK ? 7 : 1;
        if (victimDirectory) {
            int empty = Ext2DirectoryEmpty(mnt, &victim);
            if (empty != 1) return finish(empty < 0 ? empty : -39);
        }
    }
    if (directory && oldParent != newParent) {
        // Reparenting rewrites the moved directory's own '..' entry.
        if (!mnt->skipPermChecks && !(ProcessFilePermissions(ProcessCurrent(),
                Ext2Uid(target), Ext2Gid(target), target.i_mode) & 2)) return finish(-13);
        // Walk '..' before modifying anything; moving into a descendant
        // would detach a cyclic directory tree from the filesystem root.
        uint32_t ancestor = newParent;
        unsigned depth = 0;
        while (ancestor != EXT2_ROOT_INO && depth++ < 1024) {
            if (ancestor == ino) return finish(-22);
            Ext2Inode data;
            if (!Ext2ReadInode(mnt, ancestor, &data)) return finish(-5);
            ancestor = Ext2DirLookup(mnt, ancestor, &data, "..");
            if (!ancestor) return finish(-5);
        }
        if (ancestor != EXT2_ROOT_INO) return finish(-40);
    }

    // Install destination first. Replacement uses the existing entry's
    // storage, and keeps the victim inode alive until namespace changes work.
    // Prepare reporting pins before mutation, so publication cannot allocate.
    if(!directory) {
        entryParentHold=Ext2HoldInode(mnt,newParent);
        if(!entryParentHold)return finish(-12);
    }
    if (existing) {
        deletionHold = Ext2HoldInode(mnt, existing);
        if (!deletionHold) return finish(-12);
    }
    bool entryInstalled;
    bool installed = existing ? Ext2DirReplace(mnt, newParent, &newDir, newName, ino, type, &entryInstalled)
                              : Ext2DirAdd(mnt, newParent, &newDir, ino, newName, type, &entryInstalled);
    auto restoreDestination = [&]() {
        bool restored=false;
        if (existing) Ext2DirReplace(mnt, newParent, &newDir, newName, existing, victimType,&restored);
        else Ext2DirRemove(mnt, &newDir, newParent, newName,&restored);
        return restored;
    };
    auto invalidateReporting = [&]() {
        // An uncertain rollback must never adopt a later same-inode alias.
        Ext2DetachEntries(mnt,oldParent,oldName,ino,true);
        if(existing)Ext2DetachEntries(mnt,newParent,newName,existing,true);
    };
    if (!installed) {
        if (entryInstalled && !restoreDestination())invalidateReporting();
        return finish(-5);
    }
    // Same-directory operations must use metadata after the destination edit.
    bool entryRemoved = false;
    if (!Ext2ReadInode(mnt, oldParent, &oldDir) ||
        Ext2DirRemove(mnt, &oldDir, oldParent, oldName, &entryRemoved) != ino) {
        bool restored=restoreDestination();
        if (entryRemoved) {
            bool sourceRestored=false;
            if(Ext2ReadInode(mnt, oldParent, &oldDir))
                Ext2DirAdd(mnt, oldParent, &oldDir, ino, oldName, type,&sourceRestored);
            restored=restored&&sourceRestored;
        }
        if(!restored)invalidateReporting();
        return finish(-5);
    }
    // Namespace committed. Even if a later metadata write fails, complete
    // victim accounting and retain the first error; never skip its unlink.
    if(existing)Ext2DetachEntries(mnt,newParent,newName,existing);
    if(entryParentHold)Ext2MoveEntries(mnt,oldParent,oldName,ino,entryParentHold,newName);
    int error = 0;
    // Updating the moved directory's '..' entry is rename bookkeeping, not
    // a user content modification. Preserve its mtime; ctime is set below.
    if (directory && oldParent != newParent &&
        !Ext2DirReplace(mnt, ino, &target, "..", newParent, 2, nullptr, false)) error = -5;
    if (!Ext2ReadInode(mnt, oldParent, &oldDir) || !Ext2ReadInode(mnt, newParent, &newDir)) {
        error = -5;
    } else {
        if (directory && oldParent != newParent) {
            if (!oldDir.i_links_count) error = -5;
            else {
                --oldDir.i_links_count;
                ++newDir.i_links_count;
                if (!Ext2WriteInode(mnt, oldParent, &oldDir)) error = -5;
            }
        }
        if (victimDirectory) {
            if (!newDir.i_links_count) error = -5;
            else --newDir.i_links_count;
        }
        if (!Ext2WriteInode(mnt, newParent, &newDir)) error = -5;
    }
    target.i_ctime = Ext2Now();
    if (!Ext2WriteInode(mnt, ino, &target)) error = -5;
    int dropped = existing ? Ext2DropLink(mnt, existing, &victim, victimDirectory) : 0;
    return finish(error ? error : dropped);
}

// ---------------------------------------------------------------------------
// symlink: create a symbolic link
// ---------------------------------------------------------------------------


static int Ext2FsRename(void* mountPriv,uint8_t pdrv,const char* oldPath,const char* newPath)
{ return Ext2FsRenameAt(mountPriv,pdrv,oldPath,newPath,EXT2_ROOT_INO,EXT2_ROOT_INO); }

static int Ext2FsSymlinkAt(void* mountPriv,uint8_t pdrv,const char* target,const char* relPath,uint32_t startInode)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    uint32_t targetLen = 0;
    for (const char* p = target; *p; ++p) ++targetLen;
    if (!targetLen) return -22;
    if (targetLen >= PathMax || targetLen >= mnt->blockSize) return -36;

    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }

    char name[256];
    int lookupError=0;
    uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name),startInode,&lookupError);
    if (!parentIno || !name[0]) {
        SerialPrintf("ext2 symlink: ResolveParent FAILED for '%s' (target='%s')\n",
                     relPath, target);
        KRwLockWriteUnlock(&g_ext2Lock); return lookupError ? lookupError : -2;
    }

    Ext2Inode parentData;
    if (!Ext2ReadInode(mnt, parentIno, &parentData)) {
        SerialPrintf("ext2 symlink: ReadInode parent %u FAILED for '%s'\n",
                     parentIno, relPath);
        KRwLockWriteUnlock(&g_ext2Lock); return -5; // -EIO
    }

    if (int denied = Ext2CheckParentMutation(mnt, parentData)) {
        KRwLockWriteUnlock(&g_ext2Lock); return denied;
    }

    // Check if already exists
    if (Ext2DirLookup(mnt, parentIno, &parentData, name, &lookupError)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return -17; // -EEXIST
    }
    if (lookupError != -2) { KRwLockWriteUnlock(&g_ext2Lock); return lookupError; }

    uint32_t newIno = Ext2AllocInode(mnt, false);
    if (!newIno) {
        SerialPrintf("ext2 symlink: AllocInode FAILED (likely out of inodes) for '%s'\n",
                     relPath);
        KRwLockWriteUnlock(&g_ext2Lock); return -28; // -ENOSPC
    }

    Ext2Inode newData;
    memset(&newData, 0, sizeof(newData));
    newData.i_mode = EXT2_S_IFLNK | 0777;
    Process* cur = ProcessCurrent();
    Ext2SetUid(newData, cur ? cur->euid : 0);
    Ext2SetGid(newData, cur ? cur->egid : 0);
    newData.i_links_count = 1;
    Ext2Touch(&newData, true);

    // Inline targets need a trailing NUL inside the 60-byte i_block area.
    // A 60-byte target must use a data block, as required by e2fsck/Linux.
    if (targetLen < sizeof(newData.i_block)) {
        auto* dst = reinterpret_cast<char*>(newData.i_block);
        memcpy(dst, target, targetLen);
        newData.i_size = targetLen;
        newData.i_blocks = 0;
    } else {
        // Slow symlink: allocate a data block
        uint32_t blk = Ext2AllocBlock(mnt);
        if (!blk) {
            SerialPrintf("ext2 symlink: AllocBlock FAILED (disk full?) for '%s' target len=%u\n",
                         relPath, targetLen);
            Ext2FreeInode(mnt, newIno, false);
            KRwLockWriteUnlock(&g_ext2Lock);
            return -28; // -ENOSPC
        }
        auto* buf = static_cast<uint8_t*>(kmalloc(mnt->blockSize));
        if (!buf) {
            SerialPrintf("ext2 symlink: kmalloc(%u) FAILED for '%s'\n",
                         mnt->blockSize, relPath);
            Ext2FreeBlock(mnt, blk);
            Ext2FreeInode(mnt, newIno, false);
            KRwLockWriteUnlock(&g_ext2Lock);
            return -12; // -ENOMEM
        }
        memset(buf, 0, mnt->blockSize);
        for (uint32_t i = 0; i < targetLen; ++i) buf[i] = static_cast<uint8_t>(target[i]);
        Ext2WriteBlock(mnt, blk, buf);
        kfree(buf);

        newData.i_block[0] = blk;
        newData.i_size = targetLen;
        newData.i_blocks = mnt->blockSize / 512;
    }

    Ext2WriteInode(mnt, newIno, &newData);

    // Add directory entry with type=7 (EXT2_FT_SYMLINK)
    bool entryCommitted;
    if (!Ext2DirAdd(mnt, parentIno, &parentData, newIno, name, 7, &entryCommitted)) {
        SerialPrintf("ext2 symlink: DirAdd FAILED parent=%u name='%s' for '%s'\n",
                     parentIno, name, relPath);
        if (!entryCommitted && Ext2FreeInodeBlocks(mnt, newIno, &newData))
            Ext2FreeInode(mnt, newIno, false);
        KRwLockWriteUnlock(&g_ext2Lock);
        return -28; // -ENOSPC (probably couldn't extend dir)
    }

    const int result = Ext2FinishMutation(mnt, 0);
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

// ---------------------------------------------------------------------------
// readlink: read a symbolic link target
// ---------------------------------------------------------------------------


static int Ext2FsSymlink(void* mountPriv,uint8_t pdrv,const char* target,const char* path)
{ return Ext2FsSymlinkAt(mountPriv,pdrv,target,path,EXT2_ROOT_INO); }

static int Ext2FsReadlink(void* mountPriv, uint8_t pdrv,
                          const char* relPath, char* buf, uint64_t bufsiz)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);

    KRwLockReadLock(&g_ext2Lock);

    // Resolve path WITHOUT following the final symlink component.
    // We split the path into parent + name and resolve the parent,
    // then look up the name directly in the parent directory.
    char name[256];
    uint32_t parentIno = Ext2ResolveParent(mnt, relPath, name, sizeof(name));
    if (!parentIno || !name[0]) { KRwLockReadUnlock(&g_ext2Lock); return -2; }

    Ext2Inode parentData;
    if (!Ext2ReadInode(mnt, parentIno, &parentData)) { KRwLockReadUnlock(&g_ext2Lock); return -5; }

    uint32_t ino = Ext2DirLookup(mnt, parentIno, &parentData, name);
    if (!ino) { KRwLockReadUnlock(&g_ext2Lock); return -2; } // -ENOENT

    Ext2Inode inodeData;
    if (!Ext2ReadInode(mnt, ino, &inodeData)) { KRwLockReadUnlock(&g_ext2Lock); return -5; }

    if ((inodeData.i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) {
        KRwLockReadUnlock(&g_ext2Lock);
        return -22; // -EINVAL: not a symlink
    }

    char* target = Ext2ReadSymlink(mnt, &inodeData);
    if (!target) { KRwLockReadUnlock(&g_ext2Lock); return -5; }

    uint32_t targetLen = 0;
    for (const char* p = target; *p; ++p) ++targetLen;

    uint32_t copyLen = targetLen;
    if (copyLen > bufsiz) copyLen = static_cast<uint32_t>(bufsiz);
    for (uint32_t i = 0; i < copyLen; ++i) buf[i] = target[i];

    kfree(target);
    KRwLockReadUnlock(&g_ext2Lock);
    return static_cast<int>(copyLen);
}

// ---------------------------------------------------------------------------
// Ext2Chmod / Ext2Chown — modify inode metadata
// ---------------------------------------------------------------------------

static int Ext2FsChmod(void* mountPriv, uint8_t pdrv, const char* relPath,
                       uint16_t mode)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    const char* path = relPath;
    while (*path == '/') ++path;
    uint32_t ino = *path ? Ext2ResolvePath(mnt, EXT2_ROOT_INO, path, 0) : EXT2_ROOT_INO;
    int result = ino ? Ext2SetInodeMode(mnt, ino, mode) : -2;
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

int Ext2Chmod(const char* path, uint16_t mode)
{
    return VfsChmodPath(path, mode);
}

int Ext2Chown(const char* path, uint32_t uid, uint32_t gid)
{
    return VfsChownPath(path, uid, gid);
}

static int Ext2FsChown(void* mountPriv, uint8_t pdrv, const char* relPath,
                       uint32_t uid, uint32_t gid, bool nofollow)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    uint32_t ino = EXT2_ROOT_INO;
    if (*relPath && nofollow) {
        char name[256];
        uint32_t parent = Ext2ResolveParent(mnt, relPath, name, sizeof(name));
        Ext2Inode parentData;
        ino = parent && Ext2ReadInode(mnt, parent, &parentData)
            ? Ext2DirLookup(mnt, parent, &parentData, name) : 0;
    } else if (*relPath) ino = Ext2ResolvePath(mnt, EXT2_ROOT_INO, relPath, 0);
    int result = ino ? Ext2SetInodeOwner(mnt, ino, uid, gid) : -2;
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

static int Ext2FsSetTimes(void* mountPriv, uint8_t pdrv, const char* relPath,
                          const VnodeTime* times, bool nofollow)
{
    (void)pdrv;
    auto* mnt = static_cast<Ext2Mount*>(mountPriv);
    KRwLockWriteLock(&g_ext2Lock);
    const char* path = relPath;
    while (*path == '/') ++path;
    uint32_t ino = EXT2_ROOT_INO;
    if (*path && nofollow) {
        char name[256];
        uint32_t parent = Ext2ResolveParent(mnt, path, name, sizeof(name));
        Ext2Inode parentData;
        ino = parent && Ext2ReadInode(mnt, parent, &parentData)
                ? Ext2DirLookup(mnt, parent, &parentData, name) : 0;
    } else if (*path) {
        ino = Ext2ResolvePath(mnt, EXT2_ROOT_INO, path, 0);
    }
    int result = ino ? Ext2SetInodeTimes(mnt, ino, times) : -2;
    KRwLockWriteUnlock(&g_ext2Lock);
    return result;
}

static int Ext2CheckAccess(void* mountPriv,const VnodeStat* st,uint8_t required)
{
    return Ext2AccessMetadata(static_cast<Ext2Mount*>(mountPriv),st,required,false);
}
static int Ext2CheckRealAccess(void* mountPriv,const VnodeStat* st,uint8_t required)
{
    return Ext2AccessMetadata(static_cast<Ext2Mount*>(mountPriv),st,required,true);
}

// Retained identities have no iterator or cached absolute opening pathname.
// A non-directory lookup also pins its exact parent/leaf entry for reporting.
// The owning VFS path separately retains the mount attachment.
static const VfsObjectOps* Ext2ObjectOperations();

// Caller holds g_ext2Lock. Inode retention precedes publication, so unlink and
// reallocation cannot replace the object behind a successful lookup.
static int Ext2AcquireObject(Ext2Mount* mount,uint32_t ino,VfsObject** out,
                            uint32_t parent=0,const char* name=nullptr)
{
    *out=nullptr;
    Ext2Inode data;
    if(!ino || !Ext2ReadInode(mount,ino,&data))return -5;
    auto* hold=Ext2HoldInode(mount,ino);
    if(!hold)return -12;
    auto* object=static_cast<Ext2RetainedObject*>(kmalloc(sizeof(Ext2RetainedObject)));
    if(!object){Ext2ReleaseInode(hold);return -12;}
    *object={{Ext2ObjectOperations(),hold,ino,1},nullptr};
    if(parent && name && (data.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR) {
        auto* entry=static_cast<Ext2EntryRecord*>(kmalloc(sizeof(Ext2EntryRecord)));
        if(!entry){Ext2ReleaseInode(hold);kfree(object);return -12;}
        auto* parentHold=Ext2HoldInode(mount,parent);
        if(!parentHold){kfree(entry);Ext2ReleaseInode(hold);kfree(object);return -12;}
        *entry={nullptr,&object->object,parentHold,false,false,{}};
        uint32_t i=0;do {entry->name[i]=name[i];}while(name[i++]);
        object->entry=entry;
        uint64_t flags=IrqSpinLockAcquire(&g_ext2OpenLock);
        entry->next=g_ext2Entries;g_ext2Entries=entry;
        IrqSpinLockRelease(&g_ext2OpenLock,flags);
    }
    *out=&object->object;return 0;
}

static void Ext2DestroyObject(VfsObject* object)
{
    auto* retained=reinterpret_cast<Ext2RetainedObject*>(object);
    if(auto* entry=retained->entry) {
        uint64_t flags=IrqSpinLockAcquire(&g_ext2OpenLock);
        auto** link=&g_ext2Entries;while(*link && *link!=entry)link=&(*link)->next;
        if(*link)*link=entry->next;
        IrqSpinLockRelease(&g_ext2OpenLock,flags);
        Ext2ReleaseInode(entry->parent);kfree(entry);
    }
    Ext2ReleaseInode(static_cast<Ext2OpenInode*>(object->priv));kfree(object);
}

static int Ext2ObjectStat(VfsObject* object,VnodeStat* stat)
{
    if(!stat)return -22;
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    Ext2Inode data;
    KRwLockReadLock(&g_ext2Lock);
    bool ok=Ext2ReadInode(hold->mnt,hold->inode,&data);
    if(ok)Ext2FillStat(stat,hold->mnt,hold->inode,data);
    KRwLockReadUnlock(&g_ext2Lock);return ok?0:-5;
}

static int Ext2ObjectAccess(VfsObject* object,uint8_t required,bool realIds)
{
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    VnodeStat stat{};int error=Ext2ObjectStat(object,&stat);
    return error?error:Ext2AccessMetadata(hold->mnt,&stat,required,realIds);
}

static int Ext2ObjectLeaf(const char* name)
{
    if(!name || !name[0])return -22;
    uint32_t length=0;
    for(;name[length];++length) {
        if(name[length]=='/')return -22;
        if(length>=255)return -36;
    }
    if((name[0]=='.' && !name[1]) ||
       (name[0]=='.' && name[1]=='.' && !name[2]))return -22;
    return 0;
}
static int Ext2ObjectParentLeaf(VfsObject* parent,const char* name)
{
    if(int error=Ext2ObjectLeaf(name))return error;
    VnodeStat stat{};int error=Ext2ObjectStat(parent,&stat);
    return error?error:stat.isDir?0:-20;
}
static int Ext2ObjectChild(VfsObject* directory,const char* name,VfsObject** out,bool realIds=false)
{
    if(!out)return -22;
    *out=nullptr;
    if(int error=Ext2ObjectLeaf(name))return error;
    auto* hold=static_cast<Ext2OpenInode*>(directory->priv);
    KRwLockReadLock(&g_ext2Lock);
    Ext2Inode data;int error=0;
    if(!Ext2ReadInode(hold->mnt,hold->inode,&data))error=-5;
    else if((data.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)error=-20;
    else {
        VnodeStat stat{};Ext2FillStat(&stat,hold->mnt,hold->inode,data);
        error=Ext2AccessMetadata(hold->mnt,&stat,1,realIds);
        if(!error) {
            int lookupError=0;
            uint32_t child=Ext2DirLookup(hold->mnt,hold->inode,&data,name,&lookupError);
            error=child?Ext2AcquireObject(hold->mnt,child,out,hold->inode,name):lookupError;
        }
    }
    KRwLockReadUnlock(&g_ext2Lock);return error;
}

static int Ext2ObjectParent(VfsObject* directory,VfsObject** out,bool realIds=false)
{
    if(!out)return -22;
    *out=nullptr;
    auto* hold=static_cast<Ext2OpenInode*>(directory->priv);
    KRwLockReadLock(&g_ext2Lock);
    Ext2Inode data;int error=0;
    if(!Ext2ReadInode(hold->mnt,hold->inode,&data))error=-5;
    else if((data.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)error=-20;
    else {
        VnodeStat stat{};Ext2FillStat(&stat,hold->mnt,hold->inode,data);
        error=Ext2AccessMetadata(hold->mnt,&stat,1,realIds);
        if(!error) {
            int lookupError=0;
            uint32_t parent=hold->inode==EXT2_ROOT_INO?EXT2_ROOT_INO:
                Ext2DirLookup(hold->mnt,hold->inode,&data,"..",&lookupError);
            error=parent?Ext2AcquireObject(hold->mnt,parent,out):lookupError;
        }
    }
    KRwLockReadUnlock(&g_ext2Lock);return error;
}

static int Ext2ObjectReadlink(VfsObject* object,char* out,uint32_t capacity)
{
    if(!out || !capacity)return -22;
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    KRwLockReadLock(&g_ext2Lock);
    Ext2Inode data;int result=0;
    if(!Ext2ReadInode(hold->mnt,hold->inode,&data))result=-5;
    else if((data.i_mode&EXT2_S_IFMT)!=EXT2_S_IFLNK)result=-22;
    else if(data.i_size>4095)result=-36;
    else if(!data.i_size)result=0;
    else {
        char* target=Ext2ReadSymlink(hold->mnt,&data);
        if(!target)result=-5;
        else {
            uint32_t bytes=data.i_size<capacity?data.i_size:capacity;
            for(uint32_t i=0;i<bytes;++i)out[i]=target[i];
            result=static_cast<int>(bytes);kfree(target);
        }
    }
    KRwLockReadUnlock(&g_ext2Lock);return result;
}

static Vnode* Ext2ObjectOpen(VfsObject* object,int flags,int* error)
{
    int localError=0;if(!error)error=&localError;*error=0;
    // Never bypass the central VFS truncate/mapping gate or create by object.
    constexpr int allowed=VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND|VFS_O_METADATA|VFS_O_EXEC;
    if(flags&~allowed){*error=-22;return nullptr;}
    if((flags&VFS_O_READWRITE) && !(flags&VFS_O_WRITE)){*error=-22;return nullptr;}
    if((flags&VFS_O_EXEC) && (flags&(VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND))){*error=-22;return nullptr;}
    if((flags&VFS_O_METADATA) && (flags&~VFS_O_METADATA)){*error=-22;return nullptr;}
    auto* source=static_cast<Ext2OpenInode*>(object->priv);
    Ext2Inode data;Ext2OpenInode* hold=nullptr;
    KRwLockReadLock(&g_ext2Lock);
    if(!Ext2ReadInode(source->mnt,source->inode,&data))*error=-5;
    else {
        uint16_t type=data.i_mode&EXT2_S_IFMT;
        if(type!=EXT2_S_IFDIR && type!=EXT2_S_IFREG && type!=EXT2_S_IFSOCK && type!=EXT2_S_IFIFO &&
           type!=EXT2_S_IFLNK)*error=-95;
        else if(type==EXT2_S_IFLNK && !(flags&VFS_O_METADATA))*error=-40;
        else if(type==EXT2_S_IFDIR && (flags&VFS_O_WRITE))*error=-21;
        else if(type!=EXT2_S_IFDIR && type!=EXT2_S_IFREG && type!=EXT2_S_IFIFO &&
                !(flags&VFS_O_METADATA))*error=-6;
        if(!*error && !(flags&VFS_O_METADATA)) {
            uint8_t required=(flags&VFS_O_EXEC)?1:((flags&VFS_O_WRITE)?2:4);
            if(flags&VFS_O_READWRITE)required|=4;
            VnodeStat stat{};Ext2FillStat(&stat,source->mnt,source->inode,data);
            *error=(flags&VFS_O_EXEC) && type!=EXT2_S_IFREG ? -13:
                Ext2AccessMetadata(source->mnt,&stat,required,false);
        }
        if(!*error) {
            hold=Ext2HoldInode(source->mnt,source->inode);
            if(!hold)*error=-12;
        }
    }
    KRwLockReadUnlock(&g_ext2Lock);
    if(!hold)return nullptr;
    Vnode* node=Ext2VnodeFromHold(source->mnt,source->inode,data,hold);
    if(!node)*error=-12;
    return node;
}

static Vnode* Ext2ObjectCreate(VfsObject* parent,const char* name,int flags,uint16_t mode,int* error)
{
    int localError=0;if(!error)error=&localError;*error=0;
    constexpr int allowed=VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND;
    if((flags&~allowed) || ((flags&VFS_O_READWRITE) && !(flags&VFS_O_WRITE))) { *error=-22;return nullptr; }
    if((*error=Ext2ObjectParentLeaf(parent,name)))return nullptr;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    Vnode* node=Ext2FsOpenModeAt(hold->mnt,0,name,flags|VFS_O_CREATE|VFS_O_EXCL,mode,error,hold->inode,0);
    if(!node && !*error)*error=-5;
    if(node) {
        auto* created=static_cast<Ext2FilePriv*>(node->priv);
        KRwLockReadLock(&g_ext2Lock);
        *error=Ext2AcquireObject(hold->mnt,created->inode,&node->backendObject,hold->inode,name);
        KRwLockReadUnlock(&g_ext2Lock);
        if(*error){node->ops->close(node);kfree(node);return nullptr;}
    }
    return node;
}
static int Ext2ObjectMkdir(VfsObject* parent,const char* name,uint16_t mode)
{
    if(int error=Ext2ObjectParentLeaf(parent,name))return error;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    return Ext2FsMkdirAt(hold->mnt,0,name,mode,hold->inode,0);
}
static int Ext2ObjectRemove(VfsObject* parent,const char* name,bool directory)
{
    if(int error=Ext2ObjectParentLeaf(parent,name))return error;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    return Ext2FsRemoveAt(hold->mnt,0,name,directory,hold->inode);
}
static int Ext2ObjectRename(VfsObject* oldParent,const char* oldName,VfsObject* newParent,const char* newName)
{
    if(!newParent || oldParent->ops!=newParent->ops)return -18;
    if(int error=Ext2ObjectParentLeaf(oldParent,oldName))return error;
    if(int error=Ext2ObjectParentLeaf(newParent,newName))return error;
    auto* oldHold=static_cast<Ext2OpenInode*>(oldParent->priv);
    auto* newHold=static_cast<Ext2OpenInode*>(newParent->priv);
    if(oldHold->mnt!=newHold->mnt)return -18;
    return Ext2FsRenameAt(oldHold->mnt,0,oldName,newName,oldHold->inode,newHold->inode);
}
static int Ext2ObjectSymlink(VfsObject* parent,const char* target,const char* name)
{
    if(!target)return -22;
    if(int error=Ext2ObjectParentLeaf(parent,name))return error;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    return Ext2FsSymlinkAt(hold->mnt,0,target,name,hold->inode);
}
static int Ext2ObjectLink(VfsObject* parent,VfsObject* source,const char* name)
{
    if(!source || source->ops!=parent->ops)return -18;
    if(int error=Ext2ObjectLeaf(name))return error;
    auto* directory=static_cast<Ext2OpenInode*>(parent->priv);
    auto* file=static_cast<Ext2OpenInode*>(source->priv);
    auto* mnt=directory->mnt;if(mnt!=file->mnt)return -18;
    KRwLockWriteLock(&g_ext2Lock);
    if (int error = Ext2PrepareMutation(mnt)) {
        KRwLockWriteUnlock(&g_ext2Lock);
        return error;
    }
    auto finish = [&](int result) {
        result = Ext2FinishMutation(mnt, result);
        KRwLockWriteUnlock(&g_ext2Lock);
        return result;
    };
    if(int error=Ext2DrainOrphans(mnt))return finish(error);
    Ext2Inode parentData{},data{};
    if(!Ext2ReadInode(mnt,directory->inode,&parentData) ||
       !Ext2ReadInode(mnt,file->inode,&data))return finish(-5);
    if(int error=Ext2CheckParentMutation(mnt,parentData))return finish(error);
    const uint16_t type=data.i_mode&EXT2_S_IFMT;
    if(type==EXT2_S_IFDIR)return finish(-1);
    if(!data.i_links_count)return finish(-2);
    if(data.i_flags&(0x10|0x20))return finish(-1); // immutable / append-only
    if(data.i_links_count>=32000)return finish(-31);
    // Linux's protected-hardlink policy: ownership/capability, or an ordinary
    // non-set-ID regular file for which the caller has both read and write.
    Process* actor=ProcessCurrent();
    if(!mnt->skipPermChecks &&
       !ProcessCapable(actor,nullptr,CapFowner) &&
       ProcessReadIds(actor,false).effective!=Ext2Uid(data)) {
        if(type!=EXT2_S_IFREG || (data.i_mode&04000) ||
           ((data.i_mode&02000) && (data.i_mode&0010)) ||
           (ProcessFilePermissions(actor,Ext2Uid(data),Ext2Gid(data),data.i_mode)&6)!=6)
            return finish(-1);
    }
    int lookupError=0;
    if(Ext2DirLookup(mnt,directory->inode,&parentData,name,&lookupError))return finish(-17);
    if(lookupError && lookupError!=-2)return finish(lookupError);
    uint8_t entryType=0;
    switch(type) {
        case EXT2_S_IFREG:entryType=1;break;
        case 0020000:entryType=3;break;
        case 0060000:entryType=4;break;
        case EXT2_S_IFIFO:entryType=5;break;
        case EXT2_S_IFSOCK:entryType=6;break;
        case EXT2_S_IFLNK:entryType=7;break;
        default:return finish(-1);
    }
    const Ext2Inode original=data;
    ++data.i_links_count;data.i_ctime=Ext2Now();
    // Persist the extra reference before exposing a name. On an I/O failure,
    // an overcount is preferable to freeing an inode still named on disk.
    if(!Ext2WriteInode(mnt,file->inode,&data))return finish(-5);
    bool attempted=false;
    if(!Ext2DirAdd(mnt,directory->inode,&parentData,file->inode,name,entryType,nullptr,&attempted)) {
        if(!attempted) {
            // Only pre-publication failures may undo the count. An attempted
            // directory write can publish bytes even when the device reports
            // a short/error result: keep the conservative count in that case.
            if(!Ext2WriteInode(mnt,file->inode,&original))
                Ext2WriteInode(mnt,file->inode,&original);
        }
        return finish(-5);
    }
    return finish(0);
}
static Vnode* Ext2ObjectSocket(VfsObject* parent,const char* name,uint16_t mode,int* error)
{
    int localError=0;if(!error)error=&localError;*error=Ext2ObjectParentLeaf(parent,name);
    if(*error)return nullptr;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    return Ext2FsCreateSocketAt(hold->mnt,0,name,mode,error,hold->inode,0);
}static Vnode* Ext2ObjectFifo(VfsObject* parent,const char* name,uint16_t mode,int* error)
{
    int localError=0;if(!error)error=&localError;*error=Ext2ObjectParentLeaf(parent,name);
    if(*error)return nullptr;
    auto* hold=static_cast<Ext2OpenInode*>(parent->priv);
    return Ext2FsCreateSocketAt(hold->mnt,0,name,mode,error,hold->inode,0,EXT2_S_IFIFO);
}
static int Ext2ObjectTimes(VfsObject* object,const VnodeTime* times)
{
    if(!times)return -22;
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    KRwLockWriteLock(&g_ext2Lock);int error=Ext2SetInodeTimes(hold->mnt,hold->inode,times);
    KRwLockWriteUnlock(&g_ext2Lock);return error;
}
static int Ext2ObjectChmod(VfsObject* object,uint16_t mode)
{
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    KRwLockWriteLock(&g_ext2Lock);int error=Ext2SetInodeMode(hold->mnt,hold->inode,mode);
    KRwLockWriteUnlock(&g_ext2Lock);return error;
}
static int Ext2ObjectChown(VfsObject* object,uint32_t uid,uint32_t gid)
{
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    KRwLockWriteLock(&g_ext2Lock);int error=Ext2SetInodeOwner(hold->mnt,hold->inode,uid,gid);
    KRwLockWriteUnlock(&g_ext2Lock);return error;
}
static int Ext2ObjectDirectoryPath(VfsObject* object,char* out,uint32_t capacity)
{
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    Ext2DirPriv directory{};directory.mnt=hold->mnt;directory.inode=hold->inode;
    Vnode vnode{};vnode.priv=&directory;return Ext2DirectoryPath(&vnode,out,capacity);
}

static int Ext2ObjectPath(VfsObject* object,char* out,uint32_t capacity)
{
    if(!out || capacity<2)return -36;
    out[0]=0;
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    auto* buffer=static_cast<uint8_t*>(kmalloc(hold->mnt->blockSize));
    if(!buffer)return -12;
    KRwLockReadLock(&g_ext2Lock);
    auto finish=[&](int error){KRwLockReadUnlock(&g_ext2Lock);kfree(buffer);return error;};
    Ext2Inode data;
    if(!Ext2ReadInode(hold->mnt,hold->inode,&data))return finish(-5);
    if((data.i_mode&EXT2_S_IFMT)==EXT2_S_IFDIR)
        return finish(Ext2DirectoryPathLocked(hold->mnt,hold->inode,out,capacity,buffer));
    auto* entry=reinterpret_cast<Ext2RetainedObject*>(object)->entry;
    // Inode-only legacy conversions cannot choose between hard-link aliases.
    if(!entry)return finish(-95);
    if(entry->invalid)return finish(-5);
    if(!entry->detached) {
        Ext2Inode parent;
        if(!Ext2ReadInode(hold->mnt,entry->parent->inode,&parent))return finish(-5);
        if((parent.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR || !parent.i_links_count)return finish(-2);
        int error=0;
        if(Ext2DirLookup(hold->mnt,entry->parent->inode,&parent,entry->name,&error)!=hold->inode)
            return finish(error?error:-2);
    }
    // The namespace read lock covers parent reconstruction and leaf appending.
    // A deleted ancestor is deliberately unreportable rather than guessed.
    int error=Ext2DirectoryPathLocked(hold->mnt,entry->parent->inode,out,capacity,buffer);
    if(error)return finish(error);
    uint32_t length=strlen(out),leaf=strlen(entry->name);
    bool slash=length>1;
    constexpr char deleted[]=" (deleted)";
    uint32_t suffix=entry->detached?sizeof(deleted)-1:0;
    if(uint64_t(length)+slash+leaf+suffix>=capacity)return finish(-36);
    if(slash)out[length++]='/';
    for(uint32_t i=0;i<leaf;++i)out[length++]=entry->name[i];
    if(suffix)for(uint32_t i=0;i<suffix;++i)out[length++]=deleted[i];
    out[length]=0;return finish(0);
}

static int Ext2ObjectEntryParent(VfsObject* object,VfsObject** out,char* leaf,uint32_t capacity)
{
    if(!out || !leaf || !capacity)return -22;
    *out=nullptr;leaf[0]=0;
    auto* hold=static_cast<Ext2OpenInode*>(object->priv);
    KRwLockReadLock(&g_ext2Lock);
    auto finish=[&](int error){KRwLockReadUnlock(&g_ext2Lock);return error;};
    auto* entry=reinterpret_cast<Ext2RetainedObject*>(object)->entry;
    if(!entry)return finish(-95);
    if(entry->invalid)return finish(-5);
    if(entry->detached)return finish(-2);
    Ext2Inode parent;
    if(!Ext2ReadInode(hold->mnt,entry->parent->inode,&parent))return finish(-5);
    if((parent.i_mode&EXT2_S_IFMT)!=EXT2_S_IFDIR || !parent.i_links_count)return finish(-2);
    int error=0;
    if(Ext2DirLookup(hold->mnt,entry->parent->inode,&parent,entry->name,&error)!=hold->inode)
        return finish(error?error:-2);
    auto length=strlen(entry->name);
    if(length>=capacity)return finish(-36);
    error=Ext2AcquireObject(hold->mnt,entry->parent->inode,out);
    if(!error)memcpy(leaf,entry->name,length+1);
    return finish(error);
}

static const VfsObjectOps g_ext2ObjectOps={
    Ext2DestroyObject,Ext2ObjectStat,Ext2ObjectAccess,Ext2ObjectChild,
    Ext2ObjectParent,Ext2ObjectReadlink,Ext2ObjectOpen,
    Ext2ObjectCreate,Ext2ObjectMkdir,Ext2ObjectRemove,Ext2ObjectRename,
    Ext2ObjectSymlink,Ext2ObjectSocket,Ext2ObjectTimes,Ext2ObjectChmod,
    Ext2ObjectChown,Ext2ObjectDirectoryPath,nullptr,Ext2ObjectPath,Ext2ObjectFifo,Ext2ObjectEntryParent,Ext2ObjectLink,
};
static const VfsObjectOps* Ext2ObjectOperations(){return &g_ext2ObjectOps;}

static int Ext2RootObject(void* privateMount,uint8_t,VfsObject** out)
{
    if(!out)return -22;
    *out=nullptr;
    if(!privateMount)return -22;
    KRwLockReadLock(&g_ext2Lock);
    int error=Ext2AcquireObject(static_cast<Ext2Mount*>(privateMount),EXT2_ROOT_INO,out);
    KRwLockReadUnlock(&g_ext2Lock);return error;
}
static int Ext2ObjectFromVnode(Vnode* vnode,VfsObject** out)
{
    if(!out)return -22;
    *out=nullptr;
    if(vnode && vnode->backendObject && vnode->backendObject->ops==Ext2ObjectOperations()) {
        VfsObjectRetain(vnode->backendObject);*out=vnode->backendObject;return 0;
    }
    Ext2OpenInode* hold=nullptr;
    if(vnode && vnode->ops==&g_ext2DirOps)hold=static_cast<Ext2DirPriv*>(vnode->priv)->hold;
    else if(vnode && (vnode->ops==&g_ext2FileOps || vnode->ops==&g_ext2SocketOps))
        hold=static_cast<Ext2FilePriv*>(vnode->priv)->hold;
    if(!hold)return -9;
    KRwLockReadLock(&g_ext2Lock);
    int error=Ext2AcquireObject(hold->mnt,hold->inode,out);
    KRwLockReadUnlock(&g_ext2Lock);return error;
}

static const VfsFsOps g_ext2FsOps = {
    .mount      = Ext2FsMount,
    .unmount    = Ext2FsUnmount,
    .open       = Ext2FsOpen,
    .stat_path  = Ext2FsStatPath,
    .lstat_path = Ext2FsLstatPath,
    .unlink     = Ext2FsUnlink,
    .mkdir      = Ext2FsMkdir,
    .rename     = Ext2FsRename,
    .symlink    = Ext2FsSymlink,
    .readlink   = Ext2FsReadlink,
    .sync       = Ext2FsSync,
    .set_times  = Ext2FsSetTimes,
    .open_mode  = Ext2FsOpenMode,
    .chmod      = Ext2FsChmod,
    .remove_path = Ext2FsRemovePath,
    .can_unmount = Ext2FsCanUnmount,
    .chown      = Ext2FsChown,
    .open_mode_checked = Ext2FsOpenModeChecked,
    .check_access = Ext2CheckAccess,
    .check_access_real = Ext2CheckRealAccess,
    .create_socket = Ext2FsCreateSocket,
    .root_object = Ext2RootObject,
    .vnode_object = Ext2ObjectFromVnode,
    .write_fenced = Ext2WriteFenced,
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void Ext2ConfigureAutoSync() {
#ifndef BROOK_HOST_TEST
    const auto reclaimable = BootFeatureOverride("ext2-reclaimable");
    g_ext2Reclaimable = features::Matches(reclaimable, "on");
    if (reclaimable.data) {
        BootFeatureApplied("ext2-reclaimable");
        SerialPrintf("features: ext2-reclaimable=%s\n", g_ext2Reclaimable ? "on" : "off");
    }
    char option[8]{};
    const uint32_t length=FwCfgReadFile("opt/ext2-auto-sync-ops",option,sizeof(option));
    g_ext2AutoSyncOps=Ext2ParseAutoSyncOps(option,length);
    // Write-behind: QEMU fw_cfg, or on hardware the initrd's /etc markers (builder
    // --ext2-writeback-mib; 0 or unset = off). --ext2-stream-io selects readahead and cache
    // retention only. 27 Nov: without the queue the RTX desktop's BROOK_SYSTEM wrote every
    // block synchronously (Steam validation: 2,500 writes/s of ~1.8 KB).
    auto option_from=[&](const char* fwcfg,const char* etc)->uint32_t {
        uint32_t n=FwCfgReadFile(fwcfg,option,sizeof(option));
        if(n)return n;
        if(auto* f=VfsOpen(etc,VFS_O_STREAM)) {
            uint64_t offset=0;const int r=VfsRead(f,option,sizeof(option),&offset);VfsRelease(f);
            return r>0?static_cast<uint32_t>(r):0;
        }
        return 0;
    };
    const auto override = BootFeatureOverride("ext2-writeback-mib");
    if (override.data) {
        g_ext2WritebackMiB = Ext2ParseBounded(override.data, override.size, 0, 16, 0);
        SerialPrintf("features: ext2-writeback-mib=%u\n", g_ext2WritebackMiB);
    } else {
        const auto size = option_from("opt/ext2-writeback-mib", "/etc/ext2-writeback-mib");
        g_ext2WritebackMiB = Ext2ParseBounded(option, size, 0, 16, 0);
    }
    const auto stacked = BootFeatureOverride("ext2-crypt-auto-sync-ops");
    if (stacked.data) {
        g_ext2StackedAutoSyncOps = Ext2ParseBounded(stacked.data, stacked.size, 1, 65536, EXT2_STACKED_AUTO_SYNC_DEFAULT);
        BootFeatureApplied("ext2-crypt-auto-sync-ops");
    } else {
        const auto size = option_from("opt/ext2-crypt-auto-sync-ops", "/etc/ext2-crypt-auto-sync-ops");
        g_ext2StackedAutoSyncOps = Ext2ParseBounded(option, size, 1, 65536, EXT2_STACKED_AUTO_SYNC_DEFAULT);
    }
    SerialPrintf("ext2: stacked (cryptvol) mounts sync every %u operations; O_APPEND writes sync per call\n",
                 g_ext2StackedAutoSyncOps);
    const auto stream=FwCfgReadFile("opt/ext2-sequential-reads",option,sizeof(option));
    g_ext2SequentialReads=Ext2ParseBounded(option,stream,0,2,2);
    const auto age=option_from("opt/ext2-writeback-ms","/etc/ext2-writeback-ms");
    g_ext2WritebackMs=Ext2ParseBounded(option,age,250,10000,1000);
    if(g_ext2WritebackMiB)SerialPrintf("ext2: write-behind %u MiB, age %u ms\n",g_ext2WritebackMiB,g_ext2WritebackMs);
    SerialPrintf("ext2: automatic sync every %u allocation/free operations\n",g_ext2AutoSyncOps);
#endif
}

// Caller holds the ext2 write lock. The safety pass is independent of the
// optional write-behind queue and only flushes mounts with pending work.
static int Ext2BackgroundMaybeSync(Ext2Mount* mnt,uint64_t now,bool safetyPass) {
    if(!mnt || Ext2DeviceWriteFenced(mnt))return 0;
    const bool queued=mnt->writeback.count || mnt->writeback.retry;
    const uint64_t age=now>=mnt->writeback.oldestNs?now-mnt->writeback.oldestNs:0;
    const bool queueDue=queued && age>=static_cast<uint64_t>(g_ext2WritebackMs)*1000000;
    if(!queueDue && !(safetyPass && (queued || mnt->pendingMetaOps || mnt->backingDirty || mnt->barrierFailed)))return 0;
    const int error=Ext2Sync(mnt,Ext2SyncReason::Background);
    if(error)mnt->deferredSyncError=error;
    return error;
}

// The filesystem writer excludes cache readers and mount teardown. Each
// slot is dispensable: pending writes are separately owned by writeback.
static uint32_t Ext2ReclaimBlockCache(Ext2Mount* mount, uint32_t limit) {
    if (!mount || !mount->blockCacheData) return 0;
    const uint32_t scanLimit = mount->blockCacheSlots < 8192 ? mount->blockCacheSlots : 8192;
    uint32_t released = 0;
    for (uint32_t i=0; i<scanLimit && released<limit; ++i) {
        const uint32_t slot=mount->blockCacheReclaimCursor++ & (mount->blockCacheSlots-1);
        auto* data=mount->blockCacheData[slot];
        if (!data) continue;
        mount->blockCacheData[slot]=nullptr;
        mount->blockCacheBlockNum[slot]=0;
        if (mount->blockSize<=4096)
            PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(data))));
        else kfree(data);
        ++released;
    }
    return released;
}

void Ext2TryReclaimBlockCache(uint32_t limit) {
    if (!g_ext2Reclaimable || !limit || !g_ext2LockInit || !KRwLockTryWriteLock(&g_ext2Lock)) return;
    for (auto* mount : g_ext2Mounts) {
        limit -= Ext2ReclaimBlockCache(mount, limit);
        if (!limit) break;
    }
    KRwLockWriteUnlock(&g_ext2Lock);
}

#ifndef BROOK_HOST_TEST
static bool g_ext2WritebackEnabled=false;
static bool g_ext2WritebackStarted=false;

static void Ext2WritebackWorker(void*) {
    uint64_t lastSafety=ApicTickCount();
    for(;;) {
        SchedulerSleepMs(250);
        KRwLockWriteLock(&g_ext2Lock);
        if(g_ext2WritebackEnabled) {
            const uint64_t now=RtcNowNs();
            const uint64_t tick=ApicTickCount();
            const bool safety=tick<lastSafety || tick-lastSafety>=5000;
            if(safety)lastSafety=tick;
            for(uint32_t i=0;i<EXT2_MAX_MOUNTS;++i) {
                (void)Ext2BackgroundMaybeSync(g_ext2Mounts[i],now,safety);
                auto* mount = g_ext2Mounts[i];
                if (mount && (g_ext2Reclaimable || mount->blockCacheSlots != Ext2Mount::BLOCK_CACHE_SLOTS)
                    && PmmGetFreePageCount()<128*1024*1024/4096)
                    Ext2ReclaimBlockCache(mount, 8192);
            }
        }
        KRwLockWriteUnlock(&g_ext2Lock);
    }
}
bool Ext2BootWritebackAdmitted() {
    if (!g_ext2WritebackMiB) return true;
    KRwLockReadLock(&g_ext2Lock);
    bool admitted = g_ext2WritebackEnabled;
    bool mounted = false;
    for (const auto* mount : g_ext2Mounts) {
        if (!mount) continue;
        mounted = true;
        if (mount->writeback.byteCapacity != g_ext2WritebackMiB * 1024 * 1024) admitted = false;
    }
    KRwLockReadUnlock(&g_ext2Lock);
    return admitted && mounted;
}

void Ext2StartWriteback() {
    if(g_ext2WritebackStarted)return;
    auto* worker=KernelThreadCreate("ext2-writeback",Ext2WritebackWorker,nullptr,3);
    if(!worker) {
        KRwLockWriteLock(&g_ext2Lock);g_ext2QueueAvailable=false;
        g_ext2SynchronousFallback=true;g_ext2AutoSyncOps=1;
        for(uint32_t i=0;i<EXT2_MAX_MOUNTS;++i)if(auto* mnt=g_ext2Mounts[i]) {
            mnt->syncProbe.autoOps=1;
            const int error=Ext2Sync(mnt);if(error)mnt->deferredSyncError=error;
        }
        KRwLockWriteUnlock(&g_ext2Lock);
        SerialPuts("ext2: writeback worker unavailable; using synchronous writes\n");return;
    }
    g_ext2WritebackEnabled=g_ext2WritebackStarted=true;SchedulerAddProcess(worker);
}
void Ext2StopWriteback() {
    KRwLockWriteLock(&g_ext2Lock);g_ext2WritebackEnabled=false;KRwLockWriteUnlock(&g_ext2Lock);
}
#endif

void Ext2VfsRegister()
{
    EnsureLock();

    VfsRegisterFs("ext2", &g_ext2FsOps);
}

#if defined(BROOK_GENERIC_INSTALL)
bool Ext2OpenUnpublishedCheckedBacking(uint8_t drive, Device* data, void** instance)
{
    if (!instance || !data || drive >= EXT2_MAX_MOUNTS || Ext2BoundDevice(drive) != data) return false;
    return Ext2OpenBacking(drive, instance, false);
}

void Ext2PublishCheckedBacking(uint8_t drive, void* instance)
{
    auto* mount = static_cast<Ext2Mount*>(instance);
    KRwLockWriteLock(&g_ext2Lock);
    if (!mount || !mount->unpublished || drive >= EXT2_MAX_MOUNTS || g_ext2Mounts[drive])
        __builtin_trap();
    mount->unpublished = false;
    g_ext2Mounts[drive] = mount;
    KRwLockWriteUnlock(&g_ext2Lock);
}

void Ext2DiscardUnpublishedCheckedBacking(void* instance)
{
    auto* mount = static_cast<Ext2Mount*>(instance);
    if (!mount) return;
    if (!mount->unpublished || mount->backingDirty || mount->bgdtDirty) __builtin_trap();
    Ext2FreeBacking(mount);
}
#endif

void Ext2SetDriveNoAtime(uint8_t pdrv, bool noAtime)
{
    if (pdrv < EXT2_MAX_MOUNTS) __atomic_store_n(&g_ext2NoAtime[pdrv], noAtime, __ATOMIC_RELEASE);
}

void Ext2SetSkipPermChecks(uint8_t pdrv, bool skip)
{
    if (pdrv >= EXT2_MAX_MOUNTS || !g_ext2Mounts[pdrv]) return;
    g_ext2Mounts[pdrv]->skipPermChecks = skip;
}
#if defined(BROOK_SSD_AUTO_RECOVERY)
bool Ext2MountGuardProfile(MountNamespace* ns,const VfsPath& target,Device* device,uint8_t& drive)
{
    for(uint8_t slot=1;slot<EXT2_MAX_MOUNTS;++slot) {
        if(!Ext2DriveAvailable(slot) || !Ext2BindDevice(slot,device))continue;
        void* instance=nullptr;
        if(!Ext2FsMount(slot,&instance))return false;
        if(VfsMountNamespaceMountGuardProfile(ns,target,&g_ext2FsOps,instance,slot)) {
            Ext2FsUnmount(instance);
            return false;
        }
        drive=slot;
        return true;
    }
    return false;
}
#endif

bool Ext2DriveAvailable(uint8_t pdrv)
{
    return pdrv<EXT2_MAX_MOUNTS && !__atomic_load_n(&g_ext2Devices[pdrv],__ATOMIC_ACQUIRE);
}

} // namespace brook

// Diagnostic: dump ext2 rwlock state (called from scheduler thread dump)
extern "C" void Ext2DumpLockState()
{
    brook::SerialPrintf("  ext2Lock: readers=%d writerActive=%u writersWaiting=%u "
                        "readWaitHead=%p writeWaitHead=%p\n",
                        brook::g_ext2Lock.readerCount,
                        brook::g_ext2Lock.writerActive,
                        brook::g_ext2Lock.writersWaiting,
                        brook::g_ext2Lock.readWaitHead,
                        brook::g_ext2Lock.writeWaitHead);
}

// Boot-only binding. A drive slot cannot be redirected underneath retained
// mounts, vnodes or page-cache identities. Repeating the same binding is safe.
extern "C" bool Ext2BindDevice(uint8_t pdrv, brook::Device* dev)
{
    if (pdrv >= brook::EXT2_MAX_MOUNTS || !dev) return false;
    brook::Device* empty=nullptr;
    if(!__atomic_compare_exchange_n(&brook::g_ext2Devices[pdrv],&empty,dev,false,
                                    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return empty==dev;
    brook::SerialPrintf("ext2: drive %u → '%s'\n", pdrv, dev->name);
    return true;
}

extern "C" brook::Device* Ext2BoundDevice(uint8_t pdrv)
{
    return pdrv < brook::EXT2_MAX_MOUNTS ?
        __atomic_load_n(&brook::g_ext2Devices[pdrv], __ATOMIC_ACQUIRE) : nullptr;
}
