#include "../../kernel/src/process.h"
#include "../../kernel/src/process_user_namespace.h"
// Actual Ext2 backend bodies on a private mkfs.ext2 image. Host shims supply
// allocation, a memory disk, synchronization and a single credential identity;
// filesystem lookup/mutation/inode lifetime/open logic is production code.
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <map>
#include <memory>
#include <shared_mutex>
#include <unordered_set>
#include <vector>
#include <thread>
#include <atomic>
#include <sys/wait.h>
#include <unistd.h>
#include "retained_path_walk.h"
#include "device_storage_policy.h"

#if defined(BROOK_GENERIC_INSTALL)
namespace brook {
static Device* retireDevice = nullptr;
static uint64_t retirePublication = 0;
static unsigned completedRetirements = 0;
static bool retainAdmission = true;
static const void* protectedBacking = nullptr;
static bool finalOwner = false, failActivation = false;
bool DeviceFinalSyncOwner() { return finalOwner; }
static unsigned protectedWrites = 0, protectedFinishes = 0;
int DeviceActivateCheckedGenericBacking(Device* device, const void* backing, uint8_t*, uint32_t bytes) {
    assert(device == retireDevice && completedRetirements == 1 && backing && bytes >= 4096);
    if (failActivation) return -5;
    protectedBacking = backing;
    return 0;
}
bool DeviceCheckedGenericBackingWritable(Device* device, const void* backing) {
    return device == retireDevice && backing == protectedBacking && !protectedFinishes;
}
int DeviceWriteCheckedGenericBacking(Device* device, const void* backing, uint64_t at, const void* input,
                                    uint64_t bytes) {
    if (!DeviceCheckedGenericBackingWritable(device, backing)) return -30;
    ++protectedWrites;
    return DeviceWrite(device, at, input, bytes);
}
int DeviceFlushCheckedGenericBacking(Device* device, const void* backing) {
    return DeviceCheckedGenericBackingWritable(device, backing) ? DeviceFlush(device) : -30;
}
int DeviceFinishCheckedGenericBacking(const void* backing) {
    if (backing != protectedBacking || !finalOwner) return -30;
    ++protectedFinishes;
    return 0;
}
int FileObjectWritebackAll(bool (*)(const Vnode*, const void*), const void*) { return 0; }
int FileObjectWriteback(FileObject*, Vnode*, uint64_t, uint64_t) { return 0; }

bool DeviceMayRetireCheckedGenericProfile(Device* device, uint64_t publication) {
    return device == retireDevice && publication == retirePublication;
}
bool DeviceFinishCheckedGenericProfileRetirement(const GenericDataProfileRetirement& retired) {
    assert(DeviceMayRetireCheckedGenericProfile(retired.Data(), retired.Publication()));
    ++completedRetirements;
    return retainAdmission;
}
}
#endif
#include "vfs_path.h"
#include "fs_context.h"
#include "mount_namespace.h"
#include "../../kernel/src/ext2_vfs.cpp"

namespace {
std::map<brook::KRwLock*,std::unique_ptr<std::shared_mutex>> fsLocks;
std::unordered_set<void*> allocations,frames;
std::mutex trackingLock;
thread_local long failAllocation=-1;
thread_local bool failTriggered=false;
unsigned requiredAccess=0;
brook::Process process{};
uint16_t legacyTestMask=022;
std::vector<unsigned char> disk;
uint64_t failWriteOffset=~uint64_t{0};
uint64_t nextFailWriteOffset=~uint64_t{0};
bool writeFailureInjected=false;
unsigned injectedWriteFailures=0;
uint64_t shortWriteOffset=~uint64_t{0};
uint64_t failReadOffset=~uint64_t{0};
int readDisk(brook::Device* device,uint64_t offset,void* out,uint64_t bytes){
    if(offset==failReadOffset)return -5;
    extern brook::SpinLock* indirectCheckLock;
    extern std::atomic<unsigned> indirectReaders;
    extern std::atomic<bool> indirectGate;
    extern bool indirectCheckSingle;
    extern bool indirectFailRead;
    if (indirectCheckLock) {
        if (indirectCheckSingle) {
            assert(brook::SpinLockTryAcquire(indirectCheckLock));
            brook::SpinLockRelease(indirectCheckLock);
        }
        ++indirectReaders;
        while (indirectGate.load(std::memory_order_acquire)) std::this_thread::yield();
        if (indirectFailRead) return -5;
    }
    auto& storage=device->priv?*static_cast<std::vector<unsigned char>*>(device->priv):disk;
    if(offset>storage.size() || bytes>storage.size()-offset)return -5;
    std::memcpy(out,storage.data()+offset,bytes);return bytes;
}
brook::SpinLock* indirectCheckLock=nullptr;
std::atomic<unsigned> indirectReaders{0};
std::atomic<bool> indirectGate{false};
bool indirectCheckSingle=false;
bool indirectFailRead=false;
unsigned diskWriteCalls=0;
int writeDisk(brook::Device* device,uint64_t offset,const void* in,uint64_t bytes){
    ++diskWriteCalls;
    if(offset==failWriteOffset){failWriteOffset=nextFailWriteOffset;nextFailWriteOffset=~uint64_t{0};writeFailureInjected=true;++injectedWriteFailures;return -5;}
    auto& storage=device->priv?*static_cast<std::vector<unsigned char>*>(device->priv):disk;
    if(offset>storage.size() || bytes>storage.size()-offset)return -5;
    if(offset==shortWriteOffset) {
        shortWriteOffset=~uint64_t{0};
        // Data reached the disk, but the completion reports a short write.
        std::memcpy(storage.data()+offset,in,bytes);return bytes-1;
    }
    std::memcpy(storage.data()+offset,in,bytes);return bytes;
}
int ioctlDisk(brook::Device*,uint32_t,void*){return 0;}
unsigned flushCalls=0;bool failFlush=false;
const brook::DeviceOps diskOps={readDisk,writeDisk,ioctlDisk,nullptr};
void closeNode(brook::Vnode* node){assert(node);auto* object=node->backendObject;node->ops->close(node);brook::kfree(node);brook::VfsObjectRelease(object);}
}
namespace brook {
bool ProcessCapable(Process* p,UserNamespace* target,unsigned capability) {
    return p && UserNamespaceCapable({p->userNamespace,p->euid,p->egid,p->capabilities.effective},target,capability);
}

extern "C" void KernelPanic(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
    std::abort();
}
extern "C" void* kmalloc(uint64_t size){
    if(failAllocation==0){failAllocation=-1;failTriggered=true;return nullptr;}
    if(failAllocation>0)--failAllocation;
    void* p=std::malloc(size);if(p){std::lock_guard<std::mutex> lock(trackingLock);allocations.insert(p);std::memset(p,0xcc,size);}return p;
}
extern "C" void kfree(void* p){if(p){std::lock_guard<std::mutex> lock(trackingLock);assert(allocations.erase(p)==1);std::free(p);}}
PhysicalAddress PmmAllocPageAccounted(MemTag tag,uint16_t pid,PmmOwner) {
    return PmmAllocPage(tag,pid);
}
PhysicalAddress PmmAllocPage(MemTag,uint16_t){
    void* p=nullptr;assert(posix_memalign(&p,4096,4096)==0);{std::lock_guard<std::mutex> lock(trackingLock);frames.insert(p);}return PhysicalAddress(reinterpret_cast<uint64_t>(p));
}
void PmmFreePage(PhysicalAddress p){if(!p)return;void* memory=reinterpret_cast<void*>(p.raw());{std::lock_guard<std::mutex> lock(trackingLock);assert(frames.erase(memory)==1);}std::free(memory);}
void KRwLockInit(KRwLock* lock){*lock={};fsLocks[lock]=std::make_unique<std::shared_mutex>();}
void KRwLockReadLock(KRwLock* lock){fsLocks.at(lock)->lock_shared();}
void KRwLockReadUnlock(KRwLock* lock){fsLocks.at(lock)->unlock_shared();}
void KRwLockWriteLock(KRwLock* lock){fsLocks.at(lock)->lock();lock->writerActive=1;}
void KRwLockWriteUnlock(KRwLock* lock){lock->writerActive=0;fsLocks.at(lock)->unlock();}
bool KRwLockTryWriteLock(KRwLock* lock) {
    if (!fsLocks.at(lock)->try_lock()) return false;
    lock->writerActive=1;
    return true;
}
void FileObjectInit(FileObject* object){*object={};}
// This backend fixture bypasses cache/coherence, which has dedicated tests.
int FileObjectRead(FileObject*,Vnode* vn,void* out,uint64_t bytes,uint64_t* offset){return vn->ops->read(vn,out,bytes,offset);}
int FileObjectReadTagged(FileObject* object,Vnode* vn,void* out,uint64_t bytes,uint64_t* offset,UsbReadSource) {
    return FileObjectRead(object,vn,out,bytes,offset);
}
int FileObjectWrite(FileObject*,Vnode* vn,const void* in,uint64_t bytes,uint64_t* offset){return vn->ops->write(vn,in,bytes,offset);}
int FileObjectTruncateUnmapped(FileObject*,Vnode* vn,uint64_t size){return vn->ops->truncate(vn,size);}
int FileObjectGrowMapped(FileObject*,Vnode*,uint64_t){assert(false);return -95;}
void FileObjectDispose(FileObject* object){assert(!object->mappings && !object->mappingRegistrations);assert(!object->residentPages);}
Process* ProcessCurrent(){return &process;}
int ProcessFsMask(Process*){return legacyTestMask;}
CredentialIds ProcessReadIds(Process* p,bool group){return group?CredentialIds{p->gid,p->egid,p->sgid}:CredentialIds{p->uid,p->euid,p->suid};}
FileCredentialAccess ProcessFileAccess(Process* p,uint32_t owner,uint32_t group,uint16_t mode,bool realIds){
    auto uid=realIds?p->uid:p->euid;auto gid=realIds?p->gid:p->egid;
    bool root=uid==0;uint8_t bits=root?7:uid==owner?(mode>>6)&7:gid==group?(mode>>3)&7:mode&7;
    return {root,uid==owner,gid==group,bits};
}
int ProcessCheckFileAccess(Process* p,uint32_t owner,uint32_t group,uint16_t mode,uint8_t required,bool realIds){
    requiredAccess=required;auto access=ProcessFileAccess(p,owner,group,mode,realIds);
    if(access.privileged && (required&1) && (mode&0170000)==0100000 && !(mode&0111))return -13;
    return (access.permissions&required)==required?0:-13;
}
uint8_t ProcessFilePermissions(Process* p,uint32_t owner,uint32_t group,uint16_t mode){return ProcessFileAccess(p,owner,group,mode).permissions;}
uint32_t FilePageCacheAllocateNamespace(){static uint32_t next=0;return ++next;}
uint64_t RtcNow(){return 1792627200;}
uint64_t RtcNowNs(){static uint64_t n=0;return ++n;}
int DeviceFlush(Device*){++flushCalls;return failFlush?-5:0;}
extern "C" int DeviceWrite(Device* device,uint64_t offset,const void* bytes,uint64_t size){return device->ops->write(device,offset,bytes,size);}
extern "C" void SerialPrintf(const char*,...){}
extern "C" void KPrintf(const char*,...){}
void SerialPuts(const char*){}
}
// Production walker combined with the production Ext2 object callbacks. This
// provider represents one retained attachment; cross-mount topology is covered
// separately by the retained-walker identity graph tests.
struct BackendProvider {
    void Retain(brook::VfsObject* o){brook::VfsObjectRetain(o);}
    void Release(brook::VfsObject* o){brook::VfsObjectRelease(o);}
    bool Same(brook::VfsObject* a,brook::VfsObject* b){
        return a->identity==b->identity &&
            static_cast<brook::Ext2OpenInode*>(a->priv)->mnt==static_cast<brook::Ext2OpenInode*>(b->priv)->mnt;
    }
    int Stat(brook::VfsObject* o,brook::RetainedNodeInfo& info){
        brook::VnodeStat stat{};int e=o->ops->stat(o,&stat);info={stat.isDir,stat.isSymlink};return e;
    }
    int Search(brook::VfsObject* o){return o->ops->access(o,1,false);}
    int Lookup(brook::VfsObject* o,const char* n,brook::VfsObject*& out){return o->ops->lookup(o,n,&out,false);}
    int Parent(brook::VfsObject* o,brook::VfsObject*,brook::VfsObject*& out){return o->ops->parent(o,&out,false);}
    int Readlink(brook::VfsObject* o,char* out,uint32_t cap){return o->ops->readlink(o,out,cap);}
};
// A stacked device (cryptvol) that is not USB-tagged but opts into stream IO
// gets ext2 readahead: sequential 64 KiB reads become large device reads,
// sized by DEVICE_IOCTL_PREFERRED_READ_BYTES. Without the opt-in, reads stay
// at the 64 KiB syscall chunk.
// Sync writes only the descriptor-table blocks that changed (whole blocks, so
// the disk image matches a full-table write); an unknown range writes it all.
static void TestPartialBgdtWrite()
{
    using namespace brook;
    struct Recorder { std::vector<std::pair<uint64_t, uint64_t>> writes; } recorder;
    const DeviceOps ops = {nullptr,
        [](Device* device, uint64_t at, const void*, uint64_t len) {
            static_cast<Recorder*>(device->priv)->writes.push_back({at, len});
            return int(len);
        }, nullptr, nullptr};
    Device device{&ops, "bgdt-range", DeviceType::Block, &recorder};
    Ext2Mount mount{};
    mount.dev = &device;
    mount.blockSize = 1024;
    mount.blockShift = 10;
    mount.groupCount = 300;
    mount.bgdtDiskOff = 2048;
    std::vector<Ext2BlockGroupDesc> table(300);
    mount.bgdt = table.data();
    const uint64_t size = 300 * sizeof(Ext2BlockGroupDesc);
    assert(Ext2WriteBGDT(&mount));
    assert(recorder.writes.size() == 1 && recorder.writes[0] == std::make_pair(uint64_t(2048), size));
    recorder.writes.clear();
    Ext2MarkGroupDirty(&mount, 100);
    assert(mount.bgdtDirty && Ext2WriteBGDT(&mount));
    assert(recorder.writes.size() == 1 && recorder.writes[0] == std::make_pair(uint64_t(2048 + 3072), uint64_t(1024)));
    recorder.writes.clear();
    Ext2MarkGroupDirty(&mount, 299); // range now spans blocks 3..9; the last is partial
    assert(Ext2WriteBGDT(&mount));
    assert(recorder.writes.size() == 1 &&
           recorder.writes[0] == std::make_pair(uint64_t(2048 + 3072), size - 3072));
}

