#include "../../shared/update/stick_set.h"
#include "../../shared/update/rtx_loader_promotion.h"
#include "../../shared/update/boot_catalog_desktop_policy.h"
#include "../../shared/update/boot_catalog_approval.h"
#include "path_buffer.h"
#include "fatfs_vfs.h"
#include "boot_modules.h"
#include "../../shared/update/feature_flag_boot.h"
#include "../../shared/update/feature_flag_journal_io.h"
#include "../../shared/update/feature_flag_history.h"
#include "panic_journal.h"
#include "tpm_shutdown_log.h"
#include "guarded_feature_journal.h"
#if defined(BROOK_SSD_GUARD_CHECK)
#include "guard_fat_profile.h"
#endif
#if defined(BROOK_SSD_GUARD_TRANSACTION)
#include "../../shared/update/recovery_guard_transaction.h"
#endif
#include "vfs.h"
#include "vfs_object.h"
#include "vfs_path.h"
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
#include "mount_namespace.h"
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_SSD_GUARDED_DESKTOP)
#include "ac_shutdown_record.h"
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY)
#include "guard_checker_runner.h"
#include "../../shared/update/guard_slot_health.h"
#endif
#include "fatfs_object.h"
#include "../../shared/brook_system_esp.h"
#include "process.h"
#include "fatfs_glue.h"
#include "device_storage_policy.h"
#include "ahci_system_volume.h"
#include "memory/heap.h"
#include "serial.h"
#include "memory/virtual_memory.h"
#include "sync/kmutex.h"
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
#include <cstring>
#else
#include "string.h"
#endif

// Forward-declare SchedulerYield — weak so test builds link without the scheduler.
namespace brook { __attribute__((weak)) void SchedulerYield(); }

extern "C" {
#include "ff.h"
}

namespace brook {

// FatFS is NOT thread-safe — all FatFS calls are serialised by this lock.
static KMutex g_fatLock;
static bool   g_fatLockInit = false;
static const char* g_writePath = nullptr;

const char* FatFsCurrentWritePath() { return g_writePath; }

template<typename Operation>
static FRESULT FatCallWithPath(const char* path, Operation operation)
{
    // All callers hold g_fatLock through the synchronous FatFS call.
    const char* previous = g_writePath;
    g_writePath = path;
    const FRESULT result = operation();
    g_writePath = previous;
    return result;
}
static constexpr uint32_t FAT_IMAGE_MAP_ENTRIES=16384;

// Linux/musl errno values used to report FatFS failures honestly. The kernel
// has no shared errno header (syscall.cpp defines its own), so the handful we
// need are defined locally here too. Historically the VFS ops returned a bare
// -1 on any FatFS error; on the Linux syscall ABI musl turns that into
// errno = 1 = EPERM ("Operation not permitted"), which is misleading — a
// transient disk read failure during shared-library loading then surfaces as a
// bogus permission error. Mapping FRESULT to a real errno keeps the failure
// honest and diagnosable.
static constexpr int FVFS_EIO    = 5;
static constexpr int FVFS_ENOENT = 2;
static constexpr int FVFS_EACCES = 13;
static constexpr int FVFS_EROFS  = 30;
static constexpr int FVFS_EINVAL = 22;
static constexpr int FVFS_EMFILE = 24;

// Map a (non-OK) FatFS result to a negative errno. FR_OK must not be passed.
static int FrToErrno(FRESULT res)
{
    switch (res) {
        case FR_NO_FILE:
        case FR_NO_PATH:            return -FVFS_ENOENT;
        case FR_DENIED:
        case FR_EXIST:
        case FR_LOCKED:             return -FVFS_EACCES;
        case FR_WRITE_PROTECTED:    return -FVFS_EROFS;
        case FR_INVALID_NAME:
        case FR_INVALID_OBJECT:
        case FR_INVALID_DRIVE:
        case FR_INVALID_PARAMETER:  return -FVFS_EINVAL;
        case FR_TOO_MANY_OPEN_FILES:return -FVFS_EMFILE;
        // FR_DISK_ERR / FR_INT_ERR / FR_NOT_READY / FR_NO_FILESYSTEM /
        // FR_TIMEOUT and anything else are low-level I/O failures.
        default:                    return -FVFS_EIO;
    }
}

// Gate noisy "f_open failed" messages — off by default to avoid blocking
// serial on the ~100+ failed opens the dynamic linker generates per app.
static bool g_fatfsDebug = false;

struct FatOpenFile;
struct FatPathObject;
struct FatImageLease {
    Vnode* owner;
    uint64_t bytes, identity;
    int error;
    DWORD* linkMap;
    bool guard;
};
struct FatMediaPath {
    const char* components[3];
    bool readTest;
};
static constexpr FatMediaPath fatMediaPublicPaths[]={
    {{"APPS.BRK"},false},
    {{"UPDATES","A","APPS.BRK"},false},
    {{"UPDATES","B","APPS.BRK"},false},
    {{"BROOK.MNT"},false},
    {{"BROOK.CFG"},false},
    {{"READTEST.BIN"},true},
};
struct FatMediaPublicFile {
    uint64_t identity;
    uint64_t ancestors[2];
};
static constexpr const char* FeatureRootNames[] = {
    "FEATL0.CFG", "FEATL1.CFG", "FEATR0.CFG",
    "FEATR1.CFG", "FEATJ0.BIN", "FEATJ1.BIN", "FEATHIST.BIN", BROOK_BOOT_APPROVAL_FILE
};
static constexpr unsigned BootApprovalRootIndex = sizeof(FeatureRootNames) / sizeof(FeatureRootNames[0]) - 1;
struct FatFsMountData {
    FATFS fs;
    uint8_t pdrv;
    FatOpenFile* writableFiles;
    FatOpenFile* allFiles;
    FatPathObject* objects;
    int deferredCloseError;
    bool intrinsicReadOnly;
    bool bootUpdate;
    bool guardedApproval;
    uint64_t featureObjects[sizeof(FeatureRootNames) / sizeof(FeatureRootNames[0])];
    bool backgroundDirty;
    uint64_t bootKeyIdentity;
    uint64_t bootKeyDirectory;
    bool restrictMediaFiles;
    FatMediaPublicFile mediaPublic[sizeof(fatMediaPublicPaths)/sizeof(fatMediaPublicPaths[0])];
};
// Ordinary mounts only. Protected by g_fatLock through removal and sync;
// private recovery mounts retain their separate boot-time ownership rules.
static FatFsMountData* g_fatBackgroundMounts[FF_VOLUMES]{};
struct FatPrivateMount {
    FatFsMountData* mount;
    Vnode* nodes[2];
    FatImageLease* leases[2];
    bool inspected;
    bool inspectionSucceeded;
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_SSD_GUARDED_DESKTOP)
    FatImageLease* acShutdownLease;
    uint64_t acShutdownSectors[AcShutdownSlots];
    bool acShutdownReady;
    BootGuardSlot slotHealthKey;
    uint64_t slotStartSequence;
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY)
    bool slotHealthInspected;
    bool slotHealthReady;
    FatImageLease* slotHealthLease;
    uint64_t slotHealthSectors[GuardSlotCount];
    bool slotHealthThird;
    uint8_t slotHealthDisk[32];
#endif
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
    Vnode* journalNode;
    FatImageLease* journalLease;
    bool journalAttempted;
    bool journalReady;
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
    bool journalPublishAttempted;
    bool journalPublished;
#endif
#endif
#if defined(BROOK_SSD_GUARD_TRANSACTION)
    bool pendingAttempted;
#if defined(BROOK_SSD_AUTO_RECOVERY)
    bool repairAttempted;
#endif
#if defined(BROOK_SSD_GUARD_COMPLETION)
    bool pendingSucceeded;
    bool completionAttempted;
#endif
#endif
};

// FIL stays first so existing vnode/cache users can retain their FIL pointer.
// Writable records are linked under g_fatLock until close has succeeded.
struct FatOpenFile {
    FIL fil;
    FatFsMountData* mount;
    FatOpenFile* next;
    FatOpenFile* allNext;
    bool cacheLoading;
    bool cacheInvalidated;
    bool writable;
    bool closing;
    bool streaming;
    FatImageLease* imageLease;
    char writePath[256]; // Drive-relative, used only for failure diagnostics.
};

// Only live leases populate this table. Their retained vnode pins the FAT
// mount/drive, so directory and mount-wide flush failures can find all affected
// image owners without performing namespace lookup inside I/O.
static FatFsMountData* g_imageLeaseMounts[FF_VOLUMES]{};
static void PoisonFatDriveLocked(uint8_t drive,int error)
{
    if(error && drive<FF_VOLUMES && g_imageLeaseMounts[drive])
        for(auto* file=g_imageLeaseMounts[drive]->allFiles;file;file=file->allNext)
            if(file->imageLease && !file->imageLease->error)file->imageLease->error=error;
}
static int FlushFatDriveLocked(uint8_t drive)
{
    const int error=FatFsFlushDrive(drive);
    PoisonFatDriveLocked(drive,error);
    return error;
}

static void RemoveWritableFile(FatOpenFile* file)
{
    auto** link = &file->mount->writableFiles;
    while (*link && *link != file) link = &(*link)->next;
    if (*link) *link = file->next;
}

static void RemoveAllFile(FatOpenFile* file)
{
    auto** link = &file->mount->allFiles;
    while (*link && *link != file) link = &(*link)->allNext;
    if (*link) *link = file->allNext;
}

static bool SameFatFile(const FIL* a, const FIL* b)
{
    return a->obj.fs == b->obj.fs && a->dir_sect == b->dir_sect && a->dir_ptr == b->dir_ptr;
}

static FRESULT CheckedFatSync(FIL* fil, bool closing);
static int FatObjectPath(VfsObject* object, char* out, uint32_t capacity);
static bool FatBootArtifactDenied(const FatOpenFile* file);
static bool FatBootArtifact(const FatFsMountData* mount,uint64_t identity);
static bool FatBootArtifactDenied(const FatFsMountData* mount,uint64_t identity);
static uint64_t FatObjectIdentity(const FF_OBJECT& object);
static bool FatDirectoryIdentity(const DIR* dir,VnodeStat* st);
static void FatRevokeMediaPublicWriteLocked(FatOpenFile* file);

// Flush private sector windows before another FIL mutates the same allocation.
static int PrepareFatMutation(FatOpenFile* file, bool flushSelf = true)
{
    if (FatBootArtifactDenied(file)) return -FVFS_EACCES;
    if (file->mount->intrinsicReadOnly) return -30;
    if (file->imageLease) return -16;
    for (auto* other = file->mount->allFiles; other; other = other->allNext) {
        if (!SameFatFile(&file->fil, &other->fil)) continue;
        if (other->cacheLoading) return -16;
        if (other->writable && (flushSelf || other != file)) {
            FRESULT r = CheckedFatSync(&other->fil, false);
            if (r != FR_OK) return FrToErrno(r);
        }
    }
    FatRevokeMediaPublicWriteLocked(file);
    return 0;
}

static void PublishFatMutation(FatOpenFile* file)
{
    for (auto* other = file->mount->allFiles; other; other = other->allNext) {
        if (!SameFatFile(&file->fil, &other->fil)) continue;
        other->cacheInvalidated = true;
        if (other == file) continue;
        other->fil.obj.objsize = file->fil.obj.objsize;
        other->fil.obj.sclust = file->fil.obj.sclust;
        // Caller flushed all sector windows. Force next operation to seek and
        // reload; logical OFD offsets belong to FdEntry, not this FIL cursor.
        other->fil.fptr = 0;
        other->fil.clust = 0;
        other->fil.sect = 0;
    }
}

static void EnsureLock()
{
    if (!g_fatLockInit) { KMutexInit(&g_fatLock); g_fatLockInit = true; }
}

// ---- String helpers (local to this TU) ----

static bool StrEqLocal(const char* a, const char* b)
{
    while (*a && *b) { if (*a != *b) return false; ++a; ++b; }
    return *a == *b;
}

static void StrCopyLocal(char* dst, const char* src, uint32_t maxLen)
{
    uint32_t i = 0;
    while (i + 1 < maxLen && src[i]) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}

static void FatDiagnosticPath(VfsObject* object, const char* leaf, char* path, uint32_t capacity)
{
    if (FatObjectPath(object, path, capacity)) path[0] = 0;
    if (!leaf) return;
    uint32_t used = strlen(path);
    if (used && path[used - 1] != '/' && used + 1 < capacity) path[used++] = '/';
    StrCopyLocal(path + used, leaf, capacity - used);
}

// Build FatFS path: "N:rest" where N = pdrv.
static bool BuildFatPath(char* out, uint32_t maxLen,
                         uint8_t pdrv, const char* relPath)
{
    if (maxLen < 4 || PathLength(relPath)>=PathMax || strlen(relPath)+3>maxLen) return false;
    out[0] = static_cast<char>('0' + pdrv);
    out[1] = ':';
    uint32_t i = 2;
    if (!relPath[0] || (relPath[0] == '/' && !relPath[1])) {
        out[i++] = '/';
        out[i] = '\0';
    } else {
        const char* p = relPath;
        while (*p && i + 1 < maxLen) out[i++] = *p++;
        out[i] = '\0';
    }
    return true;
}

// ---- File cache (for large read-only files) ----

struct CachedFile {
    FIL*     fil;
    uint8_t* data;
    uint64_t size;
    int32_t  refCount;
    volatile bool loading;
    char     path[64];
};

static constexpr uint32_t FILE_CACHE_MAX = 16;
static CachedFile* g_fileCache[FILE_CACHE_MAX] = {};

static CachedFile* FileCacheLookup(const char* fatPath)
{
    for (uint32_t i = 0; i < FILE_CACHE_MAX; ++i) {
        if (g_fileCache[i] && StrEqLocal(g_fileCache[i]->path, fatPath))
            return g_fileCache[i];
    }
    return nullptr;
}

static bool FileCacheInsert(CachedFile* cf)
{
    for (uint32_t i = 0; i < FILE_CACHE_MAX; ++i) {
        if (!g_fileCache[i]) { g_fileCache[i] = cf; return true; }
    }
    return false;
}

static void FileCacheRemove(CachedFile* cf)
{
    for (uint32_t i = 0; i < FILE_CACHE_MAX; ++i) {
        if (g_fileCache[i] == cf) { g_fileCache[i] = nullptr; return; }
    }
}

// Preload file into memory (caller must NOT hold g_fatLock).
static CachedFile* CacheFileUnlocked(FIL* fil, const char* fatPath)
{
    uint64_t size = f_size(fil);
    auto* cf = static_cast<CachedFile*>(kmalloc(sizeof(CachedFile)));
    if (!cf) return nullptr;

    cf->fil      = fil;
    cf->size     = size;
    cf->refCount = 1;
    cf->loading  = false;
    uint32_t pi = 0;
    for (; fatPath[pi] && pi < sizeof(cf->path) - 1; ++pi) cf->path[pi] = fatPath[pi];
    cf->path[pi] = '\0';

    uint64_t numPages = (size + 4095) / 4096;
    cf->data = static_cast<uint8_t*>(
        reinterpret_cast<void*>(VmmAllocPagesAccounted(numPages, VMM_WRITABLE, MemTag::KernelData, KernelPid, PmmOwner::FileCache).raw()));
    if (!cf->data) {
        SerialPrintf("FATFS_VFS: cache alloc failed (%lu pages)\n", (unsigned long)numPages);
        kfree(cf);
        return nullptr;
    }

    {
        KMutexLock(&g_fatLock);
        f_lseek(fil, 0);
        KMutexUnlock(&g_fatLock);
    }
    uint64_t remaining = size;
    uint64_t off = 0;
    while (remaining > 0) {
        UINT chunk = (remaining > 65536) ? 65536 : static_cast<UINT>(remaining);
        UINT br = 0;
        KMutexLock(&g_fatLock);
        FRESULT res = f_read(fil, cf->data + off, chunk, &br);
        KMutexUnlock(&g_fatLock);
        if (res != FR_OK || br == 0) {
            VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(cf->data)), numPages);
            kfree(cf);
            return nullptr;
        }
        off += br;
        remaining -= br;
    }
    DbgPrintf("FATFS_VFS: cached file (%lu bytes)\n", (unsigned long)size);
    return cf;
}

// ---- Vnode operations ----

static int FatFileOpen(Vnode* vn, int flags) { (void)vn; (void)flags; return 0; }

static int FatFileRead(Vnode* vn, void* buf, uint64_t len, uint64_t* offset)
{
    FIL* fil = static_cast<FIL*>(vn->priv);
    KMutexLock(&g_fatLock);
    const auto* file = reinterpret_cast<FatOpenFile*>(fil);
    if (FatBootArtifactDenied(file)) { KMutexUnlock(&g_fatLock); return -FVFS_EACCES; }
    if (file->imageLease) { KMutexUnlock(&g_fatLock); return -16; }
    if (*offset >= f_size(fil)) { KMutexUnlock(&g_fatLock); return 0; }
    if (f_tell(fil) != *offset) {
        FRESULT sres = f_lseek(fil, static_cast<FSIZE_t>(*offset));
        if (sres != FR_OK) {
            KMutexUnlock(&g_fatLock);
            return FrToErrno(sres);
        }
    }
    UINT br = 0;
    FRESULT res = f_read(fil, buf, static_cast<UINT>(len), &br);
    if (res != FR_OK) { KMutexUnlock(&g_fatLock); return FrToErrno(res); }
    *offset += br;
    KMutexUnlock(&g_fatLock);
    return static_cast<int>(br);
}

static constexpr uint64_t FatMaxFileSize = 0xffffffffULL;

// A growing FatFs seek allocates clusters without initializing their data.
// Write zeroes before raising EOF so even a partially failed gap is safe.
static FRESULT FatWriteZeroGap(FatOpenFile* file, uint64_t end, bool& full)
{
    FIL* fil = &file->fil;
    static constexpr uint8_t zeros[4096]{};
    FRESULT result = f_lseek(fil, f_size(fil));
    while (result == FR_OK && f_size(fil) < end) {
        const uint64_t remain = end - f_size(fil);
        const UINT chunk = remain < sizeof(zeros) ? static_cast<UINT>(remain) : sizeof(zeros);
        UINT written = 0;
        result = f_write(fil, zeros, chunk, &written);
        if (result == FR_OK && written != chunk) { full = true; return FR_OK; }
    }
    return result;
}

static int FatFileWriteAt(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset, bool append)
{
    FIL* fil = static_cast<FIL*>(vn->priv);
    KMutexLock(&g_fatLock);
    auto* file = reinterpret_cast<FatOpenFile*>(fil);
    int ready = PrepareFatMutation(file, false);
    if (ready) { KMutexUnlock(&g_fatLock); return ready; }
    // Alias metadata has been synchronized; EOF and write share g_fatLock.
    uint64_t position = append ? f_size(fil) : *offset;
    if (!len || position >= FatMaxFileSize) {
        KMutexUnlock(&g_fatLock);
        return len ? -27 : 0; // EFBIG even if the volume also happens to be full.
    }
    const uint64_t initialSize = f_size(fil);
    bool full = false;
    FRESULT res = FatCallWithPath(file->writePath, [&] {
        if (position > initialSize) {
            const FRESULT grow = FatWriteZeroGap(file, position, full);
            if (grow != FR_OK || full) {
                if (f_size(fil) > initialSize) {
                    const FRESULT seek = f_lseek(fil, static_cast<FSIZE_t>(initialSize));
                    const FRESULT shrink = seek == FR_OK ? f_truncate(fil) : seek;
                    if (shrink != FR_OK) return shrink;
                }
                return grow;
            }
        }
        if (f_tell(fil) == position) return FR_OK;
        return f_lseek(fil, static_cast<FSIZE_t>(position));
    });
    UINT bw = 0;
    if (res == FR_OK && !full) {
        const uint64_t limit = FatMaxFileSize - position;
        const UINT count = static_cast<UINT>(len < limit ? len : limit);
        res = FatCallWithPath(file->writePath, [&] { return f_write(fil, buf, count, &bw); });
    }
    // Even a partial or failed write can have changed FAT buffers. A later
    // idle pass must retry both the file metadata and the device flush.
    file->mount->backgroundDirty = true;
    // Only alias sharing requires an immediate flush. Keep the normal
    // single-writer path buffered; open() flushes pending writers below.
    bool aliases = false;
    for (auto* other = file->mount->allFiles; other; other = other->allNext)
        if (other != file && SameFatFile(fil, &other->fil)) { aliases = true; break; }
    FRESULT sync = aliases ? CheckedFatSync(fil, false) : FR_OK;
    PublishFatMutation(file);
    if (res == FR_OK) res = sync;
    if (res != FR_OK) { KMutexUnlock(&g_fatLock); return FrToErrno(res); }
    if (bw) *offset = position + bw;
    KMutexUnlock(&g_fatLock);
    return len && !bw ? -28 : static_cast<int>(bw);
}

