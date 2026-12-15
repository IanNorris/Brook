// ntfs_vfs.cpp -- Brook VFS adapter for the read-only NTFS parser.
//
// Never add a write path here: no DeviceWrite, no ops->write, no flush. The
// host test test_ntfs_no_write_paths enforces this by grepping the sources.
#include "ntfs_vfs.h"
#include "device.h"
#include "kprintf.h"
#include "memory/file_page_cache.h"
#include "memory/heap.h"
#include "process.h"
#include "serial.h"
#include "sync/kmutex.h"
#include "vfs.h"
#include "vfs_object.h"
#include "mount_namespace.h"

inline void* operator new(__SIZE_TYPE__, void* pointer) noexcept { return pointer; }

namespace brook {

void* NtfsAllocate(uint64_t bytes) { return kmalloc(bytes ? bytes : 1); }
void NtfsFree(void* memory) { kfree(memory); }

namespace {
constexpr int ERofs = -30, EIo = -5, ENoMem = -12, EBadF = -9, EInval = -22, ENotDir = -20,
              ENameTooLong = -36, EOverflow = -75, EExist = -17, ELoop = -40, ENoEnt = -2;
constexpr uint64_t NtfsMagic = 0x5346544e; // Linux NTFS_SB_MAGIC
constexpr uint32_t MaxDrives = 256;

struct Mount {
    Device* device;
    uint32_t references;
    uint32_t cacheNamespace;
    KMutex io;
    NtfsVolume volume;
    char name[32];
};
Device* g_drives[MaxDrives]{};

struct Object { VfsObject base; Mount* mount; uint64_t record; };
Object* Private(VfsObject* object) { return static_cast<Object*>(object->priv); }

void Retain(Mount* m) { __atomic_add_fetch(&m->references, 1, __ATOMIC_RELAXED); }
void Drop(Mount* m) {
    if (__atomic_sub_fetch(&m->references, 1, __ATOMIC_ACQ_REL)) return;
    m->volume.~NtfsVolume();
    SerialPrintf("ntfs: %s released\n", m->name);
    kfree(m);
}

struct Lock {
    Mount* m;
    explicit Lock(Mount* mount) : m(mount) { KMutexLock(&m->io); }
    ~Lock() { KMutexUnlock(&m->io); }
};

// Read-only device access. Reads exact, aligning to the device block size.
int DeviceRead(void* context, uint64_t offset, void* out, uint64_t bytes) {
    auto* m = static_cast<Mount*>(context);
    Device* dev = m->device;
    if (!DeviceIsRegistered(dev) || !dev->ops || !dev->ops->read) return EIo;
    const uint64_t block = DeviceBlockSize(dev);
    auto exact = [&](uint64_t at, uint8_t* to, uint64_t length) -> int {
        uint64_t done = 0;
        while (done < length) {
            const int n = dev->ops->read(dev, at + done, to + done, length - done);
            if (n <= 0 || uint64_t(n) > length - done) return n < 0 ? n : EIo;
            done += uint64_t(n);
        }
        return 0;
    };
    if (block <= 512 || (offset % block == 0 && bytes % block == 0)) {
        const int e = exact(offset, static_cast<uint8_t*>(out), bytes);
        return e ? e : int(bytes);
    }
    // 4Kn device: bounce through block-aligned reads.
    const uint64_t start = offset - offset % block;
    const uint64_t span = ((offset + bytes - start) + block - 1) / block * block;
    auto* bounce = static_cast<uint8_t*>(kmalloc(span));
    if (!bounce) return ENoMem;
    int e = exact(start, bounce, span);
    if (!e) __builtin_memcpy(out, bounce + (offset - start), bytes);
    kfree(bounce);
    return e ? e : int(bytes);
}

uint16_t ModeOf(const NtfsStat& st) { return st.isDir ? 040755 : 0100644; }
VnodeTime TimeOf(NtfsTime t) { return {t.sec, t.nsec}; }

int FillStat(Mount* m, uint64_t record, VnodeStat* out) {
    NtfsStat st;
    if (int e = m->volume.Stat(record, &st)) return e;
    *out = {};
    out->size = st.isDir ? uint64_t(m->volume.Info().clusterSize) : st.size;
    out->ino = record;
    out->mode = ModeOf(st);
    out->isDir = st.isDir;
    out->atime = TimeOf(st.accessed);
    out->mtime = TimeOf(st.modified);
    out->ctime = TimeOf(st.changed);
    out->nlink = st.isDir ? 1 : st.links;
    out->dev = (254ULL << 32) | m->cacheNamespace;
    out->blocks = (st.allocated + 511) / 512;
    return 0;
}

int Access(const VnodeStat* st, uint8_t required, bool real) {
    if (required & 2) return ERofs;
    return ProcessCheckFileAccess(ProcessCurrent(), st->uid, st->gid, st->mode, required, real);
}

const VfsObjectOps* ObjectOps();
int NewObject(Mount* m, uint64_t record, VfsObject** out) {
    *out = nullptr;
    if (record >= 0xFFFFFFFFull) return EOverflow;
    auto* o = static_cast<Object*>(kmalloc(sizeof(Object)));
    if (!o) return ENoMem;
    __builtin_memset(o, 0, sizeof(*o));
    o->mount = m; o->record = record;
    o->base = {ObjectOps(), o, (uint64_t(m->cacheNamespace) << 32) | (record + 1), 1};
    Retain(m);
    *out = &o->base;
    return 0;
}
void ObjectDestroy(VfsObject* object) { auto* o = Private(object); auto* m = o->mount; kfree(o); Drop(m); }
int ObjectStat(VfsObject* object, VnodeStat* out) {
    auto* o = Private(object);
    Lock lock(o->mount);
    return FillStat(o->mount, o->record, out);
}
int ObjectAccess(VfsObject* object, uint8_t required, bool real) {
    VnodeStat st{};
    if (int e = ObjectStat(object, &st)) return e;
    return Access(&st, required, real);
}
int ObjectLookup(VfsObject* object, const char* name, VfsObject** out, bool real) {
    if (out) *out = nullptr;
    if (!out || !name) return EInval;
    if (int e = ObjectAccess(object, 1, real)) return e;
    uint32_t length = 0;
    for (; name[length]; ++length) { if (length >= 255 * 4) return ENameTooLong; if (name[length] == '/') return EInval; }
    if (!length || (length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.')) return EInval;
    auto* o = Private(object);
    uint64_t child = 0;
    {
        Lock lock(o->mount);
        if (int e = o->mount->volume.Lookup(o->record, name, length, &child)) return e;
    }
    return NewObject(o->mount, child, out);
}
int ObjectParent(VfsObject* object, VfsObject** out, bool real) {
    if (!out) return EInval;
    *out = nullptr;
    auto* o = Private(object);
    VnodeStat st{};
    if (int e = ObjectStat(object, &st)) return e;
    if (!st.isDir) return ENotDir;
    if (int e = Access(&st, 1, real)) return e;
    uint64_t parent = 0;
    {
        Lock lock(o->mount);
        char leaf[255 * 3 + 1];
        if (int e = o->mount->volume.ParentOf(o->record, &parent, leaf, sizeof(leaf))) return e;
    }
    return NewObject(o->mount, parent, out);
}
int ObjectReadlink(VfsObject*, char*, uint32_t) { return EInval; }
int ObjectPath(VfsObject* object, char* out, uint32_t capacity) {
    auto* o = Private(object);
    if (!out || capacity < 2) return ENameTooLong;
    // Build right-to-left, then move to the front.
    char* scratch = static_cast<char*>(kmalloc(capacity));
    char* leaf = static_cast<char*>(kmalloc(255 * 3 + 1));
    if (!scratch || !leaf) { kfree(scratch); kfree(leaf); return ENoMem; }
    uint32_t at = capacity - 1;
    scratch[at] = 0;
    int error = 0;
    {
        Lock lock(o->mount);
        uint64_t record = o->record;
        for (uint32_t depth = 0; record != NtfsVolume::RootRecord && !error; ++depth) {
            uint64_t parent = 0;
            if (depth > 512) { error = ELoop; break; }
            if ((error = o->mount->volume.ParentOf(record, &parent, leaf, 255 * 3 + 1))) break;
            uint32_t n = 0;
            while (leaf[n]) ++n;
            if (n + 1 > at) { error = ENameTooLong; break; }
            at -= n; __builtin_memcpy(scratch + at, leaf, n);
            scratch[--at] = '/';
            record = parent;
        }
    }
    if (!error) {
        if (at == capacity - 1) { out[0] = '/'; out[1] = 0; }
        else __builtin_memcpy(out, scratch + at, capacity - at);
    }
    kfree(scratch); kfree(leaf);
    return error;
}
int DirectoryPath(VfsObject* object, char* out, uint32_t capacity) {
    VnodeStat st{};
    if (int e = ObjectStat(object, &st)) return e;
    return st.isDir ? ObjectPath(object, out, capacity) : ENotDir;
}
int ObjectEntryParent(VfsObject* object, VfsObject** out, char* leaf, uint32_t capacity) {
    if (!out || !leaf) return EInval;
    *out = nullptr;
    auto* o = Private(object);
    if (o->record == NtfsVolume::RootRecord) return ENoEnt;
    uint64_t parent = 0;
    {
        Lock lock(o->mount);
        if (int e = o->mount->volume.ParentOf(o->record, &parent, leaf, capacity)) return e;
    }
    return NewObject(o->mount, parent, out);
}

// ---------------------------------------------------------------- vnodes

struct DirItem { uint32_t nameOffset; uint16_t nameBytes; bool isDir; uint64_t size; };
struct DirList {
    DirItem* items = nullptr; uint32_t count = 0, capacity = 0;
    char* names = nullptr; uint64_t used = 0, room = 0;
    uint32_t skipped = 0;
    bool failed = false;
};
struct OpenState {
    Object* object;
    bool directory;
    NtfsStream stream;
    DirList* list;
};

bool Collect(void* context, const NtfsDirEntry& entry) {
    auto* list = static_cast<DirList*>(context);
    if (entry.nameBytes > 255) { ++list->skipped; return true; } // DirEntry holds 255 bytes
    if (list->count == list->capacity) {
        const uint32_t next = list->capacity ? list->capacity * 2 : 64;
        auto* grown = static_cast<DirItem*>(kmalloc(uint64_t(next) * sizeof(DirItem)));
        if (!grown) { list->failed = true; return false; }
        if (list->count) __builtin_memcpy(grown, list->items, uint64_t(list->count) * sizeof(DirItem));
        kfree(list->items); list->items = grown; list->capacity = next;
    }
    if (list->used + entry.nameBytes + 1 > list->room) {
        uint64_t next = list->room ? list->room * 2 : 4096;
        while (next < list->used + entry.nameBytes + 1) next *= 2;
        auto* grown = static_cast<char*>(kmalloc(next));
        if (!grown) { list->failed = true; return false; }
        if (list->used) __builtin_memcpy(grown, list->names, list->used);
        kfree(list->names); list->names = grown; list->room = next;
    }
    __builtin_memcpy(list->names + list->used, entry.name, entry.nameBytes + 1);
    list->items[list->count++] = {uint32_t(list->used), uint16_t(entry.nameBytes), entry.isDir, entry.size};
    list->used += entry.nameBytes + 1;
    return true;
}
void FreeList(DirList* list) { if (!list) return; kfree(list->items); kfree(list->names); kfree(list); }

OpenState* State(Vnode* vn) { return static_cast<OpenState*>(vn->priv); }

int VnodeRead(Vnode* vn, void* out, uint64_t length, uint64_t* offset) {
    if (!offset || (!out && length)) return EInval;
    auto* state = State(vn);
    if (state->directory) return -21;
    if (length > 0x7fffffffu) length = 0x7fffffffu;
    Mount* m = state->object->mount;
    Lock lock(m);
    // A user destination must never reach the block driver: virtio-blk's
    // scatter-gather path resolves its destination through the kernel page
    // table, where a user address is the low identity map, so DMA would land
    // in the physical frame numbered like the user address (13 Dec: wrong file
    // contents and stray writes to unrelated memory).
    const bool kernelBuffer = reinterpret_cast<uint64_t>(out) >= 0xffff800000000000ull;
    const int result = m->volume.ReadStream(&state->stream, *offset, out, length, kernelBuffer);
    if (result > 0) *offset += uint64_t(result);
    return result;
}
int VnodeWrite(Vnode*, const void*, uint64_t, uint64_t*) { return ERofs; }
int VnodeStatFn(Vnode* vn, VnodeStat* out) { return ObjectStat(vn->backendObject, out); }
int VnodeAccess(Vnode* vn, uint8_t required, bool real) { return ObjectAccess(vn->backendObject, required, real); }
int VnodeDirectoryPath(Vnode* vn, char* out, uint32_t capacity) { return DirectoryPath(vn->backendObject, out, capacity); }
int VnodeReadDir(Vnode* vn, DirEntry* out, uint32_t* cookie) {
    if (!out || !cookie) return EInval;
    auto* state = State(vn);
    if (!state->directory) return ENotDir;
    *out = {};
    if (*cookie < 2) { out->name[0] = '.'; if (*cookie == 1) out->name[1] = '.'; out->isDir = true; ++*cookie; return 1; }
    if (!state->list || *cookie == 2) {
        // (Re)build the listing when iteration starts; later cookies index it.
        FreeList(state->list);
        state->list = static_cast<DirList*>(kmalloc(sizeof(DirList)));
        if (!state->list) return ENoMem;
        *state->list = {};
        Mount* m = state->object->mount;
        int e;
        {
            Lock lock(m);
            e = m->volume.ReadDirectory(state->object->record, Collect, state->list);
        }
        if (!e && state->list->failed) e = ENoMem;
        if (state->list->skipped)
            SerialPrintf("ntfs: %s record %lu: %u name(s) longer than 255 UTF-8 bytes not listed\n",
                         m->name, (unsigned long)state->object->record, state->list->skipped);
        if (e) { FreeList(state->list); state->list = nullptr; return e; }
    }
    const uint32_t index = *cookie - 2;
    if (index >= state->list->count) return 0;
    const DirItem& item = state->list->items[index];
    __builtin_memcpy(out->name, state->list->names + item.nameOffset, item.nameBytes + 1u);
    out->isDir = item.isDir;
    out->size = item.size;
    ++*cookie;
    return 1;
}
void VnodeClose(Vnode* vn) {
    auto* state = State(vn);
    if (!state) return;
    if (!state->directory) {
        Lock lock(state->object->mount);
        state->object->mount->volume.CloseStream(&state->stream);
    }
    FreeList(state->list);
    kfree(state);
    vn->priv = nullptr;
}
int VnodeSync(Vnode*) { return 0; }
int VnodeTimes(Vnode*, const VnodeTime*) { return ERofs; }
int VnodeChmod(Vnode*, uint16_t) { return ERofs; }
int VnodeTruncate(Vnode*, uint64_t) { return ERofs; }
int VnodeChown(Vnode*, uint32_t, uint32_t) { return ERofs; }
int VnodeAppend(Vnode*, const void*, uint64_t, uint64_t*) { return ERofs; }
int VnodeFallocate(Vnode*, uint64_t, uint64_t, uint64_t*) { return ERofs; }
int VnodeSpace(Vnode* vn, VfsSpace* out) {
    if (!out) return EInval;
    Mount* m = Private(vn->backendObject)->mount;
    uint64_t freeClusters = 0;
    int e;
    {
        Lock lock(m);
        e = m->volume.FreeClusters(&freeClusters);
    }
    const auto& info = m->volume.Info();
    *out = {};
    out->type = NtfsMagic; out->blockSize = info.clusterSize; out->blocks = info.totalClusters;
    out->freeBlocks = out->availableBlocks = e ? 0 : freeClusters;
    out->identity = m->cacheNamespace; out->maxName = 255; out->fragmentSize = info.clusterSize;
    out->flags = 1; // ST_RDONLY
    return 0;
}
constexpr VnodeOps MakeVnodeOps() {
    VnodeOps ops{};
    ops.open = nullptr; ops.read = VnodeRead; ops.write = VnodeWrite; ops.readdir = VnodeReadDir;
    ops.close = VnodeClose; ops.stat = VnodeStatFn; ops.fsync = VnodeSync; ops.set_times = VnodeTimes;
    ops.chmod = VnodeChmod; ops.truncate = VnodeTruncate; ops.chown = VnodeChown; ops.append = VnodeAppend;
    ops.space = VnodeSpace; ops.access = VnodeAccess; ops.directory_path = VnodeDirectoryPath;
    ops.fallocate = VnodeFallocate;
    return ops;
}
const VnodeOps vnodeOps = MakeVnodeOps();

Vnode* ObjectOpen(VfsObject* object, int flags, int* error) {
    auto fail = [&](int e) -> Vnode* { if (error) *error = e; return nullptr; };
    if (flags & (VFS_O_WRITE | VFS_O_TRUNC | VFS_O_READWRITE)) return fail(ERofs);
    if ((flags & (VFS_O_CREATE | VFS_O_EXCL)) == (VFS_O_CREATE | VFS_O_EXCL)) return fail(EExist);
    auto* o = Private(object);
    VnodeStat st{};
    if (int e = ObjectStat(object, &st)) return fail(e);
    if (!(flags & VFS_O_METADATA))
        if (int e = Access(&st, (flags & VFS_O_EXEC) ? 1 : 4, false)) return fail(e);
    auto* state = static_cast<OpenState*>(kmalloc(sizeof(OpenState)));
    if (!state) return fail(ENoMem);
    __builtin_memset(state, 0, sizeof(*state));
    state->object = o;
    state->directory = st.isDir;
    if (!st.isDir && !(flags & VFS_O_METADATA)) {
        Lock lock(o->mount);
        if (int e = o->mount->volume.OpenData(o->record, &state->stream)) {
            kfree(state);
            if (e == -95)
                SerialPrintf("ntfs: %s record %lu refused (encrypted, reparse point or unsupported compression)\n",
                             o->mount->name, (unsigned long)o->record);
            return fail(e);
        }
    }
    auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    if (!vn) {
        if (!st.isDir) { Lock lock(o->mount); o->mount->volume.CloseStream(&state->stream); }
        kfree(state);
        return fail(ENoMem);
    }
    __builtin_memset(static_cast<void*>(vn), 0, sizeof(*vn));
    vn->ops = &vnodeOps;
    vn->type = st.isDir ? VnodeType::Dir : VnodeType::File;
    vn->priv = state;
    vn->refCount = 1;
    vn->backendObject = object;
    VfsObjectRetain(object);
    // Metadata handles carry no stream, so they never feed the page cache.
    vn->cacheId = (!st.isDir && !(flags & VFS_O_METADATA)) ? object->identity : 0;
    if (error) *error = 0;
    return vn;
}
Vnode* ObjectCreate(VfsObject*, const char*, int, uint16_t, int* error) { if (error) *error = ERofs; return nullptr; }
int ObjectMkdir(VfsObject*, const char*, uint16_t) { return ERofs; }
int ObjectRemove(VfsObject*, const char*, bool) { return ERofs; }
int ObjectRename(VfsObject*, const char*, VfsObject*, const char*) { return ERofs; }
int ObjectSymlink(VfsObject*, const char*, const char*) { return ERofs; }
Vnode* ObjectSpecial(VfsObject*, const char*, uint16_t, int* error) { if (error) *error = ERofs; return nullptr; }
int ObjectTimes(VfsObject*, const VnodeTime*) { return ERofs; }
int ObjectChmod(VfsObject*, uint16_t) { return ERofs; }
int ObjectChown(VfsObject*, uint32_t, uint32_t) { return ERofs; }
int ObjectLink(VfsObject*, VfsObject*, const char*) { return ERofs; }
constexpr VfsObjectOps MakeObjectOps() {
    VfsObjectOps ops{};
    ops.destroy = ObjectDestroy; ops.stat = ObjectStat; ops.access = ObjectAccess; ops.lookup = ObjectLookup;
    ops.parent = ObjectParent; ops.readlink = ObjectReadlink; ops.open = ObjectOpen; ops.create = ObjectCreate;
    ops.mkdir = ObjectMkdir; ops.remove = ObjectRemove; ops.rename = ObjectRename; ops.symlink = ObjectSymlink;
    ops.create_socket = ObjectSpecial; ops.set_times = ObjectTimes; ops.chmod = ObjectChmod;
    ops.chown = ObjectChown; ops.directory_path = DirectoryPath; ops.object_path = ObjectPath;
    ops.create_fifo = ObjectSpecial; ops.entry_parent = ObjectEntryParent; ops.link = ObjectLink;
    return ops;
}
const VfsObjectOps objectOps = MakeObjectOps();
const VfsObjectOps* ObjectOps() { return &objectOps; }

// ---------------------------------------------------------------- mounts

int CreateMount(Device* dev, Mount** out) {
    *out = nullptr;
    if (!dev || !DeviceIsRegistered(dev) || dev->type != DeviceType::Block || !dev->ops || !dev->ops->read)
        return -19;
    const uint64_t blocks = DeviceBlockCount(dev), blockSize = DeviceBlockSize(dev);
    if (!blocks || !blockSize || blocks > ~uint64_t{0} / blockSize) return EInval;
    // Only the boot sector is read before sealing, so a mistaken
    // `mount -t ntfs` of another filesystem never fences that device.
    const NtfsProbeResult kind = NtfsProbeDevice(dev);
    if (kind == NtfsProbeResult::None) return EInval;
    // Seal before the parser reads anything: no write can reach this range.
    if (!DeviceSealReadOnly(dev)) {
        SerialPrintf("ntfs: %s could not be sealed read-only; refusing to mount\n", dev->name);
        return -16;
    }
    if (kind == NtfsProbeResult::BitLocker) {
        KPrintf("ntfs: %s is a BitLocker volume; not mounted (device sealed read-only)\n", dev->name);
        return -95;
    }
    auto* m = static_cast<Mount*>(kmalloc(sizeof(Mount)));
    if (!m) return ENoMem;
    __builtin_memset(static_cast<void*>(m), 0, sizeof(*m));
    new (&m->volume) NtfsVolume();
    m->device = dev;
    m->references = 1;
    KMutexInit(&m->io);
    uint32_t i = 0;
    for (; dev->name && dev->name[i] && i + 1 < sizeof(m->name); ++i) m->name[i] = dev->name[i];
    m->name[i] = 0;
    m->cacheNamespace = FilePageCacheAllocateNamespace();
    int e = m->cacheNamespace ? 0 : ENoMem;
    if (!e) {
        Lock lock(m);
        e = m->volume.Mount({m, DeviceRead}, blocks * blockSize);
    }
    if (e) {
        KPrintf("ntfs: %s not mounted (%s, error %d)\n", m->name,
                e == -95 ? "unsupported: BitLocker or NTFS < 3.0" : "not a valid NTFS volume", e);
        Drop(m);
        return e;
    }
    const auto& info = m->volume.Info();
    KPrintf("ntfs: %s label \"%s\" NTFS %u.%u cluster %u record %u, read-only%s%s\n", m->name, info.label,
            info.majorVersion, info.minorVersion, info.clusterSize, info.recordSize,
            info.dirty ? ", volume is DIRTY (journal not replayed)" : "",
            info.hibernated ? ", Windows is HIBERNATED on this volume" : "");
    *out = m;
    return 0;
}

bool MountDrive(uint8_t drive, void** out) {
    if (!out || !g_drives[drive]) return false;
    *out = nullptr;
    Mount* m = nullptr;
    if (CreateMount(g_drives[drive], &m)) return false;
    *out = m;
    return true;
}
int UnmountDrive(void* p) { Drop(static_cast<Mount*>(p)); return 0; }
Vnode* OpenPath(void* p, uint8_t, const char* path, int flags, uint16_t, int* error) {
    auto* m = static_cast<Mount*>(p);
    uint64_t record = 0;
    int e;
    {
        Lock lock(m);
        e = m->volume.LookupPath(path ? path : "", &record);
    }
    if (e) { if (error) *error = (e == ENoEnt && (flags & VFS_O_CREATE)) ? ERofs : e; return nullptr; }
    VfsObject* object = nullptr;
    if ((e = NewObject(m, record, &object))) { if (error) *error = e; return nullptr; }
    auto* vn = ObjectOpen(object, flags, error);
    VfsObjectRelease(object);
    return vn;
}
Vnode* OpenLegacy(void* p, uint8_t drive, const char* path, int flags) { return OpenPath(p, drive, path, flags, 0, nullptr); }
int StatPath(void* p, uint8_t, const char* path, VnodeStat* out) {
    auto* m = static_cast<Mount*>(p);
    Lock lock(m);
    uint64_t record = 0;
    if (int e = m->volume.LookupPath(path ? path : "", &record)) return e;
    return FillStat(m, record, out);
}
int ReadlinkPath(void*, uint8_t, const char*, char*, uint64_t) { return EInval; }
int FsUnlink(void*, uint8_t, const char*) { return ERofs; }
int FsMkdir(void*, uint8_t, const char*, uint16_t) { return ERofs; }
int FsRename(void*, uint8_t, const char*, const char*) { return ERofs; }
int FsSymlink(void*, uint8_t, const char*, const char*) { return ERofs; }
int FsSync(void*) { return 0; }
int FsTimes(void*, uint8_t, const char*, const VnodeTime*, bool) { return ERofs; }
int FsChmod(void*, uint8_t, const char*, uint16_t) { return ERofs; }
int FsChown(void*, uint8_t, const char*, uint32_t, uint32_t, bool) { return ERofs; }
int FsRemove(void*, uint8_t, const char*, bool) { return ERofs; }
Vnode* FsSocket(void*, uint8_t, const char*, uint16_t, int* error) { if (error) *error = ERofs; return nullptr; }
int FsAccess(void*, const VnodeStat* st, uint8_t required) { return Access(st, required, false); }
int FsRealAccess(void*, const VnodeStat* st, uint8_t required) { return Access(st, required, true); }
int RootObject(void* p, uint8_t, VfsObject** out) { return NewObject(static_cast<Mount*>(p), NtfsVolume::RootRecord, out); }
int FromVnode(Vnode* vn, VfsObject** out) {
    if (!out || !vn || !vn->backendObject || vn->backendObject->ops != &objectOps) return EBadF;
    *out = vn->backendObject;
    VfsObjectRetain(*out);
    return 0;
}
// Every NTFS backing is permanently write-fenced: the VFS then reports and
// enforces MountReadOnly on each attachment, whatever its attributes.
bool AlwaysFenced(void*) { return true; }

constexpr VfsFsOps MakeFsOps() {
    VfsFsOps ops{};
    ops.mount = MountDrive; ops.unmount = UnmountDrive; ops.open = OpenLegacy; ops.stat_path = StatPath;
    ops.lstat_path = StatPath; ops.unlink = FsUnlink; ops.mkdir = FsMkdir; ops.rename = FsRename;
    ops.symlink = FsSymlink; ops.readlink = ReadlinkPath; ops.sync = FsSync; ops.set_times = FsTimes;
    ops.chmod = FsChmod; ops.remove_path = FsRemove; ops.chown = FsChown; ops.open_mode_checked = OpenPath;
    ops.check_access = FsAccess; ops.check_access_real = FsRealAccess; ops.create_socket = FsSocket;
    ops.root_object = RootObject; ops.vnode_object = FromVnode; ops.write_fenced = AlwaysFenced;
    return ops;
}
const VfsFsOps fsOps = MakeFsOps();
} // namespace

const VfsFsOps* NtfsVfsOperations() { return &fsOps; }
void NtfsVfsRegister() {
    if (!VfsRegisterFs("ntfs", &fsOps)) SerialPuts("VFS: ntfs registration failed\n");
}

NtfsProbeResult NtfsProbeDevice(Device* dev) {
    if (!dev || !DeviceIsRegistered(dev) || dev->type != DeviceType::Block || !dev->ops || !dev->ops->read)
        return NtfsProbeResult::None;
    const uint64_t block = DeviceBlockSize(dev);
    if (block < 512 || block > 4096 || DeviceBlockCount(dev) < 2) return NtfsProbeResult::None;
    auto* sector = static_cast<uint8_t*>(kmalloc(block));
    if (!sector) return NtfsProbeResult::None;
    NtfsProbeResult result = NtfsProbeResult::None;
    if (dev->ops->read(dev, 0, sector, block) == int(block)) result = NtfsProbeBootSector(sector);
    kfree(sector);
    return result;
}

bool NtfsAutomount(const char* label, Device* dev, uint8_t drive) {
    const NtfsProbeResult kind = NtfsProbeDevice(dev);
    if (kind == NtfsProbeResult::BitLocker) {
        // Never hand an encrypted volume to a writable driver either.
        const bool sealed = DeviceSealReadOnly(dev);
        KPrintf("%s - BitLocker volume, not mounted (sealed read-only: %s)\n", label, sealed ? "yes" : "no");
        return false;
    }
    if (kind != NtfsProbeResult::Ntfs) return false;
    g_drives[drive] = dev;
    char path[64] = "/media/";
    uint32_t at = 7;
    for (uint32_t i = 0; dev->name && dev->name[i] && at + 1 < sizeof(path); ++i) {
        const char c = dev->name[i];
        path[at++] = (c == '/' || c < 0x21 || c > 0x7e) ? '_' : c;
    }
    path[at] = 0;
    if (!VfsMountConfigured(path, "ntfs", drive, MountRestrictionMask)) {
        KPrintf("%s - NTFS volume could not be mounted (device stays sealed read-only)\n", label);
        return false;
    }
    KPrintf("%s mounted read-only (ntfs) at %s\n", label, path);
    return true;
}

bool NtfsBindDrive(uint8_t drive, Device* dev) {
    if (!dev || g_drives[drive]) return false;
    g_drives[drive] = dev;
    return true;
}
Device* NtfsBoundDevice(uint8_t drive) { return g_drives[drive]; }

int NtfsCreateInstance(Device* dev, void** instance) {
    if (!instance) return EInval;
    *instance = nullptr;
    Mount* m = nullptr;
    if (int e = CreateMount(dev, &m)) return e;
    *instance = m;
    return 0;
}
void NtfsDestroyInstance(void* instance) { if (instance) Drop(static_cast<Mount*>(instance)); }
bool NtfsInstanceLabel(void* instance, char* out, uint32_t capacity) {
    if (!instance || !out || !capacity) return false;
    auto* m = static_cast<Mount*>(instance);
    Lock lock(m);
    const char* label = m->volume.Info().label;
    uint32_t i = 0;
    for (; label[i] && i + 1 < capacity; ++i) out[i] = label[i];
    out[i] = 0;
    return i != 0;
}

} // namespace brook