static void TestStackedReadahead(const char* fixturePath, bool stream)
{
    using namespace brook;
    std::ifstream input(fixturePath, std::ios::binary);
    assert(input);
    struct Stacked {
        std::vector<unsigned char> image;
        std::vector<uint64_t> reads, writes;
        bool stream;
    } stacked{{std::istreambuf_iterator<char>(input), {}}, {}, {}, stream};
    const DeviceOps ops = {
        [](Device* device, uint64_t at, void* data, uint64_t len) {
            auto& fixture = *static_cast<Stacked*>(device->priv);
            fixture.reads.push_back(len);
            Device raw = *device;
            raw.priv = &fixture.image;
            return readDisk(&raw, at, data, len);
        },
        [](Device* device, uint64_t at, const void* data, uint64_t len) {
            auto& fixture = *static_cast<Stacked*>(device->priv);
            fixture.writes.push_back(len);
            Device raw = *device;
            raw.priv = &fixture.image;
            return writeDisk(&raw, at, data, len);
        },
        [](Device* device, uint32_t cmd, void*) {
            const auto& fixture = *static_cast<Stacked*>(device->priv);
            if (cmd == DEVICE_IOCTL_EXT2_STREAM_IO) return fixture.stream ? 1 : 0;
            if (cmd == DEVICE_IOCTL_PREFERRED_READ_BYTES) return 1 << 20;
            if (cmd == DEVICE_IOCTL_FLUSH) return 0;
            return -95; // not USB-tagged, no write fence, no DMA reads
        }, nullptr,
    };
    constexpr uint8_t drive = 2;
    Device device{&ops, "stacked-stream", DeviceType::Block, &stacked};
    auto* savedDevice = g_ext2Devices[drive];
    g_ext2Devices[drive] = &device;
    void* priv = nullptr;
    assert(Ext2FsMount(drive, &priv));
    auto* mnt = static_cast<Ext2Mount*>(priv);
    mnt->skipPermChecks = true;
    assert(!mnt->taggedReads && mnt->sequentialReads == stream && mnt->readBurst == (1u << 20));
    // 1 MiB append transactions only on the stream opt-in; 64 KiB otherwise.
    assert(Ext2AppendBlocks(mnt) == (stream ? 256u : 16u));
    VfsObject* root = nullptr;
    assert(!Ext2RootObject(mnt, drive, &root));
    int error = 0;
    Vnode* node = Ext2ObjectCreate(root, "stream", VFS_O_WRITE, 0600, &error);
    assert(node && !error);
    constexpr uint64_t bytes = 6u << 20;
    constexpr uint64_t total = bytes + 300000;
    std::vector<unsigned char> data(bytes);
    for (uint64_t i = 0; i < bytes; ++i) data[i] = static_cast<unsigned char>(i * 131 + (i >> 16));
    uint64_t offset = 0;
    stacked.writes.clear();
    assert(node->ops->write(node, data.data(), bytes, &offset) == int(bytes));
    uint64_t largestWrite = 0;
    for (auto n : stacked.writes) largestWrite = n > largestWrite ? n : largestWrite;
    assert(largestWrite == (stream ? (1u << 20) : 65536u));
    // An unaligned tail append and a small append still land correctly.
    std::vector<unsigned char> tail(300000);
    for (size_t i = 0; i < tail.size(); ++i) tail[i] = static_cast<unsigned char>(i * 7 + 1);
    assert(node->ops->write(node, tail.data(), tail.size(), &offset) == int(tail.size()));
    data.insert(data.end(), tail.begin(), tail.end());
    closeNode(node);
    // Drop cached data blocks so the reads below reach the device.
    for (uint32_t i = 0; i < mnt->blockCacheSlots; ++i) mnt->blockCacheBlockNum[i] = 0;
    VfsObject* object = nullptr;
    assert(!Ext2ObjectChild(root, "stream", &object));
    node = Ext2ObjectOpen(object, VFS_O_READ, &error);
    assert(node && !error);
    stacked.reads.clear();
    std::vector<unsigned char> back(total);
    offset = 0;
    for (uint64_t at = 0; at < total; at += 65536) {
        const uint64_t want = total - at < 65536 ? total - at : 65536;
        assert(Ext2FileReadKernel(node, back.data() + at, want, &offset) == int(want));
    }
    assert(back == data);
    uint64_t largest = 0;
    for (auto n : stacked.reads) largest = n > largest ? n : largest;
    if (stream) {
        assert(largest >= (512u << 10));
        assert(stacked.reads.size() < bytes / 65536 / 2);
    } else {
        assert(largest <= 65536);
    }
    closeNode(node);
    VfsObjectRelease(object);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));
    g_ext2Devices[drive] = savedDevice;
    // run.py checks every child image with e2fsck -fn.
    std::ofstream result(std::string(fixturePath) + (stream ? ".child-stacked" : ".child-stacked-64k"),
                         std::ios::binary);
    result.write(reinterpret_cast<const char*>(stacked.image.data()), stacked.image.size());
    assert(result);
}

// 13 Dec durability policy on a stacked stream (cryptvol) mount: bulk writes
// sync on the 16 MiB cadence; O_SYNC syncs and flushes per write call;
// O_APPEND syncs per write call, leaving no metadata pending. A plain stacked
// mount without the cryptvol stream opt-in keeps the old behaviour.
static void TestCryptDurability(const char* fixturePath, bool stream)
{
    using namespace brook;
    std::ifstream input(fixturePath, std::ios::binary);
    assert(input);
    struct Stacked { std::vector<unsigned char> image; bool stream; } stacked{{std::istreambuf_iterator<char>(input), {}}, stream};
    const DeviceOps ops = {
        [](Device* device, uint64_t at, void* data, uint64_t len) {
            Device raw = *device; raw.priv = &static_cast<Stacked*>(device->priv)->image;
            return readDisk(&raw, at, data, len);
        },
        [](Device* device, uint64_t at, const void* data, uint64_t len) {
            Device raw = *device; raw.priv = &static_cast<Stacked*>(device->priv)->image;
            return writeDisk(&raw, at, data, len);
        },
        [](Device* device, uint32_t cmd, void*) {
            const auto& fixture = *static_cast<Stacked*>(device->priv);
            if (cmd == DEVICE_IOCTL_EXT2_STREAM_IO) return fixture.stream ? 1 : 0;
            if (cmd == DEVICE_IOCTL_PREFERRED_READ_BYTES) return 1 << 20;
            if (cmd == DEVICE_IOCTL_FLUSH) return 0;
            return -95;
        }, nullptr,
    };
    constexpr uint8_t drive = 2;
    Device device{&ops, "stacked-durability", DeviceType::Block, &stacked};
    auto* savedDevice = g_ext2Devices[drive];
    g_ext2Devices[drive] = &device;
    void* priv = nullptr;
    assert(Ext2FsMount(drive, &priv));
    auto* mnt = static_cast<Ext2Mount*>(priv);
    mnt->skipPermChecks = true;
    assert(mnt->logAppendSync == stream);
    assert(mnt->syncProbe.autoOps == (stream ? 4096u : 256u));
    VfsObject* root = nullptr;
    assert(!Ext2RootObject(mnt, drive, &root));
    int error = 0;

    // Bulk: 20 MiB in 1 MiB calls, no sync flags. About 5125 allocations:
    // one automatic sync at 4096 (was one per 256, i.e. about 20).
    Vnode* bulk = Ext2ObjectCreate(root, "bulk", VFS_O_WRITE, 0600, &error);
    assert(bulk && !error);
    std::vector<unsigned char> mib(1u << 20, 0x5a);
    uint64_t offset = 0;
    const auto autoBefore = mnt->syncProbe.autoCount;
    const unsigned flushBefore = flushCalls;
    for (int i = 0; i < 20; ++i) {
        assert(bulk->ops->write(bulk, mib.data(), mib.size(), &offset) == int(mib.size()));
        assert(!VfsWriteDurability(bulk, 0)); // plain write: nothing extra
    }
    const auto autoSyncs = mnt->syncProbe.autoCount - autoBefore;
    if (stream) assert(autoSyncs == 1 && flushCalls - flushBefore == 1);
    else assert(autoSyncs >= 19 && autoSyncs <= 21);
    if (stream) assert(mnt->pendingMetaOps > 1000); // the tail stays inside the 16 MiB window
    closeNode(bulk);

    // O_APPEND log: each call syncs (cryptvol only) and leaves nothing pending.
    Vnode* log = Ext2ObjectCreate(root, "log", VFS_O_WRITE, 0600, &error);
    assert(log && !error);
    const char line[] = "2026-12-13 brook: log line\n";
    offset = 0;
    for (int i = 0; i < 300; ++i) { // crosses block boundaries: allocations each ~150 calls
        const unsigned flushes = flushCalls;
        const auto logs = mnt->syncProbe.logCount;
        assert(log->ops->write(log, line, sizeof line - 1, &offset) == int(sizeof line - 1));
        assert(!VfsWriteDurability(log, 0x400));
        if (stream) {
            assert(mnt->syncProbe.logCount == logs + 1 && flushCalls == flushes + 1);
            assert(mnt->pendingMetaOps == 0 && !mnt->bgdtDirty);
        } else {
            assert(mnt->syncProbe.logCount == logs && flushCalls == flushes);
        }
    }

    // O_SYNC / O_DSYNC (and RWF_[D]SYNC): every mount, every call.
    for (int i = 0; i < 5; ++i) {
        const unsigned flushes = flushCalls;
        const auto osyncs = mnt->syncProbe.osyncCount;
        assert(log->ops->write(log, line, sizeof line - 1, &offset) == int(sizeof line - 1));
        assert(!VfsWriteDurability(log, 0x1000));
        assert(mnt->syncProbe.osyncCount == osyncs + 1 && flushCalls == flushes + 1);
        assert(mnt->pendingMetaOps == 0 && !mnt->bgdtDirty);
    }
    // Both flags: one sync, counted as O_SYNC.
    {
        const unsigned flushes = flushCalls;
        assert(log->ops->write(log, line, sizeof line - 1, &offset) == int(sizeof line - 1));
        assert(!VfsWriteDurability(log, 0x1000 | 0x400) && flushCalls == flushes + 1);
    }
    closeNode(log);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));
    g_ext2Devices[drive] = savedDevice;
    std::ofstream result(std::string(fixturePath) + (stream ? ".child-durable" : ".child-durable-64k"),
                         std::ios::binary);
    result.write(reinterpret_cast<const char*>(stacked.image.data()), stacked.image.size());
    assert(result);
}

static void TestTaggedInodeTable(const char* fixturePath, bool writeBehind)
{
    using namespace brook;
    std::ifstream input(fixturePath, std::ios::binary);
    assert(input);
    std::vector<unsigned char> image{std::istreambuf_iterator<char>(input), {}};
    uint64_t failedBatchAt = UINT64_MAX;
    unsigned rejectedBatches = 0;
    unsigned singleRetries = 0;
    struct TaggedDisk {
        std::vector<unsigned char>& image;
        uint64_t& failedBatchAt;
        unsigned& rejectedBatches;
        unsigned& singleRetries;
    } tagged{image, failedBatchAt, rejectedBatches, singleRetries};
    const DeviceOps ops = {
        [](Device* device, uint64_t at, void* data, uint64_t len) {
            Device raw = *device;
            raw.priv = &static_cast<TaggedDisk*>(device->priv)->image;
            return readDisk(&raw, at, data, len);
        },
        [](Device* device, uint64_t at, const void* data, uint64_t len) {
            Device raw = *device;
            raw.priv = &static_cast<TaggedDisk*>(device->priv)->image;
            return writeDisk(&raw, at, data, len);
        },
        [](Device* device, uint32_t cmd, void* arg) {
            if (cmd != DEVICE_IOCTL_USB_TAGGED_READ) return 0;
            if (!arg) return 1;
            const auto& request = *static_cast<const UsbTaggedRead*>(arg);
            auto& fixture = *static_cast<TaggedDisk*>(device->priv);
            if (request.source == UsbReadSource::Inode && request.offset == fixture.failedBatchAt) {
                if (request.bytes > 4096) {
                    assert(request.bytes == 16384);
                    ++fixture.rejectedBatches;
                    return -5;
                }
                assert(request.bytes == 4096);
                ++fixture.singleRetries;
            }
            return device->ops->read(device, request.offset, request.data, request.bytes);
        }, nullptr,
    };
    constexpr uint8_t drive = 1;
    Device device{&ops, "tagged-inode-table", DeviceType::Block, &tagged};
    auto* savedDevice = g_ext2Devices[drive];
    g_ext2Devices[drive] = &device;
    auto mountDisk = [&]() {
        g_ext2WritebackMiB = writeBehind ? 1 : 0;
        void* priv = nullptr;
        assert(Ext2FsMount(drive, &priv));
        g_ext2WritebackMiB = 0;
        auto* mnt = static_cast<Ext2Mount*>(priv);
        assert(mnt->taggedReads && bool(mnt->writeback.bytes) == writeBehind);
        mnt->skipPermChecks = true;
        return mnt;
    };
    auto* mnt = mountDisk();
    VfsObject* root = nullptr;
    assert(!Ext2RootObject(mnt, drive, &root));
    int error = 0;
    Vnode* node = Ext2ObjectCreate(root, "tagged", VFS_O_WRITE, 0600, &error);
    assert(node && !error);
    const uint32_t ino = static_cast<Ext2FilePriv*>(node->priv)->inode;
    const uint32_t inodeIndex = ino - 1;
    const auto group = inodeIndex / mnt->inodesPerGroup;
    const uint64_t inodeOffset = uint64_t(mnt->bgdt[group].bg_inode_table) * mnt->blockSize +
        uint64_t(inodeIndex % mnt->inodesPerGroup) * mnt->inodeSize;
    const uint32_t blockSize = mnt->blockSize;
    assert(blockSize == 4096);
    const uint32_t pointers = blockSize / sizeof(uint32_t);
    const uint32_t firstDouble = 12 + pointers;
    const uint32_t extent = firstDouble + pointers + 3;
    auto rawPointer = [&](uint32_t block, uint32_t slot) {
        if (!block) return uint32_t{0};
        uint32_t value;
        const uint64_t offset = uint64_t(block) * blockSize + slot * sizeof(value);
        assert(offset + sizeof(value) <= image.size());
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
    };
    unsigned checkCount = 0;
    auto check = [&]() {
        ++checkCount;
        // Read the table and walk cached pointers before draining write-behind.
        // Compare against the independent raw disk walk after the drain.
        Ext2Inode observed{};
        std::vector<uint32_t> observedMap(extent);
        KRwLockReadLock(&g_ext2Lock);
        Ext2InodeCacheInvalidate(mnt, ino);
        assert(Ext2ReadInode(mnt, ino, &observed));
        for (uint32_t i = 0; i < extent; ++i) {
            const auto mapped = Ext2BlockMap(mnt, &observed, i);
            assert(!mapped.failed);
            observedMap[i] = mapped.block;
        }
        KRwLockReadUnlock(&g_ext2Lock);
        assert(!Ext2FsSync(mnt));
        Ext2Inode raw{};
        std::memcpy(&raw, image.data() + inodeOffset, sizeof(raw));
        if (std::memcmp(&observed, &raw, sizeof(raw))) {
            std::fprintf(stderr, "tagged inode mismatch at step %u (write-behind=%u)\n",
                         checkCount, writeBehind);
            std::abort();
        }
        for (uint32_t i = 0; i < extent; ++i) {
            uint32_t block;
            if (i < 12) block = raw.i_block[i];
            else if (i < firstDouble) block = rawPointer(raw.i_block[12], i - 12);
            else block = rawPointer(rawPointer(raw.i_block[13], (i - firstDouble) / pointers),
                                    (i - firstDouble) % pointers);
            assert(observedMap[i] == block);
        }
        return observed;
    };

    assert(check().i_size == 0);
    Ext2BlockCacheInvalidate(mnt, inodeOffset / blockSize);
    failedBatchAt = inodeOffset / blockSize * blockSize;
    assert(check().i_size == 0);
    assert(rejectedBatches == 1 && singleRetries == 1);
    failedBatchAt = UINT64_MAX;

    std::vector<uint8_t> payload(uint64_t(extent) * blockSize, 0x5a);
    uint64_t position = 0;
    for (size_t done = 0; done < payload.size();) {
        const size_t count = std::min(size_t{65536}, payload.size() - done);
        assert(node->ops->write(node, payload.data() + done, count, &position) == int(count));
        if (writeBehind) assert(mnt->writeback.count);
        done += count;
        assert(check().i_size == done);
    }
    assert(check().i_block[13]);
    assert(!node->ops->chmod(node, 0644));
    assert((check().i_mode & 0777) == 0644);
    const VnodeTime times[] = {{1792627101, 0}, {1792627102, 0}};
    assert(!node->ops->set_times(node, times));
    const auto dated = check();
    assert(dated.i_atime == times[0].sec && dated.i_mtime == times[1].sec);

    const uint64_t smaller = uint64_t(firstDouble + 1) * blockSize + 17;
    assert(!node->ops->truncate(node, smaller));
    assert(check().i_size == smaller);
    assert(!node->ops->truncate(node, payload.size()));
    assert(check().i_size == payload.size());
    assert(!root->ops->rename(root, "tagged", root, "renamed"));
    assert(check().i_links_count == 1);
    closeNode(node);
    VfsObjectRelease(root);
    assert(Ext2FsCanUnmount(mnt) && !Ext2FsUnmount(mnt));

    mnt = mountDisk();
    assert(check().i_size == payload.size());
    assert(!Ext2RootObject(mnt, drive, &root));
    VfsObject* renamed = nullptr;
    assert(!Ext2ObjectChild(root, "renamed", &renamed));
    assert(static_cast<Ext2OpenInode*>(renamed->priv)->inode == ino);
    assert(!root->ops->remove(root, "renamed", false));
    assert(check().i_links_count == 0);
    VfsObjectRelease(renamed);
    // Sync reclaims zero-holder orphans. Compare the reclaimed inode after
    // that transaction has run, separately from the open-unlinked check.
    assert(!Ext2FsSync(mnt));
    const auto freed = check();
    assert(freed.i_size == 0 && freed.i_blocks == 0);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));

    mnt = mountDisk();
    assert(check().i_links_count == 0);
    assert(!Ext2RootObject(mnt, drive, &root));
    renamed = nullptr;
    assert(Ext2ObjectChild(root, "renamed", &renamed) == -2 && !renamed);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));
    g_ext2Devices[drive] = savedDevice;
    std::ofstream result(std::string(fixturePath) + (writeBehind ? ".child-queued" : ".child-sync"),
                         std::ios::binary);
    result.write(reinterpret_cast<const char*>(image.data()), image.size());
    assert(result);
}