static int FatFileWrite(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{ return FatFileWriteAt(vn, buf, len, offset, false); }
static int FatFileAppend(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{ return len ? FatFileWriteAt(vn, buf, len, offset, true) : 0; }

static int FatDirReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    DIR* dir = static_cast<DIR*>(vn->priv);
    (void)cookie;
    KMutexLock(&g_fatLock);
    FILINFO fno{};
    auto* mount=dir->obj.fs?g_fatBackgroundMounts[dir->obj.fs->pdrv]:nullptr;
    const bool filter=mount && mount->restrictMediaFiles && !VfsCanAccessSystemFiles();
    FF_OBJECT parent{};
    if(filter && (f_object_from_directory(dir,&parent)!=FR_OK ||
                  FatBootArtifact(mount,FatObjectIdentity(parent)))) {
        KMutexUnlock(&g_fatLock);return -FVFS_EACCES;
    }
    FRESULT res;
    for(;;) {
        res=f_readdir(dir,&fno);
        if(res!=FR_OK || !fno.fname[0] || !filter)break;
        FF_OBJECT child{};
        // Only names with a live, allowed FAT object are public. A failed
        // identity lookup hides that entry and leaves the other files usable.
        if(f_object_lookup(&parent,fno.fname,&child)==FR_OK &&
           !FatBootArtifact(mount,FatObjectIdentity(child)))break;
    }
    KMutexUnlock(&g_fatLock);
    if (res != FR_OK) return -1;
    if (fno.fname[0] == '\0') return 0;
    StrCopyLocal(out->name, fno.fname, sizeof(out->name));
    out->size  = fno.fsize;
    out->isDir = (fno.fattrib & AM_DIR) != 0;
    return 1;
}

static FRESULT CheckedFatSync(FIL* fil, bool closing)
{
    // FatFS clears FA_MODIFIED even if sync_fs/CTRL_SYNC fails. Retain its
    // pre-call flags so a retry rewrites dirty data and directory metadata.
    auto* file=reinterpret_cast<FatOpenFile*>(fil);
    if(file->imageLease && file->imageLease->error)return FR_DISK_ERR;
    BYTE flags = fil->flag;
    FRESULT result = FatCallWithPath(file->writePath, [&] { return closing ? f_close(fil) : f_sync(fil); });
    if (result != FR_OK) {
        fil->flag |= flags;
        file->mount->backgroundDirty = true;
        if(file->imageLease && !file->imageLease->error)file->imageLease->error=FrToErrno(result);
    }
    return result;
}

static void CloseFatFileLocked(FIL* fil)
{
    auto* file = reinterpret_cast<FatOpenFile*>(fil);
    FRESULT result = CheckedFatSync(fil, true);
    if (file->writable && result != FR_OK) {
        // The vnode can disappear, but preserve failed dirty FIL state for
        // a later checked mount sync; never silently discard its buffers.
        file->closing = true;
        file->mount->deferredCloseError = FrToErrno(result);
    } else {
        if (file->writable) RemoveWritableFile(file);
        RemoveAllFile(file);
        kfree(file);
    }
}

static void FatFileClose(Vnode* vn)
{
    KMutexLock(&g_fatLock);
    if (vn->type == VnodeType::File) {
        CloseFatFileLocked(static_cast<FIL*>(vn->priv));
    } else {
        DIR* dir = static_cast<DIR*>(vn->priv);
        f_closedir(dir);
        kfree(dir);
    }
    KMutexUnlock(&g_fatLock);
}

static int FatFileFsync(Vnode* vn)
{
    if (vn->type != VnodeType::File) return -FVFS_EINVAL;
    FIL* fil = static_cast<FIL*>(vn->priv);
    KMutexLock(&g_fatLock);
    if (auto* lease=reinterpret_cast<FatOpenFile*>(fil)->imageLease; lease && lease->error) {
        KMutexUnlock(&g_fatLock);return lease->error;
    }
    // f_sync flushes the file's cached window AND rewrites the directory
    // entry (size, first cluster, timestamps) + FAT, so the on-disk file is
    // valid even if the system loses power before f_close.
    FRESULT res = CheckedFatSync(fil, false);
    int error = res == FR_OK ? FlushFatDriveLocked(fil->obj.fs->pdrv) : FrToErrno(res);
    KMutexUnlock(&g_fatLock);
    return error;
}

static int FatDirFsync(Vnode* vn)
{
    auto* dir = static_cast<DIR*>(vn->priv);
    KMutexLock(&g_fatLock);
    int result = FlushFatDriveLocked(dir->obj.fs->pdrv);
    KMutexUnlock(&g_fatLock);
    return result;
}

static int FatCachedFsync(Vnode* vn)
{
    auto* cached = static_cast<CachedFile*>(vn->priv);
    KMutexLock(&g_fatLock);
    int result = FlushFatDriveLocked(cached->fil->obj.fs->pdrv);
    KMutexUnlock(&g_fatLock);
    return result;
}

// FAT has no persistent inode field. For a file, the physical short-name
// directory entry is its exact identity while that entry remains allocated.
// This survives independent opens, empty files, growth and truncation (unlike
// the first data cluster), and uses no path hash or identity registry.
// Rename may relocate the entry and unlink/recreate may reuse it: those are
// explicit FAT identity limitations, not persistent POSIX inode semantics.
// Keep cacheId == 0: stat identity must not opt FAT into the VFS page cache.
static_assert(FF_FS_EXFAT == 0 && FF_FS_READONLY == 0,
              "FAT stat identity requires FAT12/16/32 directory-entry metadata");
static_assert(FF_MIN_SS == 512 && FF_MAX_SS == 512 && sizeof(LBA_t) <= 4,
              "FAT inode encoding assumes 512-byte sectors and 32-bit LBAs");

static uint64_t FatDeviceIdentity(const FATFS* fs)
{
    // Virtual FAT major, distinct from ext2's 254. FatFS drive numbers are
    // unique in the mounted volume table (FF_MULTI_PARTITION is disabled).
    return (253ULL << 8) | (uint64_t{fs->pdrv} + 1);
}

// Caller holds g_fatLock, including while inspecting the shared window base.
static bool FatFileIdentity(const FIL* fil, VnodeStat* st)
{
    const FATFS* fs = fil->obj.fs;
    if (!fs || !fil->dir_ptr || !fil->dir_sect) return false;
    const uintptr_t entry = reinterpret_cast<uintptr_t>(fil->dir_ptr);
    const uintptr_t window = reinterpret_cast<uintptr_t>(fs->win);
    if (entry < window || entry - window >= FF_MAX_SS || ((entry - window) & 31))
        return false;
    st->ino = uint64_t{fil->dir_sect} * (FF_MAX_SS / 32) + (entry - window) / 32 + 1;
    st->dev = FatDeviceIdentity(fs);
    return true;
}

// FAT directory identities occupy a separate range from file entry identities.
static constexpr uint64_t FatDirectoryIdentityBit=1ULL<<62;

static bool FatBootArtifact(const FatFsMountData* mount,uint64_t identity)
{
    if(identity && identity==mount->bootKeyIdentity)return true;
    if(!mount->restrictMediaFiles || identity==(FatDirectoryIdentityBit|1))return false;
    for(const auto& file:mount->mediaPublic)
        if(file.identity && identity &&
           (identity==file.identity || identity==file.ancestors[0] || identity==file.ancestors[1]))return false;
    return true;
}

static bool FatBootArtifactDenied(const FatFsMountData* mount,uint64_t identity)
{
    return FatBootArtifact(mount,identity) && !VfsCanAccessSystemFiles();
}

static bool FatBootArtifactDenied(const FatOpenFile* file)
{
    if(!file->mount->bootKeyIdentity && !file->mount->restrictMediaFiles)return false;
    VnodeStat stat{};
    return (!FatFileIdentity(&file->fil,&stat) || FatBootArtifact(file->mount,stat.ino)) &&
        !VfsCanAccessSystemFiles();
}

static bool FatIsBootArtifact(const FatOpenFile* file)
{
    if(!file->mount->bootKeyIdentity && !file->mount->restrictMediaFiles)return false;
    VnodeStat stat{};
    return !FatFileIdentity(&file->fil,&stat) || FatBootArtifact(file->mount,stat.ino);
}

// Do not let a write, a rename of an ancestor, or slot reuse turn a
// mount-time public object into a way to read other content. Revocation stays
// in place until remount. This does not pin recovery directories.
static void FatRevokeMediaPublicLocked(FatFsMountData* mount,uint64_t identity)
{
    if(!mount->restrictMediaFiles)return;
    for(auto& file:mount->mediaPublic)
        if(!identity || identity==file.identity || identity==file.ancestors[0] ||
           identity==file.ancestors[1])file={};
}

static void FatRevokeMediaPublicWriteLocked(FatOpenFile* file)
{
    if(!file->mount->restrictMediaFiles)return;
    VnodeStat stat{};
    FatRevokeMediaPublicLocked(file->mount,FatFileIdentity(&file->fil,&stat)?stat.ino:0);
}

// The private FAT session does not publish a VFS mount and is the only
// runtime writer of these files.
static bool FatFeatureObject(const FatFsMountData* mount, uint64_t identity)
{
    if (!identity) return false;
    if (mount->guardedApproval && identity == mount->featureObjects[BootApprovalRootIndex]) return true;
    if (!mount->bootUpdate) return false;
    for (const auto reserved : mount->featureObjects)
        if (reserved == identity) return true;
    return false;
}

static int FatFeatureMutationName(FatFsMountData* mount, const char* path)
{
    if (!mount->bootUpdate && !mount->guardedApproval) return 0;
    const auto result = f_object_boot_feature_target(&mount->fs, path, !mount->bootUpdate);
    return result == FR_OK ? 0 : result == FR_DENIED ? -30 : FrToErrno(result);
}

static bool FatBootArtifactPinned(const FatFsMountData* mount,uint64_t identity)
{
    return identity && (identity==mount->bootKeyIdentity || identity==mount->bootKeyDirectory);
}

// Called under g_fatLock. Stable directory-slot identity covers SFN/LFN and
// case aliases without a pathname registry.
static bool FatImageIdentityLeased(FatFsMountData* mount, uint64_t identity)
{
    for (auto* file=mount->allFiles;file;file=file->allNext)
        if (file->imageLease && file->imageLease->identity==identity) return true;
    return false;
}

// Legacy pathname opens must check before f_open's CREATE_ALWAYS can mutate.
// The temporary read-only FIL is only an identity probe, never an alias exposed
// outside this mutex. Unknown I/O errors fail closed.
static int FatPathOpenAllowedLocked(FatFsMountData* mount,const char* path,bool writing,bool truncating)
{
    // FatFs f_stat does not accept the volume root, which cannot be a
    // leased file. Permit the subsequent directory-open path to handle it.
    if(path && path[0]==char('0'+mount->pdrv) && path[1]==':' && path[2]=='/' && !path[3])return 0;
    const bool protectedWrite = writing && (mount->bootUpdate || mount->guardedApproval);
    if (protectedWrite) {
        const int guarded = FatFeatureMutationName(mount, path + 2);
        if (guarded) return guarded;
    }
    bool any=false;
    for(auto* file=mount->allFiles;file;file=file->allNext)if(file->imageLease){any=true;break;}
    if(!protectedWrite && !any && (!truncating || !mount->restrictMediaFiles) &&
       ((!mount->bootKeyIdentity && !mount->restrictMediaFiles) || VfsCanAccessSystemFiles()))return 0;
    FILINFO stat{};FRESULT result=f_stat(path,&stat);
    if(result==FR_NO_FILE || result==FR_NO_PATH)return 0;
    if(result!=FR_OK)return FrToErrno(result);
    if(stat.fattrib&AM_DIR)return 0;
    FIL fil{};result=f_open(&fil,path,FA_READ);
    if(result!=FR_OK)return FrToErrno(result);
    VnodeStat identity{};int error=!FatFileIdentity(&fil,&identity)?-5:
        FatBootArtifactDenied(mount,identity.ino)?-FVFS_EACCES:
        (protectedWrite && FatFeatureObject(mount,identity.ino))?-30:
        FatImageIdentityLeased(mount,identity.ino)?-16:0;
    const auto closed=f_close(&fil);
    if(!error && closed==FR_OK && truncating)FatRevokeMediaPublicLocked(mount,identity.ino);
    return error?error:closed==FR_OK?0:FrToErrno(closed);
}

static bool FatDirectoryIdentity(const DIR* dir, VnodeStat* st)
{
    if (!dir->obj.fs) return false;
    // Directory chains have a stable start cluster; FatFS represents the root
    // by zero. Use a separate namespace from all possible file entry numbers.
    st->ino = FatDirectoryIdentityBit | (uint64_t{dir->obj.sclust} + 1);
    st->dev = FatDeviceIdentity(dir->obj.fs);
    return true;
}

static int FatStat(Vnode* vn, VnodeStat* st)
{
    KMutexLock(&g_fatLock);
    bool valid;
    if (vn->type == VnodeType::File) {
        const FIL* fil = static_cast<FIL*>(vn->priv);
        st->size = f_size(fil);
        st->isDir = false;
        const auto* file=reinterpret_cast<const FatOpenFile*>(fil);
        if(FatBootArtifactDenied(file)) { KMutexUnlock(&g_fatLock); return -FVFS_EACCES; }
        valid = FatFileIdentity(fil, st);
        if(valid && FatBootArtifact(file->mount,st->ino))st->mode=0100600;
    } else {
        st->size = 0;
        st->isDir = true;
        auto* dir=static_cast<DIR*>(vn->priv);
        valid=FatDirectoryIdentity(dir,st);
        auto* mount=dir->obj.fs?g_fatBackgroundMounts[dir->obj.fs->pdrv]:nullptr;
        if(mount && FatBootArtifact(mount,valid?st->ino:0)) {
            if(!VfsCanAccessSystemFiles()) {KMutexUnlock(&g_fatLock);return -FVFS_EACCES;}
            st->mode=0040700;
        }
    }
    st->isSymlink = false;
    KMutexUnlock(&g_fatLock);
    return valid ? 0 : -FVFS_EIO;
}

static int CachedFileRead(Vnode* vn, void* buf, uint64_t len, uint64_t* offset)
{
    auto* cf = static_cast<CachedFile*>(vn->priv);
    KMutexLock(&g_fatLock);
    auto* file = reinterpret_cast<FatOpenFile*>(cf->fil);
    if (FatBootArtifactDenied(file)) { KMutexUnlock(&g_fatLock); return -FVFS_EACCES; }
    if (file->cacheInvalidated) {
        if (*offset >= f_size(cf->fil)) { KMutexUnlock(&g_fatLock); return 0; }
        FRESULT r = f_lseek(cf->fil, static_cast<FSIZE_t>(*offset));
        UINT count = 0;
        if (r == FR_OK) r = f_read(cf->fil, buf, static_cast<UINT>(len), &count);
        if (r == FR_OK) *offset += count;
        KMutexUnlock(&g_fatLock);
        return r == FR_OK ? static_cast<int>(count) : FrToErrno(r);
    }
    if (*offset >= cf->size) { KMutexUnlock(&g_fatLock); return 0; }
    if (len > cf->size - *offset) len = cf->size - *offset;
    memcpy(buf, cf->data + *offset, len);
    *offset += len;
    KMutexUnlock(&g_fatLock);
    return static_cast<int>(len);
}

static void CachedFileClose(Vnode* vn)
{
    auto* cf = static_cast<CachedFile*>(vn->priv);
    if (!cf) return;
    KMutexLock(&g_fatLock);
    int32_t refs = --cf->refCount;
    if (refs <= 0) { FileCacheRemove(cf); CloseFatFileLocked(cf->fil); }
    KMutexUnlock(&g_fatLock);
    if (refs <= 0) {
        if (cf->data) {
            uint64_t numPages = (cf->size + 4095) / 4096;
            VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(cf->data)), numPages);
        }
        kfree(cf);
    }
}

static int CachedFileStat(Vnode* vn, VnodeStat* st)
{
    auto* cf = static_cast<CachedFile*>(vn->priv);
    KMutexLock(&g_fatLock);
    st->size = f_size(cf->fil);
    st->isDir = false;
    st->isSymlink = false;
    const auto* file=reinterpret_cast<const FatOpenFile*>(cf->fil);
    if(FatBootArtifactDenied(file)) { KMutexUnlock(&g_fatLock); return -FVFS_EACCES; }
    const bool valid = FatFileIdentity(cf->fil, st);
    if(valid && FatBootArtifact(file->mount,st->ino))st->mode=0100600;
    KMutexUnlock(&g_fatLock);
    return valid ? 0 : -FVFS_EIO;
}

static int FatFileTruncate(Vnode* vn, uint64_t size)
{
    if (size > FatMaxFileSize) return -27;
    auto* file = static_cast<FatOpenFile*>(vn->priv);
    uint8_t* zeros = static_cast<uint8_t*>(kmalloc(4096));
    if (!zeros) return -12;
    memset(zeros, 0, 4096);
    KMutexLock(&g_fatLock);
    int result = PrepareFatMutation(file);
    FIL* fil = &file->fil;
    if (!result) {
        FRESULT r = FatCallWithPath(file->writePath, [&] {
            auto status = f_lseek(fil, static_cast<FSIZE_t>(size < f_size(fil) ? size : f_size(fil)));
            if (status == FR_OK && size < f_size(fil)) status = f_truncate(fil);
            return status;
        });
        while (r == FR_OK && f_size(fil) < size) {
            UINT count = 0;
            UINT chunk = size - f_size(fil) > 4096 ? 4096 : size - f_size(fil);
            r = FatCallWithPath(file->writePath, [&] { return f_write(fil, zeros, chunk, &count); });
            if (r == FR_OK && count != chunk) { result = -28; break; }
        }
        FRESULT sync = CheckedFatSync(fil, false);
        PublishFatMutation(file);
        if (!result && r != FR_OK) result = FrToErrno(r);
        if (!result && sync != FR_OK) result = FrToErrno(sync);
    }
    KMutexUnlock(&g_fatLock);
    kfree(zeros);
    return result;
}

static int FatSpaceFor(FATFS* expected, VfsSpace* out)
{
    if (!expected) return -FVFS_EIO;
    char drive[] = {static_cast<char>('0' + expected->pdrv), ':', 0};
    FATFS* fs = nullptr;
    DWORD freeClusters = 0;
    FRESULT result = f_getfree(drive, &freeClusters, &fs);
    if (result != FR_OK) return FrToErrno(result);
    if (fs != expected || fs->n_fatent < 2 || freeClusters > fs->n_fatent - 2)
        return -FVFS_EIO;
    const uint64_t clusterBytes = uint64_t{fs->csize} * 512;
    *out = {0x4d44, clusterBytes, fs->n_fatent - 2, freeClusters, freeClusters,
            0, 0, FatDeviceIdentity(fs), 255, clusterBytes, FatFsDriveReadOnly(fs->pdrv) ? 1ULL : 0ULL};
    return 0;
}
static int FatSpace(Vnode* vn, VfsSpace* out)
{
    KMutexLock(&g_fatLock);
    FATFS* fs = vn->type == VnodeType::Dir ? static_cast<DIR*>(vn->priv)->obj.fs
        : static_cast<FIL*>(vn->priv)->obj.fs;
    int result = FatSpaceFor(fs, out);
    KMutexUnlock(&g_fatLock);
    return result;
}
static int FatCachedSpace(Vnode* vn, VfsSpace* out)
{
    KMutexLock(&g_fatLock);
    int result = FatSpaceFor(static_cast<CachedFile*>(vn->priv)->fil->obj.fs, out);
    KMutexUnlock(&g_fatLock);
    return result;
}

static const VnodeOps g_cachedFileOps = {
    .open = FatFileOpen, .read = CachedFileRead, .write = nullptr,
    .readdir = nullptr, .close = CachedFileClose, .stat = CachedFileStat,
    .fsync = FatCachedFsync,
    .space = FatCachedSpace,
};

static constexpr VnodeOps g_fatFileOps = {
    .open = FatFileOpen, .read = FatFileRead, .write = FatFileWrite,
    .readdir = nullptr, .close = FatFileClose, .stat = FatStat,
    .fsync = FatFileFsync,
    .truncate = FatFileTruncate,
    .append = FatFileAppend,
    .space = FatSpace,
};

static constexpr VnodeOps g_fatBootArtifactOps = [] {
    auto ops=g_fatFileOps;
    ops.deny_mapping=true;
    return ops;
}();

static const VnodeOps g_fatImageOwnerOps = {
    .open=FatFileOpen,.read=FatFileRead,.write=FatFileWrite,.readdir=nullptr,
    .close=FatFileClose,.stat=FatStat,.fsync=FatFileFsync,
    .truncate=FatFileTruncate,.append=FatFileAppend,.space=FatSpace,
    .deny_mapping=true,
};

static const VnodeOps g_fatDirOps = {
    .open = FatFileOpen, .read = nullptr, .write = nullptr,
    .readdir = FatDirReaddir, .close = FatFileClose, .stat = FatStat,
    .fsync = FatDirFsync,
    .space = FatSpace,
};

bool FatFsFileSourceReadOnly(Vnode* node)
{
    if (!node || node->type != VnodeType::File || node->ops != &g_fatFileOps || !node->priv) return false;
    auto* file = static_cast<FatOpenFile*>(node->priv);
    return file->streaming && !file->writable && file->mount->intrinsicReadOnly;
}

// ---- VfsFsOps callbacks ----

namespace {
struct FeatureFatJournal {
    uint8_t drive;

    static features::JournalRead Read(void* context, unsigned slot, features::JournalBytes& bytes,
                                      BrookUpdateSize& length) {
        const auto& self = *static_cast<FeatureFatJournal*>(context);
        char path[] = "0:/FEATJ0.BIN";
        path[0] += self.drive;
        path[8] += slot;
        FIL file{};
        const auto opened = f_open(&file, path, FA_READ);
        if (opened == FR_NO_FILE) return features::JournalRead::Missing;
        if (opened != FR_OK) return features::JournalRead::Error;
        length = f_size(&file);
        UINT count = 0;
        const auto read = length <= sizeof(bytes) ? f_read(&file, bytes, length, &count) : FR_OK;
        const auto closed = f_close(&file);
        if (read != FR_OK || closed != FR_OK || (length <= sizeof(bytes) && count != length))
            return features::JournalRead::Error;
        return features::JournalRead::Present;
    }

    static bool Write(void* context, unsigned slot, const features::JournalBytes& bytes) {
        const auto& self = *static_cast<FeatureFatJournal*>(context);
        char path[] = "0:/FEATJ0.BIN";
        path[0] += self.drive;
        path[8] += slot;
        FIL file{};
        return FatCallWithPath(path, [&] {
            const auto opened = f_open(&file, path, FA_WRITE | FA_OPEN_ALWAYS);
            if (opened != FR_OK) return opened;
            UINT count = 0;
            const auto write = f_size(&file) <= sizeof(bytes) ? f_write(&file, bytes, sizeof(bytes), &count)
                                                             : FR_INVALID_OBJECT;
            const auto closed = f_close(&file);
            if (write != FR_OK || count != sizeof(bytes)) return FR_DISK_ERR;
            return closed;
        }) == FR_OK;
    }

    static bool Flush(void* context) {
        return FatFsFlushDrive(static_cast<FeatureFatJournal*>(context)->drive) == 0;
    }

    void RecordPath(char (&path)[14], features::Origin origin) const {
        path[0] += drive;
        path[7] = origin == features::Origin::LocalDesktop ? 'L' : 'R';
    }

    int FindRecord(const features::GenerationRef& ref, features::Origin origin, uint8_t* out = nullptr,
                   BrookUpdateSize* bytes = nullptr) const {
        char path[] = "0:/FEATL0.CFG";
        RecordPath(path, origin);
        for (unsigned slot = 0; slot < BootFeatureCopies; ++slot) {
            path[8] = char('0' + slot);
            FIL file{};
            const auto opened = f_open(&file, path, FA_READ);
            if (opened == FR_NO_FILE) continue;
            if (opened != FR_OK) return -5;
            const auto length = f_size(&file);
            auto remaining = length;
            bool valid = remaining && remaining <= BootFeatureRecordMax;
            BrookSha256 hash{};
            BrookShaInit(&hash);
            while (valid && remaining) {
                uint8_t chunk[512];
                const UINT request = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
                UINT count = 0;
                valid = f_read(&file, chunk, request, &count) == FR_OK && count == request;
                if (!valid) break;
                BrookShaAdd(&hash, chunk, count);
                if (out) memcpy(out + length - remaining, chunk, count);
                remaining -= count;
            }
            if (f_close(&file) != FR_OK) return -5;
            uint8_t digest[32];
            BrookShaFinish(&hash, digest);
            if (valid && BrookUpdateEqual(ref.digest, digest, sizeof(digest))) {
                if (bytes) *bytes = length;
                return static_cast<int>(slot);
            }
        }
        return -2;
    }