static void TestBatchedIndirectReads(bool badNeighbor)
{
    using namespace brook;
    constexpr uint32_t size = 1024;
    constexpr uint32_t pointers = size / sizeof(uint32_t);
    std::vector<unsigned char> blocks(12 * size);
    auto pointer = [&](uint32_t block, uint32_t index, uint32_t target) {
        std::memcpy(blocks.data() + block * size + index * sizeof(target), &target, sizeof(target));
    };
    pointer(1, 0, 4);
    pointer(1, 1, 5);
    pointer(1, 2, 7); // The batch must stop at this gap.
    pointer(4, 0, 8);
    pointer(5, 0, 9);
    pointer(7, 0, 10);
    unsigned reads = 0;
    struct Reader {
        std::vector<unsigned char>& blocks;
        unsigned& reads;
        bool badNeighbor;
    } reader{blocks, reads, badNeighbor};
    const DeviceOps ops = {nullptr, nullptr,
        [](Device* dev, uint32_t cmd, void* arg) -> int {
            if (cmd != DEVICE_IOCTL_USB_TAGGED_READ) return 0;
            const auto& read = *static_cast<const UsbTaggedRead*>(arg);
            auto& fixture = *static_cast<Reader*>(dev->priv);
            assert(read.source == UsbReadSource::Indirect);
            ++fixture.reads;
            if (fixture.badNeighbor && read.offset <= 5 * size &&
                read.offset + read.bytes > 5 * size) return -5;
            if (!fixture.badNeighbor && read.offset == 4 * size) assert(read.bytes == 2 * size);
            std::memcpy(read.data, fixture.blocks.data() + read.offset, read.bytes);
            return read.bytes;
        }, nullptr};
    Device device{&ops, "indirect-batch-test", DeviceType::Block, &reader};
    Ext2Mount mount{};
    mount.dev = &device;
    mount.taggedReads = true;
    mount.blockSize = size;
    mount.blockShift = 10;
    mount.maxFileBytes = Ext2MaxFileBytes(10);
    mount.totalBlocks = 12;
    Ext2Inode inode{};
    inode.i_block[13] = 1;
    assert(Ext2BlockMap(&mount, &inode, 12 + pointers).block == 8);
    assert(reads == (badNeighbor ? 3u : 2u));
    const auto next = Ext2BlockMap(&mount, &inode, 12 + 2 * pointers);
    if (badNeighbor) assert(next.failed);
    else assert(!next.failed && next.block == 9 && reads == 2);
    assert(Ext2BlockMap(&mount, &inode, 12 + 3 * pointers).block == 10);
    assert(reads == (badNeighbor ? 5u : 3u));
    for (auto* page : mount.indCacheData) if (page) kfree(page);
}

static void TestFailedIndirectReads()
{
    using namespace brook;
    constexpr uint32_t size = 1024;
    constexpr uint32_t pointers = size / sizeof(uint32_t);
    std::vector<unsigned char> blocks(8 * size);
    blocks[2 * size] = 0x5a;
    uint32_t allocatedBlock = 5;
    std::memcpy(blocks.data() + size, &allocatedBlock, sizeof(allocatedBlock));
    blocks[5 * size] = 0x92;
    uint32_t doubleLeaf = 4;
    std::memcpy(blocks.data() + 3 * size, &doubleLeaf, sizeof(doubleLeaf));
    std::memcpy(blocks.data() + 4 * size, &allocatedBlock, sizeof(allocatedBlock));

    Device source{&diskOps,"indirect-io-test",DeviceType::Block,&blocks};
    Ext2Mount fixture{};
    fixture.dev = &source;
    fixture.blockSize = size;
    fixture.blockShift = 10;
    fixture.maxFileBytes = Ext2MaxFileBytes(10);
    fixture.totalBlocks = 8;
    Ext2Inode inode{};
    inode.i_size = (12 + pointers + pointers * pointers + 1) * size;
    inode.i_block[11] = 2;
    inode.i_block[12] = 1;
    inode.i_block[13] = 3;
    inode.i_block[14] = 7;
    unsigned char out[2 * size];

    failReadOffset = size;
    std::memset(out, 0xcc, sizeof(out));
    assert(Ext2ReadInodeData(&fixture, &inode, out, size, 12 * size) == -5);
    assert(out[0] == 0xcc);
    // Never allocate a replacement on a failed read of existing pointers.
    assert(Ext2EnsureBlock(&fixture, &inode, 0, 12) == 0);
    assert(Ext2ReadInodeData(&fixture, &inode, out, 2 * size, 11 * size) == size);
    assert(out[0] == 0x5a && out[size] == 0xcc);

    failAllocation = 0;
    assert(Ext2ReadInodeData(&fixture, &inode, out, size, 12 * size) == -5 && failTriggered);
    failTriggered = false;
    failReadOffset = 4 * size;
    assert(Ext2ReadInodeData(&fixture, &inode, out, size, (12 + pointers) * size) == -5);
    failReadOffset = 7 * size;
    assert(Ext2ReadInodeData(&fixture, &inode, out, size,
                            (12 + pointers + pointers * pointers) * size) == -5);
    failReadOffset = ~uint64_t{0};

    assert(Ext2ReadInodeData(&fixture, &inode, out, size, 12 * size) == size);
    assert(out[0] == 0x92);
    // The next pointer in that same, successfully read block is a true hole.
    std::memset(out, 0xcc, sizeof(out));
    assert(Ext2ReadInodeData(&fixture, &inode, out, size, 13 * size) == size);
    unsigned char zeros[size]{};
    assert(std::memcmp(out, zeros, size) == 0);
    failReadOffset = 5 * size;
    assert(Ext2ReadInodeData(&fixture, &inode, out, size, 12 * size) == -5);
    assert(Ext2ReadInodeData(&fixture, &inode, out, 32, 12 * size + 8) == -5);
    failReadOffset = ~uint64_t{0};
    for (auto* buffer : fixture.indCacheData) kfree(buffer);
}

static void TestDirectoryReadFailure(brook::Ext2Mount* mount)
{
    using namespace brook;
    const bool skipPermissions = mount->skipPermChecks;
    mount->skipPermChecks = true;
    int error = 0;
    auto* source = Ext2FsOpenModeChecked(mount, 0, "rename-source", VFS_O_CREATE | VFS_O_WRITE, 0600, &error);
    assert(source && !error);
    closeNode(source);

    Ext2Inode root{}, directory{};
    KRwLockReadLock(&g_ext2Lock);
    assert(Ext2ReadInode(mount, EXT2_ROOT_INO, &root));
    const auto inode = Ext2DirLookup(mount, EXT2_ROOT_INO, &root, "dir");
    assert(inode && Ext2ReadInode(mount, inode, &directory));
    KRwLockReadUnlock(&g_ext2Lock);
    assert(directory.i_block[0]);
    const auto before = disk;

    failReadOffset = uint64_t(directory.i_block[0]) << mount->blockShift;
    assert(!Ext2FsOpenModeChecked(mount, 0, "dir/marker", 0, 0, &error) && error == -5);
    assert(!Ext2FsOpenModeChecked(mount, 0, "dir/marker", VFS_O_CREATE | VFS_O_WRITE, 0600, &error) && error == -5);
    assert(!Ext2FsOpenModeChecked(mount, 0, "dir/marker", VFS_O_CREATE | VFS_O_EXCL, 0600, &error) && error == -5);
    assert(Ext2FsRename(mount, 0, "rename-source", "dir/marker") == -5);
    assert(Ext2FsRemoveAt(mount, 0, "dir/marker", false, EXT2_ROOT_INO) == -5);
    assert(Ext2FsMkdir(mount, 0, "dir/subdir", 0755) == -5);
    assert(Ext2FsSymlink(mount, 0, "marker", "dir/linked") == -5);
    assert(!Ext2FsCreateSocket(mount, 0, "dir/socket", 0600, &error) && error == -5);
    assert(disk == before);
    failReadOffset = ~uint64_t{0};

    auto* marker = Ext2FsOpenModeChecked(mount, 0, "dir/marker", 0, 0, &error);
    assert(marker && !error);
    closeNode(marker);
    assert(!Ext2FsUnlink(mount, 0, "rename-source"));
    mount->skipPermChecks = skipPermissions;
}


// Byte pattern for large-file tests; depends on the high offset bits so a
// wrapped 32-bit offset or size cannot read back as the expected data.
static uint8_t LargePattern(uint64_t offset)
{
    uint64_t x = offset * 0x9e3779b97f4a7c15ULL;
    return static_cast<uint8_t>((x >> 29) ^ (offset >> 32) ^ 0x5a);
}

// Files above 4 GiB on a private image: i_size_high, triply indirect
// allocation/lookup/truncate, append batches across the doubly/triply
// boundary, i_blocks accounting and the size limit. The written image is
// checked with e2fsck -fn by run.py; a raw block-tree walk is the oracle here.
static void TestLargeFiles(const char* fixturePath, bool expectLargeFileFeature)
{
    using namespace brook;
    std::ifstream input(fixturePath, std::ios::binary);
    assert(input);
    std::vector<unsigned char> image{std::istreambuf_iterator<char>(input), {}};
    input.close();
    constexpr uint8_t drive = 2;
    Device device{&diskOps, "large-file-fixture", DeviceType::Block, &image};
    auto* savedDevice = g_ext2Devices[drive];
    g_ext2Devices[drive] = &device;
    void* priv = nullptr;
    assert(Ext2FsMount(drive, &priv));
    auto* mnt = static_cast<Ext2Mount*>(priv);
    mnt->skipPermChecks = true;
    const uint64_t blockSize = mnt->blockSize;
    const uint64_t pointers = blockSize / 4;
    assert(bool(mnt->roCompat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE) == expectLargeFileFeature);
    // Linux ext2_max_size values for 1 KiB (tree-limited, ~16 GiB) and
    // 4 KiB (i_blocks-limited, ~2 TiB) blocks.
    assert(Ext2MaxFileBytes(10) == 16843020ULL * 1024);
    assert(Ext2MaxFileBytes(12) == 536346110ULL * 4096);
    assert(mnt->maxFileBytes == Ext2MaxFileBytes(mnt->blockShift));

    auto raw32 = [&](uint64_t offset) {
        uint32_t value;
        assert(offset + 4 <= image.size());
        std::memcpy(&value, image.data() + offset, 4);
        return value;
    };
    auto rawInode = [&](uint32_t ino) {
        assert(!Ext2FsSync(mnt));
        const uint32_t index = ino - 1, group = index / mnt->inodesPerGroup;
        const uint64_t at = uint64_t(mnt->bgdt[group].bg_inode_table) * blockSize +
            uint64_t(index % mnt->inodesPerGroup) * mnt->inodeSize;
        Ext2Inode inode{};
        std::memcpy(&inode, image.data() + at, sizeof(inode));
        return inode;
    };
    // Independent walk of the on-disk block tree.
    auto rawMap = [&](const Ext2Inode& inode, uint64_t fileBlock) -> uint32_t {
        if (fileBlock < 12) return inode.i_block[fileBlock];
        fileBlock -= 12;
        uint64_t span = 1;
        for (unsigned depth = 1; depth <= 3; ++depth) {
            span *= pointers;
            if (fileBlock < span) {
                uint32_t block = inode.i_block[11 + depth];
                for (uint64_t level = span / pointers; block; level /= pointers) {
                    block = raw32(uint64_t(block) * blockSize + (fileBlock / level % pointers) * 4);
                    if (level == 1) break;
                }
                return block;
            }
            fileBlock -= span;
        }
        assert(false);
        return 0;
    };
    // Count every allocated tree block (data and indirect), as i_blocks must.
    std::function<uint64_t(uint32_t, unsigned)> rawCount = [&](uint32_t block, unsigned depth) -> uint64_t {
        if (!block) return 0;
        uint64_t count = 1;
        if (depth)
            for (uint64_t i = 0; i < pointers; ++i)
                count += rawCount(raw32(uint64_t(block) * blockSize + i * 4), depth - 1);
        return count;
    };
    auto checkBlocks = [&](uint32_t ino) {
        const auto inode = rawInode(ino);
        uint64_t blocks = 0;
        for (unsigned i = 0; i < 15; ++i) blocks += rawCount(inode.i_block[i], i < 12 ? 0 : i - 11);
        assert(inode.i_blocks == blocks * (blockSize / 512));
        return inode;
    };
    auto rawSize = [](const Ext2Inode& inode) {
        return uint64_t(inode.i_size) | (uint64_t(inode.i_dir_acl) << 32);
    };

    VfsObject* root = nullptr;
    assert(!Ext2RootObject(mnt, drive, &root));
    int error = 0;
    Vnode* node = Ext2ObjectCreate(root, "large", VFS_O_WRITE, 0600, &error);
    assert(node && !error);
    const uint32_t ino = static_cast<Ext2FilePriv*>(node->priv)->inode;
    constexpr uint64_t GiB = 1ULL << 30;
    const uint64_t tripleStart = (12 + pointers + pointers * pointers) * blockSize;
    const uint64_t tripleMiddle = tripleStart + pointers * pointers * blockSize;
    struct Region { uint64_t offset, length; };
    // At least 6 GiB, and past the second triply indirect middle block.
    const uint64_t end = std::max(6 * GiB, tripleMiddle + 64 * 1024);
    std::vector<Region> regions = {
        {0, 3 * blockSize + 7},
        {4 * GiB - 1 - 2 * blockSize - 3, 4 * blockSize + 9}, // 4 GiB - 1, 4 GiB, 4 GiB + 1
        {tripleStart - blockSize - 5, 2 * blockSize + 11},    // double -> triple
        {tripleMiddle - 3, 7},                                // second triple middle
        {5 * GiB, blockSize + 1},
        {end - 2 * blockSize - 13, 2 * blockSize + 13},
    };
    for (const auto& region : regions) {
        std::vector<uint8_t> data(region.length);
        for (uint64_t i = 0; i < region.length; ++i) data[i] = LargePattern(region.offset + i);
        uint64_t position = region.offset;
        assert(node->ops->write(node, data.data(), data.size(), &position) == int(data.size()));
        assert(position == region.offset + region.length);
    }
    VnodeStat stat{};
    assert(!node->ops->stat(node, &stat) && stat.size == end);
    uint64_t kept = end; // data survives below the smallest size since written
    auto inRegion = [&](uint64_t offset, uint64_t size) {
        if (offset >= size || offset >= kept) return false;
        for (const auto& region : regions)
            if (offset >= region.offset && offset < region.offset + region.length) return true;
        return false;
    };
    // Read back through the backend around each region, and compare the
    // backend's block map with the raw tree walk.
    auto verify = [&](uint64_t size) {
        auto inode = checkBlocks(ino);
        assert(rawSize(inode) == size && inode.i_size == uint32_t(size));
        for (const auto& region : regions) {
            const uint64_t from = region.offset > 2 * blockSize ? region.offset - 2 * blockSize : 0;
            const uint64_t length = region.length + 4 * blockSize;
            std::vector<uint8_t> data(length, 0xee);
            uint64_t position = from;
            const int got = node->ops->read(node, data.data(), length, &position);
            const uint64_t expect = from >= size ? 0 : std::min(length, size - from);
            assert(got == int(expect));
            for (uint64_t i = 0; i < expect; ++i)
                if (data[i] != (inRegion(from + i, size) ? LargePattern(from + i) : 0)) {
                    std::fprintf(stderr, "large read mismatch block=%llu size=%llu at=%llu got=%u\n",
                                 (unsigned long long)blockSize, (unsigned long long)size,
                                 (unsigned long long)(from + i), data[i]);
                    std::abort();
                }
            for (uint64_t at = from; at < from + length; at += blockSize) {
                const uint64_t fileBlock = at / blockSize;
                KRwLockReadLock(&g_ext2Lock);
                const auto mapped = Ext2BlockMap(mnt, &inode, uint32_t(fileBlock));
                KRwLockReadUnlock(&g_ext2Lock);
                assert(!mapped.failed && mapped.block == rawMap(inode, fileBlock));
                if (fileBlock * blockSize >= size) assert(!mapped.block);
                if (mapped.block)
                    for (uint64_t i = 0; i < blockSize && fileBlock * blockSize + i < size; ++i) {
                        const uint64_t offset = fileBlock * blockSize + i;
                        assert(image[uint64_t(mapped.block) * blockSize + i] ==
                               (inRegion(offset, size) ? LargePattern(offset) : 0));
                    }
            }
        }
        // A sparse 6 GiB file keeps only the touched blocks and their tree.
        assert(inode.i_blocks < 256 * (blockSize / 512));
        return inode;
    };
    auto inode = verify(end);
    assert(inode.i_block[14] && inode.i_dir_acl == end >> 32);

    // Shrink inside the triply indirect range, then below 4 GiB (and below
    // the doubly/triply boundary), then grow sparsely again.
    std::vector<uint64_t> sizes = {tripleMiddle + 1, 4 * GiB + GiB / 2, tripleStart + 1, 4 * GiB, 3 * GiB};
    std::sort(sizes.rbegin(), sizes.rend());
    for (uint64_t size : sizes) {
        assert(size < end);
        assert(!node->ops->truncate(node, size));
        kept = std::min(kept, size);
        assert(!node->ops->stat(node, &stat) && stat.size == size);
        inode = verify(size);
        if (size <= tripleStart) assert(!inode.i_block[14]);
    }
    assert(!inode.i_dir_acl);
    assert(!node->ops->truncate(node, end));
    verify(end);

    // Size limit: write the last byte, EFBIG at the limit, never wrap.
    const uint64_t limit = mnt->maxFileBytes;
    uint64_t position = limit - 1;
    const uint8_t last = 0xa5;
    assert(node->ops->write(node, &last, 1, &position) == 1 && position == limit);
    inode = checkBlocks(ino);
    assert(rawSize(inode) == limit && image[uint64_t(rawMap(inode, (limit - 1) / blockSize)) *
                                            blockSize + (limit - 1) % blockSize] == last);
    position = limit;
    assert(node->ops->write(node, &last, 1, &position) == -27 && position == limit);
    position = limit - 1;
    const uint8_t pair[2] = {1, 2};
    assert(node->ops->write(node, pair, 2, &position) == 1);
    assert(node->ops->truncate(node, limit + 1) == -27);
    assert(rawSize(checkBlocks(ino)) == limit);
    assert(!node->ops->truncate(node, 0));
    assert(rawSize(checkBlocks(ino)) == 0 && !rawInode(ino).i_blocks);

    // Batched appends (64 KiB, block aligned at EOF) across the doubly to
    // triply indirect boundary and a triply indirect middle boundary.
    for (uint64_t start : {tripleStart - 128 * 1024, tripleMiddle - 128 * 1024}) {
        assert(!node->ops->truncate(node, start));
        std::vector<uint8_t> data(64 * 1024);
        for (unsigned chunk = 0; chunk < 4; ++chunk) {
            position = start + chunk * data.size();
            for (uint64_t i = 0; i < data.size(); ++i) data[i] = LargePattern(position + i);
            assert(node->ops->write(node, data.data(), data.size(), &position) == int(data.size()));
        }
        inode = checkBlocks(ino);
        assert(rawSize(inode) == start + 256 * 1024);
        for (uint64_t at = start; at < start + 256 * 1024; at += blockSize) {
            const uint32_t block = rawMap(inode, at / blockSize);
            assert(block);
            for (uint64_t i = 0; i < blockSize; i += 61)
                assert(image[uint64_t(block) * blockSize + i] == LargePattern(at + i));
        }
        // Partial truncate in the middle of the appended run.
        assert(!node->ops->truncate(node, start + 100 * 1024 + 3));
        inode = checkBlocks(ino);
        assert(rawSize(inode) == start + 100 * 1024 + 3);
        assert(!rawMap(inode, (start + 104 * 1024) / blockSize));
        assert(!node->ops->truncate(node, 0));
    }
    // Leave a > 4 GiB sparse file for e2fsck.
    kept = end;
    for (const auto& region : regions) {
        std::vector<uint8_t> data(region.length);
        for (uint64_t i = 0; i < region.length; ++i) data[i] = LargePattern(region.offset + i);
        position = region.offset;
        assert(node->ops->write(node, data.data(), data.size(), &position) == int(data.size()));
    }
    verify(end);
    // The feature is set on disk by now even if mkfs omitted it.
    assert(mnt->roCompat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE);
    assert(raw32(1024 + __builtin_offsetof(Ext2Superblock, s_feature_ro_compat)) &
           EXT2_FEATURE_RO_COMPAT_LARGE_FILE);
    closeNode(node);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));

    // Remount: the 64-bit size and data survive.
    priv = nullptr;
    assert(Ext2FsMount(drive, &priv));
    mnt = static_cast<Ext2Mount*>(priv);
    mnt->skipPermChecks = true;
    assert(!Ext2RootObject(mnt, drive, &root));
    VfsObject* large = nullptr;
    assert(!Ext2ObjectChild(root, "large", &large));
    node = Ext2ObjectOpen(large, VFS_O_READ, &error);
    assert(node && !error);
    VfsObjectRelease(large);
    assert(!node->ops->stat(node, &stat) && stat.size == end);
    std::vector<uint8_t> tail(64);
    position = end - tail.size();
    assert(node->ops->read(node, tail.data(), tail.size(), &position) == int(tail.size()));
    for (uint64_t i = 0; i < tail.size(); ++i) assert(tail[i] == LargePattern(end - tail.size() + i));
    closeNode(node);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));
    g_ext2Devices[drive] = savedDevice;
    std::ofstream result(std::string(fixturePath) + ".child-large", std::ios::binary | std::ios::trunc);
    result.write(reinterpret_cast<const char*>(image.data()), image.size());
    assert(result);
}