    bool WriteRecord(unsigned slot, const features::Config& record) const {
        char path[] = "0:/FEATL0.CFG";
        RecordPath(path, record.origin);
        path[8] += slot;
        FIL file{};
        return FatCallWithPath(path, [&] {
            const auto opened = f_open(&file, path, FA_WRITE | FA_OPEN_ALWAYS);
            if (opened != FR_OK) return opened;
            UINT count = 0;
            auto result = f_size(&file) <= BootFeatureRecordMax
                ? f_write(&file, record.raw, record.bytes, &count) : FR_INVALID_OBJECT;
            if (result == FR_OK && count == record.bytes) result = f_truncate(&file);
            else result = FR_DISK_ERR;
            const auto closed = f_close(&file);
            return result == FR_OK ? closed : result;
        }) == FR_OK;
    }

    int HistoryRecord(const features::GenerationRef& ref, uint8_t* out, features::Record& record) const {
        using namespace features;
        if (!ref.generation) return 0;
        const Origin lanes[] = {Origin::LocalDesktop, Origin::SignedRemote};
        for (const auto origin : lanes) {
            BrookUpdateSize size = 0;
            const int slot = FindRecord(ref, origin, out, &size);
            if (slot == -FVFS_EIO) return slot;
            if (slot >= 0) {
                record = {out, size};
                break;
            }
        }
        return 0;
    }

    int ArchiveOutcome(const features::Journal& journal, const features::Journal& previous) {
        using namespace features;
        if (!Terminal(journal)) return 0;
        struct Workspace {
            HistoryBytes bytes;
            uint8_t before[kRecordMax], after[kRecordMax];
        };
        auto* storage = static_cast<Workspace*>(kmalloc(sizeof(Workspace)));
        if (!storage) return -12;
        char path[] = "0:/FEATHIST.BIN";
        path[0] += drive;
        FSIZE_t position = 0;
        bool appended = false;
        uint8_t expected[32]{};
        const auto result = FatCallWithPath(path, [&] {
            FIL file{};
            const auto opened = f_open(&file, path, FA_READ | FA_WRITE | FA_OPEN_ALWAYS);
            if (opened != FR_OK) return opened;
            const auto publish = [&]() -> FRESULT {
                // Fixed entries make it possible to recover a partial final
                // write without scanning or truncating the verified prefix.
                position = (f_size(&file) / kHistoryBytes) * kHistoryBytes;
                if (position) {
                    UINT count = 0;
                    if (f_lseek(&file, position - kHistoryBytes) != FR_OK ||
                        f_read(&file, storage->bytes, kHistoryBytes, &count) != FR_OK ||
                        count != kHistoryBytes) return FR_DISK_ERR;
                    const auto last = DecodeHistory({storage->bytes, kHistoryBytes});
                    if (!last.outcome.revision) position -= kHistoryBytes;
                    else if (last.outcome.revision > journal.revision) return FR_INVALID_OBJECT;
                    else if (last.outcome.revision == journal.revision) {
                        JournalBytes expectedJournal{};
                        JournalBytes lastJournal{};
                        return EncodeJournal(journal, expectedJournal) && EncodeJournal(last.outcome, lastJournal) &&
                            BrookUpdateEqual(expectedJournal, lastJournal, kJournalBytes) ? FR_OK : FR_INVALID_OBJECT;
                    }
                }
                auto entry = HistoryOutcome(journal, previous);
                if (HistoryRecord(entry.before, storage->before, entry.beforeRecord) ||
                    HistoryRecord(journal.trial.proposal, storage->after, entry.proposedRecord) ||
                    !EncodeHistory(entry, storage->bytes)) return FR_DISK_ERR;
                BrookUpdateHash(storage->bytes, kHistoryBytes, expected);
                UINT count = 0;
                if (f_lseek(&file, position) != FR_OK ||
                    f_write(&file, storage->bytes, kHistoryBytes, &count) != FR_OK ||
                    count != kHistoryBytes || f_truncate(&file) != FR_OK) return FR_DISK_ERR;
                appended = true;
                return FR_OK;
            }();
            const auto closed = f_close(&file);
            return publish == FR_OK ? closed : publish;
        });
        bool verified = result == FR_OK && Flush(this);
        if (verified && appended) {
            FIL file{};
            if (f_open(&file, path, FA_READ) == FR_OK) {
                UINT count = 0;
                verified = f_lseek(&file, position) == FR_OK &&
                    f_read(&file, storage->bytes, kHistoryBytes, &count) == FR_OK && count == kHistoryBytes;
                if (f_close(&file) != FR_OK) verified = false;
                if (verified) {
                    uint8_t found[32];
                    BrookUpdateHash(storage->bytes, kHistoryBytes, found);
                    verified = BrookUpdateEqual(expected, found, sizeof(found));
                }
            } else verified = false;
        }
        kfree(storage);
        return verified ? 0 : -FVFS_EIO;
    }

    bool HasVerifiedRef(const features::GenerationRef& ref) const {
        const int local=FindRecord(ref,features::Origin::LocalDesktop);
        return local>=0 || (local==-2 && FindRecord(ref,features::Origin::SignedRemote)>=0);
    }

    int StageVerified(const features::Config& proposal, features::Journal* published, const uint64_t* expectedRevision,
                      bool runtime, features::PreparedFeatureKeep* prepared=nullptr,
                      const features::Journal* expectedJournal=nullptr) {
        using namespace features;
        JournalBytes bytes[2]{};
        BrookUpdateSize lengths[2]{};
        const auto a = Read(this, 0, bytes[0], lengths[0]);
        const auto b = Read(this, 1, bytes[1], lengths[1]);
        if (a == JournalRead::Error || b == JournalRead::Error) return -FVFS_EIO;
        const auto journal = NewestJournal({bytes[0], lengths[0]}, {bytes[1], lengths[1]});
        if ((!journal.revision && (a != JournalRead::Missing || b != JournalRead::Missing)) ||
            journal.revision == ~uint64_t{0} ||
            (expectedRevision && *expectedRevision != journal.revision) ||
            (expectedJournal && !SameGuardedJournal(journal,*expectedJournal))) return -116;

        const auto proposed = Identify(proposal);
        auto next = journal.trial;
        if (!(runtime ? KeepRuntime(next, proposed) : Stage(next, proposed))) return -116;

        unsigned target = 0;
        if (journal.trial.good.generation) {
            const auto found = FindRecord(journal.trial.good, proposal.origin);
            if (found == -FVFS_EIO) return found;
            if (found >= 0) target = 1 - found;
            else {
                const auto other = proposal.origin == Origin::LocalDesktop ? Origin::SignedRemote : Origin::LocalDesktop;
                const auto otherSlot = FindRecord(journal.trial.good, other);
                if (otherSlot < 0) return otherSlot == -FVFS_EIO ? otherSlot : -116;
            }
        }
        const auto first = DecodeJournal({bytes[0], lengths[0]});
        const auto previous = first.revision == journal.revision ? DecodeJournal({bytes[1], lengths[1]}) : first;
        if (const int history = ArchiveOutcome(journal, previous)) return history;
        if (!WriteRecord(target, proposal) || !Flush(this) ||
            FindRecord(proposed, proposal.origin) != static_cast<int>(target)) return -FVFS_EIO;
        if(prepared){
            *prepared={journal,{journal.revision+1,next}};
            return 0;
        }
        const JournalIo io{this, Read, Write, Flush};
        const auto result = PersistJournal(io, journal, next);
        if (result == JournalWrite::Committed) {
            if (published) *published = {journal.revision + 1, next};
            return 0;
        }
        return result == JournalWrite::Stale ? -116 : -FVFS_EIO;
    }
};
} // namespace

template<typename Operation>
static int WithPrivateFeatureFat(uint8_t pdrv, Device* device, Operation operation) {
    EnsureLock();
    KMutexLock(&g_fatLock);
    if (!FatFsAcquirePrivateBootWriter(pdrv, device)) {
        KMutexUnlock(&g_fatLock);
        return -16;
    }
    char drive[] = "0:";
    drive[0] += pdrv;
    FATFS fs{};
    int result = -FVFS_EIO;
    if (f_mount(&fs, drive, 1) == FR_OK) {
        FeatureFatJournal files{pdrv};
        result = operation(files);
    }
    if (f_mount(nullptr, drive, 0) != FR_OK) result = -FVFS_EIO;
    FatFsReleasePrivateBootWriter(pdrv);
    KMutexUnlock(&g_fatLock);
    return result;
}

#if defined(BROOK_GENERIC_INSTALL)
int FatFsGenericEspTransaction(uint8_t pdrv, Device* esp, uint64_t inventoryEpoch,
                               GenericEspFatOperation operation, void* context)
{
    if (pdrv >= FF_VOLUMES || pdrv > 9 || !operation) return -FVFS_EINVAL;
    EnsureLock();
    KMutexLock(&g_fatLock);
    const auto writer = DeviceBeginGenericEspWriter(esp, inventoryEpoch);
    int result = -16;
    if (writer && FatFsAcquireGenericEspWriter(pdrv, esp, writer)) {
        char drive[] = "0:";
        drive[0] += pdrv;
        FATFS fs{};
        result = -FVFS_EIO;
        if (f_mount(&fs, drive, 1) == FR_OK) {
            result = operation(drive, context);
            if (!result && FatFsFlushDrive(pdrv)) result = -FVFS_EIO;
        }
        if (f_mount(nullptr, drive, 0) != FR_OK) result = -FVFS_EIO;
        FatFsReleaseGenericEspWriter(pdrv, writer);
    }
    if (writer && !DeviceEndGenericEspWriter(esp, writer)) result = -FVFS_EIO;
    KMutexUnlock(&g_fatLock);
    return result;
}
int FatFsGenericEspReadTransaction(uint8_t pdrv, Device* esp, uint64_t inventoryEpoch,
                                   GenericEspFatOperation operation, void* context)
{
    if (pdrv >= FF_VOLUMES || pdrv > 9 || !operation) return -FVFS_EINVAL;
    EnsureLock();
    KMutexLock(&g_fatLock);
    int result = -16;
    if (esp && DeviceGenericEspAlias(inventoryEpoch) == esp && FatFsAcquireGenericEspReader(pdrv, esp)) {
        char drive[] = "0:";
        drive[0] += pdrv;
        FATFS fs{};
        result = -FVFS_EIO;
        if (f_mount(&fs, drive, 1) == FR_OK) result = operation(drive, context);
        if (f_mount(nullptr, drive, 0) != FR_OK || DeviceGenericEspAlias(inventoryEpoch) != esp)
            result = -FVFS_EIO;
        FatFsReleaseGenericEspReader(pdrv, esp);
    }
    KMutexUnlock(&g_fatLock);
    return result;
}
#endif

static FRESULT PrivateBootReadSmall(const char* path, void* bytes, UINT limit, UINT& count) {
    FIL file{};
    const auto opened = f_open(&file, path, FA_READ);
    if (opened != FR_OK) return opened;
    const auto read = f_read(&file, bytes, limit, &count);
    const auto closed = f_close(&file);
    return read == FR_OK ? closed : read;
}

namespace {

// Hash an EFI image (MZ, 512 B..4 MiB), optionally copying it into `copy`.
int HashRtxLoader(const FF_OBJECT& entry, uint8_t digest[32], FIL* copy = nullptr)
{
    if (entry.object.objsize < 512 || entry.object.objsize > (4u << 20) ||
        entry.object.attr & AM_DIR)
        return -FVFS_EINVAL;
    FIL file{};
    if (f_object_open(&entry, &file, FA_READ) != FR_OK) return -FVFS_EIO;
    BrookSha256 hash{};
    BrookShaInit(&hash);
    int result = 0;
    uint8_t bytes[1024];
    for (FSIZE_t remaining = entry.object.objsize; remaining;) {
        const UINT request = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
        UINT count = 0;
        if (f_read(&file, bytes, request, &count) != FR_OK || count != request) {
            result = -FVFS_EIO;
            break;
        }
        if (remaining == entry.object.objsize && (bytes[0] != 'M' || bytes[1] != 'Z')) {
            result = -FVFS_EINVAL;
            break;
        }
        BrookShaAdd(&hash, bytes, count);
        if (copy) {
            UINT written = 0;
            if (f_write(copy, bytes, count, &written) != FR_OK || written != count) {
                result = -FVFS_EIO;
                break;
            }
        }
        remaining -= count;
    }
    if (f_close(&file) != FR_OK) return -FVFS_EIO;
    BrookShaFinish(&hash, digest);
    return result;
}

// rtx_loader_promotion::Promote over EFI/BOOT on the private FAT mount.
struct RtxLoaderEsp {
    FeatureFatJournal& files;
    FF_OBJECT parent{};

    int Lookup(const char* name, FF_OBJECT& out) const {
        const auto found = f_object_lookup(&parent, name, &out);
        return found == FR_OK ? 0 : found == FR_NO_FILE ? -2 : -FVFS_EIO;
    }
    int Hash(const char* name, uint8_t out[32]) const {
        FF_OBJECT entry{};
        if (const int found = Lookup(name, entry)) return found;
        return HashRtxLoader(entry, out);
    }
    int Copy(const char* from, const char* to, const uint8_t expected[32]) {
        FF_OBJECT source{}, existing{};
        if (const int found = Lookup(from, source)) return found;
        if (Lookup(to, existing) != -2) return -16;
        FIL file{};
        const auto created = f_object_create(&parent, to, &file, FA_WRITE);
        if (created != FR_OK) return FrToErrno(created);
        uint8_t digest[32];
        const int copied = HashRtxLoader(source, digest, &file);
        const auto finished = f_close(&file);
        if (copied) return copied;
        if (finished != FR_OK) return -FVFS_EIO;
        return BrookUpdateEqual(digest, expected, 32) ? 0 : -116;
    }
    int Exchange(const char* a, const char* b) {
        FF_OBJECT first{}, second{};
        if (Lookup(a, first) || Lookup(b, second) || first.object.sclust == second.object.sclust)
            return -FVFS_EIO;
        return f_object_exchange_file_data(&first, &second) == FR_OK ? 0 : -FVFS_EIO;
    }
    int Unlink(const char* name) { return f_object_unlink(&parent, name) == FR_OK ? 0 : -FVFS_EIO; }
    bool Flush() { return FeatureFatJournal::Flush(&files); }
};

} // namespace

int FatFsPromoteRtxLoader(uint8_t pdrv, Device* device, const uint8_t candidate[32], uint8_t previous[32])
{
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        char folder[] = "0:/EFI/BOOT";
        folder[0] += pdrv;
        DIR directory{};
        if (f_opendir(&directory, folder) != FR_OK) return -FVFS_EIO;
        RtxLoaderEsp esp{files};
        const auto opened = f_object_from_directory(&directory, &esp.parent);
        const auto closed = f_closedir(&directory);
        if (opened != FR_OK || closed != FR_OK) return -FVFS_EIO;
        const auto result = rtx_loader_promotion::Promote(esp, candidate);
        if (result.previousKnown) memcpy(previous, result.previous, 32);
        return result.error;
    });
}

int FatFsReadRtxLoaders(uint8_t pdrv, Device* device, const uint8_t candidate[32], uint8_t* current,
                        uint32_t& currentBytes, uint8_t* staged, uint32_t& stagedBytes, uint32_t capacity)
{
    currentBytes = stagedBytes = 0;
    if (pdrv >= FF_VOLUMES || pdrv > 9 || !current || !staged) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal&) {
        char name[rtx_loader_promotion::NameBytes];
        rtx_loader_promotion::Name(name, candidate);
        const auto read = [&](const char* file, uint8_t* out, uint32_t& bytes) {
            char path[16 + rtx_loader_promotion::NameBytes] = "0:/EFI/BOOT/";
            path[0] = char('0' + pdrv);
            unsigned at = 12;
            for (unsigned i = 0; file[i] && at < sizeof path - 1; ++i) path[at++] = file[i];
            path[at] = 0;
            FIL f{};
            if (f_open(&f, path, FA_READ) != FR_OK) return -2;
            const FSIZE_t size = f_size(&f);
            UINT count = 0;
            const bool ok = size >= 512 && size <= capacity && f_read(&f, out, UINT(size), &count) == FR_OK &&
                            count == size;
            const bool closed = f_close(&f) == FR_OK;
            if (!ok || !closed) return -FVFS_EIO;
            bytes = uint32_t(size);
            return 0;
        };
        if (const int r = read(rtx_loader_promotion::DefaultName, current, currentBytes)) return r;
        if (const int r = read(name, staged, stagedBytes)) return r;
        uint8_t digest[32];
        BrookUpdateHash(staged, stagedBytes, digest);
        return BrookUpdateEqual(digest, candidate, 32) ? 0 : -116;
    });
}

int FatFsAcceptLegacyBootTrial(uint8_t pdrv, Device* device, uint64_t revision) {
    if (pdrv >= FF_VOLUMES || pdrv > 9 || !revision) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        char set[] = "0:/SET.BIN", run[] = "0:/TRIAL.RUN", pending[] = "0:/TRIAL.BIN";
        char keep[] = "0:/TRIAL.KPT", slot0[] = "0:/SLOT0.BIN", slot1[] = "0:/SLOT1.BIN";
        set[0] += pdrv; run[0] += pdrv; pending[0] += pdrv;
        keep[0] += pdrv; slot0[0] += pdrv; slot1[0] += pdrv;
        FILINFO info{};
        if (f_stat(pending, &info) != FR_NO_FILE || f_stat(slot0, &info) != FR_NO_FILE ||
            f_stat(slot1, &info) != FR_NO_FILE) return -116;
        uint8_t record[BROOK_STICK_SET_BYTES + 1]{};
        char payload[BROOK_STICK_PAYLOAD_ID_BYTES]{};
        UINT count = 0;
        if (PrivateBootReadSmall(set, record, sizeof(record), count) != FR_OK ||
            count != BROOK_STICK_SET_BYTES || !BrookStickSetValid(record) ||
            BrookStickSetRevision(record) != revision ||
            PrivateBootReadSmall(run, payload, sizeof(payload), count) != FR_OK ||
            count != strlen(BrookStickSetPayloadId(record)) ||
            memcmp(payload, BrookStickSetPayloadId(record), count)) return -116;
        const auto removed = FatCallWithPath(keep, [&] { return f_unlink(keep); });
        if (removed != FR_OK && removed != FR_NO_FILE) return -FVFS_EIO;
        if (FatCallWithPath(run, [&] { return f_unlink(run); }) != FR_OK ||
            !FeatureFatJournal::Flush(&files) || f_stat(run, &info) != FR_NO_FILE) return -FVFS_EIO;
        return 0;
    });
}

int FatFsSetBootStickTrialKeep(uint8_t pdrv, Device* device, bool rearm) {
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        char keep[] = "0:/TRIAL.KPT";
        keep[0] += pdrv;
        const auto remove = [&] {
            const auto removed = FatCallWithPath(keep, [&] { return f_unlink(keep); });
            return (removed == FR_OK || removed == FR_NO_FILE) && FeatureFatJournal::Flush(&files);
        };
        if (!rearm) return remove() ? 0 : -FVFS_EIO;

        const auto read = [&](char* path, void* bytes, UINT limit, UINT& count) {
            path[0] = char('0' + pdrv);
            FIL file{};
            auto result = f_open(&file, path, FA_READ);
            if (result != FR_OK) return result;
            result = f_read(&file, bytes, limit, &count);
            const auto closed = f_close(&file);
            return result == FR_OK ? closed : result;
        };
        char set[] = "0:/SET.BIN", trial[] = "0:/TRIAL.RUN", pending[] = "0:/TRIAL.BIN";
        uint8_t record[BROOK_STICK_SET_BYTES + 1]{};
        char payload[BROOK_STICK_PAYLOAD_ID_BYTES]{};
        UINT count = 0;
        if (read(set, record, sizeof(record), count) != FR_OK ||
            count != BROOK_STICK_SET_BYTES || !BrookStickSetValid(record)) return -FVFS_EIO;
        if (read(trial, payload, sizeof(payload), count) != FR_OK ||
            count != strlen(BrookStickSetPayloadId(record)) ||
            memcmp(payload, BrookStickSetPayloadId(record), count)) return -116;
        if (read(pending, payload, sizeof(payload), count) != FR_NO_FILE) return -116;

        const auto written = FatCallWithPath(keep, [&] {
            FIL file{};
            auto result = f_open(&file, keep, FA_WRITE | FA_CREATE_ALWAYS);
            if (result != FR_OK) return result;
            result = f_write(&file, record, BROOK_STICK_SET_BYTES, &count);
            if (result == FR_OK && count != BROOK_STICK_SET_BYTES) result = FR_DISK_ERR;
            const auto closed = f_close(&file);
            return result == FR_OK ? closed : result;
        });
        uint8_t verified[BROOK_STICK_SET_BYTES + 1]{};
        if (written == FR_OK && FeatureFatJournal::Flush(&files) &&
            read(keep, verified, sizeof(verified), count) == FR_OK && count == BROOK_STICK_SET_BYTES &&
            !memcmp(record, verified, count)) return 0;
        remove();
        return -FVFS_EIO;
    });
}

static int AppendBootCatalogApprovalLocked(FeatureFatJournal& files, const BrookBootCatalogEntry& entry,
                                           uint64_t date, uint32_t platform) {
    if (!entry.verifiedOrder || !date) return -FVFS_EINVAL;
    char path[] = "0:/" BROOK_BOOT_APPROVAL_FILE;
    path[0] += files.drive;
    FIL file{};
    if (f_open(&file, path, FA_READ | FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) return -FVFS_EIO;
    if (f_size(&file) > BROOK_BOOT_APPROVAL_LIMIT) {
        f_close(&file);
        return -FVFS_EIO;
    }
    const auto aligned = f_size(&file) / BROOK_BOOT_APPROVAL_BYTES * BROOK_BOOT_APPROVAL_BYTES;
    uint8_t record[BROOK_BOOT_APPROVAL_BYTES]{};
    UINT count = 0;
    for (FSIZE_t offset = 0; offset < aligned; offset += sizeof(record)) {
        if (f_read(&file, record, sizeof(record), &count) != FR_OK || count != sizeof(record)) {
            f_close(&file);
            return -FVFS_EIO;
        }
        if (BrookBootApprovalDate(record, &entry, platform))
            return f_close(&file) == FR_OK ? 0 : -FVFS_EIO;
    }
    if (aligned > BROOK_BOOT_APPROVAL_LIMIT - sizeof(record) ||
        f_lseek(&file, aligned) != FR_OK) {
        f_close(&file);
        return -FVFS_EIO;
    }
    BrookBootApprovalEncode(record, &entry, date, platform);
    const auto write = FatCallWithPath(path, [&] { return f_write(&file, record, sizeof(record), &count); });
    const auto closed = f_close(&file);
    if (write != FR_OK || count != sizeof(record) || closed != FR_OK ||
        !FeatureFatJournal::Flush(&files) || f_open(&file, path, FA_READ) != FR_OK) return -FVFS_EIO;
    const bool verified = f_size(&file) == aligned + sizeof(record) &&
        f_lseek(&file, aligned) == FR_OK && f_read(&file, record, sizeof(record), &count) == FR_OK &&
        count == sizeof(record) && BrookBootApprovalDate(record, &entry, platform) == date;
    const auto readClosed = f_close(&file);
    return verified && readClosed == FR_OK ? 0 : -FVFS_EIO;
}

int FatFsApproveBootCatalogEntry(uint8_t pdrv, Device* device, const BrookBootCatalogEntry& entry,
                               uint64_t date, uint32_t platform) {
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        return AppendBootCatalogApprovalLocked(files, entry, date, platform);
    });
}