// fallocate on a private image: holes inside and past EOF become zeroed,
// allocated blocks (including over freed blocks holding old data), across
// the doubly/triply boundary on 1 KiB blocks; KEEP_SIZE keeps the size;
// ENOSPC keeps the allocated prefix; a full write returns ENOSPC, not 0.
// run.py checks the resulting image with e2fsck -fn.
static void TestFallocate(const char* fixturePath)
{
    using namespace brook;
    std::ifstream input(fixturePath, std::ios::binary);
    assert(input);
    std::vector<unsigned char> image{std::istreambuf_iterator<char>(input), {}};
    input.close();
    constexpr uint8_t drive = 2;
    Device device{&diskOps, "fallocate-fixture", DeviceType::Block, &image};
    auto* savedDevice = g_ext2Devices[drive];
    g_ext2Devices[drive] = &device;
    void* priv = nullptr;
    assert(Ext2FsMount(drive, &priv));
    auto* mnt = static_cast<Ext2Mount*>(priv);
    mnt->skipPermChecks = true;
    const uint64_t blockSize = mnt->blockSize, pointers = blockSize / 4;
    VfsObject* root = nullptr;
    assert(!Ext2RootObject(mnt, drive, &root));
    int error = 0;
    auto freeBlocks = [&]() {
        uint64_t total = 0;
        for (uint32_t g = 0; g < mnt->groupCount; ++g) total += mnt->bgdt[g].bg_free_blocks_count;
        return total;
    };
    auto sizeOf = [&](Vnode* node) { VnodeStat st{}; assert(!node->ops->stat(node, &st)); return st.size; };
    auto mapped = [&](Vnode* node, uint64_t fileBlock) {
        Ext2Inode inode{};
        KRwLockReadLock(&g_ext2Lock);
        assert(Ext2ReadInode(mnt, static_cast<Ext2FilePriv*>(node->priv)->inode, &inode));
        const auto lookup = Ext2BlockMap(mnt, &inode, uint32_t(fileBlock));
        KRwLockReadUnlock(&g_ext2Lock);
        assert(!lookup.failed);
        return lookup.block;
    };
    auto expectBytes = [&](Vnode* node, uint64_t offset, uint64_t length, auto want) {
        std::vector<uint8_t> data(length, 0xee);
        uint64_t position = offset;
        assert(node->ops->read(node, data.data(), length, &position) == int(length));
        for (uint64_t i = 0; i < length; ++i) assert(data[i] == want(offset + i));
    };

    // Leave old data in free blocks: fallocated blocks must read as zeros.
    Vnode* junk = Ext2ObjectCreate(root, "junk", VFS_O_WRITE, 0600, &error);
    assert(junk && !error);
    std::vector<uint8_t> stale(1 << 20, 0xab);
    uint64_t position = 0;
    assert(junk->ops->write(junk, stale.data(), stale.size(), &position) == int(stale.size()));
    closeNode(junk);
    assert(!root->ops->remove(root, "junk", false));
    assert(!Ext2FsSync(mnt));

    Vnode* node = Ext2ObjectCreate(root, "prealloc", VFS_O_WRITE, 0600, &error);
    assert(node && !error);
    const char marker[] = "keep me";
    position = 0;
    assert(node->ops->write(node, marker, sizeof(marker), &position) == int(sizeof(marker)));
    assert(VfsFallocate(node, 0, 0, 0) == -22);
    assert(VfsFallocate(node, 2, 0, 4096) == -95);
    const uint64_t length = 3 * 1024 * 1024 + 123;
    const uint64_t before = freeBlocks();
    assert(!VfsFallocate(node, 0, 0, length));
    assert(sizeOf(node) == length);
    for (uint64_t b = 0; b * blockSize < length; ++b) assert(mapped(node, b));
    assert(before - freeBlocks() >= (length + blockSize - 1) / blockSize);
    expectBytes(node, 0, sizeof(marker), [&](uint64_t i) { return uint8_t(marker[i]); });
    expectBytes(node, sizeof(marker), length - sizeof(marker), [](uint64_t) { return uint8_t(0); });
    // Already allocated: no change. KEEP_SIZE past EOF: size unchanged and,
    // since e2fsck rejects blocks past i_size on ext2, nothing reserved.
    const uint64_t settled = freeBlocks();
    assert(!VfsFallocate(node, 0, 4096, 8192) && freeBlocks() == settled);
    assert(!VfsFallocate(node, 1, length - 10, 1 << 20));
    assert(sizeOf(node) == length && freeBlocks() == settled);

    // Fill the holes of a sparse file around existing data.
    assert(!node->ops->truncate(node, 0));
    assert(!node->ops->truncate(node, 6 << 20));
    const char inside[] = "inside";
    position = (5 << 20) + 17;
    assert(node->ops->write(node, inside, sizeof(inside), &position) == int(sizeof(inside)));
    assert(!VfsFallocate(node, 1, (1 << 20) + 5, 4 << 20)); // KEEP_SIZE inside EOF
    assert(sizeOf(node) == 6 << 20);
    for (uint64_t b = (1 << 20) / blockSize; b < (5 << 20) / blockSize; ++b) assert(mapped(node, b));
    assert(!mapped(node, (6 << 20) / blockSize - 1) && !mapped(node, 0));
    expectBytes(node, (5 << 20) + 17, sizeof(inside), [&](uint64_t i) { return uint8_t(inside[i - (5 << 20) - 17]); });
    expectBytes(node, 1 << 20, 4 << 20, [](uint64_t) { return uint8_t(0); });

    // Across the doubly -> triply indirect boundary (reachable on 1 KiB blocks).
    const uint64_t tripleStart = (12 + pointers + pointers * pointers) * blockSize;
    if (tripleStart < (256ULL << 20)) {
        assert(!node->ops->truncate(node, 0));
        assert(!VfsFallocate(node, 0, tripleStart - 100 * 1024, 200 * 1024));
        assert(sizeOf(node) == tripleStart + 100 * 1024);
        for (uint64_t b = (tripleStart - 100 * 1024) / blockSize; b < (tripleStart + 100 * 1024) / blockSize; ++b)
            assert(mapped(node, b));
        assert(!mapped(node, 0));
        expectBytes(node, tripleStart - 4096, 8192, [](uint64_t) { return uint8_t(0); });
    }
    // EFBIG at the size limit.
    assert(VfsFallocate(node, 0, mnt->maxFileBytes, 1) == -27);

    // ENOSPC: keep the allocated prefix, size at its end; the rest is free.
    assert(!node->ops->truncate(node, 0));
    const uint64_t huge = 1ULL << 30;
    assert(VfsFallocate(node, 0, 0, huge) == -28);
    const uint64_t reached = sizeOf(node);
    assert(reached > 0 && reached < huge && reached % blockSize == 0);
    for (uint64_t b = 0; b * blockSize < reached; b += 7) assert(mapped(node, b));
    assert(freeBlocks() < 64 + 8);
    // A write that cannot allocate reports ENOSPC instead of 0.
    Vnode* other = Ext2ObjectCreate(root, "full", VFS_O_WRITE, 0600, &error);
    if (other) {
        std::vector<uint8_t> data(256 * 1024, 1);
        position = 0;
        int result = 1;
        while (result > 0) result = other->ops->write(other, data.data(), data.size(), &position);
        assert(result == -28 && freeBlocks() == 0); // every block that fit was used
        position = 1 << 30;
        const int late = other->ops->write(other, "x", 1, &position);
        if (late != -28) { std::fprintf(stderr, "late write %d free=%llu\n", late, (unsigned long long)freeBlocks()); std::abort(); }
        closeNode(other);
    } else assert(error == -28);
    closeNode(node);
    VfsObjectRelease(root);
    assert(!Ext2FsUnmount(mnt));
    g_ext2Devices[drive] = savedDevice;
    std::ofstream result(std::string(fixturePath) + ".child-falloc", std::ios::binary | std::ios::trunc);
    result.write(reinterpret_cast<const char*>(image.data()), image.size());
    assert(result);
}