static bool PrivateCatalogTicketMatches(const char* path, uint64_t id, uint64_t token) {
    FIL file{};
    if (f_open(&file, path, FA_READ) != FR_OK) return false;
    uint8_t bytes[BROOK_BOOT_CATALOG_TICKET_BYTES + 1]{};
    UINT read = 0;
    const auto result = f_read(&file, bytes, sizeof(bytes), &read);
    const auto closed = f_close(&file);
    return result == FR_OK && closed == FR_OK && BrookBootCatalogTicketMatches(bytes, read, id, token);
}

static bool PrivateCatalogWrite(const char* path, const uint8_t* bytes, UINT length) {
    return FatCallWithPath(path, [&] {
        FIL file{};
        auto result = f_open(&file, path, FA_WRITE | FA_CREATE_ALWAYS);
        if (result != FR_OK) return result;
        UINT count = 0;
        result = f_write(&file, bytes, length, &count);
        const auto closed = f_close(&file);
        return result == FR_OK && count == length ? closed : FR_DISK_ERR;
    }) == FR_OK;
}

int FatFsRecordBootModuleFailure(uint8_t pdrv, Device* device, const BootModuleFailureRecord& record) {
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        char path[] = "0:/BOOTFAIL.BIN";
        path[0] += pdrv;
        const auto* bytes = reinterpret_cast<const uint8_t*>(&record);
        uint8_t check[sizeof(record) + 1]{};
        UINT count = 0;
        return PrivateCatalogWrite(path, bytes, sizeof(record)) && FeatureFatJournal::Flush(&files) &&
            PrivateBootReadSmall(path, check, sizeof(check), count) == FR_OK &&
            count == sizeof(record) && !memcmp(bytes, check, sizeof(record)) ? 0 : -FVFS_EIO;
    });
}

int FatFsRecordTpmShutdown(uint8_t pdrv, Device* device, const TpmShutdownLog& record) {
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        struct Io {
            FeatureFatJournal& files;
            void Path(char (&path)[14], unsigned slot) const {
                path[0] += files.drive;
                path[8] += slot;
            }
            bool Write(unsigned slot, const uint8_t (&bytes)[TpmShutdownLogBytes]) {
                char path[14] = "0:/TPMSD0.BIN";
                Path(path, slot);
                return PrivateCatalogWrite(path, bytes, sizeof(bytes));
            }
            bool Flush() { return FeatureFatJournal::Flush(&files); }
            bool Read(unsigned slot, uint8_t (&bytes)[TpmShutdownLogBytes]) {
                char path[14] = "0:/TPMSD0.BIN";
                Path(path, slot);
                UINT count = 0;
                return PrivateBootReadSmall(path, bytes, sizeof(bytes), count) == FR_OK &&
                       count == sizeof(bytes);
            }
        } io{files};
        TpmShutdownLog slots[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            char path[14] = "0:/TPMSD0.BIN";
            io.Path(path, i);
            uint8_t bytes[TpmShutdownLogBytes + 1]{};
            UINT count = 0;
            const auto read = PrivateBootReadSmall(path, bytes, sizeof(bytes), count);
            if (read == FR_NO_FILE) continue;
            if (read != FR_OK) return -FVFS_EIO;
            slots[i] = TpmShutdownLogDecode(bytes, count);
        }
        return TpmShutdownLogCommit(io, record, slots);
    });
}

static int PublishBootCatalogDesktopLocked(FeatureFatJournal& files, uint32_t platform,
                                           unsigned slot, const uint8_t* table,
                                   uint64_t length, const BootCatalogDesktopRequest& request,
                                   const BootCatalogDesktopPlan& plan) {
    constexpr uint64_t maximum = 16 * 1024 * 1024;
    if (slot > 1 || length > maximum) return -FVFS_EINVAL;
    BrookBootCatalogView view{};
    if (!BrookBootCatalogParse(table, length, platform, &view) ||
        view.generation != plan.revision || view.active != plan.active || view.trial != plan.trial)
        return -FVFS_EINVAL;

    char ticket[3 + BROOK_BOOT_CATALOG_PATH_BYTES] = "0:/";
    ticket[0] += files.drive;
    if (request.action == BootCatalogDesktopAction::Accept) {
        if (!BrookBootCatalogTicket(ticket + 3, request.running, request.runningTrial, 1) ||
            !PrivateCatalogTicketMatches(ticket, request.running, request.runningTrial)) return -116;
    } else if (plan.trial) {
        if (!BrookBootCatalogTicket(ticket + 3, plan.active, plan.trial, 1)) return -FVFS_EINVAL;
        FILINFO info{};
        if (f_stat(ticket, &info) != FR_NO_FILE) return -116;
        BrookBootCatalogTicket(ticket + 3, plan.active, plan.trial, 0);
        uint8_t bytes[BROOK_BOOT_CATALOG_TICKET_BYTES];
        BrookUpdatePut64(bytes, plan.trial);
        BrookUpdatePut64(bytes + 8, plan.active);
        if (!PrivateCatalogWrite(ticket, bytes, sizeof(bytes)) || !FeatureFatJournal::Flush(&files) ||
            !PrivateCatalogTicketMatches(ticket, plan.active, plan.trial)) return -FVFS_EIO;
    }

    // The selected old table remains valid throughout. A torn write can
    // invalidate only the replacement, and firmware then keeps the old table.
    char path[] = "0:/BOOT0.TBL";
    path[0] += files.drive;
    path[7] += slot;
    if (!PrivateCatalogWrite(path, table, UINT(length)) || !FeatureFatJournal::Flush(&files)) return -FVFS_EIO;
    FIL file{};
    if (f_open(&file, path, FA_READ) != FR_OK) return -FVFS_EIO;
    bool valid = f_size(&file) == length;
    uint8_t buffer[1024];
    for (uint64_t offset = 0; valid && offset < length;) {
        const UINT span = length - offset > sizeof(buffer) ? sizeof(buffer) : UINT(length - offset);
        UINT count = 0;
        valid = f_read(&file, buffer, span, &count) == FR_OK && count == span &&
            !memcmp(table + offset, buffer, span);
        offset += span;
    }
    const auto closed = f_close(&file);
    return valid && closed == FR_OK ? 0 : -FVFS_EIO;
}

int FatFsPublishBootCatalogDesktop(uint8_t pdrv, Device* device, unsigned slot, const uint8_t* table,
                                   uint64_t length, const BootCatalogDesktopRequest& request,
                                   const BootCatalogDesktopPlan& plan) {
    if (pdrv >= FF_VOLUMES || pdrv > 9) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        return PublishBootCatalogDesktopLocked(files, BROOK_BOOT_CATALOG_RTX, slot, table, length, request, plan);
    });
}

int FatFsSetBootCatalogTrialKeep(uint8_t pdrv, Device* device, uint64_t id, uint64_t token, bool rearm) {
    if (pdrv >= FF_VOLUMES || pdrv > 9 || !id || !token) return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        char keep[] = "0:/" BROOK_BOOT_CATALOG_KEEP_FILE;
        keep[0] += pdrv;
        const auto remove = [&] {
            const auto removed = FatCallWithPath(keep, [&] { return f_unlink(keep); });
            return (removed == FR_OK || removed == FR_NO_FILE) && FeatureFatJournal::Flush(&files);
        };
        if (!rearm) return remove() ? 0 : -FVFS_EIO;

        char consumed[3 + BROOK_BOOT_CATALOG_PATH_BYTES] = "0:/";
        consumed[0] += pdrv;
        if (!BrookBootCatalogTicket(consumed + 3, id, token, 1) || !PrivateCatalogTicketMatches(consumed, id, token)) return -116;

        uint8_t bytes[BROOK_BOOT_CATALOG_TICKET_BYTES];
        BrookUpdatePut64(bytes, token);
        BrookUpdatePut64(bytes + 8, id);
        if (PrivateCatalogWrite(keep, bytes, sizeof(bytes)) && FeatureFatJournal::Flush(&files) &&
            PrivateCatalogTicketMatches(keep, id, token)) return 0;
        remove();
        return -FVFS_EIO;
    });
}

int FatFsCommitFeatureKeep(uint8_t pdrv, Device* device, const features::Journal& expected,
                           const features::TrialState& kept, features::Origin origin) {
    using namespace features;
    if (pdrv >= FF_VOLUMES || pdrv > 9 || origin == Origin::Image || !expected.revision ||
        expected.trial.phase != TrialPhase::Booting || !ValidTrial(kept) || kept.phase != TrialPhase::Kept ||
        kept.attempt != expected.trial.attempt || !Same(kept.good, expected.trial.proposal)) return -FVFS_EINVAL;

    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) {
        const JournalIo io{&files, FeatureFatJournal::Read, FeatureFatJournal::Write, FeatureFatJournal::Flush};
        if (files.FindRecord(kept.good, origin) < 0) return -116;
        const auto committed = PersistJournal(io, expected, kept);
        if (committed == JournalWrite::Committed) return 0;
        return committed == JournalWrite::Stale ? -116 : -FVFS_EIO;
    });
}

int FatFsStageVerifiedFeature(uint8_t pdrv, Device* device, const features::Config& proposal,
                            features::Journal* published, const uint64_t* expectedRevision, bool runtime) {
    if (pdrv >= FF_VOLUMES || pdrv > 9 || (proposal.origin != features::Origin::SignedRemote &&
         proposal.origin != features::Origin::LocalDesktop) ||
        !proposal.raw || !proposal.bytes || proposal.bytes > BootFeatureRecordMax || !proposal.generation)
        return -FVFS_EINVAL;
    return WithPrivateFeatureFat(pdrv, device, [&](FeatureFatJournal& files) { return files.StageVerified(proposal, published, expectedRevision, runtime); });
}

int FatFsPrepareGlassKeep(uint8_t drive,Device* device,const features::Config& proposal,
                         const features::Journal& expected,features::PreparedFeatureKeep& staged)
{
    if(drive>=FF_VOLUMES || drive>9)return -FVFS_EINVAL;
    return WithPrivateFeatureFat(drive,device,[&](FeatureFatJournal& files){
        return files.StageVerified(proposal,nullptr,nullptr,true,&staged,&expected);
    });
}

features::GuardedKeep FatFsPublishGlassKeep(uint8_t drive,Device* device,
                                           const features::PreparedFeatureKeep& staged,
                                           bool (*authorize)(void*),void* context)
{
    using namespace features;
    GuardedKeep result=GuardedKeep::Unpublished;
    const int access=WithPrivateFeatureFat(drive,device,[&](FeatureFatJournal& files){
        const JournalIo io{&files,FeatureFatJournal::Read,FeatureFatJournal::Write,FeatureFatJournal::Flush};
        result=PublishPreparedFeature(io,staged,[&](const GenerationRef& id){return files.HasVerifiedRef(id);},
                                     [&]{return authorize(context);});
        return 0;
    });
    if(access && result==GuardedKeep::Kept)return GuardedKeep::Unknown;
    return result;
}

features::GuardedKeep FatFsReconcileGlassKeep(uint8_t drive,Device* device,
                                             const features::PreparedFeatureKeep& staged)
{
    using namespace features;
    GuardedKeep result=GuardedKeep::Unknown;
    const int access=WithPrivateFeatureFat(drive,device,[&](FeatureFatJournal& files){
        const JournalIo io{&files,FeatureFatJournal::Read,FeatureFatJournal::Write,FeatureFatJournal::Flush};
        result=ReconcilePreparedFeature(io,staged,[&](const GenerationRef& id){return files.HasVerifiedRef(id);});
        return 0;
    });
    return access?GuardedKeep::Unknown:result;
}

bool FatFsMountPrivateRecovery(uint8_t pdrv,Device* expected,FatPrivateMount** out)
{
    if(!out)return false;
    *out=nullptr;
    // The prepared checker device has no authenticated completion/handoff
    // protocol yet. A raw pointer must not grant private-mount authority.
    if(!expected || AhciSystemGuardIsReservedDevice(expected))return false;
    EnsureLock();
    auto* session=static_cast<FatPrivateMount*>(kmalloc(sizeof(FatPrivateMount)));
    if(!session)return false;
    *session={};
    auto* data=static_cast<FatFsMountData*>(kmalloc(sizeof(FatFsMountData)));
    if(!data) {kfree(session);return false;}
    __builtin_memset(data,0,sizeof(FatFsMountData));data->pdrv=pdrv;
    if(!FatFsBindExclusiveDrive(pdrv,expected) ||
       !FatFsAcquireExclusiveDrive(pdrv,expected,&data->intrinsicReadOnly)) {
        kfree(data);kfree(session);return false;
    }
    char path[3]={static_cast<char>('0'+pdrv),':',0};
    KMutexLock(&g_fatLock);
    const FRESULT result=f_mount(&data->fs,path,1);
    if(result!=FR_OK)f_mount(nullptr,path,0);
    KMutexUnlock(&g_fatLock);
    if(result!=FR_OK) {kfree(data);kfree(session);return false;}
    session->mount=data;*out=session;return true;
}

#if defined(BROOK_SSD_GUARD_CHECK)
int FatFsGuardInspectReadOnly(uint8_t pdrv,Device* device,const GuardFatProfile& profile,
                              uint8_t (&records)[2][128])
{
    __builtin_memset(records,0,sizeof(records));
    static bool attempted=false;
    if(__atomic_exchange_n(&attempted,true,__ATOMIC_ACQ_REL) || pdrv!=1 ||
       (profile.type!=16 && profile.type!=32) || !device ||
       !AhciSystemGuardIsReservedDevice(device) || !DeviceIsRegistered(device) ||
       device->type!=DeviceType::Block || !device->ops || !device->ops->ioctl ||
       device->ops->ioctl(device,DEVICE_IOCTL_READ_ONLY,nullptr)!=1 ||
       DeviceBlockSize(device)!=512 || DeviceBlockCount(device)!=profile.total)return -22;
    EnsureLock();
    auto* data=static_cast<FatFsMountData*>(kmalloc(sizeof(FatFsMountData)));
    if(!data)return -12;
    __builtin_memset(data,0,sizeof(FatFsMountData));data->pdrv=pdrv;
    if(!FatFsBindExclusiveDrive(pdrv,device) ||
       !FatFsAcquireExclusiveDrive(pdrv,device,&data->intrinsicReadOnly) || !data->intrinsicReadOnly) {
        kfree(data);return -16;
    }
    char drive[3]={static_cast<char>('0'+pdrv),':',0};
    uint8_t scratch[2][128]{};FIL files[2]{};bool opened[2]{};int error=0;
    KMutexLock(&g_fatLock);
    FRESULT result=f_mount(&data->fs,drive,1);
    if(result!=FR_OK)error=FrToErrno(result);
    const auto& fs=data->fs;
    if(!error && (fs.fs_type!=(profile.type==16?FS_FAT16:FS_FAT32) || fs.volbase!=0 ||
        fs.fatbase!=profile.fatStart || fs.fsize!=profile.fatSectors || fs.database!=profile.dataStart ||
        fs.csize!=profile.sectorsPerCluster || fs.n_fatent!=profile.clusters+2 ||
        fs.n_rootdir!=profile.rootEntries || fs.n_fats!=2 ||
        fs.dirbase!=(profile.type==32?profile.rootCluster:profile.fatStart+2*profile.fatSectors)))error=-22;
    const char* paths[2]={"1:/RECOVERY/GUARD0.BIN","1:/RECOVERY/GUARD1.BIN"};
    for(unsigned i=0;!error && i<2;++i) {
        result=f_open(&files[i],paths[i],FA_READ);
        if(result!=FR_OK) {error=FrToErrno(result);break;}
        opened[i]=true;
        if(f_size(&files[i])!=128) {error=-22;break;}
        UINT count=0;result=f_read(&files[i],scratch[i],128,&count);
        if(result!=FR_OK || count!=128)error=result!=FR_OK?FrToErrno(result):-5;
    }
    if(!error && (files[0].obj.sclust<2 || files[0].obj.sclust==files[1].obj.sclust))error=-22;
    for(unsigned i=0;i<2;++i)if(opened[i] && f_close(&files[i])!=FR_OK && !error)error=-5;
    if(result!=FR_OK && !data->fs.fs_type)f_mount(nullptr,drive,0);
    KMutexUnlock(&g_fatLock);
    // A successful f_mount retains &data->fs. Keep it pinned for this boot,
    // including later inspection errors; otherwise unregister before free.
    if(!data->fs.fs_type)kfree(data);
    if(!error)__builtin_memcpy(records,scratch,sizeof(scratch));
    return error;
}
#endif

static void FatClassifyBootMediaLocked(FatFsMountData* data);
static FRESULT FatIndexFeatureObjectsLocked(FatFsMountData* data, unsigned first = 0);
static bool FatFsMount(uint8_t pdrv, void** mountPriv)
{
    EnsureLock();
    auto* data = static_cast<FatFsMountData*>(kmalloc(sizeof(FatFsMountData)));
    if (!data) { SerialPuts("FATFS_VFS: kmalloc failed for FATFS\n"); return false; }
    __builtin_memset(data, 0, sizeof(FatFsMountData));
    data->pdrv = pdrv;
    if (!FatFsAcquireDrive(pdrv, &data->intrinsicReadOnly, &data->bootUpdate)) { kfree(data); return false; }

    char fatPath[8];
    fatPath[0] = static_cast<char>('0' + pdrv);
    fatPath[1] = ':'; fatPath[2] = '\0';

    KMutexLock(&g_fatLock);
    FRESULT res = f_mount(&data->fs, fatPath, 1);
    if(res==FR_OK && data->bootUpdate)res=FatIndexFeatureObjectsLocked(data);
    if(res==FR_OK && pdrv!=0)FatClassifyBootMediaLocked(data);
    if (res != FR_OK)
        f_mount(nullptr, fatPath, 0);
    else if (pdrv < FF_VOLUMES)
        g_fatBackgroundMounts[pdrv] = data;
    KMutexUnlock(&g_fatLock);

    if (res != FR_OK) {
        SerialPrintf("FATFS_VFS: f_mount failed (res=%u) for drive %u\n",
                     static_cast<unsigned>(res), pdrv);
        FatFsReleaseDrive(pdrv);
        kfree(data);
        return false;
    }

    *mountPriv = data;
    DbgPrintf("FATFS_VFS: mounted drive %u\n", pdrv);
    return true;
}

static int FatFsSyncLocked(FatFsMountData* data)
{
    int result = data->deferredCloseError;
    data->deferredCloseError = 0;
    auto** link = &data->writableFiles;
    while (*link) {
        auto* file = *link;
        if(file->imageLease && file->imageLease->error && !result)result=file->imageLease->error;
        FRESULT error = CheckedFatSync(&file->fil, file->closing);
        if (error != FR_OK && !result) result = FrToErrno(error);
        if (file->closing && error == FR_OK) {
            *link = file->next;
            RemoveAllFile(file);
            kfree(file);
        } else {
            link = &file->next;
        }
    }
    int error = FlushFatDriveLocked(data->pdrv);
    result = result ? result : error;
    if (!result) data->backgroundDirty = false;
    return result;
}

int FatFsBackgroundSync()
{
    EnsureLock();
    KMutexLock(&g_fatLock);
    int result = 0;
    for (auto* data : g_fatBackgroundMounts) {
        if (!data || data->intrinsicReadOnly ||
            (data->bootUpdate && FatFsBootStickHasOwner(data->pdrv)) ||
            (!data->backgroundDirty && !data->deferredCloseError)) continue;
        const int error = FatFsSyncLocked(data);
        if (error) { data->backgroundDirty = true; if (!result) result = error; }
    }
    KMutexUnlock(&g_fatLock);
    return result;
}

static int FatFsSync(void* mountPriv)
{
    auto* data = static_cast<FatFsMountData*>(mountPriv);
    if (!data) return -FVFS_EINVAL;
    KMutexLock(&g_fatLock);
    int result = FatFsSyncLocked(data);
    KMutexUnlock(&g_fatLock);
    return result;
}

static int FatFsUnmount(void* mountPriv)
{
    auto* data = static_cast<FatFsMountData*>(mountPriv);
    if (!data) return -FVFS_EINVAL;

    char fatPath[8];
    fatPath[0] = static_cast<char>('0' + data->pdrv);
    fatPath[1] = ':'; fatPath[2] = '\0';

    KMutexLock(&g_fatLock);
    int result = FatFsSyncLocked(data);
    if (!result && (data->allFiles || data->objects)) result = -16; // EBUSY: live FIL, including mapped readers
    if (!result) {
        FRESULT error = f_mount(nullptr, fatPath, 0);
        if (error != FR_OK) result = FrToErrno(error);
        else if (data->pdrv < FF_VOLUMES && g_fatBackgroundMounts[data->pdrv] == data)
            g_fatBackgroundMounts[data->pdrv] = nullptr;
    }
    KMutexUnlock(&g_fatLock);
    if (result) return result;
    FatFsReleaseDrive(data->pdrv);
    kfree(data);
    return 0;
}

static int FatDirectoryObjectLocked(FatFsMountData*,const DIR*,VfsObject**);
static bool FatObjectPinnedLocked(FatFsMountData*,uint64_t);