int main(int argc,char** argv){
    assert(argc==5);std::ifstream input(argv[1],std::ios::binary);assert(input);
    disk.assign(std::istreambuf_iterator<char>(input),{});input.close();
    using namespace brook;
    process.uid=process.euid=process.suid=1000;process.gid=process.egid=process.sgid=1000;legacyTestMask=022;
    Device device{&diskOps,"host-ext2-object-fixture",DeviceType::Block,nullptr};
    // Exercise the production indirect cache with a blocking device. A cold
    // miss must never hold its spinlock while invoking the backend.
    {
        std::vector<unsigned char> blocks(8*4096);
        for (unsigned i=1;i<8;++i) {
            uint32_t value=1000+i;
            std::memcpy(blocks.data()+i*4096+4,&value,sizeof(value));
        }
        Device source{&diskOps,"indirect-cache-test",DeviceType::Block,&blocks};
        Ext2Mount fixture{};fixture.dev=&source;fixture.blockSize=4096;
        fixture.blockShift=12;fixture.totalBlocks=8;
        indirectCheckLock=&fixture.indCacheLock;indirectCheckSingle=true;
        assert(Ext2ReadIndPointer(&fixture,1,1).block==1001);
        indirectCheckSingle=false;indirectReaders=0;indirectGate=true;
        uint32_t first=0,second=0;
        std::thread a([&]{first=Ext2ReadIndPointer(&fixture,2,1).block;});
        std::thread b([&]{second=Ext2ReadIndPointer(&fixture,2,1).block;});
        while(indirectReaders.load()<2)std::this_thread::yield();
        indirectGate.store(false,std::memory_order_release);a.join();b.join();
        assert(first==1002 && second==1002);
        unsigned copies=0;for(auto block:fixture.indCacheBlockNum)copies+=block==2;
        assert(copies==1);
        indirectFailRead=true;assert(Ext2ReadIndPointer(&fixture,3,1).failed);
        indirectFailRead=false;assert(Ext2ReadIndPointer(&fixture,2,1).block==1002);
        failAllocation=0;assert(Ext2ReadIndPointer(&fixture,3,1).block==1003 && failTriggered);
        failTriggered=false;
        for(unsigned i=3;i<8;++i)assert(Ext2ReadIndPointer(&fixture,i,1).block==1000+i);
        indirectCheckLock=nullptr;
        for(auto* buffer:fixture.indCacheData)if(buffer)kfree(buffer);
    }
    TestBatchedIndirectReads(false);
    TestBatchedIndirectReads(true);
    TestTaggedInodeTable(argv[2], false);
    TestTaggedInodeTable(argv[2], true);
    TestPartialBgdtWrite();
    TestStackedReadahead(argv[2], true);
    TestStackedReadahead(argv[2], false);
    TestCryptDurability(argv[2], true);
    TestCryptDurability(argv[2], false);
    TestFailedIndirectReads();
    TestLargeFiles(argv[3], false);
    TestLargeFiles(argv[4], true);
    g_ext2Devices[0]=&device;void* mount=nullptr;assert(Ext2FsMount(0,&mount));
    auto* m=static_cast<Ext2Mount*>(mount);
    assert(m->writeError==0 && m->deferredSyncError==0);
    TestDirectoryReadFailure(m);
    {
        // Regular files stop at the size limit with EFBIG; i_size never wraps.
        KRwLockWriteLock(&g_ext2Lock);
        const uint32_t marker=Ext2ResolvePath(m,EXT2_ROOT_INO,"dir/marker",0);
        Ext2Inode inode{};assert(marker && Ext2ReadInode(m,marker,&inode));
        const uint32_t size=inode.i_size,blocks=inode.i_blocks;
        const char data[16]="past the limit";
        for(uint64_t offset:{m->maxFileBytes,m->maxFileBytes+4096,uint64_t{0x7fffffffffffffffULL}})
            assert(Ext2WriteInodeData(m,&inode,marker,data,sizeof(data),offset)==-27);
        assert(Ext2WriteInodeData(m,&inode,marker,data,0,m->maxFileBytes)==0);
        assert(inode.i_size==size && inode.i_blocks==blocks && !inode.i_dir_acl);
        Ext2Inode stored{};assert(Ext2ReadInode(m,marker,&stored) && stored.i_size==size);
        KRwLockWriteUnlock(&g_ext2Lock);
    }
    // These tests call lock-requiring backend helpers directly.
    auto backgroundSync = [](Ext2Mount* mount, uint64_t now, bool safety) {
        KRwLockWriteLock(&g_ext2Lock);
        const int result = Ext2BackgroundMaybeSync(mount, now, safety);
        KRwLockWriteUnlock(&g_ext2Lock);
        return result;
    };
    auto allocateBlock = [](Ext2Mount* mount) {
        KRwLockWriteLock(&g_ext2Lock);
        const uint32_t block = Ext2AllocBlock(mount);
        if (block) (void)Ext2FinishMutation(mount, 0);
        KRwLockWriteUnlock(&g_ext2Lock);
        return block;
    };
    auto freeBlock = [](Ext2Mount* mount, uint32_t block) {
        KRwLockWriteLock(&g_ext2Lock);
        const bool freed = Ext2FreeBlock(mount, block);
        if (freed) (void)Ext2FinishMutation(mount, 0);
        KRwLockWriteUnlock(&g_ext2Lock);
        return freed;
    };
    // A low-volume mutation must not depend on reaching the operation-count
    // threshold. A safety pass flushes it, and idle passes do not flush again.
    assert(!Ext2FsSync(m));m->syncProbe.autoOps=4096;
    auto periodicBlock=allocateBlock(m);assert(periodicBlock && m->pendingMetaOps);
    auto periodicFlushes=flushCalls;auto backgrounds=m->syncProbe.backgroundCount;
    assert(!backgroundSync(m,0,false) && flushCalls==periodicFlushes);
    assert(!backgroundSync(m,0,true));
    assert(flushCalls==periodicFlushes+1 && !m->pendingMetaOps && !m->backingDirty);
    assert(m->syncProbe.backgroundCount==backgrounds+1);
    assert(!backgroundSync(m,0,true) && flushCalls==periodicFlushes+1);
    assert(freeBlock(m,periodicBlock));assert(!Ext2FsSync(m));
    // Even a direct write with no allocation metadata must cause a flush;
    // a failed flush remains dirty and is retried while its error is retained.
    uint8_t stableBytes[512];std::memcpy(stableBytes,disk.data()+4096,sizeof(stableBytes));
    Ext2RawBackend periodicIo{m};
    assert(periodicIo.Write(4096,stableBytes,sizeof(stableBytes)) && m->backingDirty && !m->pendingMetaOps);
    failFlush=true;assert(backgroundSync(m,0,true)==-5 && m->backingDirty);
    assert(m->deferredSyncError==-5);failFlush=false;
    assert(!backgroundSync(m,0,true) && !m->backingDirty);
    assert(Ext2FsSync(m)==-5); // report the earlier failed flush once
    // If the worker cannot start, successful writes flush synchronously.
    g_ext2SynchronousFallback=true;periodicFlushes=flushCalls;
    assert(periodicIo.Write(4096,stableBytes,sizeof(stableBytes)));
    assert(!Ext2FinishMutation(m,0) && !m->backingDirty);
    assert(flushCalls==periodicFlushes+1);
    failFlush=true;assert(periodicIo.Write(4096,stableBytes,sizeof(stableBytes)));
    assert(Ext2FinishMutation(m,0)==-5 && m->backingDirty);
    assert(m->deferredSyncError==-5);failFlush=false;g_ext2SynchronousFallback=false;
    assert(Ext2FsSync(m)==-5 && !m->backingDirty);
    m->syncProbe.errors=0;
    // Real allocation/free batching, forced durability and retry semantics.
    assert(Ext2ParseAutoSyncOps("4096",4)==4096);
    for(const char* bad:{"0","65537","-1","1x","999999",""})
        assert(Ext2ParseAutoSyncOps(bad,strlen(bad))==256);
    for(unsigned limit:{256u,4096u}) {
        assert(!Ext2FsSync(m));m->syncProbe.autoOps=limit;
        const auto before=m->syncProbe.autoCount;
        const auto flushBefore=flushCalls;
        for(unsigned i=0;i<2048;++i) {
            auto b=allocateBlock(m);assert(b);assert(freeBlock(m,b));
        }
        assert(m->syncProbe.autoCount-before==4096/limit);
        assert(flushCalls-flushBefore==4096/limit);
        assert(!m->pendingMetaOps);
    }
    m->syncProbe.autoOps=1;failFlush=true;
    auto retainedBlock=allocateBlock(m);assert(retainedBlock);
    assert(m->pendingMetaOps==1 && m->bgdtDirty && m->deferredSyncError==-5);
    assert(m->syncProbe.errors==1);
    const unsigned submittedWrites=diskWriteCalls;
    assert(Ext2PrepareMutation(m)==-5);
    assert(!Ext2DevWrite(m,4096,stableBytes,sizeof(stableBytes)));
    assert(Ext2FsSync(m)==-5 && m->bgdtDirty);
    assert(diskWriteCalls==submittedWrites);
    failFlush=false;
    assert(Ext2FsSync(m)==-5); // sticky automatic error is reported once
    assert(!m->pendingMetaOps && !m->bgdtDirty);
    assert(!Ext2PrepareMutation(m) && diskWriteCalls==submittedWrites);
    assert(freeBlock(m,retainedBlock));assert(!Ext2FsSync(m));
    m->syncProbe.autoOps=4096;
    retainedBlock=allocateBlock(m);assert(retainedBlock && m->pendingMetaOps);
    const auto fsyncBefore=m->syncProbe.fsyncCount;
    assert(!Ext2FsSyncReason(m,Ext2SyncReason::Fsync));
    assert(m->syncProbe.fsyncCount==fsyncBefore+1 && !m->pendingMetaOps);
    assert(freeBlock(m,retainedBlock));assert(!Ext2FsSync(m));
    m->syncProbe.autoOps=256;
    // Make ownership independent of the host account that generated fixtures.
    m->skipPermChecks=true;
    VfsObject *root=nullptr,*held=nullptr,*marker=nullptr,*link=nullptr,*parent=nullptr;
    assert(!Ext2RootObject(m,0,&root));
    // Actual ext2 namespace/data paths with write-behind enabled on a private
    // second disk, including sticky short-OUT and failed-unmount retention.
    {
        auto cachedDisk=disk;
        Device cachedDevice{&diskOps,"host-ext2-writebehind",DeviceType::Block,&cachedDisk};
        auto* savedDevice=g_ext2Devices[1];g_ext2Devices[1]=&cachedDevice;
        g_ext2WritebackMiB=1;void* cacheMount=nullptr;assert(Ext2FsMount(1,&cacheMount));
        g_ext2WritebackMiB=0;
        auto* cm=static_cast<Ext2Mount*>(cacheMount);cm->skipPermChecks=true;
        assert(cm->writeback.byteCapacity==1024*1024);
        VfsObject* cr=nullptr;assert(!Ext2RootObject(cm,1,&cr));int error=0;
        auto* file=Ext2ObjectCreate(cr,"writebehind",VFS_O_WRITE,0600,&error);
        assert(file&&!error);
        std::vector<uint8_t> expected(64*1024),actual(expected.size());
        for(unsigned i=0;i<expected.size();++i)expected[i]=(i*37+(i>>8))&255;
        uint64_t position=0;
        assert(file->ops->write(file,expected.data(),expected.size(),&position)==static_cast<int>(expected.size()));
        assert(cm->writeback.count && cachedDisk==disk); // accepted, not persisted
        position=0;assert(file->ops->read(file,actual.data(),actual.size(),&position)==static_cast<int>(actual.size()));
        assert(actual==expected);
        // Drop only the clean copies. A cache miss must still see any
        // queued data, and reclaim must preserve the pending writes.
        const auto queuedBeforeReclaim = cm->writeback.count;
        const auto beforeReclaim = frames.size();
        KRwLockWriteLock(&g_ext2Lock);
        std::thread contender([] { Ext2TryReclaimBlockCache(1); });
        contender.join();
        KRwLockWriteUnlock(&g_ext2Lock);
        assert(frames.size() == beforeReclaim);
        Ext2TryReclaimBlockCache(1);
        assert(frames.size() == beforeReclaim - 1);
        Ext2TryReclaimBlockCache(2 * Ext2Mount::BLOCK_CACHE_SLOTS);
        for (uint32_t i = 0; i < cm->blockCacheSlots; ++i)
            assert(!cm->blockCacheData[i]);
        assert(cm->writeback.count == queuedBeforeReclaim);
        std::fill(actual.begin(), actual.end(), 0);
        position=0;
        assert(file->ops->read(file,actual.data(),actual.size(),&position)==static_cast<int>(actual.size()));
        assert(actual==expected && cachedDisk==disk);
        failFlush=true;assert(file->ops->fsync(file)==-5);
        assert(cm->writeback.count && cm->bgdtDirty);
        assert(Ext2FsUnmount(cm)==-5 && g_ext2Mounts[1]==cm && cm->writeback.count);
        failFlush=false;assert(file->ops->fsync(file)==-5); // report deferred failed admission once
        assert(!file->ops->fsync(file));assert(!cm->writeback.count);
        // Queued writes still drain at their own shorter age deadline.
        const uint8_t backgroundPatch=0x73;position=50;expected[position]=backgroundPatch;
        assert(file->ops->write(file,&backgroundPatch,1,&position)==1 && cm->writeback.count);
        const uint64_t queuedAt=cm->writeback.oldestNs;
        const auto drained=cm->syncProbe.backgroundCount;
        assert(!backgroundSync(cm,queuedAt,false) && cm->writeback.count);
        assert(!backgroundSync(cm,queuedAt+uint64_t(g_ext2WritebackMs)*1000000,false));
        assert(!cm->writeback.count && cm->syncProbe.backgroundCount==drained+1 && !cm->backingDirty);
        // A short OUT is sticky even after ordered replay repairs the bytes.
        const uint8_t patch=0xab;position=321;expected[position]=patch;
        assert(file->ops->write(file,&patch,1,&position)==1 && cm->writeback.count);
        shortWriteOffset=cm->writeback.records[0].offset;
        assert(file->ops->fsync(file)==-5 && cm->writeError==-5 && cm->writeback.count);
        assert(file->ops->fsync(file)==-5 && !cm->writeback.count);
        assert(Ext2FsUnmount(cm)==-5 && g_ext2Mounts[1]==cm);
        // Test-only repair acknowledgment; production never clears this error.
        cm->writeError=cm->deferredSyncError=0;
        position=0;assert(file->ops->read(file,actual.data(),actual.size(),&position)==static_cast<int>(actual.size()));
        assert(actual==expected);assert(!file->ops->fsync(file));
        closeNode(file);VfsObjectRelease(cr);assert(!Ext2FsUnmount(cm));
        Ext2WritebackProbe gone{};assert(!Ext2GetWritebackProbe(1,gone));g_ext2Devices[1]=savedDevice;
        std::ofstream cached(std::string(argv[1])+".child-writebehind",std::ios::binary|std::ios::trunc);
        cached.write(reinterpret_cast<char*>(cachedDisk.data()),cachedDisk.size());assert(cached);
    }
    // Exact inode identity survives hash collisions and cross-mount aliases.
    // A retained hit must succeed even when allocating a candidate would fail.
    {
        const auto live=allocations.size();Ext2Mount otherMount{};
        std::vector<Ext2OpenInode*> holds;
        for(uint32_t ino=100000;holds.size()<128;++ino)
            if(Ext2OpenBucket(m,ino)==0)holds.push_back(Ext2HoldInode(m,ino));
        for(auto* h:holds)assert(h);
        auto* alias=Ext2HoldInode(&otherMount,holds[0]->inode);assert(alias && alias!=holds[0]);
        for(auto* h:holds) {
            failTriggered=false;failAllocation=0;
            auto* again=Ext2HoldInode(m,h->inode);
            failAllocation=-1;assert(again==h && !failTriggered);Ext2ReleaseInode(again);
        }
        // Remove interleaved entries, then verify the surviving collision chain.
        for(size_t i=0;i<holds.size();i+=2)Ext2ReleaseInode(holds[i]);
        for(size_t i=1;i<holds.size();i+=2) {
            assert(Ext2FindOpenLocked(m,holds[i]->inode)==holds[i]);Ext2ReleaseInode(holds[i]);
        }
        Ext2ReleaseInode(alias);assert(allocations.size()==live);
    }
    // Exact entry reporting, independently of shared inode identity. These
    // production callbacks back ordinary and O_PATH proc-fd readlink alike.
    {
        assert(!root->ops->mkdir(root,"report",0700));
        assert(!root->ops->mkdir(root,"report-other",0700));
        VfsObject *directory=nullptr,*other=nullptr;
        assert(!Ext2ObjectChild(root,"report",&directory));
        assert(!Ext2ObjectChild(root,"report-other",&other));
        auto pathIs=[](VfsObject* object,const char* expected) {
            char text[512];assert(object->ops->object_path);
            assert(!object->ops->object_path(object,text,sizeof(text)));
            assert(!std::strcmp(text,expected));
            VfsObject* parent=nullptr;char leaf[256];
            int error=object->ops->entry_parent(object,&parent,leaf,sizeof(leaf));
            if(strstr(expected," (deleted)"))assert(error==-2 && !parent);
            else {
                assert(!error && parent);char directory[512];
                assert(!parent->ops->directory_path(parent,directory,sizeof(directory)));
                std::string joined=std::string(directory)+(strcmp(directory,"/")?"/":"")+leaf;
                assert(joined==expected);VfsObjectRelease(parent);
            }
        };
        auto create=[&](const char* name) {
            int error=0;auto* node=Ext2ObjectCreate(directory,name,VFS_O_WRITE,0600,&error);
            assert(node&&!error&&node->backendObject);
            VfsObject* object=nullptr;assert(!Ext2ObjectFromVnode(node,&object));
            assert(object==node->backendObject);closeNode(node);return object;
        };
        auto* source=create("source");auto* victim=create("victim");
        pathIs(source,"/report/source");pathIs(victim,"/report/victim");
        char tiny[4];assert(source->ops->object_path(source,tiny,sizeof(tiny))==-36);
        assert(!directory->ops->rename(directory,"source",directory,"victim"));
        pathIs(source,"/report/victim");pathIs(victim,"/report/victim (deleted)");
        assert(!root->ops->rename(root,"report",root,"report-moved"));
        pathIs(source,"/report-moved/victim");pathIs(victim,"/report-moved/victim (deleted)");
        assert(!directory->ops->rename(directory,"victim",other,"moved"));
        pathIs(source,"/report-other/moved");
        assert(!other->ops->remove(other,"moved",false));
        pathIs(source,"/report-other/moved (deleted)");
        int error=0;auto* replacement=Ext2ObjectCreate(other,"moved",VFS_O_WRITE,0600,&error);
        assert(replacement&&!error);pathIs(replacement->backendObject,"/report-other/moved");
        pathIs(source,"/report-other/moved (deleted)");closeNode(replacement);
        assert(!other->ops->remove(other,"moved",false));
        VfsObjectRelease(source);VfsObjectRelease(victim);

        // Real hard-link publication preserves separate entry provenance.
        auto* left=create("left");
        auto* dh=static_cast<Ext2OpenInode*>(directory->priv);
        Ext2Inode dd{};assert(Ext2ReadInode(m,dh->inode,&dd));
        assert(!directory->ops->link(directory,left,"right"));
        assert(directory->ops->link(directory,left,"right")==-17);
        assert(directory->ops->link(directory,directory,"cycle")==-1);
        VnodeStat linked{};assert(!Ext2ObjectStat(left,&linked) && linked.nlink==2);
        {
            assert(!directory->ops->chmod(directory,0777));m->skipPermChecks=false;
            process.euid=2000;
            assert(directory->ops->link(directory,left,"protected")==-1);
            process.euid=1000;assert(!left->ops->chmod(left,0666));process.euid=2000;
            assert(!directory->ops->link(directory,left,"shared"));
            assert(!directory->ops->remove(directory,"shared",false));
            process.euid=1000;assert(!left->ops->chmod(left,04666));process.euid=2000;
            assert(directory->ops->link(directory,left,"setid")==-1);
            process.euid=1000;assert(!left->ops->chmod(left,0600));
            assert(!directory->ops->chmod(directory,0700));m->skipPermChecks=true;
        }
        {
            auto* fault=create("fault-source");
            assert(Ext2ReadInode(m,dh->inode,&dd));
            shortWriteOffset=uint64_t(Ext2BlockMap(m,&dd,0).block)<<m->blockShift;
            assert(directory->ops->link(directory,fault,"fault-alias")==-5);
            assert(shortWriteOffset==~uint64_t{0} && m->writeError==-5);
            VfsObject* alias=nullptr;assert(!Ext2ObjectChild(directory,"fault-alias",&alias));
            VnodeStat a{},b{};assert(!Ext2ObjectStat(fault,&a)&&!Ext2ObjectStat(alias,&b));
            assert(a.ino==b.ino && a.nlink==2 && b.nlink==2);
            // Clear only the injected host failure latch after checking that
            // a published alias never had its link count rolled back.
            m->writeError=m->deferredSyncError=0;
            assert(!directory->ops->remove(directory,"fault-alias",false));
            assert(!directory->ops->remove(directory,"fault-source",false));
            VfsObjectRelease(alias);VfsObjectRelease(fault);
        }
        for(long failure=0;failure<8;++failure) {
            failTriggered=false;failAllocation=failure;
            int result=directory->ops->link(directory,left,"oom-link");
            const bool injected=failTriggered;failAllocation=-1;
            if(!result)assert(!directory->ops->remove(directory,"oom-link",false));
            else {VfsObject* absent=nullptr;assert(Ext2ObjectChild(directory,"oom-link",&absent)==-2 && !absent);}
            assert(!Ext2ObjectStat(left,&linked) && linked.nlink==2);
            if(!injected){assert(!result);break;}
        }
        VfsObject* right=nullptr;assert(!Ext2ObjectChild(directory,"right",&right));
        pathIs(left,"/report-moved/left");pathIs(right,"/report-moved/right");
        assert(!directory->ops->rename(directory,"left",directory,"right"));
        pathIs(left,"/report-moved/left");pathIs(right,"/report-moved/right");
        assert(!directory->ops->rename(directory,"left",directory,"renamed"));
        pathIs(left,"/report-moved/renamed");pathIs(right,"/report-moved/right");
        assert(!directory->ops->remove(directory,"right",false));
        pathIs(left,"/report-moved/renamed");pathIs(right,"/report-moved/right (deleted)");

        // Report, rename and retire other references concurrently. Every
        // report must be one complete committed entry, never a mixed label.
        std::atomic<bool> go{false};
        std::thread renamer([&]{while(!go.load()){};for(unsigned i=0;i<50;++i){
            assert(!directory->ops->rename(directory,"renamed",directory,"alternate"));
            assert(!directory->ops->rename(directory,"alternate",directory,"renamed"));
        }});
        std::thread observer([&]{while(!go.load()){};for(unsigned i=0;i<100;++i){
            VfsObject* temporary=nullptr;int e=Ext2ObjectChild(directory,"renamed",&temporary);
            assert(e==0||e==-2);VfsObjectRelease(temporary);
        }});
        go=true;
        for(unsigned i=0;i<100;++i){char text[512];assert(!left->ops->object_path(left,text,sizeof(text)));
            assert(!strcmp(text,"/report-moved/renamed")||!strcmp(text,"/report-moved/alternate"));}
        renamer.join();observer.join();

        // Fail the final source-inode metadata write, after both directory
        // entries have committed. EIO must not leave reporting at the old name.
        uint32_t ino=left->identity,group=(ino-1)/m->inodesPerGroup,index=(ino-1)%m->inodesPerGroup;
        failWriteOffset=(uint64_t(m->bgdt[group].bg_inode_table)<<m->blockShift)+uint64_t(index)*m->inodeSize;
        assert(directory->ops->rename(directory,"renamed",directory,"after-error")==-5);
        assert(writeFailureInjected&&m->writeError==-5);
        pathIs(left,"/report-moved/after-error");
        // Restore only the host fault fixture for later unrelated cases. This
        // is not a production filesystem error-recovery mechanism.
        m->writeError=0;
        assert(!directory->ops->remove(directory,"after-error",false));
        VfsObjectRelease(left);VfsObjectRelease(right);

        auto inodeOffset=[&](uint32_t number){return
            (uint64_t(m->bgdt[(number-1)/m->inodesPerGroup].bg_inode_table)<<m->blockShift)+
            uint64_t((number-1)%m->inodesPerGroup)*m->inodeSize;};
        // Failed destination and source restoration must permanently reject
        // uncertain reporting, even after the same inode appears there again.
        for(bool failSource : {false,true}) {
            auto* uncertain=create("rollback-source");
            auto* parentHold=static_cast<Ext2OpenInode*>((failSource?directory:other)->priv);
            Ext2Inode parentData{};
            KRwLockReadLock(&g_ext2Lock);assert(Ext2ReadInode(m,parentHold->inode,&parentData));
            auto block=Ext2BlockMap(m,&parentData,0).block;KRwLockReadUnlock(&g_ext2Lock);assert(block);
            failWriteOffset=inodeOffset(parentHold->inode);
            nextFailWriteOffset=uint64_t(block)<<m->blockShift;
            auto prior=injectedWriteFailures;
            assert(directory->ops->rename(directory,"rollback-source",other,"rollback-target")==-5);
            assert(injectedWriteFailures==prior+2);
            char text[512];assert(uncertain->ops->object_path(uncertain,text,sizeof(text))==-5);
            // Repair only the memory-disk fixture's directory entry, then
            // prove the old reporting record cannot resurrect by name reuse.
            KRwLockWriteLock(&g_ext2Lock);
            if(failSource) {
                auto* dh=static_cast<Ext2OpenInode*>(directory->priv);Ext2Inode data{};
                assert(Ext2ReadInode(m,dh->inode,&data));
                assert(Ext2DirAdd(m,dh->inode,&data,uncertain->identity,"rollback-source",1));
            } else {
                auto* dh=static_cast<Ext2OpenInode*>(other->priv);Ext2Inode data{};
                assert(Ext2ReadInode(m,dh->inode,&data));
                assert(Ext2DirRemove(m,&data,dh->inode,"rollback-target")==uncertain->identity);
            }
            m->writeError=0;KRwLockWriteUnlock(&g_ext2Lock);
            assert(uncertain->ops->object_path(uncertain,text,sizeof(text))==-5);
            VfsObject* fresh=nullptr;assert(!Ext2ObjectChild(directory,"rollback-source",&fresh));
            pathIs(fresh,"/report-moved/rollback-source");VfsObjectRelease(fresh);
            assert(!directory->ops->remove(directory,"rollback-source",false));VfsObjectRelease(uncertain);
        }
        VfsObjectRelease(directory);VfsObjectRelease(other);
        assert(!root->ops->remove(root,"report-moved",true));
        assert(!root->ops->remove(root,"report-other",true));
    }
    assert(!Ext2ObjectChild(root,"dir",&held));
    assert(!Ext2ObjectChild(held,"marker",&marker));
    VnodeStat original{};assert(!Ext2ObjectStat(marker,&original));
    int error=0;Vnode* first=Ext2ObjectOpen(marker,VFS_O_READ,&error);assert(first && !error);
    Vnode* second=Ext2ObjectOpen(marker,VFS_O_READ,&error);assert(second && !error && first!=second && first->priv!=second->priv);
    char bytes[32]{};uint64_t offset=0;assert(first->ops->read(first,bytes,8,&offset)==8 && !std::memcmp(bytes,"original",8));
    VfsObject* from=nullptr;assert(!Ext2ObjectFromVnode(first,&from));assert(from->identity==marker->identity);VfsObjectRelease(from);
    Vnode* directoryA=Ext2ObjectOpen(held,VFS_O_READ,&error);
    Vnode* directoryB=Ext2ObjectOpen(held,VFS_O_READ,&error);assert(directoryA && directoryB && directoryA->priv!=directoryB->priv);
    DirEntry entryA{},entryB{};uint32_t cookieA=0,cookieB=0;
    assert(directoryA->ops->readdir(directoryA,&entryA,&cookieA)==1);
    char firstEntry[256];std::strcpy(firstEntry,entryA.name);
    assert(directoryA->ops->readdir(directoryA,&entryA,&cookieA)==1);
    assert(directoryB->ops->readdir(directoryB,&entryB,&cookieB)==1 && !std::strcmp(firstEntry,entryB.name));
    assert(!Ext2FsRename(m,0,"/dir","/moved"));assert(!Ext2FsMkdir(m,0,"/dir",0755));
    Vnode* poison=Ext2FsOpenModeChecked(m,0,"/dir/marker",VFS_O_CREATE|VFS_O_WRITE,0644,&error);assert(poison);closeNode(poison);
    VfsObject* after=nullptr;assert(!Ext2ObjectChild(held,"marker",&after));assert(after->identity==marker->identity);VfsObjectRelease(after);
    assert(!Ext2ObjectParent(held,&parent));assert(parent->identity==root->identity);VfsObjectRelease(parent);
    assert(!Ext2ObjectChild(held,"relative",&link));char target[32];assert(Ext2ObjectReadlink(link,target,sizeof(target))==6 && !std::memcmp(target,"marker",6));
    assert(!Ext2ObjectOpen(link,VFS_O_READ,&error) && error==-40);
    Vnode* metadata=Ext2ObjectOpen(link,VFS_O_METADATA,&error);assert(metadata && !error && !metadata->ops->read);closeNode(metadata);VfsObjectRelease(link);
    BackendProvider provider;
    auto walk=[&](const char* text,VfsObject* expected){
        RetainedWalkResult<VfsObject*> result{};
        assert(!WalkRetainedPath(root,held,text,&result,provider));
        assert(provider.Same(result.object,expected));
        VfsObjectRelease(result.object);VfsObjectRelease(result.parent);
    };
    walk("relative",marker);walk("../moved/marker",marker);
    VfsObject* replacement=nullptr;assert(!Ext2ObjectChild(root,"dir",&replacement));walk("../dir",replacement);VfsObjectRelease(replacement);
    // Concurrent ancestor renames cannot redirect held-object child lookup.
    std::atomic<bool> begin{false};
    std::thread writer([&]{
        while(!begin.load(std::memory_order_acquire))std::this_thread::yield();
        for(unsigned i=0;i<100;++i){assert(!Ext2FsRename(m,0,"/moved","/alternate"));assert(!Ext2FsRename(m,0,"/alternate","/moved"));}
    });
    begin.store(true,std::memory_order_release);
    for(unsigned i=0;i<200;++i)walk("relative",marker);
    writer.join();
    // Mutations use the held parent inode after its old global name has been
    // replaced. Modes are already masked by the context snapshot, never by a
    // second read of the process mask inside the inode lock.
    legacyTestMask=077;
    Vnode* newlyCreated=held->ops->create(held,"created",VFS_O_WRITE,0640,&error);assert(newlyCreated&&!error);
    assert(!held->ops->create(held,"created",VFS_O_WRITE,0600,&error)&&error==-17);
    assert(!held->ops->symlink(held,"nonexistent","dangling"));
    assert(!held->ops->create(held,"dangling",VFS_O_WRITE,0600,&error)&&error==-17);
    assert(!held->ops->remove(held,"dangling",false));
    VfsObject* createdObject=nullptr;assert(!Ext2ObjectChild(held,"created",&createdObject));
    VnodeStat createdStat{};assert(!createdObject->ops->stat(createdObject,&createdStat)&&(createdStat.mode&0777)==0640);
    assert(!held->ops->mkdir(held,"nested",0750));
    VfsObject* nested=nullptr;assert(!Ext2ObjectChild(held,"nested",&nested));
    assert(!nested->ops->stat(nested,&createdStat)&&(createdStat.mode&0777)==0750);
    assert(!held->ops->rename(held,"created",nested,"renamed"));
    assert(!held->ops->symlink(held,"nested/renamed","made-link"));
    VfsObject* madeLink=nullptr;assert(!Ext2ObjectChild(held,"made-link",&madeLink));
    char madeTarget[64];assert(madeLink->ops->readlink(madeLink,madeTarget,sizeof(madeTarget))==14);
    VfsObjectRelease(madeLink);
    assert(!held->ops->remove(held,"made-link",false));
    Vnode* madeSocket=held->ops->create_socket(held,"made-socket",0660,&error);assert(madeSocket&&!error);
    assert(!madeSocket->ops->stat(madeSocket,&createdStat)&&(createdStat.mode&0777)==0660);closeNode(madeSocket);
    assert(!held->ops->remove(held,"made-socket",false));
    assert(!createdObject->ops->chmod(createdObject,0604));
    VnodeTime changedTimes[2]={{1234,0},{5678,0}};assert(!createdObject->ops->set_times(createdObject,changedTimes));
    assert(!createdObject->ops->stat(createdObject,&createdStat)&&createdStat.mtime.sec==5678&&(createdStat.mode&0777)==0604);
    assert(createdObject->ops->chown(createdObject,2000,2000)==-1);
    assert(createdStat.uid == 1000);
    assert(!createdObject->ops->chown(createdObject, createdStat.uid, createdStat.gid));
    assert(createdObject->ops->chown(createdObject, createdStat.uid, 2000) == -1);
    process.euid = 2000;
    assert(createdObject->ops->chown(createdObject, createdStat.uid, createdStat.gid) == -1);
    process.euid=0;assert(!createdObject->ops->chown(createdObject,1000,1000));process.euid=1000;
    char liveDirectory[128];assert(!held->ops->directory_path(held,liveDirectory,sizeof(liveDirectory))&&!std::strcmp(liveDirectory,"/moved"));
    assert(!held->ops->chmod(held,01777));m->skipPermChecks=false;process.uid=process.euid=2000;
    assert(nested->ops->remove(nested,"renamed",false)==-13); // Nested directory search/write denied.
    assert(held->ops->remove(held,"nested",true)==-1); // Sticky parent ownership.
    process.uid=process.euid=1000;m->skipPermChecks=true;assert(!held->ops->chmod(held,0755));
    closeNode(newlyCreated);assert(!nested->ops->remove(nested,"renamed",false));
    assert(!createdObject->ops->stat(createdObject,&createdStat)&&!createdStat.nlink);VfsObjectRelease(createdObject);
    assert(!held->ops->remove(held,"nested",true));VfsObjectRelease(nested);
    assert(held->ops->mkdir(held,"..",0700)==-22);assert(held->ops->remove(held,"a/b",false)==-22);
    assert(!held->ops->create(held,"/escape",VFS_O_WRITE,0600,&error)&&error==-22);
    legacyTestMask=022;
    assert(!held->ops->chmod(held,0600));m->skipPermChecks=false;
    assert(!held->ops->create(held,"marker",VFS_O_WRITE,0600,&error)&&error==-13);
    assert(held->ops->mkdir(held,"marker",0700)==-13);
    assert(!held->ops->create_socket(held,"marker",0600,&error)&&error==-13);
    m->skipPermChecks=true;assert(!held->ops->chmod(held,0755));
    // Real object-open authorization path: inspect exact required bits through
    // the host's single-identity credential shim, with on-disk mode changes.
    assert(!Ext2FsChmod(m,0,"/moved/marker",0444));m->skipPermChecks=false;
    assert(!Ext2ObjectOpen(marker,VFS_O_READWRITE,&error) && error==-22);
    assert(!Ext2ObjectOpen(held,VFS_O_READWRITE,&error) && error==-22);
    assert(!Ext2ObjectOpen(marker,VFS_O_WRITE|VFS_O_READWRITE,&error) && error==-13 && requiredAccess==6);
    assert(!Ext2ObjectOpen(marker,VFS_O_WRITE|VFS_O_EXEC,&error) && error==-22);
    assert(!Ext2ObjectOpen(marker,VFS_O_TRUNC,&error) && error==-22);
    assert(!Ext2ObjectOpen(held,VFS_O_WRITE,&error) && error==-21);
    m->skipPermChecks=true;assert(!Ext2FsChmod(m,0,"/moved/marker",0644));
    // Warm caches before forcing each object-factory allocation failure. No
    // failed acquisition may leave an inode holder or wrapper behind.
    assert(!Ext2ObjectChild(held,"marker",&after));VfsObjectRelease(after);
    const auto before=allocations.size();
    bool factoryComplete=false;
    for(long failure=0;failure<32;++failure){
        failTriggered=false;failAllocation=failure;after=reinterpret_cast<VfsObject*>(1);
        int result=Ext2ObjectChild(held,"marker",&after);
        if(result)assert(result==-12&&!after);else VfsObjectRelease(after);
        failAllocation=-1;assert(allocations.size()==before);
        if(!failTriggered){assert(!result);factoryComplete=true;break;}
    }
    assert(factoryComplete);
    for(auto* object : {held,marker})for(long failure=0;failure<3;++failure){
        const auto live=allocations.size();failTriggered=false;failAllocation=failure;
        auto* opened=Ext2ObjectOpen(object,VFS_O_READ,&error);
        if(failTriggered)assert(!opened && error==-12);
        else {assert(opened && !error);closeNode(opened);}
        failAllocation=-1;assert(allocations.size()==live);
        VnodeStat intact{};assert(!Ext2ObjectStat(object,&intact));
    }
    closeNode(directoryB);closeNode(directoryA);closeNode(second);closeNode(first);
    assert(!Ext2FsRemovePath(m,0,"/moved/marker",false));
    Vnode* reopened=Ext2ObjectOpen(marker,VFS_O_READ,&error);assert(reopened && !error);
    offset=0;assert(reopened->ops->read(reopened,bytes,8,&offset)==8 && !std::memcmp(bytes,"original",8));closeNode(reopened);
    VnodeStat orphan{};assert(!Ext2ObjectStat(marker,&orphan) && !orphan.nlink && orphan.ino==original.ino);
    VfsObjectRelease(marker);assert(!Ext2FsRemovePath(m,0,"/moved/relative",false));
    assert(!Ext2FsRemovePath(m,0,"/moved",true));
    assert(!Ext2ObjectStat(held,&orphan) && !orphan.nlink && orphan.isDir);
    assert(!held->ops->create(held,"new",VFS_O_WRITE,0600,&error)&&error==-2);
    assert(held->ops->mkdir(held,"new",0700)==-2);
    assert(held->ops->symlink(held,"target","new")==-2);
    assert(!held->ops->create_socket(held,"new",0600,&error)&&error==-2);
    char detachedName[64];assert(held->ops->directory_path(held,detachedName,sizeof(detachedName))==-2);
    assert(!Ext2FsMkdir(m,0,"/fresh",0755));
    VfsObject* fresh=nullptr;assert(!Ext2ObjectChild(root,"fresh",&fresh));assert(fresh->identity!=held->identity);
    after=reinterpret_cast<VfsObject*>(1);assert(Ext2ObjectChild(held,"marker",&after)==-2 && !after);
    VfsObjectRelease(fresh);assert(!Ext2FsRemovePath(m,0,"/fresh",true));
    VfsObjectRelease(held);assert(!Ext2FsCanUnmount(m)); // root still held
    VfsObjectRelease(root);assert(Ext2FsCanUnmount(m));assert(!Ext2FsUnmount(m));
    assert(!g_ext2OpenInodes && allocations.empty() && frames.empty());
    // Production VFS transactions with distinct backend/namespace locks and
    // independent device images, so overmount writes never share stale caches.
    VfsInit();TestFallocate(argv[3]);TestFallocate(argv[4]);assert(VfsRegisterFs("ext2",&g_ext2FsOps));assert(VfsMount("/","ext2",0));
    process.uid=process.euid=process.suid=0;process.gid=process.egid=process.sgid=0;
    assert(!VfsMkdir("/container",0755));assert(!VfsMkdir("/container/context-dir",0755));
    Vnode* created=VfsOpen("/container/context-dir/value",VFS_O_CREATE|VFS_O_WRITE);assert(created);VfsClose(created);
    VfsPath fsRoot{},cwd{},value{},resolved{};assert(!VfsPathRoot(&fsRoot));
    assert(!VfsPathResolve(fsRoot,fsRoot,"/container/context-dir",&cwd));
    assert(!VfsPathResolve(fsRoot,cwd,"value",&value));
    // Mapped Ext2 backing survives unlink and replacement. Retained mutations
    // must use the same backend-specific gate as the legacy pathname API.
    auto* mappedSource=VfsOpenAt(fsRoot,cwd,"mapped-source",VFS_O_CREATE|VFS_O_WRITE,0600,0,&error);
    auto* mappedTarget=VfsOpenAt(fsRoot,cwd,"mapped-target",VFS_O_CREATE|VFS_O_WRITE,0600,0,&error);
    assert(mappedSource && mappedTarget && !VfsFileMapPin(mappedSource) && !VfsFileMapPin(mappedTarget));
    assert(!VfsRenameAt(fsRoot,cwd,"mapped-source",cwd,"mapped-target"));
    VnodeStat mappedStat{};assert(!VfsStat(mappedTarget,&mappedStat) && !mappedStat.nlink);
    assert(!VfsRemoveAt(fsRoot,cwd,"mapped-target",false));
    assert(!VfsStat(mappedSource,&mappedStat) && !mappedStat.nlink);
    VfsFileMapUnpin(mappedSource);VfsFileMapUnpin(mappedTarget);VfsClose(mappedSource);VfsClose(mappedTarget);
    FsContext* context=FsContextCreate(fsRoot,cwd,022,&error);assert(context&&!error);
    FsContext* copied=FsContextCopy(context,&error);assert(copied&&!error);
    FsContextRetain(context);FsContext* shared=context;
    assert(FsContextExchangeMask(shared,0077)==022);assert(FsContextReadMask(context)==0077&&FsContextReadMask(copied)==022);
    assert(!FsContextSetCwd(shared,fsRoot));FsSnapshot snapshot{};
    assert(!FsContextSnapshot(context,&snapshot)&&VfsPathSame(snapshot.cwd,fsRoot));FsSnapshotRelease(&snapshot);
    assert(!FsContextSnapshot(copied,&snapshot)&&VfsPathSame(snapshot.cwd,cwd));FsSnapshotRelease(&snapshot);
    assert(FsContextSetCwd(context,value)==-20);
    const auto contextAllocations=allocations.size();failAllocation=0;
    assert(!FsContextCopy(context,&error)&&error==-12);failAllocation=-1;assert(allocations.size()==contextAllocations);
    assert(!FsContextCreate(fsRoot,value,022,&error)&&error==-20);
    assert(!FsContextSetCwd(context,cwd));
    std::thread contextWriter([&]{
        for(unsigned i=0;i<100;++i){assert(!FsContextSetCwd(shared,i&1?cwd:fsRoot));FsContextExchangeMask(shared,i&1?022:077);}
    });
    for(unsigned i=0;i<200;++i){
        FsSnapshot current{};assert(!FsContextSnapshot(context,&current));
        assert(VfsPathSame(current.root,fsRoot)&&(VfsPathSame(current.cwd,cwd)||VfsPathSame(current.cwd,fsRoot)));
        assert(current.mask==022||current.mask==077);FsSnapshotRelease(&current);
    }
    contextWriter.join();FsContextRelease(shared);FsContextRelease(context);
    assert(!FsContextSnapshot(copied,&snapshot));FsContextRelease(copied);
    assert(VfsPathSame(snapshot.cwd,cwd));FsSnapshotRelease(&snapshot);
    Vnode* legacyDirectory=VfsOpen("/container/context-dir");assert(legacyDirectory);
    VfsPath captured{};assert(!VfsPathFromVnode(legacyDirectory,&captured));assert(VfsPathSame(captured,cwd));VfsPathRelease(captured);
    assert(!VfsRename("/container/context-dir","/container/context-moved"));assert(!VfsMkdir("/container/context-dir",0755));
    char cwdName[128];assert(!VfsDirectoryPath(legacyDirectory,cwdName,sizeof(cwdName))&&!std::strcmp(cwdName,"/container/context-moved"));VfsClose(legacyDirectory);
    assert(!VfsPathDirectoryPath(cwd,cwdName,sizeof(cwdName))&&!std::strcmp(cwdName,"/container/context-moved"));
    auto* exactDirectory=VfsPathOpen(cwd,VFS_O_METADATA,&error);assert(exactDirectory);
    assert(!VfsDirectoryPath(exactDirectory,cwdName,sizeof(cwdName))&&!std::strcmp(cwdName,"/container/context-moved"));VfsClose(exactDirectory);
    auto* atFile=VfsOpenAt(fsRoot,cwd,"at-created",VFS_O_CREATE|VFS_O_WRITE,0666,0027,&error);assert(atFile&&!error);
    VnodeStat atStat{};assert(!VfsStatAt(fsRoot,cwd,"at-created",&atStat)&&(atStat.mode&0777)==0640);
    assert(!VfsOpenAt(fsRoot,cwd,"at-created",VFS_O_CREATE|VFS_O_EXCL|VFS_O_WRITE,0600,0,&error)&&error==-17);
    assert(VfsMkdirAt(fsRoot,cwd,".",0755,0)==-17);assert(VfsMkdirAt(fsRoot,fsRoot,"/",0755,0)==-17);
    assert(!VfsMkdirAt(fsRoot,cwd,"nested",0777,0027));
    assert(!VfsStatAt(fsRoot,cwd,"nested",&atStat)&&(atStat.mode&0777)==0750);
    assert(!VfsSymlinkAt(fsRoot,cwd,"at-created","at-link"));
    assert(VfsReadlinkAt(fsRoot,cwd,"at-link",cwdName,sizeof(cwdName))==10);
    assert(!VfsStatAt(fsRoot,cwd,"at-link",&atStat,false)&&atStat.isSymlink);
    assert(!VfsStatAt(fsRoot,cwd,"at-link",&atStat)&&!atStat.isSymlink);
    VfsPath nestedPath{};assert(!VfsPathResolve(fsRoot,cwd,"nested",&nestedPath));
    g_ext2Mounts[0]->skipPermChecks=false;
    assert(!VfsChmodAt(fsRoot,cwd,".",0700));assert(!VfsChmodAt(fsRoot,nestedPath,".",0700));
    process.uid=0;process.euid=1000;
    assert(!VfsAccessAt(fsRoot,nestedPath,"../at-created",4,true));
    assert(VfsAccessAt(fsRoot,nestedPath,"../at-created",4,false)==-13);
    process.uid=1000;process.euid=0;
    assert(VfsAccessAt(fsRoot,nestedPath,"../at-created",4,true)==-13);
    assert(!VfsAccessAt(fsRoot,nestedPath,"../at-created",4,false));
    process.uid=process.euid=0;
    assert(!VfsChmodAt(fsRoot,cwd,".",0755));assert(!VfsChmodAt(fsRoot,nestedPath,".",0750));
    assert(!VfsRenameAt(fsRoot,cwd,"at-created",nestedPath,"renamed"));
    assert(VfsStatAt(fsRoot,cwd,"at-created",&atStat)==-2);
    assert(!VfsChmodAt(fsRoot,nestedPath,"renamed",0604));
    assert(!VfsChownAt(fsRoot,nestedPath,"renamed",0,0));
    assert(!VfsSetTimesAt(fsRoot,nestedPath,"renamed",changedTimes));
    assert(!VfsAccessAt(fsRoot,nestedPath,"renamed",4));
    auto* atSocket=VfsCreateSocketAt(fsRoot,cwd,"at-socket",0777,0077,&error);assert(atSocket&&!error);VfsClose(atSocket);
    assert(!VfsRemoveAt(fsRoot,cwd,"at-socket",false));
    assert(!VfsRemoveAt(fsRoot,cwd,"at-link",false));
    VfsClose(atFile);assert(!VfsRemoveAt(fsRoot,nestedPath,"renamed",false));
    VfsPathRelease(nestedPath);assert(!VfsRemoveAt(fsRoot,cwd,"nested",true));
    assert(!VfsPathResolve(fsRoot,cwd,"value",&resolved)&&VfsPathSame(resolved,value));VfsPathRelease(resolved);
    std::vector<unsigned char> otherDisks[4];Device otherDevices[4]{};
    auto prepareVolume=[&](unsigned number){
        assert(number>0 && number<4);assert(!Ext2FsSync(g_ext2Mounts[0]));otherDisks[number]=disk;
        otherDevices[number]={&diskOps,"private-independent-ext2",DeviceType::Block,&otherDisks[number]};g_ext2Devices[number]=&otherDevices[number];
    };
    auto parity=[&](const char* text){
        VfsPath path{};assert(!VfsPathResolve(fsRoot,fsRoot,text,&path));
        Vnode* legacy=VfsOpen(text);assert(legacy&&legacy->mountOwner==path.attachment);
        VfsClose(legacy);VfsPathRelease(path);
    };
    assert(!VfsMkdirAt(fsRoot,cwd,"d",0755,0));prepareVolume(2);
    assert(VfsMount("/container/context-moved/d/m","ext2",2));prepareVolume(1);
    assert(VfsMount("/container/context-moved","ext2",1));
    assert(!VfsPathResolve(fsRoot,fsRoot,"/container/context-moved",&resolved));assert(resolved.attachment!=cwd.attachment);
    assert(cwd.object->ops->rename(cwd.object,"value",resolved.object,"new-value")==-18);
    assert(VfsRenameAt(fsRoot,cwd,"value",resolved,"new-value")==-18);VfsPathRelease(resolved);
    assert(!VfsMkdir("/container/context-moved/d",0755));prepareVolume(3);
    assert(VfsMount("/container/context-moved/d/m","ext2",3));
    // Fail every allocation through retained rename's label preflight. No
    // partial backend rename or mount-label publication may escape failure.
    bool renamedWithLabels=false;
    for(long failure=0;failure<128;++failure) {
        failTriggered=false;failAllocation=failure;
        int renameResult=VfsRenameAt(fsRoot,cwd,"d",cwd,"e");failAllocation=-1;
        if(!renameResult) {
            if(!failTriggered) { renamedWithLabels=true;break; }
            // Backend advisory reads may retry a transient allocation failure.
            // Undo a successful operation and continue through every position.
            assert(!VfsRenameAt(fsRoot,cwd,"e",cwd,"d"));continue;
        }
        assert(renameResult<0); // Exact backend OOM errno is a separate contract.
        VnodeStat beforeRename{};
        assert(!VfsStatAt(fsRoot,cwd,"d",&beforeRename) && beforeRename.isDir);
        assert(VfsStatAt(fsRoot,cwd,"e",&beforeRename)==-2);
        parity("/container/context-moved/d/m");
    }
    assert(renamedWithLabels); // Held lower parent while covered.
    parity("/container/context-moved/d/m");
    assert(!VfsRenameAt(fsRoot,fsRoot,"container",fsRoot,"renamed-container"));
    parity("/renamed-container/context-moved/d/m");assert(!VfsOpen("/container/context-moved/d/m"));
    assert(VfsUnmount("/renamed-container/context-moved/d/m"));
    assert(VfsUnmount("/renamed-container/context-moved"));
    parity("/renamed-container/context-moved/e/m");assert(!VfsOpen("/renamed-container/context-moved/d/m"));
    assert(VfsUnmount("/renamed-container/context-moved/e/m"));assert(!VfsRemoveAt(fsRoot,cwd,"e",true));
    assert(!VfsPathResolve(fsRoot,cwd,"value",&resolved)&&VfsPathSame(resolved,value));VfsPathRelease(resolved);
    // Exercise namespace leases against actual Ext2 inode objects, including
    // a vnode surviving both detach and last-member namespace retirement.
    assert(!VfsMkdirAt(fsRoot,fsRoot,"namespace-bind",0755,0));
    auto* initialNs=VfsMountNamespaceInitial();MountNamespace* privateNs=nullptr;
    {
        MountNamespace* ns=nullptr;VfsPath nr{},nc{},base{};
        assert(!VfsMountNamespaceCopy(initialNs,fsRoot,fsRoot,&ns,&nr,&nc));assert(VfsMountNamespaceActivate(ns));
        assert(!VfsMkdirAt(nr,nr,"link-bind-check",0700,0));
        assert(!VfsPathResolve(nr,nr,"link-bind-check",&base));
        auto make=[&](const char* name,char c) {
            auto* n=VfsOpenAt(nr,base,name,VFS_O_CREATE|VFS_O_WRITE,0600,0,&error);assert(n&&!error);
            uint64_t at=0;assert(VfsWrite(n,&c,1,&at)==1);return n;
        };
        auto read=[&](const char* name) {
            auto* n=VfsOpenAt(nr,base,name,VFS_O_READ,0,0,&error);assert(n&&!error);
            char c=0;uint64_t at=0;assert(VfsRead(n,&c,1,&at)==1);VfsClose(n);return c;
        };
        auto* sourceNode=make("source",'A');auto* targetNode=make("target",'B');VfsClose(make("second",'C'));
        VfsPath oldTarget{};assert(!VfsPathFromVnode(targetNode,&oldTarget));
        assert(!VfsLinkAt(nr,base,"source",base,"source-alias",false));
        assert(!VfsLinkAt(nr,base,"target",base,"target-alias",false));
        assert(!VfsMountNamespaceBindAt(ns,nr,base,"source","target"));
        assert(!VfsMountNamespaceBindAt(ns,nr,base,"source-alias","second"));
        assert(read("target")=='A' && read("target-alias")=='B');
        assert(VfsRemoveAt(nr,base,"target",false)==-16);
        // A descriptor from before the overmount links the original inode.
        assert(!VfsLinkPathAt(nr,oldTarget,base,"from-old-fd"));assert(read("from-old-fd")=='B');
        assert(!VfsRemoveAt(nr,base,"target-alias",false));
        assert(!VfsRenameAt(nr,base,"from-old-fd",base,"fd-renamed"));assert(read("fd-renamed")=='B');
        assert(!VfsRemoveAt(nr,base,"source-alias",false));
        VfsMountInfo* info=nullptr;uint32_t count=0;assert(!VfsMountNamespaceInfo(ns,nr,&info,&count));
        bool live=false,deleted=false;
        for(uint32_t i=0;i<count;++i) {
            if(!strcmp(info[i].root,"/link-bind-check/source"))live=true;
            if(!strcmp(info[i].root,"/link-bind-check/source-alias (deleted)"))deleted=true;
        }
        VfsMountInfoFree(info);assert(live && deleted);
        assert(!VfsRenameAt(nr,base,"source",base,"source-renamed"));
        assert(read("target")=='A' && read("second")=='A');
        for(const char* name:{"target","second"}) {
            VfsPath bound{};assert(!VfsPathResolve(nr,base,name,&bound));assert(!VfsMountNamespaceDetach(ns,bound));VfsPathRelease(bound);
        }
        assert(read("target")=='B' && read("second")=='C');
        for(const char* name:{"target","second","source-renamed","fd-renamed"})assert(!VfsRemoveAt(nr,base,name,false));
        assert(VfsLinkPathAt(nr,oldTarget,base,"resurrect")==-2);
        VfsPathRelease(oldTarget);VfsClose(sourceNode);VfsClose(targetNode);VfsPathRelease(base);
        assert(!VfsRemoveAt(nr,nr,"link-bind-check",true));
        VfsMountNamespaceLeave(ns);VfsPathRelease(nc);VfsPathRelease(nr);VfsDrainMountCleanup();VfsMountNamespaceRelease(ns);
    }
    VfsPath privateRoot{},privateCwd{},bindTarget{},heldBound{},boundValue{},initialMissing{};
    assert(!VfsMountNamespaceCopy(initialNs,fsRoot,cwd,&privateNs,&privateRoot,&privateCwd));
    assert(VfsMountNamespaceActivate(privateNs));
    assert(!VfsPathResolve(privateRoot,privateRoot,"/namespace-bind",&bindTarget));
    assert(!VfsMountNamespaceBind(privateNs,privateCwd,bindTarget));VfsPathRelease(bindTarget);
    assert(!VfsPathResolve(privateRoot,privateRoot,"/namespace-bind",&heldBound));
    assert(!VfsPathResolve(privateRoot,heldBound,"value",&boundValue));
    assert(VfsPathResolve(fsRoot,fsRoot,"/namespace-bind/value",&initialMissing)==-2);
    VnodeStat boundStat{},valueStat{};assert(!VfsPathStat(boundValue,&boundStat)&&!VfsPathStat(value,&valueStat));
    assert(boundStat.ino==valueStat.ino && boundStat.dev==valueStat.dev);
    auto* ordinary=VfsPathOpen(boundValue,VFS_O_READ,&error);assert(ordinary&&!error);
    assert(VfsMountNamespaceRemount(privateNs,heldBound,7)==-16);VfsClose(ordinary);
    auto* metadataOnly=VfsPathOpen(boundValue,VFS_O_METADATA,&error);assert(metadataOnly&&!error);
    auto* sourceWriter=VfsPathOpen(value,VFS_O_WRITE,&error);assert(sourceWriter&&!error);
    uint64_t position=0;assert(VfsWrite(sourceWriter,"A",1,&position)==1);
    VnodeTime oldTimes[2]={{1,0},{2,0}};assert(!VfsSetTimes(sourceWriter,oldTimes));VfsClose(sourceWriter);
    assert(!VfsMountNamespaceRemount(privateNs,heldBound,7));assert(VfsMountReadOnly(metadataOnly));VfsClose(metadataOnly);
    auto* roReader=VfsPathOpen(boundValue,VFS_O_READ,&error);assert(roReader&&!error);
    char readByte=0;position=0;assert(VfsRead(roReader,&readByte,1,&position)==1&&readByte=='A');
    VnodeStat roStat{};assert(!VfsStat(roReader,&roStat)&&roStat.atime.sec==1); // no read-only relatime write
    VfsSpace roSpace{};assert(!VfsSpaceInfo(roReader,&roSpace)&&(roSpace.flags&7)==7);
    position=0;assert(VfsWrite(roReader,"B",1,&position)==-30&&VfsTruncate(roReader,0)==-30);
    assert(!VfsOpenAt(privateRoot,heldBound,"forbidden",VFS_O_CREATE|VFS_O_WRITE,0600,0,&error)&&error==-30);
    sourceWriter=VfsPathOpen(value,VFS_O_WRITE,&error);assert(sourceWriter&&!error&&!VfsMountReadOnly(sourceWriter));VfsClose(sourceWriter);
    VfsClose(roReader);
    auto* retainedBindNode=VfsPathOpen(boundValue,VFS_O_READ,&error);assert(retainedBindNode&&!error);
    VfsPathRelease(boundValue);assert(!VfsMountNamespaceDetach(privateNs,heldBound));
    assert(!VfsPathResolve(privateRoot,heldBound,"..",&resolved)&&VfsPathSame(resolved,heldBound));VfsPathRelease(resolved);
    assert(!VfsPathResolve(privateRoot,heldBound,"value",&boundValue));VfsPathRelease(boundValue);
    VfsMountNamespaceLeave(privateNs);VfsDrainMountCleanup();VfsMountNamespaceRelease(privateNs);
    VfsPathRelease(heldBound);VfsPathRelease(privateCwd);VfsPathRelease(privateRoot);
    VnodeStat retainedStat{};assert(!retainedBindNode->ops->stat(retainedBindNode,&retainedStat)&&retainedStat.ino==valueStat.ino);
    VfsClose(retainedBindNode);VfsDrainMountCleanup();
    assert(!VfsPathResolve(fsRoot,fsRoot,"/namespace-bind",&bindTarget));
    assert(!VfsMountNamespaceBind(initialNs,cwd,bindTarget));VfsPathRelease(bindTarget);
    assert(!VfsPathResolve(fsRoot,fsRoot,"/namespace-bind",&heldBound));
    auto* legacyBound=VfsOpen("/namespace-bind/value");assert(legacyBound);
    assert(!VfsStat(legacyBound,&retainedStat)&&retainedStat.ino==valueStat.ino);VfsClose(legacyBound);
    assert(!VfsMkdir("/namespace-bind/legacy-directory",0755));
    assert(!VfsRename("/namespace-bind/legacy-directory","/namespace-bind/legacy-renamed"));
    assert(!VfsStatAt(fsRoot,cwd,"legacy-renamed",&retainedStat)&&retainedStat.isDir);
    assert(!VfsSymlink("value","/namespace-bind/legacy-link"));
    char bindLink[32]{};assert(VfsReadlink("/namespace-bind/legacy-link",bindLink,sizeof(bindLink))==5);
    assert(!std::memcmp(bindLink,"value",5));legacyBound=VfsOpen("/namespace-bind/legacy-link");assert(legacyBound);
    assert(!VfsStat(legacyBound,&retainedStat)&&retainedStat.ino==valueStat.ino);VfsClose(legacyBound);
    assert(!VfsChmodPath("/namespace-bind/legacy-renamed",0700));
    assert(!VfsRemovePath("/namespace-bind/legacy-link",false));
    assert(!VfsRemovePath("/namespace-bind/legacy-renamed",true));
    assert(!VfsMountNamespaceDetach(initialNs,heldBound));VfsPathRelease(heldBound);VfsDrainMountCleanup();
    VfsMountNamespaceRelease(initialNs);
    assert(!VfsRemoveAt(fsRoot,fsRoot,"namespace-bind",true));
    {
        auto* fifo=VfsCreateFifoAt(fsRoot,cwd,"host-fifo",0640,0020,&error);assert(fifo && !error);
        VnodeStat stat{};assert(!VfsStat(fifo,&stat) && (stat.mode&0177777)==0010640 && fifo->type==VnodeType::Device);
        assert(!VfsCreateFifoAt(fsRoot,cwd,"host-fifo",0600,0,&error) && error==-17);
        auto* again=VfsOpenAt(fsRoot,cwd,"host-fifo",VFS_O_WRITE|VFS_O_READWRITE,0,0,&error);assert(again && !error);
        VfsPath a{},b{};assert(!VfsPathFromVnode(fifo,&a) && !VfsPathFromVnode(again,&b));assert(VfsPathSameObject(a,b));
        assert(!VfsRenameAt(fsRoot,cwd,"host-fifo",cwd,"host-fifo-moved"));
        assert(!VfsRemoveAt(fsRoot,cwd,"host-fifo-moved",false));assert(!VfsStat(again,&stat) && !stat.nlink);
        VfsPathRelease(a);VfsPathRelease(b);VfsClose(fifo);VfsClose(again);VfsDrainMountCleanup();
    }
    Vnode* exact=VfsOpenAt(fsRoot,cwd,"value",VFS_O_READ,0,0,&error);assert(exact&&!error);
#if defined(BROOK_GENERIC_INSTALL)
    {
        constexpr uint8_t probeDrive = 15;
        assert(!VfsMkdirAt(fsRoot,fsRoot,"nix",0755,0));
        assert(!VfsMkdirAt(fsRoot,fsRoot,"nix-alias",0755,0));
        assert(!VfsMkdir("/home",0755) && !VfsMkdir("/home/brook",0700));
        assert(!VfsChownAt(fsRoot,fsRoot,"/home/brook",1000,1000));
        assert(!Ext2FsSync(g_ext2Mounts[0]));
        auto dataBytes = disk;
        Device dataDevice{&diskOps,"fixture-installed-data",DeviceType::Block,&dataBytes};
        assert(Ext2BindDevice(probeDrive,&dataDevice));
        retireDevice = &dataDevice;
        uint64_t publication = 0;
        assert(VfsMountConfiguredWithPublication("/nix","ext2",probeDrive,MountNoSuid|MountNoDev,&publication));
        retirePublication = publication;
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::Retained);
        assert(VfsUnmount("/nix"));
        assert(VfsMountConfiguredWithPublication("/nix","ext2",probeDrive,MountReadOnly|MountNoSuid|MountNoDev,&publication));
        retirePublication = publication + 1;
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,retirePublication)==GenericProfileRetire::Retained);
        retirePublication = publication;
        // Exercise the diagnostic's production VFS preflight. The companion
        // image supplies a synthetic tmpfs namespace edge; ext2 is still the
        // actual source backend, including on-disk objects and cache lifetime.
        assert(VfsPublishCheckedGenericBacking(&dataDevice,probeDrive,publication)==GenericWritablePublish::RetainedReadOnly);
        assert(VfsUnmount("/nix"));
        auto ramBytes = disk;
        Device ramDevice{&diskOps,"fixture-ram-data",DeviceType::Block,&ramBytes};
        constexpr uint8_t ramDrive = 14;
        assert(VfsRegisterFs("tmpfs",&g_ext2FsOps));
        assert(Ext2BindDevice(ramDrive,&ramDevice));
        assert(!VfsMkdir("/data",0755));
        assert(VfsMountConfigured("/data","tmpfs",ramDrive,MountVolatileBacking));
        assert(VfsMountConfiguredWithPublication("/nix","ext2",probeDrive,MountReadOnly|MountNoSuid|MountNoDev,&publication));
        retirePublication = publication;
        auto* beforeStage = g_ext2Mounts[probeDrive];
        const auto beforeStageFlushes = flushCalls;
        const auto beforeStageDisk = dataBytes;
        const auto beforeStageAllocations = allocations.size();
        assert(VfsPublishCheckedGenericBacking(&dataDevice,probeDrive,publication+1)==GenericWritablePublish::RetainedReadOnly);
        const pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            assert(VfsPublishCheckedGenericBacking(&dataDevice,probeDrive,publication)==GenericWritablePublish::Ready);
            assert(g_ext2Mounts[probeDrive] == protectedBacking);
            auto* a = VfsOpen("/nix/home/brook",VFS_O_METADATA);
            auto* b = VfsOpen("/data/home",VFS_O_METADATA);
            VfsPath aPath{}, bPath{};
            assert(a && b && !VfsMountReadOnly(a) && !VfsMountReadOnly(b));
            assert(!VfsPathFromVnode(a,&aPath) && !VfsPathFromVnode(b,&bPath) && VfsPathSameObject(aPath,bPath));
            auto* ns = VfsMountNamespaceInitial();
            assert(VfsMountNamespaceDetach(ns,bPath)==-16);
            VfsMountNamespaceRelease(ns);
            VfsPathRelease(aPath);
            VfsPathRelease(bPath);
            VfsClose(a);
            VfsClose(b);
            assert(!VfsUnmount("/nix"));
            assert(!VfsMkdir("/data/home/persisted",0700));
            auto* persisted = VfsOpen("/nix/home/brook/persisted",VFS_O_METADATA);
            assert(persisted);
            VfsClose(persisted);
            assert(protectedWrites && VfsFinishCheckedGenericBacking()==-30);
            finalOwner = true;
            assert(VfsFinishCheckedGenericBacking()==-30);
            failFlush = true;
            assert(VfsSyncForShutdown()==-5 && VfsFinishCheckedGenericBacking()==-30);
            failFlush = false;
            assert(VfsSyncForShutdown()==-5 && VfsFinishCheckedGenericBacking()==-30);
            assert(!VfsSyncForShutdown() && !VfsFinishCheckedGenericBacking() && protectedFinishes==1);
            std::ofstream image(std::string(argv[1])+".child-generic",std::ios::binary|std::ios::trunc);
            image.write(reinterpret_cast<char*>(dataBytes.data()),dataBytes.size());
            image.close();
            assert(image);
            _exit(0);
        }
        int status = 0;
        assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
        const pid_t failed = fork();
        assert(failed >= 0);
        if (!failed) {
            failActivation = true;
            assert(VfsPublishCheckedGenericBacking(&dataDevice,probeDrive,publication)==GenericWritablePublish::RecoveryRequired);
            assert(!protectedBacking && !protectedWrites && !g_ext2Mounts[probeDrive]);
            auto* home = VfsOpen("/data/home",VFS_O_METADATA);
            assert(home && !VfsOpen("/nix/home/brook",VFS_O_METADATA));
            VfsClose(home);
            _exit(0);
        }
        assert(waitpid(failed,&status,0)==failed && WIFEXITED(status) && WEXITSTATUS(status)==0);
        assert(g_ext2Mounts[probeDrive]==beforeStage && flushCalls==beforeStageFlushes && dataBytes==beforeStageDisk);
        assert(allocations.size()==beforeStageAllocations);
        assert(VfsMountConfigured("/data/home","ext2",probeDrive,MountReadOnly|MountNoDev|MountNoSuid));
        assert(VfsPublishCheckedGenericBacking(&dataDevice,probeDrive,publication)==GenericWritablePublish::RetainedReadOnly);
        assert(VfsUnmount("/data/home"));
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive-1,publication)==GenericProfileRetire::Retained);
        assert(VfsMountConfigured("/nix-alias","ext2",probeDrive,MountReadOnly|MountNoSuid|MountNoDev));
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::Retained);
        assert(VfsUnmount("/nix-alias"));
        VfsPath held{};
        assert(!VfsPathResolve(fsRoot,fsRoot,"/nix",&held,false));
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::Retained);
        VfsPathRelease(held);
        assert(!completedRetirements && VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::Retired);
        Ext2SyncProbe state{};
        assert(completedRetirements==1 && !Ext2GetSyncProbe(probeDrive,state));
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::Retained);
        assert(VfsMountConfiguredWithPublication("/nix","ext2",probeDrive,MountReadOnly|MountNoSuid|MountNoDev,&publication));
        retirePublication = publication;
        retainAdmission = false;
        assert(VfsRetireCheckedGenericProfile(&dataDevice,probeDrive,publication)==GenericProfileRetire::AdmissionLost);
        assert(completedRetirements==2 && !Ext2GetSyncProbe(probeDrive,state));
        assert(!VfsRemoveAt(fsRoot,fsRoot,"nix",true));
        assert(!VfsRemoveAt(fsRoot,fsRoot,"nix-alias",true));
        assert(VfsUnmount("/data"));
        assert(!VfsRemoveAt(fsRoot,fsRoot,"data",true));
        assert(!VfsRemoveAt(fsRoot,fsRoot,"home/brook",true));
        assert(!VfsRemoveAt(fsRoot,fsRoot,"home",true));
    }
#endif
    VfsPathRelease(value);VfsPathRelease(cwd);VfsPathRelease(fsRoot);assert(!VfsUnmount("/"));
    VfsClose(exact);assert(VfsUnmount("/"));assert(!g_ext2OpenInodes && allocations.empty() && frames.empty());
    for(unsigned i=1;i<4;++i){
        std::ofstream child(std::string(argv[1])+".child"+std::to_string(i),std::ios::binary|std::ios::trunc);
        child.write(reinterpret_cast<char*>(otherDisks[i].data()),otherDisks[i].size());assert(child);
    }
    std::ofstream output(argv[1],std::ios::binary|std::ios::trunc);output.write(reinterpret_cast<char*>(disk.data()),disk.size());assert(output);output.close();
    std::puts("EXT2_OBJECTS_PASS production-backend rename/orphan/independent-opens/permission-modes/allocation-unwind/teardown");
}