static Vnode* FatFsOpen(void* mountPriv, uint8_t pdrv,
                        const char* relPath, int flags)
{
    auto* mount = static_cast<FatFsMountData*>(mountPriv);
    const int mutation = VFS_O_WRITE | VFS_O_READWRITE | VFS_O_CREATE | VFS_O_TRUNC | VFS_O_APPEND;
    if ((mount->intrinsicReadOnly && (flags & mutation)) ||
        ((flags & VFS_O_STREAM) && (flags & (mutation | VFS_O_METADATA | VFS_O_EXEC)))) return nullptr;
    PathBuffer fatPath(PathMax+2);
    if(!fatPath.allocate())return nullptr;
    if(!BuildFatPath(fatPath,fatPath.capacity(),pdrv,relPath))return nullptr;

    auto* file = static_cast<FatOpenFile*>(kmalloc(sizeof(FatOpenFile)));
    if (!file) return nullptr;
    __builtin_memset(file, 0, sizeof(*file));
    file->mount = mount;
    StrCopyLocal(file->writePath, fatPath + 2, sizeof(file->writePath));
    file->streaming = (flags & VFS_O_STREAM) != 0;
    auto* fil = &file->fil;

    BYTE mode = FA_READ;
    if (flags & VFS_O_WRITE)  mode |= FA_WRITE;
    if (flags & VFS_O_CREATE) mode |= (flags & VFS_O_TRUNC) ? FA_CREATE_ALWAYS : FA_OPEN_ALWAYS;
    if (flags & VFS_O_TRUNC)  mode |= FA_CREATE_ALWAYS;

    const bool cacheable=PathLength(fatPath,sizeof(CachedFile::path))<sizeof(CachedFile::path);
    // Check shared cache first (read-only opens).
    if (cacheable && !(flags & (VFS_O_METADATA | VFS_O_STREAM)) && !(mode & (FA_WRITE | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS))) {
        KMutexLock(&g_fatLock);
        CachedFile* existing = FileCacheLookup(fatPath);
        if (existing && FatBootArtifactDenied(reinterpret_cast<FatOpenFile*>(existing->fil))) {
            KMutexUnlock(&g_fatLock);kfree(file);return nullptr;
        }
        if (existing) {
            existing->refCount++;
            KMutexUnlock(&g_fatLock);
            kfree(fil);
            while (__atomic_load_n(&existing->loading, __ATOMIC_ACQUIRE)) {
                if (SchedulerYield) SchedulerYield();
            }
            if (!existing->data) {
                KMutexLock(&g_fatLock);
                if (--existing->refCount == 0) kfree(existing);
                KMutexUnlock(&g_fatLock);
                return nullptr;
            }
            auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
            if (!vn) {
                KMutexLock(&g_fatLock);
                existing->refCount--;
                KMutexUnlock(&g_fatLock);
                return nullptr;
            }
            vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
            vn->mountOwner = nullptr;
            vn->backendObject = nullptr;
            vn->ops = &g_cachedFileOps; vn->type = VnodeType::File;
            vn->priv = existing; vn->refCount = 1; vn->cacheId = 0;
            return vn;
        }
        KMutexUnlock(&g_fatLock);
    }

    KMutexLock(&g_fatLock);
    // FatFS keeps size/first-cluster metadata in each FIL. Publish pending
    // writers before opening another FIL, then all mutations update aliases.
    if(FatPathOpenAllowedLocked(mount,fatPath,(flags&mutation)!=0,(mode&FA_CREATE_ALWAYS)!=0)) {
        KMutexUnlock(&g_fatLock);kfree(file);return nullptr;
    }
    for (auto* writer = file->mount->writableFiles; writer; writer = writer->next) {
        if(writer->imageLease && writer->imageLease->error) {
            KMutexUnlock(&g_fatLock);kfree(file);return nullptr;
        }
        FRESULT sync = CheckedFatSync(&writer->fil, false);
        if (sync != FR_OK) { KMutexUnlock(&g_fatLock); kfree(file); return nullptr; }
    }
    FRESULT res = FatCallWithPath(file->writePath, [&] { return f_open(fil, fatPath, mode); });
    if (res != FR_OK) {
        if (g_fatfsDebug)
            SerialPrintf("FATFS: f_open('%s', 0x%x) failed: %d\n", fatPath.data(), mode, res);
        KMutexUnlock(&g_fatLock);
    }
    if (res == FR_OK) {
        if (mode & (FA_CREATE_ALWAYS | FA_OPEN_ALWAYS)) mount->backgroundDirty = true;
        file->allNext = file->mount->allFiles;
        file->mount->allFiles = file;
        if (mode & (FA_WRITE | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS)) {
            file->writable = true;
            file->next = file->mount->writableFiles;
            file->mount->writableFiles = file;
        }
        auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
        if (!vn) { CloseFatFileLocked(fil); KMutexUnlock(&g_fatLock); return nullptr; }

        static constexpr uint64_t CACHE_THRESHOLD = 64 * 1024;
        uint64_t fileSize = f_size(fil);
        const bool bootKey=FatIsBootArtifact(file);
        if (cacheable && !bootKey && !(flags & (VFS_O_METADATA | VFS_O_STREAM)) &&
            !file->writable && fileSize >= CACHE_THRESHOLD) {
            file->cacheLoading = true;
            auto* placeholder = static_cast<CachedFile*>(kmalloc(sizeof(CachedFile)));
            if (placeholder) {
                placeholder->fil = fil; placeholder->data = nullptr;
                placeholder->size = fileSize; placeholder->refCount = 1;
                placeholder->loading = true;
                uint32_t pi = 0;
                for (; fatPath[pi] && pi < sizeof(placeholder->path) - 1; ++pi)
                    placeholder->path[pi] = fatPath[pi];
                placeholder->path[pi] = '\0';
                FileCacheInsert(placeholder);
            }
            KMutexUnlock(&g_fatLock);

            CachedFile* cf = CacheFileUnlocked(fil, fatPath);
            KMutexLock(&g_fatLock);
            file->cacheLoading = false;
            KMutexUnlock(&g_fatLock);
            if (cf && placeholder) {
                placeholder->data = cf->data;
                placeholder->size = cf->size;
                __atomic_store_n(&placeholder->loading, false, __ATOMIC_RELEASE);
                cf->data = nullptr;
                kfree(cf);
                vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
                vn->mountOwner = nullptr;
                vn->backendObject = nullptr;
                vn->ops = &g_cachedFileOps; vn->type = VnodeType::File;
                vn->priv = placeholder; vn->refCount = 1; vn->cacheId = 0;
                return vn;
            }
            if (placeholder) {
                KMutexLock(&g_fatLock);
                FileCacheRemove(placeholder);
                __atomic_store_n(&placeholder->loading, false, __ATOMIC_RELEASE);
                if (--placeholder->refCount == 0) kfree(placeholder);
                KMutexUnlock(&g_fatLock);
            }
            if (cf) {
                KMutexLock(&g_fatLock);
                FileCacheInsert(cf);
                KMutexUnlock(&g_fatLock);
                vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
                vn->mountOwner = nullptr;
                vn->backendObject = nullptr;
                vn->ops = &g_cachedFileOps; vn->type = VnodeType::File;
                vn->priv = cf; vn->refCount = 1; vn->cacheId = 0;
                return vn;
            }
        } else {
            KMutexUnlock(&g_fatLock);
        }

        vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
        vn->mountOwner = nullptr;
        vn->backendObject = nullptr;
        vn->ops = bootKey ? &g_fatBootArtifactOps : &g_fatFileOps; vn->type = VnodeType::File;
        vn->priv = fil; vn->refCount = 1; vn->cacheId = 0;

        if (flags & VFS_O_APPEND) {
            KMutexLock(&g_fatLock);
            f_lseek(fil, f_size(fil));
            KMutexUnlock(&g_fatLock);
        }
        return vn;
    }

    kfree(fil);

    // Try as directory.
    auto* dir = static_cast<DIR*>(kmalloc(sizeof(DIR)));
    if (!dir) return nullptr;

    KMutexLock(&g_fatLock);
    VfsObject* identity=nullptr;
    res = f_opendir(dir, fatPath);
    if(res==FR_OK) {
        VnodeStat stat{};
        const bool known=FatDirectoryIdentity(dir,&stat);
        if(FatBootArtifactDenied(mount,known?stat.ino:0)) {
            f_closedir(dir);res=FR_DENIED;
        } else if(FatDirectoryObjectLocked(mount,dir,&identity)) {
            f_closedir(dir);res=FR_NOT_ENOUGH_CORE;
        }
    }
    KMutexUnlock(&g_fatLock);

    if (res == FR_OK) {
        auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
        if (!vn) {
            KMutexLock(&g_fatLock);
            f_closedir(dir);
            KMutexUnlock(&g_fatLock);
            VfsObjectRelease(identity);
            kfree(dir);
            return nullptr;
        }
        vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
        vn->mountOwner = nullptr;
        vn->backendObject = identity;
        vn->ops = &g_fatDirOps; vn->type = VnodeType::Dir;
        vn->priv = dir; vn->refCount = 1; vn->cacheId = 0;
        return vn;
    }
    kfree(dir);
    return nullptr;
}

static bool FatStatBufferValid(uint64_t address)
{
#if defined(BROOK_HOST_TEST)
    // Hosted allocations and the standalone UEFI test stack are below the
    // kernel half. Keep the small-pointer corruption check in those tests.
    return address>=0x10000;
#else
    return address>=0xFFFF800000000000ULL;
#endif
}

static int FatFsStatPath(void* mountPriv, uint8_t pdrv,
                         const char* relPath, VnodeStat* st)
{
    // Guard: st must be a canonical kernel-half pointer.
    // BRO-051 showed callee-saved reg corruption setting st to 0x46.
    uint64_t stVal = reinterpret_cast<uint64_t>(st);
    if (!FatStatBufferValid(stVal))
    {
        SerialPrintf("FATFS: FatFsStatPath st=%p (corrupt!) pdrv=%u path='%s' "
                     "caller=%p\n",
                     st, pdrv, relPath ? relPath : "(null)",
                     __builtin_return_address(0));
        return -1;
    }

    bool isRoot = (relPath[0] == '/' && relPath[1] == '\0') || relPath[0] == '\0';

    PathBuffer fatPath(PathMax+2);
    if(!fatPath.allocate())return -12;
    if(!BuildFatPath(fatPath,fatPath.capacity(),pdrv,relPath))return -36;

    FILINFO fno = {};
    VnodeStat identity = {};
    KMutexLock(&g_fatLock);
    FRESULT res = isRoot ? FR_OK : f_stat(fatPath, &fno);
    bool valid = false;
    if (res == FR_OK) {
        if (isRoot || (fno.fattrib & AM_DIR)) {
            DIR dir = {};
            res = f_opendir(&dir, fatPath);
            if (res == FR_OK) {
                valid = FatDirectoryIdentity(&dir, &identity);
                res = f_closedir(&dir);
            }
        } else {
            // f_stat's FILINFO omits the entry location. A read-only open
            // exposes that exact location without changing file contents;
            // keep stat/open/close under the same namespace lock.
            FIL fil = {};
            res = f_open(&fil, fatPath, FA_READ);
            if (res == FR_OK) {
                valid = FatFileIdentity(&fil, &identity);
                res = f_close(&fil);
            }
        }
    }
    const auto* mount=static_cast<FatFsMountData*>(mountPriv);
    const bool key=valid && mount && FatBootArtifact(mount,identity.ino);
    const bool denied=key && !VfsCanAccessSystemFiles();
    KMutexUnlock(&g_fatLock);
    if (res != FR_OK) return FrToErrno(res);
    if (!valid) return -FVFS_EIO;
    if (denied) return -FVFS_EACCES;

    // Recheck st after lock round-trip — catches SMP register corruption.
    stVal = reinterpret_cast<uint64_t>(st);
    if (!FatStatBufferValid(stVal))
    {
        SerialPrintf("FATFS: FatFsStatPath st=%p CORRUPTED after f_stat! "
                     "pdrv=%u path='%s' fattrib=0x%x caller=%p\n",
                     st, pdrv, relPath ? relPath : "(null)",
                     fno.fattrib, __builtin_return_address(0));
        return -1;
    }

    st->isDir = isRoot || (fno.fattrib & AM_DIR) != 0;
    st->ino = identity.ino;
    st->dev = identity.dev;
    if(key)st->mode=st->isDir?0040700:0100600;
    st->size  = st->isDir ? 0 : fno.fsize;
    st->isSymlink = false;
    return 0;
}

// FatFS does not preserve unlinked or renamed open FILs (FF_FS_LOCK=0).
// Reject moving their directory slots, including handles not mapped yet.
static bool FatPathOpenLocked(FatFsMountData* mount,const char* path,bool renameSource=false,
                              uint64_t* mutationIdentity=nullptr)
{
    FILINFO info;
    const auto result=f_stat(path,&info);
    if(result==FR_NO_FILE || result==FR_NO_PATH)return false;
    if(result!=FR_OK)return true;
    if(info.fattrib & AM_DIR) {
        DIR directory{};
        if(f_opendir(&directory,path)!=FR_OK)return true;
        VnodeStat identity{};
        bool busy=!FatDirectoryIdentity(&directory,&identity) ||
            FatBootArtifactPinned(mount,identity.ino) || FatFeatureObject(mount,identity.ino) ||
            (!renameSource && FatObjectPinnedLocked(mount,identity.ino));
        if(!busy && mount->allFiles)for(;;) {
            FILINFO child{};
            if(f_readdir(&directory,&child)!=FR_OK){busy=true;break;}
            if(!child.fname[0])break;
            bool dot=child.fname[0]=='.' && !child.fname[1];
            bool dotdot=child.fname[0]=='.' && child.fname[1]=='.' && !child.fname[2];
            if(!dot && !dotdot){busy=true;break;}
        }
        if(f_closedir(&directory)!=FR_OK)busy=true;
        if(!busy && mutationIdentity)*mutationIdentity=identity.ino;
        return busy;
    }
    FIL lookup{};
    if(f_open(&lookup,path,FA_READ)!=FR_OK)return true;
    VnodeStat identity{};
    bool busy=!FatFileIdentity(&lookup,&identity) || FatBootArtifactPinned(mount,identity.ino) ||
        FatFeatureObject(mount,identity.ino) ||
        FatObjectPinnedLocked(mount,identity.ino);
    for(auto* file=mount->allFiles;!busy && file;file=file->allNext)
        if(SameFatFile(&lookup,&file->fil))busy=true;
    if(f_close(&lookup)!=FR_OK)busy=true;
    if(!busy && mutationIdentity)*mutationIdentity=identity.ino;
    return busy;
}

static int FatFsUnlink(void* mountPriv, uint8_t pdrv, const char* relPath)
{
    if (static_cast<FatFsMountData*>(mountPriv)->intrinsicReadOnly) return -30;
    PathBuffer fatPath(PathMax+2);
    if(!fatPath.allocate())return -12;
    if(!BuildFatPath(fatPath,fatPath.capacity(),pdrv,relPath))return -36;
    KMutexLock(&g_fatLock);
    auto* mount=static_cast<FatFsMountData*>(mountPriv);
    const int feature = FatFeatureMutationName(mount, fatPath + 2);
    if (feature) { KMutexUnlock(&g_fatLock); return feature; }
    uint64_t identity=0;
    if(FatPathOpenLocked(mount,fatPath,false,&identity)) {
        KMutexUnlock(&g_fatLock);return -16;
    }
    if(identity)FatRevokeMediaPublicLocked(mount,identity);
    FRESULT res = FatCallWithPath(fatPath + 2, [&] { return f_unlink(fatPath); });
    KMutexUnlock(&g_fatLock);
    return res == FR_OK ? 0 : FrToErrno(res);
}

static int FatFsMkdir(void* mountPriv, uint8_t pdrv, const char* relPath, uint16_t /*mode*/)
{
    if (static_cast<FatFsMountData*>(mountPriv)->intrinsicReadOnly) return -30;
    PathBuffer fatPath(PathMax+2);
    if(!fatPath.allocate())return -12;
    if(!BuildFatPath(fatPath,fatPath.capacity(),pdrv,relPath))return -36;
    KMutexLock(&g_fatLock);
    const int feature = FatFeatureMutationName(static_cast<FatFsMountData*>(mountPriv), fatPath + 2);
    if (feature) { KMutexUnlock(&g_fatLock); return feature; }
    FRESULT res = FatCallWithPath(fatPath + 2, [&] { return f_mkdir(fatPath); });
    KMutexUnlock(&g_fatLock);
    return res == FR_OK ? 0 : (res == FR_EXIST ? -17 : FrToErrno(res));
}

static int FatFsRename(void* mountPriv, uint8_t pdrv,
                       const char* oldRelPath, const char* newRelPath)
{
    if (static_cast<FatFsMountData*>(mountPriv)->intrinsicReadOnly) return -30;
    PathBuffer fatOld(PathMax+2), fatNew(PathMax+2);
    if(!fatOld.allocate() || !fatNew.allocate())return -12;
    if(!BuildFatPath(fatOld,fatOld.capacity(),pdrv,oldRelPath) ||
       !BuildFatPath(fatNew,fatNew.capacity(),pdrv,newRelPath))return -36;
    KMutexLock(&g_fatLock);
    auto* mount = static_cast<FatFsMountData*>(mountPriv);
    int feature = FatFeatureMutationName(mount, fatOld + 2);
    if (!feature) feature = FatFeatureMutationName(mount, fatNew + 2);
    if (feature) { KMutexUnlock(&g_fatLock); return feature; }
    uint64_t oldIdentity=0,newIdentity=0;
    if(FatPathOpenLocked(mount,fatOld,true,&oldIdentity) ||
       FatPathOpenLocked(mount,fatNew,false,&newIdentity)) {
        KMutexUnlock(&g_fatLock);return -16;
    }
    if(oldIdentity)FatRevokeMediaPublicLocked(mount,oldIdentity);
    if(newIdentity)FatRevokeMediaPublicLocked(mount,newIdentity);
    // POSIX rename atomically replaces destination; FatFS f_rename fails if
    // destination exists.  Delete the target first (ignore errors — it may
    // not exist).
    FatCallWithPath(fatNew + 2, [&] { return f_unlink(fatNew); });
    FRESULT res = FatCallWithPath(fatOld + 2, [&] { return f_rename(fatOld, fatNew); });
    KMutexUnlock(&g_fatLock);
    return res == FR_OK ? 0 : FrToErrno(res);
}

// A retained object is independent of any FIL or DIR iterator. Directory
// cluster reuse and file entry reuse are excluded by the mutation guards above.
struct FatPathObject {
    VfsObject object;
    FatFsMountData* mount;
    FF_OBJECT location;
    bool directory; // Immutable; location refreshes are serialized separately.
    FatPathObject* next;
};
static const VfsObjectOps* FatObjectOperations();
// Pin only the empty /etc/localtime entry on the boot ramdisk. Its binding
// follows retained inode identity, never names or contents on other media.
static VfsPath g_bootLocaltime;
static char g_bootLocaltimeTarget[128];

#ifndef BROOK_HOST_TEST
int FatFsInstallBootLocaltime(const char* target)
{
    if (g_bootLocaltime.object) return -16;
    if (strlen(target) >= sizeof(g_bootLocaltimeTarget)) return -36;

    VfsPath root{}, link{};
    int error = VfsPathRoot(&root);
    if (!error) error = VfsPathResolve(root, root, "/etc/localtime", &link, false);
    if (!error && (link.attachment != root.attachment ||
                   link.object->ops != FatObjectOperations() ||
                   static_cast<FatPathObject*>(link.object->priv)->mount->pdrv != 0))
        error = -22;
    VnodeStat stat{};
    if (!error) error = VfsPathStat(link, &stat);
    if (!error && ((stat.mode & 0170000) != 0100000 || stat.size != 0)) error = -22;
    VfsPathRelease(root);
    if (error) {
        VfsPathRelease(link);
        return error;
    }
    StrCopyLocal(g_bootLocaltimeTarget, target, sizeof(g_bootLocaltimeTarget));
    g_bootLocaltime = link;
    return 0;
}
#endif
static uint64_t FatObjectIdentity(const FF_OBJECT& object)
{
    return (object.object.attr&AM_DIR)?FatDirectoryIdentityBit|(uint64_t{object.object.sclust}+1):
        uint64_t{object.entry_sector}*(FF_MAX_SS/32)+object.entry_offset/32+1;
}
static FRESULT FatIndexFeatureObjectsLocked(FatFsMountData* data, unsigned first)
{
    FF_OBJECT root{};
    const auto rootStatus = f_object_root(&data->fs, &root);
    if (rootStatus != FR_OK) return rootStatus;
    for (unsigned i = first; i <= BootApprovalRootIndex; ++i) {
        FF_OBJECT object{};
        const auto result = f_object_lookup(&root, FeatureRootNames[i], &object);
        if (result == FR_NO_FILE) {
            data->featureObjects[i] = 0;
            continue;
        }
        if (result != FR_OK) return result;
        data->featureObjects[i] = FatObjectIdentity(object);
    }
    return FR_OK;
}

static FRESULT FatLookupMediaPathLocked(const FF_OBJECT& root,const FatMediaPath& path,
                                      FF_OBJECT& result,uint64_t (&ancestors)[2])
{
    result=root;
    for(unsigned i=0;i<3 && path.components[i];++i) {
        FF_OBJECT child{};
        const auto status=f_object_lookup(&result,path.components[i],&child);
        if(status!=FR_OK)return status;
        if(i<2 && path.components[i+1])ancestors[i]=FatObjectIdentity(child);
        result=child;
    }
    return FR_OK;
}

static bool FatMediaMissing(FRESULT status)
{
    return status==FR_NO_FILE || status==FR_NO_PATH;
}

static void FatClassifyBootMediaLocked(FatFsMountData* data)
{
    FF_OBJECT root{};
    if(f_object_root(&data->fs,&root)!=FR_OK) {data->restrictMediaFiles=true;return;}
    // Both marked removable boot volumes and firmware layouts are admitted.
    // An uncertain scan may hide a boot marker. Deny unknown files, keep the
    // mount usable by initial root, and only admit individually verified files.
    static constexpr const char* markers[]={"BROOK.MNT","BROOK.CFG"};
    for(const auto* marker:markers) {
        FF_OBJECT object{};
        const auto status=f_object_lookup(&root,marker,&object);
        if(!FatMediaMissing(status))data->restrictMediaFiles=true;
    }
    if(!data->restrictMediaFiles) {
        static constexpr FatMediaPath key={{"ETC","hardware-update-key"},false};
        FF_OBJECT object{};uint64_t ancestors[2]{};
        const auto status=FatLookupMediaPathLocked(root,key,object,ancestors);
        if(status==FR_OK && !(object.object.attr&AM_DIR)) {
            data->bootKeyIdentity=FatObjectIdentity(object);
            data->bootKeyDirectory=ancestors[0];
        } else if(!FatMediaMissing(status) && status!=FR_OK)data->restrictMediaFiles=true;
        return;
    }
    for(unsigned i=0;i<sizeof(fatMediaPublicPaths)/sizeof(fatMediaPublicPaths[0]);++i) {
        const auto& path=fatMediaPublicPaths[i];
        if(path.readTest && !data->intrinsicReadOnly)continue;
        auto& file=data->mediaPublic[i];
        FF_OBJECT object{};
        const auto status=FatLookupMediaPathLocked(root,path,object,file.ancestors);
        if(status!=FR_OK || (object.object.attr&AM_DIR) ||
           (path.readTest && object.object.objsize!=8*1024*1024))continue;
        file.identity=FatObjectIdentity(object);
    }
}
int FatFsProtectBootKey()
{
    KMutexLock(&g_fatLock);
    auto* mount=g_fatBackgroundMounts[0];
    if(!mount) { KMutexUnlock(&g_fatLock);return -19; }
    FF_OBJECT root{},directory{},key{};
    FRESULT result=f_object_root(&mount->fs,&root);
    if(result==FR_OK)result=f_object_lookup(&root,"etc",&directory);
    if(result==FR_OK) {
        if(!(directory.object.attr&AM_DIR))result=FR_INVALID_OBJECT;
        else result=f_object_lookup(&directory,"hardware-update-key",&key);
    }
    if(result==FR_OK && (key.object.attr&AM_DIR))result=FR_INVALID_OBJECT;
    if(result==FR_OK) {
        mount->bootKeyIdentity=FatObjectIdentity(key);
        mount->bootKeyDirectory=FatObjectIdentity(directory);
    }
    KMutexUnlock(&g_fatLock);
    return result==FR_OK || result==FR_NO_FILE ? 0 : FrToErrno(result);
}

static bool FatObjectPinnedLocked(FatFsMountData* mount,uint64_t identity)
{
    for(auto* object=mount->objects;object;object=object->next)
        if(object->object.identity==identity)return true;
    return false;
}
static int FatInternObjectLocked(FatFsMountData* mount,const FF_OBJECT& location,VfsObject** out)
{
    *out=nullptr;uint64_t identity=FatObjectIdentity(location);
    for(auto* object=mount->objects;object;object=object->next) {
        if(object->object.identity==identity && VfsObjectTryRetain(&object->object)) {
            // Directory entry coordinates may change on rename; its cluster
            // remains authoritative. File renames are blocked while pinned.
            if(location.entry_sector)object->location=location;
            *out=&object->object;return 0;
        }
    }
    auto* object=static_cast<FatPathObject*>(kmalloc(sizeof(FatPathObject)));
    if(!object)return -12;
    *object={{FatObjectOperations(),object,identity,1},mount,location,
             (location.object.attr&AM_DIR)!=0,mount->objects};
    mount->objects=object;*out=&object->object;return 0;
}
static void FatObjectDestroy(VfsObject* object)
{
    auto* retained=static_cast<FatPathObject*>(object->priv);
    KMutexLock(&g_fatLock);
    auto** link=&retained->mount->objects;
    while(*link && *link!=retained)link=&(*link)->next;
    if(*link)*link=retained->next;
    KMutexUnlock(&g_fatLock);kfree(retained);
}
static int FatFlushWritersLocked(FatFsMountData* mount)
{
    for(auto* writer=mount->writableFiles;writer;writer=writer->next) {
        if(writer->imageLease && writer->imageLease->error)return writer->imageLease->error;
        FRESULT result=CheckedFatSync(&writer->fil,false);
        if(result!=FR_OK)return FrToErrno(result);
    }
    return 0;
}
static int FatObjectStat(VfsObject* object,VnodeStat* stat)
{
    if(!stat)return -22;
    auto* retained=static_cast<FatPathObject*>(object->priv);
    KMutexLock(&g_fatLock);
    if(FatBootArtifactDenied(retained->mount,object->identity)) {
        KMutexUnlock(&g_fatLock);return -FVFS_EACCES;
    }
    int error=(retained->location.object.attr&AM_DIR)?0:FatFlushWritersLocked(retained->mount);
    FF_OBJECT live{};
    if(!error) {
        FRESULT result=f_object_info(&retained->location,&live);
        if(result!=FR_OK)error=FrToErrno(result);
    }
    if(!error) {
        *stat={};stat->ino=object->identity;stat->dev=FatDeviceIdentity(live.object.fs);
        stat->isDir=(live.object.attr&AM_DIR)!=0;stat->size=stat->isDir?0:live.object.objsize;
        // Match the legacy Linux-facing 0755 fallback for FAT metadata.
        stat->mode=stat->isDir?0040755:0100755;
        if(FatBootArtifact(retained->mount,object->identity))stat->mode=stat->isDir?0040700:0100600;
        if(live.object.attr&AM_RDO)stat->mode&=~0222;
        if (object == g_bootLocaltime.object) {
            stat->isSymlink = true;
            stat->mode = 0120777;
            stat->size = strlen(g_bootLocaltimeTarget);
        }
    }
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectAccess(VfsObject* object,uint8_t required,bool)
{
    if(required&~7u)return -22;
    if ((required & 2) && static_cast<FatPathObject*>(object->priv)->mount->intrinsicReadOnly) return -30;
    VnodeStat stat{};int error=FatObjectStat(object,&stat);
    if(error)return error;
    // FAT retains Brook's volume policy rather than inventing POSIX owners.
    return (required&2) && !(stat.mode&0222)?-13:0;
}
static int FatObjectChild(VfsObject* object,const char* name,VfsObject** out,bool=false)
{
    if(!out)return -22;
    *out=nullptr;
    auto* retained=static_cast<FatPathObject*>(object->priv);
    if(!retained->directory)return -20;
    KMutexLock(&g_fatLock);
    if(FatBootArtifactDenied(retained->mount,object->identity)) {
        KMutexUnlock(&g_fatLock);return -FVFS_EACCES;
    }
    FF_OBJECT child{};FRESULT result=f_object_lookup(&retained->location,name,&child);
    int error=result!=FR_OK?FrToErrno(result):
        FatBootArtifactDenied(retained->mount,FatObjectIdentity(child))?-FVFS_EACCES:
        FatInternObjectLocked(retained->mount,child,out);
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectParent(VfsObject* object,VfsObject** out,bool=false)
{
    if(!out)return -22;
    *out=nullptr;
    auto* retained=static_cast<FatPathObject*>(object->priv);
    if(!retained->directory)return -20;
    KMutexLock(&g_fatLock);
    FF_OBJECT parent{};FRESULT result=f_object_parent(&retained->location,&parent);
    int error=result==FR_OK?FatInternObjectLocked(retained->mount,parent,out):FrToErrno(result);
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectReadlink(VfsObject* object, char* out, uint32_t capacity)
{
    if (object != g_bootLocaltime.object) return -22;
    uint32_t count = strlen(g_bootLocaltimeTarget);
    if (capacity < count) count = capacity;
    if (count) memcpy(out, g_bootLocaltimeTarget, count);
    return static_cast<int>(count);
}
static Vnode* FatObjectOpen(VfsObject* object,int flags,int* error)
{
    int localError=0;if(!error)error=&localError;*error=0;
    constexpr int allowed=VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND|VFS_O_METADATA|VFS_O_EXEC|VFS_O_STREAM;
    if((flags&~allowed) || ((flags&VFS_O_READWRITE) && !(flags&VFS_O_WRITE)) ||
       ((flags&VFS_O_METADATA) && (flags&~VFS_O_METADATA)) ||
       ((flags&VFS_O_EXEC) && (flags&(VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND)))) {
        *error=-22;return nullptr;
    }
    auto* retained=static_cast<FatPathObject*>(object->priv);
    if ((flags & VFS_O_STREAM) && (flags & ~VFS_O_STREAM)) { *error=-22; return nullptr; }
    if (retained->mount->intrinsicReadOnly && (flags & (VFS_O_WRITE|VFS_O_READWRITE|VFS_O_APPEND))) { *error=-30; return nullptr; }
    const bool directory=retained->directory;
    if(directory && (flags&VFS_O_WRITE)){*error=-21;return nullptr;}
    if(directory && (flags&VFS_O_EXEC)){*error=-13;return nullptr;}
    auto* node=static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    if(!node){*error=-12;return nullptr;}
    *node={};node->refCount=1;node->backendObject=object;
    char writePath[256]{};
    if (flags & VFS_O_WRITE) FatDiagnosticPath(object, nullptr, writePath, sizeof(writePath));
    KMutexLock(&g_fatLock);
    *error=FatBootArtifactDenied(retained->mount,object->identity)?-FVFS_EACCES:
        ((flags&VFS_O_WRITE) && FatFeatureObject(retained->mount,object->identity))?-30:
        FatImageIdentityLeased(retained->mount,object->identity)?-16:FatFlushWritersLocked(retained->mount);
    if(!*error && directory) {
        auto* dir=static_cast<DIR*>(kmalloc(sizeof(DIR)));
        if(!dir)*error=-12;
        else {
            FRESULT result=f_object_opendir(&retained->location,dir);
            if(result!=FR_OK){*error=FrToErrno(result);kfree(dir);}
            else {node->ops=&g_fatDirOps;node->type=VnodeType::Dir;node->priv=dir;}
        }
    } else if(!*error) {
        auto* file=static_cast<FatOpenFile*>(kmalloc(sizeof(FatOpenFile)));
        if(!file)*error=-12;
        else {
            *file={};file->mount=retained->mount;file->streaming=(flags&VFS_O_STREAM)!=0;
            StrCopyLocal(file->writePath, writePath, sizeof(file->writePath));
            BYTE mode=(flags&VFS_O_WRITE)?FA_WRITE:FA_READ;
            if(flags&VFS_O_READWRITE)mode|=FA_READ;
            FRESULT result=f_object_open(&retained->location,&file->fil,mode);
            if(result!=FR_OK){*error=FrToErrno(result);kfree(file);}
            else {
                file->allNext=retained->mount->allFiles;retained->mount->allFiles=file;
                if(mode&FA_WRITE) {
                    file->writable=true;file->next=retained->mount->writableFiles;
                    retained->mount->writableFiles=file;
                }
                node->ops=FatBootArtifact(retained->mount,object->identity)?&g_fatBootArtifactOps:&g_fatFileOps;
                node->type=VnodeType::File;node->priv=&file->fil;
            }
        }
    }
    if(!*error)VfsObjectRetain(object);
    KMutexUnlock(&g_fatLock);
    if(*error){kfree(node);return nullptr;}
    return node;
}
static Vnode* FatObjectCreate(VfsObject* parent,const char* name,int flags,uint16_t,int* error)
{
    int local=0;if(!error)error=&local;*error=0;
    auto* dir=static_cast<FatPathObject*>(parent->priv);
    if(!dir->directory){*error=-20;return nullptr;}
    if(dir->mount->intrinsicReadOnly){*error=-30;return nullptr;}
    // Allocate all objects before publishing the directory entry.
    auto* node=static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    auto* file=static_cast<FatOpenFile*>(kmalloc(sizeof(FatOpenFile)));
    auto* identity=static_cast<FatPathObject*>(kmalloc(sizeof(FatPathObject)));
    if(!node||!file||!identity){kfree(node);kfree(file);kfree(identity);*error=-12;return nullptr;}
    *node={};*file={};node->refCount=1;file->mount=dir->mount;
    FatDiagnosticPath(parent, name, file->writePath, sizeof(file->writePath));
    BYTE mode=(flags&VFS_O_WRITE)?FA_WRITE:FA_READ;if(flags&VFS_O_READWRITE)mode|=FA_READ;
    KMutexLock(&g_fatLock);
    *error=dir->location.object.sclust ? 0 : FatFeatureMutationName(dir->mount,name);
    if(!*error)*error=FatFlushWritersLocked(dir->mount);
    if(!*error){
        FRESULT result=FatCallWithPath(file->writePath, [&] {
            return f_object_create(&dir->location, name, &file->fil, mode);
        });
        if(result!=FR_OK)*error=result==FR_EXIST?-17:FrToErrno(result);
        else {
            dir->mount->backgroundDirty=true;
            FF_OBJECT location{};result=f_object_from_file(&file->fil,&location);
            if(result!=FR_OK){*error=FrToErrno(result);f_close(&file->fil);}
            else {
                uint64_t id=FatObjectIdentity(location);
                if(FatObjectPinnedLocked(dir->mount,id)){*error=-16;f_close(&file->fil);}
                else {
                    *identity={{FatObjectOperations(),identity,id,1},dir->mount,location,false,dir->mount->objects};
                    dir->mount->objects=identity;node->backendObject=&identity->object;
                    file->allNext=dir->mount->allFiles;dir->mount->allFiles=file;
                    // Creation leaves FA_MODIFIED even for an O_RDONLY handle.
                    // Track it until close so aliases flush metadata and failed
                    // closes retain the dirty FIL for checked mount sync.
                    file->writable=true;file->next=dir->mount->writableFiles;dir->mount->writableFiles=file;
                    node->ops=&g_fatFileOps;node->type=VnodeType::File;node->priv=&file->fil;
                }
            }
        }
    }
    KMutexUnlock(&g_fatLock);
    if(*error){kfree(node);kfree(file);kfree(identity);return nullptr;}
    return node;
}
static int FatObjectMkdir(VfsObject* parent,const char* name,uint16_t)
{
    auto* dir=static_cast<FatPathObject*>(parent->priv);
    if(!dir->directory)return -20;
    if(dir->mount->intrinsicReadOnly)return -30;
    KMutexLock(&g_fatLock);
    int error=dir->location.object.sclust ? 0 : FatFeatureMutationName(dir->mount,name);
    if(!error)error=FatFlushWritersLocked(dir->mount);
    if(!error){FRESULT result=f_object_mkdir(&dir->location,name);
        if(result!=FR_OK){error=result==FR_EXIST?-17:FrToErrno(result);
            if(error==-FVFS_EIO)PoisonFatDriveLocked(dir->mount->pdrv,error);}}
    KMutexUnlock(&g_fatLock);return error;
}
// VfsRemoveAt holds exactly one reference to the target while it calls us.
// Any other retained reference or FIL must keep the FAT directory slot alive.
static bool FatMutationBusyLocked(FatFsMountData* mount,uint64_t identity)
{
    if(FatBootArtifactPinned(mount,identity) || FatFeatureObject(mount,identity))return true;
    for(auto* object=mount->objects;object;object=object->next) {
        if(object->object.identity!=identity)continue;
        if(__atomic_load_n(&object->object.references,__ATOMIC_ACQUIRE)!=1)return true;
    }
    for(auto* file=mount->allFiles;file;file=file->allNext) {
        VnodeStat stat{};
        if(!FatFileIdentity(&file->fil,&stat) || stat.ino==identity)return true;
    }
    return false;
}
static int FatObjectRemove(VfsObject* parent,const char* name,bool directory)
{
    auto* dir=static_cast<FatPathObject*>(parent->priv);
    if(!dir->directory)return -20;
    if(dir->mount->intrinsicReadOnly)return -30;
    KMutexLock(&g_fatLock);
    int error=dir->location.object.sclust ? 0 : FatFeatureMutationName(dir->mount,name);
    if(!error)error=FatFlushWritersLocked(dir->mount);
    FF_OBJECT child{};
    if(!error) {
        FRESULT result=f_object_lookup(&dir->location,name,&child);
        if(result!=FR_OK)error=FrToErrno(result);
        else if(bool(child.object.attr&AM_DIR)!=directory)error=directory?-20:-21;
        else if(FatMutationBusyLocked(dir->mount,FatObjectIdentity(child)))error=-16;
        else {
            FatRevokeMediaPublicLocked(dir->mount,FatObjectIdentity(child));
            result=f_object_unlink(&dir->location,name);
            if(result!=FR_OK)error=result==FR_DENIED && directory && !(child.object.attr&AM_RDO)?-39:FrToErrno(result);
        }
        if(error==-FVFS_EIO)PoisonFatDriveLocked(dir->mount->pdrv,error);
    }
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectRename(VfsObject* oldParent,const char* oldName,VfsObject* newParent,const char* newName)
{
    auto* from=static_cast<FatPathObject*>(oldParent->priv);
    auto* to=static_cast<FatPathObject*>(newParent->priv);
    if(!from->directory || !to->directory)return -20;
    if(from->mount!=to->mount)return -18;
    if(from->mount->intrinsicReadOnly)return -30;
    KMutexLock(&g_fatLock);
    int error=to->location.object.sclust ? 0 : FatFeatureMutationName(to->mount,newName);
    if(!error)error=FatFlushWritersLocked(from->mount);
    FF_OBJECT source{},target{};
    if(!error) {
        FRESULT result=f_object_lookup(&from->location,oldName,&source);
        if(result!=FR_OK)error=FrToErrno(result);
    }
    if(!error) {
        FRESULT result=f_object_lookup(&to->location,newName,&target);
        if(result==FR_OK) {
            if(FatObjectIdentity(source)==FatObjectIdentity(target)) {
                KMutexUnlock(&g_fatLock);return 0;
            }
            // Never delete an existing target: FAT cannot provide an atomic
            // replace here, and it may be the leased crash journal.
            error=FatMutationBusyLocked(from->mount,FatObjectIdentity(target))?-16:-95;
        } else if(result!=FR_NO_FILE)error=FrToErrno(result);
    }
    if(!error && FatMutationBusyLocked(from->mount,FatObjectIdentity(source)))error=-16;
    if(!error && (source.object.attr&AM_DIR)) {
        FF_OBJECT ancestor=to->location;
        unsigned depth=0;
        for(;depth<1024;++depth) {
            if(FatObjectIdentity(ancestor)==FatObjectIdentity(source)){error=-22;break;}
            if(!ancestor.object.sclust)break;
            FF_OBJECT parent{};FRESULT result=f_object_parent(&ancestor,&parent);
            if(result!=FR_OK){error=FrToErrno(result);break;}
            ancestor=parent;
        }
        if(!error && depth==1024)error=-40;
    }
    if(!error) {
        FatRevokeMediaPublicLocked(from->mount,FatObjectIdentity(source));
        FRESULT result=f_object_rename(&from->location,oldName,&to->location,newName);
        if(result!=FR_OK)error=result==FR_EXIST?-17:FrToErrno(result);
    }
    if(error==-FVFS_EIO)PoisonFatDriveLocked(from->mount->pdrv,error);
    KMutexUnlock(&g_fatLock);return error;
}
// Current-name reporting by cluster identity. The namespace transaction
// excludes rename; the FAT mutex protects parent scans and the LFN workspace.
// This string is never used to reopen or mutate a retained directory.
// File entry coordinates remain pinned by FatPathOpenLocked. Enumerate only
// that retained parent and match the exact sector/offset, never a cluster alias
// or a reconstructed absolute pathname. Caller holds g_fatLock.
static int FatFileEntryLocked(FatPathObject* retained,FF_OBJECT* parent,char* leaf,uint32_t capacity)
{
    *parent={};leaf[0]=0;
    if(retained->directory)return -20;
    const auto& current=retained->location;
    parent->object=current.object;parent->object.attr=AM_DIR;parent->object.sclust=current.parent_cluster;
    DIR directory{};FRESULT result=f_object_opendir(parent,&directory);
    if(result!=FR_OK)return FrToErrno(result);
    FILINFO entry{};bool found=false;
    for(;;) {
        result=f_readdir(&directory,&entry);
        if(result!=FR_OK || !entry.fname[0])break;
        if((entry.fattrib&AM_DIR) || !strcmp(entry.fname,".") || !strcmp(entry.fname,".."))continue;
        FF_OBJECT candidate{};result=f_object_lookup(parent,entry.fname,&candidate);
        if(result!=FR_OK)break;
        if(candidate.entry_sector==current.entry_sector && candidate.entry_offset==current.entry_offset) {found=true;break;}
    }
    FRESULT closed=f_closedir(&directory);
    if(result!=FR_OK)return FrToErrno(result);
    if(closed!=FR_OK)return FrToErrno(closed);
    if(!found)return -2;
    uint32_t length=strlen(entry.fname);if(length>=capacity)return -36;
    memcpy(leaf,entry.fname,length+1);return 0;
}
static int FatObjectEntryParent(VfsObject* object,VfsObject** out,char* leaf,uint32_t capacity)
{
    if(!out || !leaf || !capacity)return -22;
    *out=nullptr;leaf[0]=0;
    auto* retained=static_cast<FatPathObject*>(object->priv);
    KMutexLock(&g_fatLock);
    FF_OBJECT parent{};int error=FatFileEntryLocked(retained,&parent,leaf,capacity);
    if(!error)error=FatInternObjectLocked(retained->mount,parent,out);
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectPath(VfsObject* object,char* out,uint32_t capacity)
{
    if(!out || capacity<2)return -36;
    out[0]=0;auto* retained=static_cast<FatPathObject*>(object->priv);
    KMutexLock(&g_fatLock);
    auto finish=[&](int error) { KMutexUnlock(&g_fatLock);return error; };
    FF_OBJECT current=retained->location;uint32_t position=capacity-1;out[position]=0;
    if(!retained->directory) {
        FF_OBJECT parent{};char leaf[256];
        if(int error=FatFileEntryLocked(retained,&parent,leaf,sizeof(leaf)))return finish(error);
        uint32_t length=strlen(leaf);if(position<length+1)return finish(-36);
        position-=length;memcpy(out+position,leaf,length);out[--position]='/';current=parent;
    }
    for(uint32_t depth=0;current.object.sclust;++depth) {
        if(depth>=PathMax/2)return finish(-40);
        FF_OBJECT parent{};FRESULT result=f_object_parent(&current,&parent);
        if(result!=FR_OK)return finish(FrToErrno(result));
        if(parent.object.sclust==current.object.sclust)return finish(-40);
        DIR directory{};result=f_object_opendir(&parent,&directory);
        if(result!=FR_OK)return finish(FrToErrno(result));
        FILINFO entry{};bool found=false;
        for(;;) {
            result=f_readdir(&directory,&entry);
            if(result!=FR_OK || !entry.fname[0])break;
            if(!(entry.fattrib&AM_DIR) || !strcmp(entry.fname,".") || !strcmp(entry.fname,".."))continue;
            FF_OBJECT child{};result=f_object_lookup(&parent,entry.fname,&child);
            if(result!=FR_OK)break;
            if(child.object.sclust==current.object.sclust) { found=true;break; }
        }
        const FRESULT closed=f_closedir(&directory);
        if(result!=FR_OK)return finish(FrToErrno(result));
        if(closed!=FR_OK)return finish(FrToErrno(closed));
        if(!found)return finish(-2);
        const uint32_t length=strlen(entry.fname);
        if(position<length+1)return finish(-36);
        position-=length;
        for(uint32_t i=0;i<length;++i)out[position+i]=entry.fname[i];
        out[--position]='/';current=parent;
    }
    if(position==capacity-1)out[--position]='/';
    for(uint32_t i=0;i<capacity-position;++i)out[i]=out[position+i];
    return finish(0);
}
static int FatObjectDirectoryPath(VfsObject* object,char* out,uint32_t capacity)
{
    if(!static_cast<FatPathObject*>(object->priv)->directory)return -20;
    return FatObjectPath(object,out,capacity);
}
static const VfsObjectOps g_fatObjectOps={
    .destroy=FatObjectDestroy,.stat=FatObjectStat,.access=FatObjectAccess,
    .lookup=FatObjectChild,.parent=FatObjectParent,.readlink=FatObjectReadlink,.open=FatObjectOpen,.create=FatObjectCreate,.mkdir=FatObjectMkdir,.remove=FatObjectRemove,.rename=FatObjectRename,
    .directory_path=FatObjectDirectoryPath,.object_path=FatObjectPath,.entry_parent=FatObjectEntryParent,
};
static const VfsObjectOps* FatObjectOperations(){return &g_fatObjectOps;}

static int FatFsAcquireFixedLease(Vnode* node,uint64_t bytes,FatImageLease** out,bool guard)
{
    if(!out)return -22;
    *out=nullptr;
    // Do not admit cached snapshots, directories or the read-only streaming
    // source API. The boot caller opens this RW vnode privately, never as an FD.
    if(!node || node->type!=VnodeType::File || node->ops!=&g_fatFileOps ||
       !node->priv || (guard ? bytes!=128 : (bytes<512 || (bytes&511) || bytes>0xfffffe00ULL)))return -22;
    auto* lease=static_cast<FatImageLease*>(kmalloc(sizeof(FatImageLease)));
    if(!lease)return -12;
    *lease={};
    constexpr uint32_t mapEntries=FAT_IMAGE_MAP_ENTRIES;
    lease->linkMap=static_cast<DWORD*>(kmalloc(mapEntries*sizeof(DWORD)));
    if(!lease->linkMap){kfree(lease);return -12;}
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(node->priv);
    int error=0;VnodeStat identity{};
    if(file->mount->intrinsicReadOnly)error=-30;
    else if(!file->writable || file->streaming || !(file->fil.flag&FA_READ) || !(file->fil.flag&FA_WRITE))error=-22;
    else if(file->closing || file->cacheLoading || file->imageLease ||
            __atomic_load_n(&node->refCount,__ATOMIC_ACQUIRE)!=1)error=-16;
    else if(f_size(&file->fil)!=bytes || !FatFileIdentity(&file->fil,&identity))error=-22;
    if(!error)for(auto* other=file->mount->allFiles;other;other=other->allNext)
        if(other!=file && SameFatFile(&file->fil,&other->fil)){error=-16;break;}
    if(!error) {
        const auto synced=CheckedFatSync(&file->fil,false);
        error=synced==FR_OK?FlushFatDriveLocked(file->mount->pdrv):FrToErrno(synced);
    }
    if(!error) {
        // Fixed ownership lets us safely retain this bounded extent map. Do
        // not repeatedly walk a multi-GB FAT chain for random ext2 blocks.
        const auto mapped=f_object_image_map(&file->fil,lease->linkMap,mapEntries);
        if(mapped!=FR_OK) {
            file->fil.cltbl=nullptr;
            error=mapped==FR_NOT_ENOUGH_CORE?-27:FrToErrno(mapped);
        }
    }
    if(!error) {
        lease->owner=node;lease->bytes=bytes;lease->identity=identity.ino;lease->guard=guard;
        VfsRetain(node);node->ops=&g_fatImageOwnerOps;file->imageLease=lease;
        g_imageLeaseMounts[file->mount->pdrv]=file->mount;
        *out=lease;
    }
    KMutexUnlock(&g_fatLock);
    if(error){kfree(lease->linkMap);kfree(lease);}
    return error;
}

int FatFsAcquireImageLease(Vnode* node,uint64_t bytes,FatImageLease** out)
{return FatFsAcquireFixedLease(node,bytes,out,false);}
int FatFsAcquireGuardLease(Vnode* node,FatImageLease** out)
{return FatFsAcquireFixedLease(node,128,out,true);}

// All mutable FIL cursor state is serialized, but offsets belong to each
// caller. Limit each FAT critical section to64KiB. FatFs owns the partial-sector
// buffer and RMW under this same mutex. Callers cannot grow the fixed file or
// wrap FSIZE_t.
static int FatImageTransfer(FatImageLease* lease,uint64_t offset,void* data,uint32_t bytes,bool write)
{
    if(!lease || (!data && bytes) || bytes>65536 || offset>lease->bytes || bytes>lease->bytes-offset)return -22;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(lease->owner->priv);
    int error=lease->error;
    if(!error && file->imageLease!=lease)error=-22;
    if(!error && bytes) {
        UINT done=0;
        FRESULT status = FatCallWithPath(file->writePath, [&] {
            auto seek = f_lseek(&file->fil, static_cast<FSIZE_t>(offset));
            if (seek != FR_OK) return seek;
            return write ? f_write(&file->fil, data, bytes, &done) : f_read(&file->fil, data, bytes, &done);
        });
        if(status!=FR_OK)error=FrToErrno(status);
        else if(done!=bytes || f_size(&file->fil)!=lease->bytes)error=-5;
        if(error)lease->error=error;
    }
    KMutexUnlock(&g_fatLock);
    return error?error:static_cast<int>(bytes);
}
int FatFsImageRead(FatImageLease* lease,uint64_t offset,void* out,uint32_t bytes)
{return FatImageTransfer(lease,offset,out,bytes,false);}
int FatFsImageWrite(FatImageLease* lease,uint64_t offset,const void* in,uint32_t bytes)
{return FatImageTransfer(lease,offset,const_cast<void*>(in),bytes,true);}
int FatFsImageFlush(FatImageLease* lease)
{
    if(!lease)return -22;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(lease->owner->priv);
    int error=lease->error;
    if(!error) {
        const auto synced=CheckedFatSync(&file->fil,false);
        error=synced==FR_OK?FlushFatDriveLocked(file->mount->pdrv):FrToErrno(synced);
        if(error)lease->error=error;
    }
    KMutexUnlock(&g_fatLock);
    return error;
}
int FatFsGuardFlushReadback(FatImageLease* lease,void* out)
{
    if(!lease || !out || !lease->guard)return -22;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(lease->owner->priv);
    int error=lease->error;
    if(!error && (file->imageLease!=lease || file->fil.cltbl!=lease->linkMap))error=-22;
    if(!error) {
        auto result=CheckedFatSync(&file->fil,false);
        error=result==FR_OK?FlushFatDriveLocked(file->mount->pdrv):FrToErrno(result);
        if(!error) {
            result=f_object_guard_readback(&file->fil,static_cast<BYTE*>(out));
            if(result!=FR_OK)error=FrToErrno(result);
        }
    }
    if(error)lease->error=error;
    KMutexUnlock(&g_fatLock);return error;
}
static int FatFsImageSectorMap(FatImageLease* lease,uint64_t* out,uint32_t sectors)
{
    if(!out || !sectors || sectors>PanicJournalSectors)return -22;
    memset(out,0,uint64_t(sectors)*sizeof(*out));
    if(!lease ||
       lease->guard || lease->bytes!=uint64_t(sectors)*512)return -22;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(lease->owner->priv);
    int error=lease->error;
    if(!error && (file->imageLease!=lease || file->fil.cltbl!=lease->linkMap))error=-22;
    if(!error) {
        const auto result=f_object_image_sectors(&file->fil,FAT_IMAGE_MAP_ENTRIES,out,sectors);
        if(result!=FR_OK)error=FrToErrno(result);
    }
    if(error)lease->error=error;
    KMutexUnlock(&g_fatLock);return error;
}
int FatFsGuardPairValidate(FatImageLease* first,FatImageLease* second)
{
    if(!first || !second || first==second || !first->guard || !second->guard)return -22;
    KMutexLock(&g_fatLock);
    auto* a=static_cast<FatOpenFile*>(first->owner->priv);
    auto* b=static_cast<FatOpenFile*>(second->owner->priv);
    int error=first->error ? first->error : second->error;
    if(!error && (a->imageLease!=first || b->imageLease!=second ||
                  a->fil.cltbl!=first->linkMap || b->fil.cltbl!=second->linkMap ||
                  a->mount!=b->mount || a->fil.obj.fs!=b->fil.obj.fs ||
                  first->identity==second->identity))error=-22;
    LBA_t as=0,bs=0;
    if(!error) {
        const auto result=f_object_guard_sector(&a->fil,&as);
        if(result!=FR_OK) {error=FrToErrno(result);first->error=error;}
    }
    if(!error) {
        const auto result=f_object_guard_sector(&b->fil,&bs);
        if(result!=FR_OK) {error=FrToErrno(result);second->error=error;}
    }
    if(!error && as==bs)error=-22;
    KMutexUnlock(&g_fatLock);return error;
}
int FatFsPrivateRecoveryInspect(FatPrivateMount* session,void* first128,void* second128)
{
    const uintptr_t first=reinterpret_cast<uintptr_t>(first128),second=reinterpret_cast<uintptr_t>(second128);
    if(!session || !session->mount || !first || !second || first>~uintptr_t{0}-128 ||
       second>~uintptr_t{0}-128 || (first<second+128 && second<first+128) ||
       __atomic_exchange_n(&session->inspected,true,__ATOMIC_ACQ_REL))return -22;
    const char* paths[2]={"/RECOVERY/GUARD0.BIN","/RECOVERY/GUARD1.BIN"};
    void* buffers[2]={first128,second128};
    for(unsigned i=0;i<2;++i) {
        session->nodes[i]=FatFsOpen(session->mount,session->mount->pdrv,paths[i],VFS_O_WRITE|VFS_O_READWRITE);
        if(!session->nodes[i])return -2;
        const int error=FatFsAcquireGuardLease(session->nodes[i],&session->leases[i]);
        if(error)return error;
    }
    int error=FatFsGuardPairValidate(session->leases[0],session->leases[1]);
    for(unsigned i=0;!error && i<2;++i)error=FatFsGuardFlushReadback(session->leases[i],buffers[i]);
    session->inspectionSucceeded=!error;
    return error;
}
int FatFsJournalSectorMap(FatImageLease* lease,uint64_t* out,uint32_t sectors)
{
    return sectors==PanicJournalSectors?FatFsImageSectorMap(lease,out,sectors):-22;
}
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
int FatFsPrivateRecoveryPinJournal(FatPrivateMount* session)
{
    if(!session || !session->mount || !session->inspected ||
       __atomic_exchange_n(&session->journalAttempted,true,__ATOMIC_ACQ_REL))return -22;
    session->journalNode=FatFsOpen(session->mount,session->mount->pdrv,"/PANIC.BIN",VFS_O_WRITE|VFS_O_READWRITE);
    if(!session->journalNode)return -2;
    const int acquired=FatFsAcquireImageLease(session->journalNode,uint64_t(PanicJournalSectors)*512,&session->journalLease);
    if(acquired)return acquired;
    uint64_t sectors[PanicJournalSectors]{};
    int error=FatFsJournalSectorMap(session->journalLease,sectors,PanicJournalSectors);
    if(error)return error;
    struct Reader {
        FatImageLease* lease;
        bool read(uint32_t sector,uint8_t* out) {
            return sector<PanicJournalSectors && FatFsImageRead(lease,uint64_t(sector)*512,out,512)==512;
        }
    } reader{session->journalLease};
    PanicJournalRecord a{},b{};
    if(PanicJournalInspect(reader,0,a)!=PanicJournalResult::Ok ||
       PanicJournalInspect(reader,1,b)!=PanicJournalResult::Ok ||
       !PanicJournalWritable(a,b))return -22;
    // The lease is retained for the boot, including all later failures.
    // Confirm normal FAT aliases cannot reopen or remove this object.
    auto* alias=FatFsOpen(session->mount,session->mount->pdrv,"/panic.bin",VFS_O_STREAM);
    if(alias) {VfsRelease(alias);return -16;}
    if(FatFsUnlink(session->mount,session->mount->pdrv,"/PANIC.BIN")!=-16 ||
       FatFsRename(session->mount,session->mount->pdrv,"/PANIC.BIN","/PANIC2.BIN")!=-16)return -16;
    session->journalReady=true;
    return 0;
}
#if defined(BROOK_SSD_GUARD_PENDING_TEST)
int FatFsPrivateRecoveryArmJournalTest(FatPrivateMount* session)
{
    if(!session || !session->mount || !session->inspectionSucceeded || !session->journalReady ||
       !__atomic_load_n(&session->journalPublished,__ATOMIC_ACQUIRE) || !session->journalLease)return -22;
    Device* device=FatFsImageLeaseDevice(session->journalLease);
    uint64_t sectors[PanicJournalSectors]{};
    if(!device || FatFsJournalSectorMap(session->journalLease,sectors,PanicJournalSectors))return -5;
    return AhciSystemGuardPanicTestArm(device,sectors,PanicJournalSectors)?0:-13;
}
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY)
int FatFsPrivateRecoveryReadPanic(FatPrivateMount* session,uint8_t* out,uint32_t capacity,
                                  uint64_t* sequence,uint32_t* bytes,uint32_t* crc,unsigned rank)
{
    if(!session || !session->journalReady || !session->journalLease || !out || !sequence || !bytes || !crc)return -22;
    *sequence=0;*bytes=0;*crc=0;
    struct Reader {
        FatImageLease* lease;
        bool read(uint32_t sector,uint8_t* output) {
            return sector<PanicJournalSectors && FatFsImageRead(lease,uint64_t(sector)*512,output,512)==512;
        }
    } reader{session->journalLease};
    PanicJournalRecord record{};const auto result=PanicJournalReadRanked(reader,out,capacity,record,rank);
    if(result!=PanicJournalResult::Ok)return result==PanicJournalResult::NoValidRecord?-2:-5;
    *sequence=record.sequence;*bytes=record.bytes;*crc=record.checksum;return 0;
}
int FatFsPrivateRecoveryArmJournal(FatPrivateMount* session)
{
    if(!session || !session->mount || !session->inspectionSucceeded || !session->journalReady || !session->journalLease)return -22;
    Device* device=FatFsImageLeaseDevice(session->journalLease);
    uint64_t sectors[PanicJournalSectors]{};
    if(!device || FatFsJournalSectorMap(session->journalLease,sectors,PanicJournalSectors))return -5;
    return AhciSystemGuardPanicRecoveryArm(device,sectors,PanicJournalSectors)?0:-13;
}
namespace {
template <unsigned Count>
struct FixedRecoverySectorIo {
    static constexpr unsigned SectorBytes = 512;
    Device* device;
    const uint64_t (&sectors)[Count];
    bool read(unsigned slot,uint8_t* out) const {
        return slot<Count && device->ops->read(device,sectors[slot]*SectorBytes,
                     out,SectorBytes)==int(SectorBytes);
    }
    bool write(unsigned slot,const uint8_t* in) const {
        return slot<Count && DeviceWrite(device,sectors[slot]*SectorBytes,
                     in,SectorBytes)==int(SectorBytes);
    }
    bool flush() const {return DeviceFlush(device)==0;}
};
using SlotHealthSectorIo = FixedRecoverySectorIo<GuardSlotCount>;
static_assert(SlotHealthSectorIo::SectorBytes == GuardSlotSectorBytes);

struct GuardFatLock {
    GuardFatLock() { KMutexLock(&g_fatLock); }
    ~GuardFatLock() { KMutexUnlock(&g_fatLock); }
};

using SlotSelectors = uint8_t[BROOK_UPDATE_ONLINE_SLOTS][BROOK_UPDATE_RECORD_BYTES];

int OpenSlotFileLocked(FatPrivateMount* session,const char* path,FIL& file)
{
    char fatPath[256];
    if(!BuildFatPath(fatPath,sizeof(fatPath),session->mount->pdrv,path))return -36;
    const auto opened=f_open(&file,fatPath,FA_READ);
    if(opened!=FR_OK)return FrToErrno(opened);
    // Private recovery has no VFS clients. A failed desktop handoff may have
    // published /media/system. A live writer could otherwise retain a cached
    // sector even with every pathname operation locked.
    for(auto* handle=session->mount->writableFiles;handle;handle=handle->next) {
        if(!SameFatFile(&file,&handle->fil))continue;
        f_close(&file);
        return -16;
    }
    return 0;
}

int ReadSlotSelectorsLocked(FatPrivateMount* session,SlotSelectors& records)
{
    constexpr const char* paths[]={"/UPDATES/SELECT0.BIN","/UPDATES/SELECT1.BIN","/UPDATES/SELECT2.BIN"};
    for(unsigned i=0;i<BROOK_UPDATE_ONLINE_SLOTS;++i) {
        FIL file{};
        const int opened=OpenSlotFileLocked(session,paths[i],file);
        if(opened==-FVFS_ENOENT)continue; // Loader ignores an absent selector.
        if(opened)return opened;
        const bool exact=f_size(&file)==sizeof(records[i]);
        UINT bytes=0;
        const auto read=exact?f_read(&file,records[i],sizeof(records[i]),&bytes):FR_OK;
        const auto closed=f_close(&file);
        if(read!=FR_OK)return FrToErrno(read);
        if(exact && bytes!=sizeof(records[i]))return -5;
        if(closed!=FR_OK)return FrToErrno(closed);
    }
    return 0;
}

int ReadSlotStateLocked(FatPrivateMount* session,const SlotHealthSectorIo& io,
                         SlotSelectors& records,GuardSlotJournal& journal,GuardRecoverySlotState& out)
{
    if(!session->slotHealthReady || session->slotHealthLease->error ||
       session->mount->deferredCloseError)return -5;
    if(!GuardSlotRead(io,session->slotHealthDisk,journal))return -117;
    if(const int error=ReadSlotSelectorsLocked(session,records))return error;
    unsigned order[BROOK_UPDATE_ONLINE_SLOTS];
    const int count=BrookUpdateOrder(records,BROOK_UPDATE_ONLINE_SLOTS,order);
    if(count<0)return -117;
    if(!count)return -FVFS_ENOENT;
    GuardSlotHealth health=journal.health;
    bool hasThird=false;
    for(int i=0;i<count;++i)hasThird|=BrookUpdateGet32(records[order[i]]+16)==2;
    if(hasThird) {
        FIL bank{};
        const char* path=session->slotHealthThird?"/RECOVERY/BOOTSTAT.BIN":"/RECOVERY/BOOTST3.BIN";
        if(const int error=OpenSlotFileLocked(session,path,bank))return error;
        struct Reader {
            FIL& bank;
            bool read(unsigned index,uint8_t* output) const {
                UINT bytes=0;
                return f_lseek(&bank,GuardSlotSectorBytes*index)==FR_OK &&
                       f_read(&bank,output,GuardSlotSectorBytes,&bytes)==FR_OK && bytes==GuardSlotSectorBytes;
            }
        } reader{bank};
        GuardSlotJournal companion;
        const bool valid=f_size(&bank)==GuardSlotCount*GuardSlotSectorBytes &&
                         GuardSlotRead(reader,session->slotHealthDisk,companion);
        if(f_close(&bank)!=FR_OK)return -5;
        if(!valid)return -117;
        if(session->slotHealthThird) {
            health=companion.health;
            health.slots[2]=journal.health.slots[0];
        } else health.slots[2]=companion.health.slots[0];
    }
    out.sequence=journal.health.sequence;
    out.newestGeneration=BrookUpdateGet64(records[order[0]]+8);
    for(int i=0;i<count;++i) {
        const auto& record=records[order[i]];
        BootGuardSlot key{};
        key.slot=BrookUpdateGet32(record+16);
        key.generation=BrookUpdateGet64(record+8);
        BrookUpdateHash(record,sizeof(record),key.selectorDigest);
        out.generations[key.slot]=key.generation;
        memcpy(out.selectorDigests[key.slot],key.selectorDigest,sizeof(key.selectorDigest));
        if(GuardSlotMatches(health,key)) {
            out.starts[key.slot]=health.slots[key.slot].starts;
            out.profileRejected[key.slot]=health.slots[key.slot].profileRejected;
        }
    }
    return 0;
}
}
int FatFsPrivateRecoveryPinSlotHealth(FatPrivateMount* session, const char (&identity)[97], bool third)
{
    if (!session || !session->inspectionSucceeded || session->slotHealthInspected) return -22;
    session->slotHealthInspected = true;
    session->slotHealthThird = third;
    const auto path = third?"/RECOVERY/BOOTST3.BIN":"/RECOVERY/BOOTSTAT.BIN";
    char fatPath[256];
    if(!BuildFatPath(fatPath,sizeof(fatPath),session->mount->pdrv,path))return -36;
    FILINFO info{};
    KMutexLock(&g_fatLock);
    const auto stat = f_stat(fatPath, &info);
    KMutexUnlock(&g_fatLock);
    // The existing guard inspection already proved the parent directory.
    // f_stat distinguishes a missing file from an unreadable directory or
    // metadata. No mount has been published, so nobody can race our open.
    if (stat == FR_NO_FILE) return third?-22:1;
    if (stat != FR_OK) return FrToErrno(stat);
    if (info.fattrib & AM_DIR) return -22;
    if (!info.fsize) return third?-22:1; // Legacy interrupted A/B provisioning.
    if (info.fsize != GuardSlotCount * GuardSlotSectorBytes) return -22;

    auto* node = FatFsOpen(session->mount, session->mount->pdrv, path, VFS_O_WRITE | VFS_O_READWRITE);
    if (!node) return -5;
    const int pinned = FatFsAcquireImageLease(node, GuardSlotCount * GuardSlotSectorBytes,
                                              &session->slotHealthLease);
    VfsRelease(node);
    if (pinned) return pinned;
    auto* device = FatFsImageLeaseDevice(session->slotHealthLease);
    auto& sectors = session->slotHealthSectors;
    if (!device || device != FatFsImageLeaseDevice(session->leases[0]) ||
        !device->ops->read || DeviceBlockSize(device) != GuardSlotSectorBytes ||
        FatFsImageSectorMap(session->slotHealthLease, sectors, GuardSlotCount)) return -5;
    const auto blocks = DeviceBlockCount(device);
    if (!sectors[0] || !sectors[1] || sectors[0] >= blocks || sectors[1] >= blocks ||
        sectors[0] == sectors[1]) return -22;

    // The independent FAT checker has excluded cross-links across the
    // volume. Recheck the extents of the other direct writers as well.
    if (session->journalReady) {
        uint64_t panicSectors[PanicJournalSectors]{};
        if (FatFsJournalSectorMap(session->journalLease, panicSectors, PanicJournalSectors)) return -5;
        for (const auto sector : sectors)
            for (const auto panic : panicSectors) if (sector == panic) return -22;
    }
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    if (session->acShutdownReady)
        for (const auto sector : sectors)
            for (const auto power : session->acShutdownSectors) if (sector == power) return -22;
#endif

    BrookUpdateHash(reinterpret_cast<const uint8_t*>(identity), 96, session->slotHealthDisk);
    SlotHealthSectorIo io{device, sectors};
    GuardSlotJournal journal;
    if (!GuardSlotRead(io, session->slotHealthDisk, journal)) return -117;
    session->slotHealthReady = true;
    return 0;
}

int FatFsPrivateRecoverySlotStatus(FatPrivateMount* session,GuardRecoverySlotState& out)
{
    out={};
    auto* device=session?FatFsImageLeaseDevice(session->slotHealthLease):nullptr;
    if(!device)return -11;
    GuardFatLock lock;
    SlotHealthSectorIo io{device,session->slotHealthSectors};
    SlotSelectors records{};
    GuardSlotJournal journal;
    return ReadSlotStateLocked(session,io,records,journal,out);
}

int FatFsPrivateRecoveryRetryRepairedProfile(FatPrivateMount* session,const GuardRecoverySlotState& observed)
{
    auto* device=session?FatFsImageLeaseDevice(session->slotHealthLease):nullptr;
    if(!device)return -11;
    GuardFatLock lock;
    SlotHealthSectorIo io{device,session->slotHealthSectors};
    SlotSelectors records{};
    GuardRecoverySlotState current{};
    GuardSlotJournal journal;
    if(const int error=ReadSlotStateLocked(session,io,records,journal,current))return error;
    if(current.sequence!=observed.sequence ||
       current.newestGeneration!=observed.newestGeneration ||
       memcmp(current.generations,observed.generations,sizeof(current.generations)) ||
       memcmp(current.selectorDigests,observed.selectorDigests,sizeof(current.selectorDigests)))return -116;
    if(current.generations[2])return -116; // Legacy cross-slot repair touches only the A/B health bank.
    const unsigned newest=current.generations[0]==current.newestGeneration?0:1;
    const unsigned previous=1-newest;
    BootGuardSlot a{current.generations[newest],newest,0,{}};
    BootGuardSlot b{current.generations[previous],previous,0,{}};
    memcpy(a.selectorDigest,current.selectorDigests[newest],sizeof(a.selectorDigest));
    memcpy(b.selectorDigest,current.selectorDigests[previous],sizeof(b.selectorDigest));
    if(!GuardSlotRetryRepairedProfile(journal.health,a,b))return -116;
    if(GuardSlotWrite(io,session->slotHealthDisk,journal.health))return 0;
    session->slotHealthReady=false;
    return -5;
}

#if defined(BROOK_SSD_GUARDED_DESKTOP)
int FatFsPrivateRecoveryCheckPinnedSlotHealth(FatPrivateMount* session,const uint8_t (&digest)[32])
{
    if(!session || !session->mount)return -11;
    auto* mount=session->mount;
    GuardFatLock lock;
    auto* lease=session->slotHealthLease;
    if(!lease)return 0; // Legacy loader or journal provisioned during this boot.
    auto* file=lease->owner?static_cast<FatOpenFile*>(lease->owner->priv):nullptr;
    if(!session->slotHealthReady || lease->error || mount->deferredCloseError ||
       !file || file->imageLease!=lease || file->mount!=mount || file->fil.cltbl!=lease->linkMap ||
       lease->guard || lease->bytes!=GuardSlotCount*GuardSlotSectorBytes)return -5;
    if(!BrookUpdateEqual(session->slotHealthDisk,digest,sizeof(digest)))return -116;
    // FatFs may synchronize a dirty shared window on lookup. A proof must
    // not trigger that write. Resolve metadata without opening the file.
    if(mount->fs.wflag)return -11;
    FF_OBJECT root{},directory{},journalFile{};
    auto looked=f_object_root(&mount->fs,&root);
    if(looked==FR_OK)looked=f_object_lookup(&root,"RECOVERY",&directory);
    if(looked==FR_OK)looked=f_object_lookup(&directory,session->slotHealthThird?"BOOTST3.BIN":"BOOTSTAT.BIN",&journalFile);
    if(looked!=FR_OK)return FrToErrno(looked);
    // The child itself cannot be renamed while pinned, but a parent rename
    // followed by recreation can put another file at the canonical spelling.
    if((journalFile.object.attr&AM_DIR) || journalFile.object.objsize!=lease->bytes ||
       FatObjectIdentity(journalFile)!=lease->identity ||
       journalFile.object.sclust!=file->fil.obj.sclust)return -116;
    auto* device=FatFsBoundDevice(mount->pdrv);
    if(!device || !device->ops || !device->ops->read)return -5;
    struct Readback {
        SlotHealthSectorIo io;
        bool failed=false;
        bool read(unsigned slot,uint8_t* bytes) {
            const bool ok=io.read(slot,bytes);
            failed|=!ok;
            return ok;
        }
    } readback{{device,session->slotHealthSectors}};
    GuardSlotJournal journal;
    const bool valid=GuardSlotRead(readback,session->slotHealthDisk,journal);
    if(readback.failed)return -5;
    return valid?BROOK_ESP_GUARD_PINNED_SLOT_HEALTH:-117;
}

int FatFsPrivateRecoveryStartSlot(FatPrivateMount* session, const BootGuardSlot& slot,
                                  uint32_t& starts, bool& newGeneration)
{
    starts = 0;
    newGeneration = false;
    if (!session || !GuardSlotKeyValid(slot) || session->slotHealthThird!=(slot.slot==2)) return -22;
    auto* device = FatFsImageLeaseDevice(session->slotHealthLease);
    if (!device) return -5;
    GuardFatLock lock;
    if (!session->slotHealthReady || session->slotHealthLease->error ||
        session->slotStartSequence) return -22;
    SlotHealthSectorIo io{device, session->slotHealthSectors};
    GuardSlotJournal journal;
    if (!GuardSlotRead(io, session->slotHealthDisk, journal)) {
        session->slotHealthReady = false;return -117;
    }
    const auto bankKey=GuardSlotBankKey(slot);
    const bool first = !GuardSlotMatches(journal.health, bankKey);
    if (!GuardSlotStart(journal.health, bankKey)) return -13;
    if (!GuardSlotWrite(io, session->slotHealthDisk, journal.health)) {
        session->slotHealthReady = false;return -5;
    }
    session->slotHealthKey = bankKey;
    session->slotStartSequence = journal.health.sequence + 1;
    starts = journal.health.slots[bankKey.slot].starts;
    newGeneration = first;
    return 0;
}

int FatFsPrivateRecoveryRejectSlotModule(FatPrivateMount* session, const BootGuardSlot& slot)
{
    if (!session || slot.slot > 1 || session->slotHealthThird) return -22;
    auto* device = FatFsImageLeaseDevice(session->slotHealthLease);
    if (!device) return -5;
    GuardFatLock lock;
    SlotHealthSectorIo io{device, session->slotHealthSectors};
    SlotSelectors records{};
    GuardSlotJournal journal;
    GuardRecoverySlotState state{};
    if (const int error = ReadSlotStateLocked(session, io, records, journal, state)) return error;
    if (state.sequence != session->slotStartSequence || state.generations[2] ||
        state.newestGeneration != slot.generation || state.generations[slot.slot] != slot.generation ||
        !BrookUpdateEqual(state.selectorDigests[slot.slot], slot.selectorDigest, sizeof(slot.selectorDigest)))
        return -116;
    const unsigned previous = 1 - slot.slot;
    BootGuardSlot fallback{state.generations[previous], previous, 0, {}};
    memcpy(fallback.selectorDigest, state.selectorDigests[previous], sizeof(fallback.selectorDigest));
    if (!GuardSlotRejectRequiredModule(journal.health, slot, fallback)) return -13;
    if (!GuardSlotWrite(io, session->slotHealthDisk, journal.health)) {
        session->slotHealthReady = false;
        return -5;
    }
    session->slotStartSequence = 0;
    return 0;
}

int FatFsPrivateRecoveryFinishSlot(FatPrivateMount* session, GuardSlotCompletion completion)
{
    if (!session) return -22;
    auto* device = FatFsImageLeaseDevice(session->slotHealthLease);
    if (!device) return -5;
    GuardFatLock lock;
    if (!session->slotHealthReady || session->slotHealthLease->error ||
        !session->slotStartSequence) return -22;
    SlotHealthSectorIo io{device, session->slotHealthSectors};
    GuardSlotJournal journal;
    if (!GuardSlotRead(io, session->slotHealthDisk, journal)) return -117;
    if (journal.health.sequence != session->slotStartSequence) return -116;
    const bool recorded = completion == GuardSlotCompletion::CheckedShutdown
        ? GuardSlotWithdrawStart(journal.health, session->slotHealthKey)
        : GuardSlotFinish(journal.health, session->slotHealthKey,
                          completion == GuardSlotCompletion::ProfileRejected);
    if (!recorded) return -13;
    if (GuardSlotWrite(io, session->slotHealthDisk, journal.health)) return 0;
    session->slotHealthReady = false;
    return -5;
}

namespace {
using AcShutdownSectorIo = FixedRecoverySectorIo<AcShutdownSlots>;
static_assert(AcShutdownSectorIo::SectorBytes == AcShutdownSectorBytes);
}
int FatFsPrivateRecoveryBootModuleFailure(FatPrivateMount* session, BootModuleFailureRecord& record, bool write)
{
    if (!session || !session->mount || !session->inspectionSucceeded || !session->journalReady)
        return -FVFS_EINVAL;
    const uint8_t drive = session->mount->pdrv;
    char path[] = "0:/BOOTFAIL.BIN";
    path[0] += drive;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&record);
    uint8_t stored[sizeof(record) + 1]{};
    UINT count = 0;
    KMutexLock(&g_fatLock);
    const bool written = !write || (PrivateCatalogWrite(path, bytes, sizeof(record)) && FatFsFlushDrive(drive) == 0);
    const bool read = written && PrivateBootReadSmall(path, stored, sizeof(stored), count) == FR_OK &&
        count == sizeof(record);
    KMutexUnlock(&g_fatLock);
    if (!read) return -FVFS_EIO;
    if (write) return memcmp(bytes, stored, sizeof(record)) ? -FVFS_EIO : 0;
    memcpy(&record, stored, sizeof(record));
    return 0;
}

int FatFsPrivateRecoveryPinAcShutdown(FatPrivateMount* session,AcShutdownRecord& previous)
{
    previous={};
    if(!session || !session->inspectionSucceeded || !session->journalReady || session->acShutdownLease)
        return -22;
    auto* node=FatFsOpen(session->mount,session->mount->pdrv,"/RECOVERY/POWER.BIN",VFS_O_WRITE|VFS_O_READWRITE);
    if(!node)return -2;
    const int pinned=FatFsAcquireImageLease(node,AcShutdownSlots*AcShutdownSectorBytes,&session->acShutdownLease);
    VfsRelease(node);
    if(pinned)return pinned;
    auto* device=FatFsImageLeaseDevice(session->acShutdownLease);
    if(!device || device!=FatFsImageLeaseDevice(session->journalLease) ||
       !device->ops->read || DeviceBlockSize(device)!=AcShutdownSectorBytes ||
       FatFsImageSectorMap(session->acShutdownLease,session->acShutdownSectors,AcShutdownSlots))return -5;
    const auto blocks=DeviceBlockCount(device);
    const auto& sectors=session->acShutdownSectors;
    if(!sectors[0] || !sectors[1] || sectors[0]>=blocks || sectors[1]>=blocks || sectors[0]==sectors[1])return -22;
    AcShutdownSectorIo io{device,sectors};
    AcShutdownSelection selection{};
    if(!AcShutdownRead(io,selection) || selection.kind[0]==AcShutdownSlotKind::Foreign ||
       selection.kind[1]==AcShutdownSlotKind::Foreign)return -22;
    previous=selection.latest;
    session->acShutdownReady=true;
    return 0;
}
bool FatFsPrivateRecoveryWriteAcShutdown(FatPrivateMount* session,const char (&bootId)[33])
{
    if(!session || !session->acShutdownReady || !DeviceFinalSyncOwner())return false;
    auto* device=FatFsImageLeaseDevice(session->acShutdownLease);
    if(!AhciSystemGuardShutdownClean(device))return false;
    AcShutdownSectorIo io{device,session->acShutdownSectors};
    return AcShutdownWrite(io,bootId);
}
#endif
#endif
#endif
#if defined(BROOK_SSD_GUARD_TRANSACTION)
bool FatFsPrivateRecoveryGeometryMatches(FatPrivateMount* session,const GuardFatProfile& p) {
    if(!session || !session->mount || (p.type!=16 && p.type!=32))return false;
    const auto& fs=session->mount->fs;
    return fs.fs_type==(p.type==16?FS_FAT16:FS_FAT32) && fs.volbase==0 &&
        fs.fatbase==p.fatStart && fs.fsize==p.fatSectors && fs.database==p.dataStart &&
        fs.csize==p.sectorsPerCluster && fs.n_fatent==p.clusters+2 &&
        fs.n_rootdir==p.rootEntries && fs.n_fats==2 &&
        fs.dirbase==(p.type==32?p.rootCluster:p.fatStart+2*p.fatSectors);
}
int FatFsPrivateRecoveryTestPending(FatPrivateMount* session,const char* identity,uint32_t failAt) {
    if(!session || !session->mount || !session->inspected || !session->leases[0] || !session->leases[1] ||
       __atomic_exchange_n(&session->pendingAttempted,true,__ATOMIC_ACQ_REL))return 0;
    struct Io {
        FatPrivateMount* session;uint32_t failAt,operation=0;
        bool Step() {return ++operation!=failAt;}
        bool Read(unsigned i,uint8_t* out,unsigned size) {
            return Step() && i<2 && size==128 && !FatFsGuardFlushReadback(session->leases[i],out);
        }
        bool Write(unsigned i,const uint8_t* bytes,unsigned size) {
            return Step() && i<2 && size==128 && FatFsImageWrite(session->leases[i],0,bytes,size)==128;
        }
        bool Sync(unsigned i) {return Step() && i<2 && !FatFsImageFlush(session->leases[i]);}
        bool Flush() {return Step() && !FatFsSync(session->mount);}
    } io{session,failAt};
    const auto result=BrookGuardBeginRepair(io,identity);
#if defined(BROOK_SSD_GUARD_COMPLETION)
    session->pendingSucceeded=result==BrookGuardBeginResult::PendingDurable;
#endif
    return result==BrookGuardBeginResult::PendingDurable?2:result==BrookGuardBeginResult::Uncertain?1:0;
}
#if defined(BROOK_SSD_AUTO_RECOVERY)
int FatFsPrivateRecoveryBeginAttempt(FatPrivateMount* session,const char* identity,uint8_t* expected) {
    if(!session || !session->mount || !session->inspected || !session->leases[0] || !session->leases[1] ||
       !expected || __atomic_exchange_n(&session->repairAttempted,true,__ATOMIC_ACQ_REL))return 0;
    struct Io {
        FatPrivateMount* session;
        bool Read(unsigned i,uint8_t* out,unsigned size) {return i<2 && size==128 && !FatFsGuardFlushReadback(session->leases[i],out);}
        bool Write(unsigned i,const uint8_t* in,unsigned size) {return i<2 && size==128 && FatFsImageWrite(session->leases[i],0,in,size)==128;}
        bool Sync(unsigned i) {return i<2 && !FatFsImageFlush(session->leases[i]);}
        bool Flush() {return !FatFsSync(session->mount);}
    } io{session};
    const auto result=BrookGuardBeginAttempt(io,identity,2,expected);
    session->pendingSucceeded=result==BrookGuardAttemptResult::PendingDurable;
    return result==BrookGuardAttemptResult::PendingDurable?2:result==BrookGuardAttemptResult::Uncertain?1:
           result==BrookGuardAttemptResult::Exhausted?3:0;
}
#endif
#if defined(BROOK_SSD_GUARD_COMPLETION)
int FatFsPrivateRecoveryTestComplete(FatPrivateMount* session,const char* identity,const uint8_t* pending,uint32_t failAt) {
    if(!session || !session->mount || !session->pendingSucceeded || !pending ||
       __atomic_exchange_n(&session->completionAttempted,true,__ATOMIC_ACQ_REL))return 0;
    struct Io {
        FatPrivateMount* session;uint32_t failAt,operation=0;
        bool Step() {return ++operation!=failAt;}
        bool Read(unsigned i,uint8_t* out,unsigned size) {
            return Step() && i<2 && size==128 && !FatFsGuardFlushReadback(session->leases[i],out);
        }
        bool Write(unsigned i,const uint8_t* bytes,unsigned size) {
            return Step() && i<2 && size==128 && FatFsImageWrite(session->leases[i],0,bytes,size)==128;
        }
        bool Sync(unsigned i) {return Step() && i<2 && !FatFsImageFlush(session->leases[i]);}
        bool Flush() {return Step() && !FatFsSync(session->mount);}
    } io{session,failAt};
    const auto result=BrookGuardCompleteRepair(io,identity,pending);
    return result==BrookGuardCompleteResult::CleanDurable?2:result==BrookGuardCompleteResult::Uncertain?1:0;
}
#endif
#endif
Device* FatFsImageLeaseDevice(FatImageLease* lease)
{
    if(!lease)return nullptr;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(lease->owner->priv);
    Device* device=file && file->imageLease==lease?FatFsBoundDevice(file->mount->pdrv):nullptr;
    KMutexUnlock(&g_fatLock);return device;
}
int FatFsReleaseImageLease(FatImageLease* lease)
{
    if(!lease)return -22;
    if(int error=FatFsImageFlush(lease))return error;
    Vnode* node=lease->owner;
    KMutexLock(&g_fatLock);
    auto* file=static_cast<FatOpenFile*>(node->priv);
    file->imageLease=nullptr;file->fil.cltbl=nullptr;node->ops=&g_fatFileOps;
    bool other=false;
    for(auto* live=file->mount->allFiles;live;live=live->allNext)if(live->imageLease){other=true;break;}
    if(!other)g_imageLeaseMounts[file->mount->pdrv]=nullptr;
    KMutexUnlock(&g_fatLock);
    // May release a retained namespace/object/mount. Never do this while FAT
    // or an upper filesystem lock is held. Published devices keep their lease
    // for the boot lifetime; this path is for unpublished setup/test cleanup.
    VfsRelease(node);kfree(lease->linkMap);kfree(lease);return 0;
}

static int FatDirectoryObjectLocked(FatFsMountData* mount,const DIR* directory,VfsObject** out)
{
    *out=nullptr;FF_OBJECT object{};
    FRESULT result=f_object_from_directory(directory,&object);
    return result==FR_OK?FatInternObjectLocked(mount,object,out):FrToErrno(result);
}
static int FatRootObject(void* privateMount,uint8_t,VfsObject** out)
{
    if(!out)return -22;
    *out=nullptr;if(!privateMount)return -22;
    auto* mount=static_cast<FatFsMountData*>(privateMount);
    KMutexLock(&g_fatLock);
    FF_OBJECT root{};FRESULT result=f_object_root(&mount->fs,&root);
    int error=result==FR_OK?FatInternObjectLocked(mount,root,out):FrToErrno(result);
    KMutexUnlock(&g_fatLock);return error;
}
static int FatObjectFromVnode(Vnode* node,VfsObject** out)
{
    if(!out)return -22;
    *out=nullptr;
    if(!node || (node->ops!=&g_fatDirOps && node->ops!=&g_fatFileOps &&
                  node->ops!=&g_fatBootArtifactOps && node->ops!=&g_cachedFileOps))return -9;
    if(node->backendObject){VfsObjectRetain(node->backendObject);*out=node->backendObject;return 0;}
    // Legacy FILs already prevent entry reuse through allFiles. Directory
    // vnodes acquire their object pin before publication in FatFsOpen.
    if(node->type==VnodeType::Dir)return -9;
    auto* file=node->ops==&g_cachedFileOps?static_cast<CachedFile*>(node->priv)->fil:
        static_cast<FIL*>(node->priv);
    auto* record=reinterpret_cast<FatOpenFile*>(file);
    KMutexLock(&g_fatLock);
    FF_OBJECT location{};FRESULT result=f_object_from_file(file,&location);
    int error=result==FR_OK?FatInternObjectLocked(record->mount,location,out):FrToErrno(result);
    KMutexUnlock(&g_fatLock);return error;
}

static const VfsFsOps g_fatFsOps = {
    .mount      = FatFsMount,
    .unmount    = FatFsUnmount,
    .open       = FatFsOpen,
    .stat_path  = FatFsStatPath,
    .lstat_path = nullptr,
    .unlink     = FatFsUnlink,
    .mkdir      = FatFsMkdir,
    .rename     = FatFsRename,
    .symlink    = nullptr,
    .readlink   = nullptr,
    .sync       = FatFsSync,
    .root_object = FatRootObject,
    .vnode_object = FatObjectFromVnode,
};

#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
#if defined(BROOK_SSD_GUARDED_DESKTOP)
int FatFsChangeGuardedBootCatalog(FatPrivateMount* session, unsigned slot, const uint8_t* table,
                                 uint64_t length, const BootCatalogDesktopRequest& request,
                                 const BootCatalogDesktopPlan& plan, const BrookBootCatalogEntry& approved)
{
    if (!session || !__atomic_load_n(&session->journalPublished, __ATOMIC_ACQUIRE)) return -19;
    KMutexLock(&g_fatLock);
    auto* mount = session->mount;
    int result = -19;
    if (mount->guardedApproval && mount->pdrv < FF_VOLUMES && mount->pdrv <= 9 && g_fatBackgroundMounts[mount->pdrv] == mount) {
        FeatureFatJournal files{mount->pdrv};
        if (request.action == BootCatalogDesktopAction::Approve) {
            // Refresh the object identity even if a failed write created the file.
            result = AppendBootCatalogApprovalLocked(files, approved, plan.acceptDate, BROOK_BOOT_CATALOG_DELL);
            const auto protectedObject = FatIndexFeatureObjectsLocked(mount, BootApprovalRootIndex);
            if (!result && protectedObject != FR_OK) result = FrToErrno(protectedObject);
        } else {
            result = PublishBootCatalogDesktopLocked(files, BROOK_BOOT_CATALOG_DELL, slot, table,
                                                     length, request, plan);
        }
    }
    KMutexUnlock(&g_fatLock);
    return result;
}
#endif

int FatFsPrivateRecoveryPublishJournalTest(FatPrivateMount* session,bool missingTarget,uint64_t* publication)
{
    if(publication)*publication=0;
    if(!session || !session->mount || !session->inspectionSucceeded || !session->journalReady || !session->journalLease ||
       __atomic_exchange_n(&session->journalPublishAttempted,true,__ATOMIC_ACQ_REL))return -22;
    auto* data=session->mount;
    KMutexLock(&g_fatLock);
    const bool available=data->pdrv<FF_VOLUMES && !g_fatBackgroundMounts[data->pdrv];
    const auto approval = available ? FatIndexFeatureObjectsLocked(data, BootApprovalRootIndex) : FR_OK;
    if (available && approval == FR_OK) data->guardedApproval = true;
    KMutexUnlock(&g_fatLock);
    if(!available)return -16;
    if(approval != FR_OK)return FrToErrno(approval);
    VfsPath root{},target{};
    int error=VfsPathRoot(&root);
    if(!error)error=VfsPathResolve(root,root,missingTarget?"/media/brook-missing-test-target":"/media/system",&target);
    if(!error)error=VfsMountNamespaceMountFresh(VfsMountNamespaceInitial(),target,"fatfs",&g_fatFsOps,data,data->pdrv,MountSystemInternal,publication);
    VfsPathRelease(target);VfsPathRelease(root);
    if(error)return error;
    KMutexLock(&g_fatLock);
    g_fatBackgroundMounts[data->pdrv]=data;
    KMutexUnlock(&g_fatLock);
    __atomic_store_n(&session->journalPublished,true,__ATOMIC_RELEASE);
    return 0;
}
#endif

// ---- Public init ----

void FatFsVfsRegister()
{
    EnsureLock();
    VfsRegisterFs("fatfs", &g_fatFsOps);
}

} // namespace brook

extern "C" void FatFsDumpLockState()
{
    brook::SerialPrintf("  fatLock: locked=%u owner=%u waitHead=%p\n",
                        brook::g_fatLock.locked, brook::g_fatLock.ownerPid,
                        brook::g_fatLock.waitHead);
    // BRO-196: walk the FAT-lock FIFO wait queue (pids blocked acquiring it).
    int n = 0;
    for (brook::Process* w = brook::g_fatLock.waitHead; w && n < 64; w = w->syncNext, ++n) {
        if (w->magic != brook::PROCESS_MAGIC) { brook::SerialPrintf("    waiter[CORRUPT]\n"); break; }
        brook::SerialPrintf("    fatLock waiter pid=%u state=%d syscall=%lu pendWake=%d\n",
                            w->pid, (int)w->state, w->currentSyscallNum,
                            __atomic_load_n(&w->pendingWakeup, __ATOMIC_RELAXED));
    }
}

// BRO-196 diagnostic: current owner pid of g_fatLock (0 = unheld). Lets the
// generic syscall layer detect a thread doing a blocking op while holding the
// global FAT lock (a lock leak across a blocking wait).
extern "C" uint32_t FatFsLockOwner()
{
    return brook::g_fatLock.locked ? brook::g_fatLock.ownerPid : 0;
}
