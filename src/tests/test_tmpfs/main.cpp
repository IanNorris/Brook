#include <cassert>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../kernel/src/tmpfs.cpp"
#include "../../kernel/src/tmpfs_mount_options.h"
#include "memory/physical_memory.h"
#include "devtmpfs.h"
namespace
{
std::mutex tracking;
std::unordered_set<void *> allocations;
std::unordered_map<brook::KMutex *, std::unique_ptr<std::mutex>> locks;
std::unordered_map<brook::KRwLock *, std::unique_ptr<std::shared_mutex>> rwLocks;
thread_local long failAllocation = -1;
thread_local brook::Process process{};
uint64_t rtcSeconds = 1792707600;
bool mappingTest = false,failFrame = false;
unsigned coherentBackendWrites=0,coherentFlushes=0;
int (*realCoherentFlush)(brook::Vnode*)=nullptr;
std::unordered_map<uint64_t,unsigned> frames;
} // namespace
extern "C" [[noreturn]] void KernelPanic(const char *, ...)
{
    std::abort();
}
namespace brook
{
extern "C" void SerialPrintf(const char*, ...) {}
extern "C" void *kmalloc(uint64_t bytes)
{
    if (failAllocation == 0)
    {
        failAllocation = -1;
        return nullptr;
    }
    if (failAllocation > 0)
        --failAllocation;
    auto *p = std::malloc(bytes);
    if (p)
    {
        std::lock_guard<std::mutex> g(tracking);
        assert(allocations.insert(p).second);
    }
    return p;
}
extern "C" void kfree(void *p)
{
    if (p)
    {
        std::lock_guard<std::mutex> g(tracking);
        assert(allocations.erase(p) == 1);
        std::free(p);
    }
}
void KMutexInit(KMutex *m)
{
    std::lock_guard<std::mutex> g(tracking);
    locks[m] = std::make_unique<std::mutex>();
}
void KMutexLock(KMutex *m)
{
    std::mutex *p;
    {
        std::lock_guard<std::mutex> g(tracking);
        p = locks.at(m).get();
    }
    p->lock();
}
void KMutexUnlock(KMutex *m)
{
    std::mutex *p;
    {
        std::lock_guard<std::mutex> g(tracking);
        p = locks.at(m).get();
    }
    p->unlock();
}
void KRwLockInit(KRwLock *rw)
{
    std::lock_guard<std::mutex> g(tracking);
    rwLocks[rw] = std::make_unique<std::shared_mutex>();
}
static std::shared_mutex& HostRwLock(KRwLock *rw)
{
    std::lock_guard<std::mutex> g(tracking);
    return *rwLocks.at(rw);
}
void KRwLockReadLock(KRwLock *rw) { HostRwLock(rw).lock_shared(); }
void KRwLockReadUnlock(KRwLock *rw) { HostRwLock(rw).unlock_shared(); }
void KRwLockWriteLock(KRwLock *rw) { HostRwLock(rw).lock(); }
void KRwLockWriteUnlock(KRwLock *rw) { HostRwLock(rw).unlock(); }
Process *ProcessCurrent()
{
    return &process;
}
CredentialIds ProcessReadIds(Process *p, bool group)
{
    return group ? CredentialIds{p->gid, p->egid, p->sgid} : CredentialIds{p->uid, p->euid, p->suid};
}
SupplementaryGroups *ProcessGroupsAcquire(Process *)
{
    return nullptr;
}
void ProcessGroupsRelease(SupplementaryGroups *)
{
}
FileCredentialAccess ProcessFileAccess(Process *p, uint32_t uid, uint32_t gid, uint16_t mode, bool real)
{
    uint32_t u = real ? p->uid : p->euid, g = real ? p->gid : p->egid;
    bool root = u == 0 && !p->userNamespace;
    return {root, u == uid, g == gid,
            uint8_t(root       ? 7
                    : u == uid ? (mode >> 6) & 7
                    : g == gid ? (mode >> 3) & 7
                               : mode & 7)};
}
bool ProcessCapable(Process *p, UserNamespace *ns, unsigned cap)
{
    return UserNamespaceCapable({p->userNamespace, p->euid, p->egid, p->capabilities.effective}, ns, cap);
}
FileActorSnapshot ProcessFileActorAcquire(Process *p, UserNamespace *owner, bool real)
{
    FileActorSnapshot out{};
    out.uid = real ? p->uid : p->euid;
    out.gid = real ? p->gid : p->egid;
    out.initialNamespace = !p->userNamespace;
    if (p->userNamespace)
    {
        if (p->userNamespace->users.written)
            out.mappedUid = p->userNamespace->users.canonical;
        if (p->userNamespace->groups.written)
            out.mappedGid = p->userNamespace->groups.canonical;
    }
    const unsigned caps[] = {CapChown, CapDacOverride, CapFowner, CapFsetid};
    for (auto c : caps)
        if (ProcessCapable(p, owner, c))
            out.capabilities |= uint64_t{1} << c;
    if (real)
    {
        if (!out.initialNamespace || out.uid != 0)
            out.capabilities = 0;
        else
            out.capabilities |= uint64_t{1} << CapDacOverride;
    }
    return out;
}
uint64_t RtcNow()
{
    return rtcSeconds;
}
PhysicalAddress PmmAllocPageAccounted(MemTag tag,uint16_t pid,PmmOwner) {
    return PmmAllocPage(tag,pid);
}
PhysicalAddress PmmAllocPage(MemTag tag, uint16_t pid)
{
    assert(tag==MemTag::User && pid==KernelPid);
    // Tmpfs backing and mapped pages both use ordinary PMM frames.
    if(failFrame)return {};
    void* memory=nullptr;assert(!posix_memalign(&memory,4096,4096));
    auto address=reinterpret_cast<uint64_t>(memory);
    assert(frames.emplace(address,1).second);return PhysicalAddress(address);
}
void PmmRefPage(PhysicalAddress page)
{
    assert(frames.at(page.raw()));++frames.at(page.raw());
}
void PmmUnrefPage(PhysicalAddress page)
{
    assert(frames.at(page.raw()));
    if(!--frames.at(page.raw())) {frames.erase(page.raw());std::free(reinterpret_cast<void*>(page.raw()));}
}
extern "C" void VfsClose(Vnode *vn)
{
    auto *object = vn->backendObject;
    vn->ops->close(vn);
    kfree(vn);
    VfsObjectRelease(object);
}
} // namespace brook
using namespace brook;
static void identity(unsigned uid)
{
    process.uid = process.euid = process.suid = uid;
    process.gid = process.egid = process.sgid = 100;
}
static Tmpfs *make()
{
    int e = 0;
    auto *fs = TmpfsCreate(1000, 100, nullptr, 6, &e);
    assert(fs && !e);
    return fs;
}
static VfsObject *root(Tmpfs *fs)
{
    VfsObject *o = nullptr;
    assert(!TmpfsOperations()->root_object(fs, 0, &o));
    return o;
}
static VfsObject *child(VfsObject *p, const char *name)
{
    VfsObject *o = nullptr;
    assert(!p->ops->lookup(p, name, &o, false));
    return o;
}
static Vnode *create(VfsObject *p, const char *name)
{
    int e = 0;
    auto *v = p->ops->create(p, name, VFS_O_WRITE | VFS_O_READWRITE, 0644, &e);
    assert(v && !e);
    return v;
}
static void clean()
{
    auto s = TmpfsGlobalUsage();
    assert(!s.bytes && !s.inodes && !s.mounts && allocations.empty() && frames.empty());
}
// Lookup must not require fresh quota: unlink needs a retained target even
// when the filesystem has no space left. The held file survives unlink.
static void lookupAtFullQuota(bool aggregate)
{
    if (aggregate) assert(!TmpfsConfigureByteBudget(TmpfsDefaultBytes));
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"held");
    uint64_t off=0;const char value='Q';
    assert(f->ops->write(f,&value,1,&off)==1);
    auto* other=aggregate?make():nullptr;
    auto* reserveFs=other?other:fs;
    const uint64_t spare=aggregate?TmpfsMaximumBytes()-TmpfsGlobalUsage().bytes:fs->byteLimit-fs->bytes;
    assert(Reserve(reserveFs,spare));
    const auto before=TmpfsGlobalUsage().bytes;
    failAllocation=0;VfsObject* target=nullptr;
    assert(!r->ops->lookup(r,"held",&target,false) && target);
    assert(failAllocation==0 && TmpfsGlobalUsage().bytes==before);
    failAllocation=-1;
    assert(!r->ops->remove(r,"held",false));
    VfsObject* missing=nullptr;assert(r->ops->lookup(r,"held",&missing,false)==-2 && !missing);
    VnodeStat stat{};assert(!target->ops->stat(target,&stat) && !stat.nlink);
    char read=0;off=0;assert(f->ops->read(f,&read,1,&off)==1 && read==value);
    Unreserve(reserveFs,spare);
    VfsObjectRelease(target);VfsClose(f);VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));if(other)assert(!TmpfsDestroy(other));clean();
    if (aggregate) assert(!TmpfsConfigureByteBudget(256ULL*1024*1024));
}
static void shortMetadataSharesReadLock()
{
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"shared");
    auto task=std::packaged_task<void()>([&] {
        auto* held=child(r,"shared");
        VnodeStat stat{};
        assert(!held->ops->stat(held,&stat) && stat.ino==held->identity);
        assert(!held->ops->access(held,4,false));
        VfsObject* parent=nullptr;
        assert(!r->ops->parent(r,&parent,false) && parent==r);
        VfsObjectRelease(parent);
        VfsObjectRelease(held);
    });
    auto completed=task.get_future();
    {
        MetadataReadGuard reader(fs);
        std::thread other(std::move(task));
        // A writer acquisition in any tested callback would wait behind
        // this reader. Bound that negative control with a useful assertion.
        assert(completed.wait_for(std::chrono::seconds(3))==std::future_status::ready);
        completed.get();
        other.join();
    }
    VfsClose(f);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
}
static void lookupUnlinkRace()
{
    auto* fs=make();auto* r=root(fs);auto* original=create(r,"race");
    uint64_t off=0;assert(original->ops->write(original,"A",1,&off)==1);
    auto* old=child(r,"race");const uint64_t oldIdentity=old->identity;
    std::atomic<bool> done{false};
    std::atomic<unsigned> started{0}, observations{0};
    std::thread observers[4];
    for(auto& observer:observers)
        observer=std::thread([&] {
            started.fetch_add(1,std::memory_order_release);
            do {
                for(const char* name:{"race","moved"}) {
                    VfsObject* seen=nullptr;int e=r->ops->lookup(r,name,&seen,false);
                    assert((e==0 && seen) || (e==-2 && !seen));
                    if(!seen)continue;
                    VnodeStat s{};
                    assert(!seen->ops->stat(seen,&s) && s.ino==seen->identity && s.nlink<=1);
                    assert(!seen->ops->access(seen,4,false));
                    VfsObjectRelease(seen);
                    observations.fetch_add(1,std::memory_order_relaxed);
                }
            } while(!done.load(std::memory_order_acquire));
        });
    while(started.load(std::memory_order_acquire)!=4 ||
          !observations.load(std::memory_order_relaxed)) std::this_thread::yield();
    for(unsigned i=0;i<500;++i) {
        assert(!r->ops->rename(r,"race",r,"moved"));
        assert(!r->ops->remove(r,"moved",false));
        auto* replacement=create(r,"race");VfsClose(replacement);
    }
    done.store(true,std::memory_order_release);
    for(auto& observer:observers) observer.join();
    auto* current=child(r,"race");assert(current->identity!=oldIdentity);
    VnodeStat stat{};assert(!old->ops->stat(old,&stat) && stat.ino==oldIdentity && !stat.nlink);
    char value=0;off=0;assert(original->ops->read(original,&value,1,&off)==1 && value=='A');
    assert(!r->ops->remove(r,"race",false));
    VfsObjectRelease(current);VfsObjectRelease(old);VfsClose(original);VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));clean();
}
static void mappedQuota()
{
    mappingTest=true;
    for(int fail=-1;fail<3;++fail) {
        auto* fs=make();auto* r=root(fs);auto* f=create(r,"sparse");auto* object=f->ops->file_object(f);
        assert(!FileObjectTruncateUnmapped(object,f,8192));
        const uint64_t before=fs->bytes;
        failAllocation=fail;failFrame=fail==2;
        int error=0;auto page=FileObjectGetPage(object,f,0,true,&error);
        failAllocation=-1;failFrame=false;
        if(fail>=0)assert(!page && (error==-12 || error==-28) && fs->bytes==before &&
                           !FindPage(VnodeNode(f),0) && frames.empty());
        else {
            assert(page && !error && frames.size()==1);
            auto charged=fs->bytes;
            auto alias=FileObjectGetPage(object,f,0,true,&error);assert(alias==page && fs->bytes==charged);
            PmmUnrefPage(alias);PmmUnrefPage(page);
            assert(!FileObjectTruncateUnmapped(object,f,0) && frames.empty());
        }
        assert(!r->ops->remove(r,"sparse",false));VfsClose(f);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
    }
    // This headroom fits one shared frame plus metadata, but not the former
    // pair of 4 KiB pages. The fault must succeed without a second copy.
    {
        auto* tight=make();auto* dir=root(tight);auto* file=create(dir,"pressure");
        auto* cache=file->ops->file_object(file);assert(!FileObjectTruncateUnmapped(cache,file,4096));
        const auto reserved=TmpfsDefaultBytes-tight->bytes-5000;assert(Reserve(tight,reserved));
        const auto before=tight->bytes;int pressureError=0;
        auto physical=FileObjectGetPage(cache,file,0,true,&pressureError);
        assert(physical && !pressureError && FindPage(VnodeNode(file),0)->physical==physical);
        assert(tight->bytes-before<5000 && frames.size()==1);PmmUnrefPage(physical);
        Unreserve(tight,reserved);assert(!dir->ops->remove(dir,"pressure",false));
        VfsClose(file);VfsObjectRelease(dir);assert(!TmpfsDestroy(tight));clean();
    }
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"sparse");auto* object=f->ops->file_object(f);
    assert(!FileObjectTruncateUnmapped(object,f,8192));
    int error=0;auto page=FileObjectGetPage(object,f,0,true,&error);assert(page && !error);
    assert(FindPage(VnodeNode(f),0)); // Persistent writeback storage exists before exposure.
    KMutexLock(&object->gate);assert(FileObjectExposeWritableLocked(object,f,0,page));KMutexUnlock(&object->gate);
    reinterpret_cast<unsigned char*>(page.raw())[0]=0x5a;
    auto spare=TmpfsDefaultBytes-fs->bytes;assert(Reserve(fs,spare));
    auto before=fs->bytes;
    auto denied=FileObjectGetPage(object,f,1,true,&error);assert(!denied && error==-28 && fs->bytes==before);
    assert(!FileObjectWriteback(object,f,0,4096)); // No ENOSPC despite zero spare quota.
    char value=0;uint64_t offset=0;assert(f->ops->read(f,&value,1,&offset)==1 && value==0x5a);
    assert(!r->ops->remove(r,"sparse",false));PmmUnrefPage(page);
    assert(f->refCount==2);--f->refCount; // Close user description; queue is final vnode owner.
    // Snapshot allocation itself is outside tmpfs quota. Draining must reclaim
    // the inode even when the filesystem has no spare capacity.
    assert(!FileObjectWritebackAll() && frames.empty());
    Unreserve(fs,spare);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
    mappingTest=false;
}
static void coherentFrameBehavior()
{
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"coherent");auto* object=f->ops->file_object(f);
    uint64_t offset=0;assert(FileObjectWrite(object,f,"abc",3,&offset)==3);
    int error=0;auto frame=FileObjectGetPage(object,f,0,true,&error);
    assert(frame && !error && FindPage(VnodeNode(f),0)->physical==frame && frames.size()==1);
    auto* bytes=reinterpret_cast<unsigned char*>(frame.raw());bytes[8]=0xa5;
    offset=10;assert(FileObjectWrite(object,f,"Z",1,&offset)==1);
    assert(bytes[0]=='a' && bytes[2]=='c' && bytes[8]==0 && bytes[10]=='Z');
    // A mapped extension within the old partial page clears the old tail,
    // even if a client dirtied it through the original page mapping.
    bytes[17]=0xa5;assert(!FileObjectGrowMapped(object,f,20));
    assert(bytes[0]=='a' && bytes[10]=='Z' && bytes[17]==0);
    KMutexLock(&object->gate);assert(FileObjectExposeWritableLocked(object,f,0,frame));KMutexUnlock(&object->gate);
    // A coherent flush must never replay a copied snapshot to backend data:
    // it could overwrite a mapped store made after that snapshot was taken.
    auto* originalOps=f->ops;VnodeOps traced=*originalOps;
    traced.write=[](Vnode*,const void*,uint64_t,uint64_t*){++coherentBackendWrites;return -5;};
    f->ops=&traced;realCoherentFlush=object->flushCoherent;
    object->flushCoherent=[](Vnode* v){++coherentFlushes;return realCoherentFlush(v);};
    bytes[12]=0x7b;coherentBackendWrites=coherentFlushes=0;failAllocation=0;
    assert(!FileObjectWriteback(object,f,0,4096));assert(failAllocation==0);
    assert(!FileObjectWritebackAll());assert(failAllocation==0);failAllocation=-1;
    assert(bytes[12]==0x7b && coherentBackendWrites==0 && coherentFlushes==2);
    object->flushCoherent=realCoherentFlush;f->ops=originalOps;
    VnodeStat stat{};assert(!f->ops->stat(f,&stat) && stat.size==20);
    const auto charged=fs->bytes;failFrame=true;offset=4096;
    assert(FileObjectWrite(object,f,"Q",1,&offset)==-12 && offset==4096);
    failFrame=false;assert(!f->ops->stat(f,&stat) && stat.size==20 && bytes[0]=='a' && fs->bytes==charged);
    PmmUnrefPage(frame);
    assert(!r->ops->remove(r,"coherent",false));VfsClose(f);VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));clean();
}
static void coherentTokenLifetime()
{
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"token");auto* object=f->ops->file_object(f);
    uint64_t offset=0;assert(FileObjectWrite(object,f,"x",1,&offset)==1);
    const auto charged=fs->bytes;void* token=nullptr;int error=0;
    auto frame=object->pinCoherentPage(object->pageBudgetContext,0,&token,&error);
    assert(frame && token && !error && frames.size()==1);
    assert(!f->ops->truncate(f,0) && !FindPage(VnodeNode(f),0));
    // The detached token retains both frame and quota even after the inode
    // removes its page. A subsequent allocation cannot reuse that charge.
    assert(fs->bytes==charged && frames.size()==1);
    PmmUnrefPage(frame);object->releaseCoherentPage(token);
    assert(fs->bytes<charged && frames.empty());
    assert(!r->ops->remove(r,"token",false));VfsClose(f);VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));clean();
}
static void indexedSparsePages()
{
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"indexed");
    constexpr unsigned count=320;
    auto pageIndex=[](unsigned i)->uint64_t {return i<256?i:(uint64_t{1}<<32)+uint64_t{i-256}*64;};
    auto value=[](unsigned i)->unsigned char {return static_cast<unsigned char>(i*17+3);};
    for(unsigned ordinal=0;ordinal<count;++ordinal) {
        unsigned i=(ordinal*73)%count;
        // Fail only the optional initial/replacement table allocation, after
        // the backing page allocation. Existing data and write success remain.
        if(ordinal==31 || ordinal==159)failAllocation=1;
        auto byte=value(i);uint64_t offset=pageIndex(i)*4096+17;
        assert(f->ops->write(f,&byte,1,&offset)==1);
        if(ordinal==31 || ordinal==159)assert(failAllocation==-1);
    }
    for(unsigned i=0;i<count;++i) {
        unsigned char byte=0;uint64_t offset=pageIndex(i)*4096+17;
        assert(f->ops->read(f,&byte,1,&offset)==1 && byte==value(i));
    }
    // Drop sparse high indices and many collision-chain members, keeping an
    // indexed file and a partially retained final page.
    unsigned char byte=0x7f;uint64_t offset=128*4096+200;
    assert(f->ops->write(f,&byte,1,&offset)==1);
    assert(!f->ops->truncate(f,128*4096+123));
    assert(!f->ops->truncate(f,256*4096));
    for(unsigned i=0;i<256;++i) {
        offset=uint64_t{i}*4096+17;byte=0xff;
        assert(f->ops->read(f,&byte,1,&offset)==1 && byte==(i<=128?value(i):0));
    }
    offset=128*4096+200;byte=0xff;assert(f->ops->read(f,&byte,1,&offset)==1 && !byte);
    // Crossing below the index threshold preserves survivors, and regrowth
    // must not resurrect freed buckets/pages or the discarded EOF tail.
    assert(!f->ops->truncate(f,16*4096));
    assert(!f->ops->truncate(f,256*4096));
    for(unsigned i=0;i<256;++i) {
        offset=uint64_t{i}*4096+17;byte=0xff;
        assert(f->ops->read(f,&byte,1,&offset)==1 && byte==(i<16?value(i):0));
        byte=value(i);offset=uint64_t{i}*4096+17;assert(f->ops->write(f,&byte,1,&offset)==1);
    }
    assert(!f->ops->truncate(f,0));
    VfsClose(f);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
}
static void indexedMappedQuota()
{
    mappingTest=true;
    auto* fs=make();auto* r=root(fs);auto* f=create(r,"indexed-mapped");auto* node=VnodeNode(f);
    assert(!f->ops->truncate(f,32*4096));
    for(unsigned i=0;i<31;++i){int error=0;auto* page=NewPage(fs,i,&error);assert(page && !error);InsertPage(node,page);}
    // Sparse indexing is optional: a fault must still work when the new
    // shared page fits but the index table may not.
    const uint64_t backend=4096+sizeof(Page)+sizeof(Allocation)+64*sizeof(Page*)+sizeof(Allocation);
    const uint64_t spare=fs->byteLimit-fs->bytes-backend;assert(Reserve(fs,spare));
    int error=0;auto* object=f->ops->file_object(f);auto page=FileObjectGetPage(object,f,31,true,&error);
    assert(page && !error && frames.size()==32 && FindPage(node,31));PmmUnrefPage(page);
    unsigned char byte=0x5a;uint64_t offset=31*4096+17;
    assert(f->ops->write(f,&byte,1,&offset)==1); // Explicit write can materialize the page and index.
    Unreserve(fs,spare);
    page=FileObjectGetPage(object,f,31,true,&error);assert(page && !error);
    assert(reinterpret_cast<unsigned char*>(page.raw())[17]==0x5a);PmmUnrefPage(page);
    assert(!FileObjectTruncateUnmapped(object,f,0) && frames.empty());
    VfsClose(f);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();mappingTest=false;
}
static Vnode *openObject(VfsObject *o, int flags = VFS_O_WRITE | VFS_O_READWRITE)
{
    int e = 0;
    auto *v = o->ops->open(o, flags, &e);
    assert(v && !e);
    return v;
}
static VnodeStat statOf(VfsObject *o)
{
    VnodeStat s{};
    assert(!o->ops->stat(o, &s));
    return s;
}
static std::vector<std::string> names(Vnode *directory)
{
    std::vector<std::string> out;
    uint32_t cookie = 0;
    DirEntry entry{};
    while (directory->ops->readdir(directory, &entry, &cookie) == 1)
        out.emplace_back(entry.name);
    return out;
}
// Hard links: one inode (pages, FileObject, identity) shared by several names.
static void hardLinks()
{
    auto *fs = make();
    auto *r = root(fs);
    char text[64]{};
    uint64_t off = 0;
    auto *a = create(r, "a");
    assert(a->ops->write(a, "hello", 5, &off) == 5);
    auto *aObject = child(r, "a");
    assert(statOf(aObject).nlink == 1);
    const auto bytesBefore = TmpfsGlobalUsage().bytes, inodesBefore = TmpfsGlobalUsage().inodes;
    assert(!r->ops->link(r, aObject, "b"));
    // Only a name is charged; no new inode is allocated.
    assert(TmpfsGlobalUsage().inodes == inodesBefore && TmpfsGlobalUsage().bytes > bytesBefore);
    auto *bObject = child(r, "b");
    auto sa = statOf(aObject), sb = statOf(bObject);
    assert(sa.nlink == 2 && sb.nlink == 2 && sa.ino == sb.ino && sa.dev == sb.dev && sb.size == 5);
    assert(aObject->identity == bObject->identity);
    // Writing through one name is visible through the other, and both names
    // share one FileObject so mappings stay coherent.
    auto *b = openObject(bObject);
    assert(b->ops->file_object(b) == a->ops->file_object(a));
    off = 0;
    assert(b->ops->write(b, "HE", 2, &off) == 2);
    off = 0;
    assert(a->ops->read(a, text, sizeof(text), &off) == 5 && !memcmp(text, "HEllo", 5));
    {
        auto *listing = openObject(r, 0);
        auto seen = names(listing);
        assert(std::count(seen.begin(), seen.end(), "a") == 1 && std::count(seen.begin(), seen.end(), "b") == 1);
        VfsClose(listing);
    }
    // Reporting uses the oldest surviving name; exact provenance refuses to guess.
    char path[256];
    assert(!bObject->ops->object_path(bObject, path, sizeof(path)) && !strcmp(path, "/a"));
    VfsObject *entryParent = nullptr;
    char leaf[256];
    assert(aObject->ops->entry_parent(aObject, &entryParent, leaf, sizeof(leaf)) == -95 && !entryParent);
    // Error cases: existing name, directory source, other instance, missing parent.
    assert(r->ops->link(r, aObject, "b") == -17);
    assert(r->ops->link(r, aObject, "a") == -17);
    assert(r->ops->link(r, r, "rootlink") == -1);
    assert(!r->ops->mkdir(r, "dir", 0755));
    auto *dir = child(r, "dir");
    assert(r->ops->link(r, dir, "dirlink") == -1);
    assert(r->ops->link(r, aObject, "bad/name") == -22 && r->ops->link(r, aObject, "..") == -22);
    auto *otherFs = make();
    auto *otherRoot = root(otherFs);
    assert(otherRoot->ops->link(otherRoot, aObject, "cross") == -18);
    assert(r->ops->link(r, otherRoot, "cross") == -18);
    // Cross-directory link reports and survives independently.
    assert(!dir->ops->link(dir, aObject, "c"));
    assert(statOf(aObject).nlink == 3);
    // Unlink the original: data survives through the remaining names.
    assert(!r->ops->remove(r, "a", false));
    assert(statOf(bObject).nlink == 2);
    VfsObject *gone = nullptr;
    assert(r->ops->lookup(r, "a", &gone, false) == -2 && !gone);
    assert(!aObject->ops->object_path(aObject, path, sizeof(path)) && !strcmp(path, "/b"));
    assert(!dir->ops->remove(dir, "c", false));
    assert(statOf(bObject).nlink == 1);
    // Single name again: exact provenance is available.
    assert(!aObject->ops->entry_parent(aObject, &entryParent, leaf, sizeof(leaf)));
    assert(entryParent && entryParent->identity == r->identity && !strcmp(leaf, "b"));
    VfsObjectRelease(entryParent);
    off = 0;
    memset(text, 0, sizeof(text));
    assert(b->ops->read(b, text, sizeof(text), &off) == 5 && !memcmp(text, "HEllo", 5));
    // Relink, then unlink both names with descriptors open: data until close,
    // and an unlinked inode is never resurrected (AT_EMPTY_PATH source).
    assert(!r->ops->link(r, bObject, "a"));
    assert(!r->ops->remove(r, "a", false) && !r->ops->remove(r, "b", false));
    assert(!statOf(bObject).nlink && !a->ops->stat(a, &sa) && !sa.nlink);
    assert(r->ops->link(r, bObject, "revived") == -2);
    assert(bObject->ops->object_path(bObject, path, sizeof(path)) == -2);
    off = 0;
    assert(a->ops->read(a, text, sizeof(text), &off) == 5 && !memcmp(text, "HEllo", 5));
    const auto heldBytes = TmpfsGlobalUsage().bytes;
    VfsClose(b);
    VfsObjectRelease(bObject);
    VfsObjectRelease(aObject);
    assert(TmpfsGlobalUsage().bytes < heldBytes && fs->inodes == 3); // root, dir, held inode
    VfsClose(a);
    assert(fs->inodes == 2);
    // A linked-from-open-vnode source (linkat AT_EMPTY_PATH uses the retained object).
    auto *temp = create(r, "fd-source");
    assert(!r->ops->link(r, temp->backendObject, "fd-alias"));
    assert(!r->ops->remove(r, "fd-source", false));
    VfsClose(temp);
    auto *alias = child(r, "fd-alias");
    assert(statOf(alias).nlink == 1);
    VfsObjectRelease(alias);
    assert(!r->ops->remove(r, "fd-alias", false));
    // Rename over a hard link removes one name only; rename between two names
    // of one inode is a successful no-op that keeps both names.
    auto *x = create(r, "x");
    off = 0;
    assert(x->ops->write(x, "X", 1, &off) == 1);
    auto *y = create(r, "y");
    off = 0;
    assert(y->ops->write(y, "Y", 1, &off) == 1);
    assert(!r->ops->link(r, x->backendObject, "x2"));
    assert(!r->ops->rename(r, "x", r, "x2"));
    assert(!x->ops->stat(x, &sa) && sa.nlink == 2);
    auto *x2 = child(r, "x2");
    auto *xAgain = child(r, "x");
    assert(x2->identity == xAgain->identity);
    VfsObjectRelease(xAgain);
    VfsObjectRelease(x2);
    assert(!r->ops->rename(r, "y", r, "x2"));
    assert(!x->ops->stat(x, &sa) && sa.nlink == 1);
    x2 = child(r, "x2");
    assert(x2->identity == y->backendObject->identity && statOf(x2).nlink == 1);
    VfsObjectRelease(x2);
    // Moving one name to another directory keeps the inode's other name.
    assert(!r->ops->link(r, x->backendObject, "x3"));
    assert(!r->ops->rename(r, "x3", dir, "moved"));
    assert(!x->ops->stat(x, &sa) && sa.nlink == 2);
    assert(!r->ops->remove(r, "x", false));
    assert(!x->backendObject->ops->object_path(x->backendObject, path, sizeof(path)) && !strcmp(path, "/dir/moved"));
    off = 0;
    assert(x->ops->read(x, text, 1, &off) == 1 && text[0] == 'X');
    VfsClose(x);
    VfsClose(y);
    assert(!dir->ops->remove(dir, "moved", false) && !r->ops->remove(r, "x2", false));
    // Xorg lock pattern: write a temporary, link into place, unlink temporary;
    // a second server loses the race with EEXIST and reads the winner's PID.
    {
        auto *lock = create(r, ".tX14-lock");
        const char pid[] = "      1234\n";
        off = 0;
        assert(lock->ops->write(lock, pid, 11, &off) == 11);
        assert(!r->ops->link(r, lock->backendObject, ".X14-lock"));
        assert(!r->ops->remove(r, ".tX14-lock", false));
        VfsClose(lock);
        auto *loser = create(r, ".tX14-lock");
        assert(r->ops->link(r, loser->backendObject, ".X14-lock") == -17);
        assert(!r->ops->remove(r, ".tX14-lock", false));
        VfsClose(loser);
        auto *placed = child(r, ".X14-lock");
        assert(statOf(placed).nlink == 1 && statOf(placed).size == 11);
        auto *reader = openObject(placed, 0);
        off = 0;
        memset(text, 0, sizeof(text));
        assert(reader->ops->read(reader, text, sizeof(text), &off) == 11 && !strcmp(text, pid));
        VfsClose(reader);
        VfsObjectRelease(placed);
        assert(!r->ops->remove(r, ".X14-lock", false));
    }
    // Special files may be hard linked too.
    assert(!r->ops->symlink(r, "target", "sym"));
    auto *sym = child(r, "sym");
    assert(!r->ops->link(r, sym, "sym2") && statOf(sym).nlink == 2);
    VfsObjectRelease(sym);
    int error = 0;
    auto *socket = r->ops->create_socket(r, "sock", 0600, &error);
    assert(socket && !error && !r->ops->link(r, socket->backendObject, "sock2"));
    assert(!socket->ops->stat(socket, &sa) && sa.nlink == 2);
    VfsClose(socket);
    // Protected hard links: an unrelated user needs an ordinary non-set-ID
    // regular file it may read and write; ownership always suffices.
    auto *owned = create(r, "owned");
    identity(2000);
    assert(r->ops->link(r, owned->backendObject, "steal") == -1);
    identity(1000);
    assert(!owned->ops->chmod(owned, 0666));
    identity(2000);
    assert(!r->ops->link(r, owned->backendObject, "shared"));
    // Sticky root: the linker owns neither the directory nor the inode.
    assert(r->ops->remove(r, "shared", false) == -1);
    identity(1000);
    assert(!owned->ops->chmod(owned, 04666));
    identity(2000);
    assert(r->ops->link(r, owned->backendObject, "setid") == -1);
    identity(1000);
    assert(!r->ops->link(r, owned->backendObject, "mine"));
    VfsClose(owned);
    // Allocation failure publishes nothing and leaves the count unchanged.
    auto *quota = create(r, "quota");
    failAllocation = 0;
    assert(r->ops->link(r, quota->backendObject, "quota2") == -28);
    failAllocation = -1;
    assert(!quota->ops->stat(quota, &sa) && sa.nlink == 1);
    assert(r->ops->lookup(r, "quota2", &gone, false) == -2 && !gone);
    assert(!r->ops->link(r, quota->backendObject, "quota2"));
    VfsClose(quota);
    // A removed directory cannot gain names.
    auto *held = create(dir, "held");
    VfsClose(held);
    assert(!dir->ops->remove(dir, "held", false) && !r->ops->remove(r, "dir", true));
    auto *keep = child(r, "quota");
    assert(dir->ops->link(dir, keep, "late") == -2);
    VfsObjectRelease(keep);
    VfsObjectRelease(dir);
    // Teardown with several names outstanding releases every alias reference.
    VfsObjectRelease(otherRoot);
    assert(!TmpfsDestroy(otherFs));
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
}
int main()
{
    // Profiles are lazy aggregate ceilings derived from boot-available pages;
    // exercise small machines, page rounding and representable upper bound.
    assert(TmpfsBootBudget(65536, false) == 32ULL * 1024 * 1024);
    assert(TmpfsBootBudget(65536, true) == 64ULL * 1024 * 1024);
    assert(TmpfsBootBudget(2097152, false) == 1024ULL * 1024 * 1024);
    assert(TmpfsBootBudget(2097152, true) == 2ULL * 1024 * 1024 * 1024);
    assert(TmpfsBootBudget(32767, false) < TmpfsDefaultBytes);
    assert(TmpfsBootBudget(32768, false) == TmpfsDefaultBytes);
    assert(TmpfsBootBudget(16383, true) < TmpfsDefaultBytes);
    assert(TmpfsBootBudget(16384, true) == TmpfsDefaultBytes);
    assert(TmpfsBootBudget(11, true) == 8192);
    assert(TmpfsBootBudget(~uint64_t{0}, true) == 0x7ffffffffffff000ULL);
    assert(TmpfsDesktopBudget(2ULL*1024*1024*1024, false) == 1024ULL*1024*1024);
    assert(TmpfsDesktopBudget(2ULL*1024*1024*1024, true) == 1536ULL*1024*1024);
    assert(TmpfsDesktopBudget(5*4096, true) == 4*4096);
    assert(TmpfsDesktopBudget(0x7ffffffffffff000ULL, true) <= 0x7ffffffffffff000ULL);
    identity(1000);
    clean();
    mappedQuota();
    coherentFrameBehavior();
    coherentTokenLifetime();
    lookupAtFullQuota(false);
    lookupAtFullQuota(true);
    shortMetadataSharesReadLock();
    lookupUnlinkRace();
    indexedSparsePages();
    indexedMappedQuota();
    hardLinks();
    {
        auto* fs=make();auto* r=root(fs);int error=0;
        auto* fifo=r->ops->create_fifo(r,"fifo",0640,&error);assert(fifo && !error && fifo->type==VnodeType::Device);
        VnodeStat stat{};assert(!fifo->ops->stat(fifo,&stat) && (stat.mode&0177777)==0010640 && stat.uid==1000);
        assert(!r->ops->create_fifo(r,"fifo",0600,&error) && error==-17);
        auto* object=child(r,"fifo");assert(!r->ops->rename(r,"fifo",r,"renamed"));
        auto* again=object->ops->open(object,VFS_O_WRITE|VFS_O_READWRITE,&error);assert(again && !error);
        assert(!r->ops->remove(r,"renamed",false));assert(!fifo->ops->stat(fifo,&stat) && !stat.nlink);
        VfsClose(again);VfsObjectRelease(object);VfsClose(fifo);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
    }
    // Exercise the actual boot directory constructor, not a test-only seed.
    {
        identity(1000);
        int error = 0;
        auto* fs = DevtmpfsCreateBootDirectory(&error);
        assert(fs && !error);
        auto* r = root(fs);
        auto* directory = r->ops->open(r, 0, &error);
        assert(directory && !error && directory->type == VnodeType::Dir);
        const auto listed = names(directory);
        const struct { const char* name; uint16_t mode; uint64_t rdev; } devices[] = {
            {"null", 0020666, 0x0103}, {"zero", 0020666, 0x0105},
            {"full", 0020666, 0x0107}, {"random", 0020666, 0x0108},
            {"urandom", 0020666, 0x0109}, {"tty", 0020666, 0x0500},
            {"console", 0020600, 0x0501}, {"dsp", 0020666, 0x0e03},
        };
        for (const auto& device : devices) {
            assert(std::count(listed.begin(), listed.end(), device.name) == 1);
            auto* object = child(r, device.name);
            VnodeStat stat{};
            assert(!object->ops->stat(object, &stat));
            assert(stat.mode == device.mode && stat.rdev == device.rdev &&
                   !stat.isDir && !stat.uid && !stat.gid && stat.nlink == 1);
            VfsObjectRelease(object);
        }
        for (const auto* name : {"shm", "dri", "fd", "stdin", "stdout", "stderr"})
            assert(std::count(listed.begin(), listed.end(), name) == 1);
        auto* console = child(r, "console");
        assert(console->ops->access(console, 2, true) == -13);
        VfsObjectRelease(console);
        auto* dsp = child(r, "dsp");
        assert(!dsp->ops->access(dsp, 6, true));
        assert(dsp->ops->access(dsp, 1, true) == -13);
        for (int flags : {VFS_O_METADATA, VFS_O_WRITE}) {
            auto* opened = dsp->ops->open(dsp, flags, &error);
            assert(opened && !error && opened->type == VnodeType::Device);
            VnodeStat stat{};
            assert(!opened->ops->stat(opened, &stat) &&
                   stat.mode == 0020666 && stat.rdev == DspDeviceNumber);
            assert(!opened->ops->read && !opened->ops->write);
            VfsClose(opened);
        }
        VfsObjectRelease(dsp);
        VfsClose(directory);
        VfsObjectRelease(r);
        assert(!TmpfsDestroy(fs));
        clean();
    }
    // Boot device directory: kernel-seeded character devices with st_rdev,
    // directories and links. Ordinary instances refuse character devices.
    {
        auto* plain=make();
        assert(TmpfsSeedEntry(plain,"null",0020666,0x0103)==-22);
        assert(!TmpfsDestroy(plain));clean();
        int error=0;auto* fs=TmpfsCreateDeviceDirectory(&error);assert(fs && !error);
        assert(!TmpfsSeedEntry(fs,"null",0020666,0x0103));
        assert(TmpfsSeedEntry(fs,"null",0020666,0x0103)==-17);
        assert(TmpfsSeedEntry(fs,"bad/name",0020666,0x0103)==-22);
        assert(TmpfsSeedEntry(fs,"reg",0100644)==-22);
        assert(TmpfsSeedEntry(fs,"dirdev",0040755,1)==-22);
        assert(TmpfsSeedEntry(fs,"nolink",0120777)==-22);
        assert(!TmpfsSeedEntry(fs,"shm",0041777));
        assert(!TmpfsSeedEntry(fs,"fd",0120777,0,"/proc/self/fd"));
        auto* r=root(fs);VnodeStat st{};
        assert(!r->ops->stat(r,&st) && (st.mode&0177777)==0040755 && st.uid==0 && st.nlink==3);
        auto* null=child(r,"null");
        assert(!null->ops->stat(null,&st) && (st.mode&0177777)==0020666 && st.rdev==0x0103 && !st.isDir);
        // Any user may open a 0666 node for writing; truncation is not data.
        auto* opened=null->ops->open(null,VFS_O_WRITE|VFS_O_READWRITE,&error);
        assert(opened && !error && opened->type==VnodeType::Device && !opened->ops->read && !opened->ops->write);
        assert(!opened->ops->stat(opened,&st) && st.rdev==0x0103);
        VfsClose(opened);
        auto* shm=child(r,"shm");assert(!shm->ops->stat(shm,&st) && (st.mode&0177777)==0041777 && st.isDir && !st.rdev);
        auto* fd=child(r,"fd");char target[64]{};
        assert(fd->ops->readlink(fd,target,sizeof(target))>=0 && !strcmp(target,"/proc/self/fd"));
        // Root may still remove or rename seeded nodes, as on devtmpfs.
        identity(0);assert(!r->ops->rename(r,"null",r,"null2"));
        assert(!null->ops->stat(null,&st) && st.rdev==0x0103);
        assert(!r->ops->remove(r,"null2",false));identity(1000);
        VfsObjectRelease(fd);VfsObjectRelease(shm);VfsObjectRelease(null);VfsObjectRelease(r);
        assert(!TmpfsDestroy(fs));clean();
    }
    {
        auto* fs=make();auto* r=root(fs);int error=0;
        auto* socket=r->ops->create_socket(r,"wayland-0",0600,&error);assert(socket && !error);
        VnodeStat st{};assert(!socket->ops->stat(socket,&st) && (st.mode&0177777)==0140600 && st.uid==1000);
        const auto inode=st.ino;
        assert(!r->ops->create_socket(r,"wayland-0",0600,&error) && error==-98);
        assert(!r->ops->remove(r,"wayland-0",false));
        assert(!socket->ops->stat(socket,&st) && !st.nlink);
        auto* replacement=r->ops->create_socket(r,"wayland-0",0600,&error);assert(replacement);
        assert(!replacement->ops->stat(replacement,&st) && st.ino!=inode);
        assert(!replacement->ops->read && !replacement->ops->write && replacement->ops->deny_mapping);
        VfsClose(socket);VfsClose(replacement);VfsObjectRelease(r);assert(!TmpfsDestroy(fs));clean();
    }
    // The boot budget scales without preallocating memory. Existing instances
    // pin the policy so accounting cannot shrink underneath live allocations.
    const uint64_t originalBudget=TmpfsMaximumBytes();
    assert(TmpfsConfigureByteBudget(0)==-22);
    assert(TmpfsConfigureByteBudget(originalBudget+1)==-22);
    assert(TmpfsMaximumBytes()==originalBudget);
    assert(!TmpfsConfigureByteBudget(1024ULL*1024*1024));
    {
        TmpfsMountOptions large{};
        assert(!ParseTmpfsMountOptions("size=512M",&large) && large.bytes==512ULL*1024*1024);
        int error=0;auto* custom=TmpfsCreate(1000,100,nullptr,6,&error,01777,large.bytes);
        assert(custom && !error && TmpfsConfigureByteBudget(originalBudget)==-16);
        auto* object=root(custom);auto* file=create(object,"budget");VfsSpace space{};
        assert(!Space(file,&space) && space.blocks==large.bytes/4096);
        VfsClose(file);VfsObjectRelease(object);assert(!TmpfsDestroy(custom));clean();
    }
    assert(!TmpfsConfigureByteBudget(originalBudget));
    {
        int error=0;auto* large=TmpfsCreate(1000,100,nullptr,6,&error,01777,originalBudget);
        auto* peer=make();assert(large && !error);
        auto* object=root(peer);auto* file=create(object,"headroom");
        const auto remaining=originalBudget-TmpfsGlobalUsage().bytes;
        assert(Reserve(large,remaining));
        VfsSpace space{};assert(!Space(file,&space) && !space.availableBlocks);
        Unreserve(large,remaining);
        assert(!Space(file,&space) && space.availableBlocks);
        VfsClose(file);VfsObjectRelease(object);
        assert(!TmpfsDestroy(peer) && !TmpfsDestroy(large));clean();
    }
    TmpfsMountOptions options{};
    uint16_t master=0123;
    assert(!ParseDevptsOptions("newinstance,ptmxmode=0666,mode=620",&master) && master==0666);
    assert(!ParseDevptsOptions("ptmxmode=0600,newinstance",&master) && master==0600);
    assert(!ParseDevptsOptions("newinstance",&master) && master==0);
    for(const char* data:{"ptmxmode=0666", "newinstance,", "newinstance,newinstance",
                          "newinstance,ptmxmode=0008", "newinstance,mode=1777",
                          "newinstance,gid=5", "newinstance,ptmxmode="})
        assert(ParseDevptsOptions(data,&master)==-22 && master==0);
    assert(!ParseTmpfsMountOptions(nullptr,&options) && options.mode==01777);
    assert(!ParseTmpfsMountOptions("",&options) && options.mode==01777);
    assert(!ParseTmpfsMountOptions("mode=0700,mode=0755",&options) && options.mode==0755);
    for(unsigned mode=0;mode<=07777;++mode) {
        char text[32];std::snprintf(text,sizeof(text),"mode=%o",mode);
        assert(!ParseTmpfsMountOptions(text,&options) && options.mode==mode);
    }
    for(const char* text:{"mode=","mode=8","mode=-1","mode=+755","mode=0x755","mode=10000","mode=777777777777777777777777777777777",",mode=755","mode=755,","mode=755,,mode=700","uid=0","size=","size=0","size=-1","size=1%","size=257M","size=1G","size=18446744073709551616","size=1Mx","mod","mode=755x"}) {
        options.mode=0123;options.bytes=8192;
        assert(ParseTmpfsMountOptions(text,&options)==-22 && options.mode==0123 && options.bytes==8192);
    }
    for(auto item:{std::pair{"size=1",uint64_t{4096}}, {"size=4097",uint64_t{8192}},
                   {"size=64k",uint64_t{65536}}, {"mode=0700,size=128M",uint64_t{128}*1024*1024},
                   {"size=256M",TmpfsMaximumBytes()}, {"size=1M,size=8192",uint64_t{8192}}})
        assert(!ParseTmpfsMountOptions(item.first,&options) && options.bytes==item.second);
    for(uint64_t quota:{uint64_t{65536},uint64_t{128}*1024*1024,TmpfsMaximumBytes()}) {
        int error=0;auto* custom=TmpfsCreate(1000,100,nullptr,6,&error,01777,quota);assert(custom && !error);
        auto* object=root(custom);auto* file=create(object,"quota");VfsSpace space{};
        assert(!Space(file,&space) && space.blocks==quota/4096);
        auto remaining=quota-custom->bytes;assert(Reserve(custom,remaining));
        auto before=TmpfsGlobalUsage().bytes;
        assert(!Reserve(custom,1) && !Allocate(custom,1) && TmpfsGlobalUsage().bytes==before);
        assert(!Space(file,&space) && !space.availableBlocks);
        Unreserve(custom,remaining);VfsClose(file);VfsObjectRelease(object);assert(!TmpfsDestroy(custom));clean();
    }
    for(uint64_t quota:{uint64_t{0},uint64_t{4095},uint64_t{4097},TmpfsMaximumBytes()+4096}) {
        int error=0;assert(!TmpfsCreate(1000,100,nullptr,6,&error,01777,quota) && error==-22);clean();
    }
    for(uint16_t mode:{uint16_t(0),uint16_t(0755),uint16_t(01777),uint16_t(07777)}) {
        int error=0;auto* custom=TmpfsCreate(1000,100,nullptr,6,&error,mode);assert(custom && !error);
        auto* object=root(custom);VnodeStat stat{};assert(!object->ops->stat(object,&stat) && (stat.mode&07777)==mode && stat.uid==1000 && stat.gid==100);
        VfsObjectRelease(object);assert(!TmpfsDestroy(custom));clean();
    }
    int invalidModeError=0;assert(!TmpfsCreate(1000,100,nullptr,6,&invalidModeError,010000) && invalidModeError==-22);clean();
    auto *fs = make();
    auto *other = make();
    auto *r = root(fs);
    auto *r2 = root(other);
    VnodeStat a{}, b{};
    assert(!r->ops->stat(r, &a) && !r2->ops->stat(r2, &b) && a.dev != b.dev && a.mode == 0041777 && a.uid == 1000);
    auto *file = create(r, "file");
    uint64_t off = 8193;
    assert(FileObjectWrite(file->ops->file_object(file), file, "ABC", 3, &off) == 3);
    char buffer[8200];
    off = 0;
    assert(FileObjectRead(file->ops->file_object(file), file, buffer, sizeof(buffer), &off) == 8196);
    for (unsigned i = 0; i < 8193; ++i)
        assert(!buffer[i]);
    assert(!memcmp(buffer + 8193, "ABC", 3));
    assert(!FileObjectTruncateUnmapped(file->ops->file_object(file), file, 8194));
    assert(!FileObjectTruncateUnmapped(file->ops->file_object(file), file, 9000));
    off = 8193;
    memset(buffer, 0xff, 10);
    assert(FileObjectRead(file->ops->file_object(file), file, buffer, 10, &off) == 10 && buffer[0] == 'A');
    for (unsigned i = 1; i < 10; ++i)
        assert(!buffer[i]);
    assert(!file->ops->deny_mapping);
    VfsObject *missing = nullptr;
    assert(r2->ops->lookup(r2, "file", &missing, false) == -2 && !missing);
    assert(!r->ops->mkdir(r, "dir", 0755));
    auto *dir = child(r, "dir");
    assert(!r->ops->symlink(r, "file", "link"));
    auto *link = child(r, "link");
    assert(link->ops->readlink(link, buffer, sizeof(buffer)) == 4 && !memcmp(buffer, "file", 4));
    assert(!link->ops->object_path(link,buffer,sizeof(buffer)) && !strcmp(buffer,"/link"));
    assert(!r->ops->rename(r, "file", dir, "moved"));
    assert(!file->backendObject->ops->object_path(file->backendObject,buffer,sizeof(buffer)) && !strcmp(buffer,"/dir/moved"));
    VfsObject* entryParent=nullptr;char entryLeaf[256];
    assert(file->backendObject->ops->entry_parent(file->backendObject,&entryParent,entryLeaf,2)==-36 && !entryParent);
    assert(!file->backendObject->ops->entry_parent(file->backendObject,&entryParent,entryLeaf,sizeof(entryLeaf)));
    assert(entryParent && entryParent->identity==dir->identity && !strcmp(entryLeaf,"moved"));
    VfsObjectRelease(entryParent);entryParent=nullptr;
    assert(!dir->ops->remove(dir, "moved", false));
    assert(file->backendObject->ops->object_path(file->backendObject,buffer,sizeof(buffer))==-2);
    assert(file->backendObject->ops->entry_parent(file->backendObject,&entryParent,entryLeaf,sizeof(entryLeaf))==-2 && !entryParent);
    assert(!file->ops->stat(file, &a) && !a.nlink);
    off = 8193;
    assert(FileObjectRead(file->ops->file_object(file), file, buffer, 1, &off) == 1 && buffer[0] == 'A');
    auto heldBytes = TmpfsGlobalUsage().bytes;
    VfsClose(file);
    assert(TmpfsGlobalUsage().bytes < heldBytes);
    assert(!r->ops->mkdir(r, "inside", 0755));
    auto *inside = child(r, "inside");
    assert(!inside->ops->mkdir(inside, "sub", 0755));
    auto *sub = child(inside, "sub");
    assert(r->ops->rename(r, "inside", sub, "cycle") == -22);
    VfsObjectRelease(sub);
    VfsObjectRelease(inside);
    auto *first = create(r, "one");
    auto *victim = create(r, "two");
    assert(!r->ops->rename(r, "one", r, "two"));
    assert(!victim->ops->stat(victim, &a) && !a.nlink);
    VfsClose(victim);
    VfsClose(first);
    identity(1001);
    assert(r->ops->remove(r, "two", false) == -1);
    assert(dir->ops->mkdir(dir, "forbidden", 0755) == -13);
    assert(dir->ops->chmod(dir, 0700) == -1);
    identity(1000);
    assert(!dir->ops->chmod(dir, 0000));
    assert(dir->ops->lookup(dir, "x", &missing, false) == -13);
    assert(!dir->ops->chmod(dir, 0700));
    assert(!r->ops->remove(r, "dir", true));
    VfsObject *parent = nullptr;
    assert(!dir->ops->parent(dir, &parent, false));
    VfsObjectRelease(parent);
    assert(dir->ops->directory_path(dir, buffer, sizeof(buffer)) == -2);
    VfsObjectRelease(dir);
    VfsObjectRelease(link);
    VfsObjectRelease(r);
    VfsObjectRelease(r2);
    assert(!TmpfsDestroy(fs) && !TmpfsDestroy(other));
    clean();
    // Both OMIT selectors do not require ownership and do not alter ctime.
    fs = make();
    r = root(fs);
    file = create(r, "times");
    assert(!file->ops->stat(file, &a));
    ++rtcSeconds;
    identity(1001);
    VnodeTime omit[2] = {{0, VFS_UTIME_OMIT}, {0, VFS_UTIME_OMIT}};
    assert(!file->ops->set_times(file, omit));
    assert(!file->ops->stat(file, &b) && b.ctime.sec == a.ctime.sec && b.mtime.sec == a.mtime.sec);
    identity(1000);
    VfsClose(file);
    // SGID-directory symlinks inherit the directory GID, like files/dirs.
    identity(0);
    assert(!r->ops->chown(r, 1000, 200));
    assert(!r->ops->chmod(r, 02777));
    identity(1000);
    assert(!r->ops->symlink(r, "target", "sgid-link"));
    link = child(r, "sgid-link");
    assert(!link->ops->stat(link, &a) && a.gid == 200);
    VfsObjectRelease(link);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
    // Scoped capabilities cannot override ownership outside the actor's map.
    auto *owner = static_cast<UserNamespace *>(kmalloc(sizeof(UserNamespace)));
    *owner = {};
    owner->owner = 1000;
    owner->users = {0, 1000, true};
    owner->groups = {0, 100, true};
    int scopedError = 0;
    fs = TmpfsCreate(1000, 100, owner, 6, &scopedError);
    assert(fs);
    r = root(fs);
    file = create(r, "unmapped");
    identity(0);
    assert(!file->ops->chown(file, 2000, 200));
    assert(!r->ops->chown(r, 3000, 300));
    process.userNamespace = owner;
    process.capabilities.effective = UserCapabilities;
    identity(1000);
    assert(file->ops->chmod(file, 0777) == -1);
    assert(file->ops->chown(file, 1000, 100) == -1);
    assert(r->ops->remove(r, "unmapped", false) == -1);
    VnodeTime explicitTimes[2] = {{5, 0}, {5, 0}};
    assert(file->ops->set_times(file, explicitTimes) == -1);
    process.userNamespace = nullptr;
    process.capabilities = {};
    identity(1000);
    VfsClose(file);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    UserNamespaceRelease(owner);
    clean();
    // Every allocation boundary in preparation and each publishing operation.
    for (long fault = 0; fault < 8; ++fault)
    {
        auto before = TmpfsGlobalUsage();
        failAllocation = fault;
        int e = 0;
        auto *f = TmpfsCreate(1000, 100, nullptr, 6, &e);
        failAllocation = -1;
        if (f)
            assert(!TmpfsDestroy(f));
        else
            assert(e < 0);
        auto after = TmpfsGlobalUsage();
        assert(before.bytes == after.bytes && before.inodes == after.inodes && before.mounts == after.mounts);
        clean();
    }
    for (unsigned operation = 0; operation < 4; ++operation)
        for (long fault = 0; fault < 10; ++fault)
        {
            fs = make();
            r = root(fs);
            auto baseline = TmpfsGlobalUsage();
            failAllocation = fault;
            int e = 0, result = 0;
            Vnode *v = nullptr;
            if (operation == 0)
                v = r->ops->create(r, "x", VFS_O_WRITE, 0600, &e);
            else if (operation == 1)
                result = r->ops->mkdir(r, "x", 0700);
            else if (operation == 2)
                result = r->ops->symlink(r, "target", "x");
            else
            {
                VfsObject *temp = nullptr;
                result = r->ops->lookup(r, "none", &temp, false);
                assert(!temp);
            }
            failAllocation = -1;
            if (v)
                VfsClose(v);
            if ((operation == 0 && !v) || ((operation == 1 || operation == 2) && result < 0))
            {
                auto after = TmpfsGlobalUsage();
                assert(baseline.bytes == after.bytes && baseline.inodes == after.inodes);
            }
            VfsObjectRelease(r);
            assert(!TmpfsDestroy(fs));
            clean();
        }
    // Concurrent appends use the actual shared FileObject gates.
    fs = make();
    r = root(fs);
    file = create(r, "append");
    std::vector<std::thread> workers;
    for (unsigned worker = 0; worker < 4; ++worker)
        workers.emplace_back(
            [&, worker]
            {
                char text[8];
                memset(text, 'A' + worker, sizeof(text));
                for (unsigned i = 0; i < 500; ++i)
                {
                    uint64_t position = 0;
                    assert(FileObjectAppend(file->ops->file_object(file), file, text, sizeof(text), &position) == 8);
                }
            });
    for (auto &t : workers)
        t.join();
    assert(!file->ops->stat(file, &a) && a.size == 16000);
    std::vector<char> appended(a.size);
    off = 0;
    assert(FileObjectRead(file->ops->file_object(file), file, appended.data(), appended.size(), &off) == 16000);
    for (unsigned i = 0; i < appended.size(); i += 8)
        for (unsigned j = 1; j < 8; ++j)
            assert(appended[i] == appended[i + j]);
    VfsClose(file);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
    // Depth bound and iterative teardown, including held removed directories.
    fs = make();
    r = root(fs);
    auto *current = r;
    VfsObjectRetain(current);
    for (unsigned i = 0; i < 255; ++i)
    {
        assert(!current->ops->mkdir(current, "x", 0700));
        auto *next = child(current, "x");
        VfsObjectRelease(current);
        current = next;
    }
    assert(current->ops->mkdir(current, "too-deep", 0700) == -40);
    VfsObjectRelease(current);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
    // Per-instance inode quota and exact reclamation.
    fs = make();
    r = root(fs);
    Vnode* retained=nullptr;
    for (unsigned i = 0; i < InstanceInodes - 1; ++i)
    {
        char name[24];
        snprintf(name, sizeof(name), "f%u", i);
        auto *v = create(r, name);
        if (!i) retained=v; else VfsClose(v);
    }
    int e = 0;
    assert(!r->ops->create(r, "full", VFS_O_WRITE, 0600, &e) && e == -28);
    VfsSpace inodeSpace{};
    assert(!Space(retained,&inodeSpace) && inodeSpace.files==InstanceInodes && !inodeSpace.freeFiles);
    assert(!r->ops->remove(r,"f0",false));
    assert(!Space(retained,&inodeSpace) && !inodeSpace.freeFiles);
    VfsClose(retained);
    auto *reused=create(r,"reused");
    assert(!Space(reused,&inodeSpace) && !inodeSpace.freeFiles);
    VfsClose(reused);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
    // Per-instance sparse-page quota: retained unlinked data stays charged.
    fs = make();
    r = root(fs);
    file = create(r, "pages");
    char page[4096] = {};
    unsigned written = 0;
    for (;;)
    {
        off = uint64_t(written) * 4096;
        int n = FileObjectWrite(file->ops->file_object(file), file, page, sizeof(page), &off);
        if (n < 0)
        {
            assert(n == -28);
            break;
        }
        assert(n == 4096);
        ++written;
        assert(written < 4096);
    }
    assert(written > 4000);
    assert(!r->ops->remove(r, "pages", false));
    heldBytes = TmpfsGlobalUsage().bytes;
    VfsClose(file);
    assert(TmpfsGlobalUsage().bytes + uint64_t(written) * 4096 < heldBytes);
    VfsObjectRelease(r);
    assert(!TmpfsDestroy(fs));
    clean();
    // Heap failure after a committed page preserves exactly the completed prefix.
    for (long fault = 0; fault < 4; ++fault)
    {
        fs = make();
        r = root(fs);
        file = create(r, "partial");
        char twoPages[8192];
        memset(twoPages, 'P', sizeof(twoPages));
        off = 0;
        failAllocation = fault;
        int result = FileObjectWrite(file->ops->file_object(file), file, twoPages, sizeof(twoPages), &off);
        failAllocation = -1;
        assert(result == -28 || result == 4096 || result == 8192);
        assert(!file->ops->stat(file, &a));
        assert(a.size == (result > 0 ? uint64_t(result) : 0) && off == a.size);
        VfsClose(file);
        VfsObjectRelease(r);
        assert(!TmpfsDestroy(fs));
        clean();
    }
    // Aggregate byte quota is independent of every instance's own ceiling.
    std::vector<Tmpfs *> aggregate;
    for (unsigned i = 0; i < 32; ++i)
        aggregate.push_back(make());
    std::vector<std::pair<Tmpfs *, void *>> blocks;
    bool full = false;
    for (unsigned i = 0; i < 300; ++i)
    {
        auto *f = aggregate[i % aggregate.size()];
        auto *block = Allocate(f, 1024 * 1024);
        if (!block)
        {
            assert(f->bytes < TmpfsDefaultBytes - 1024 * 1024);
            full = true;
            break;
        }
        blocks.push_back({f, block});
    }
    assert(full && TmpfsGlobalUsage().bytes <= GlobalBytes);
    for (auto item : blocks)
        Free(item.first, item.second);
    for (auto *f : aggregate)
        assert(!TmpfsDestroy(f));
    clean();
    // Aggregate inode quota reached while the selected instance has free slots.
    aggregate.clear();
    for (unsigned i = 0; i < 17; ++i)
        aggregate.push_back(make());
    auto *globalRoot=root(aggregate[0]);
    auto *globalFile=create(globalRoot,"space-probe");
    std::vector<Node *> prepared;
    full = false;
    for (unsigned i = 0; i < 17000; ++i)
    {
        auto *f = aggregate[i % aggregate.size()];
        auto *n = NewNode(f, Regular | 0600, 1000, 100);
        if (!n)
        {
            assert(f->inodes < InstanceInodes && TmpfsGlobalUsage().inodes == GlobalInodes);
            full = true;
            break;
        }
        prepared.push_back(n);
    }
    assert(full);
    VfsSpace globalSpace{};
    assert(!Space(globalFile,&globalSpace) && !globalSpace.freeFiles);
    for (auto *n : prepared)
        Drop(n);
    assert(!Space(globalFile,&globalSpace) && globalSpace.freeFiles);
    VfsClose(globalFile);
    VfsObjectRelease(globalRoot);
    for (auto *f : aggregate)
        assert(!TmpfsDestroy(f));
    clean();
    // Global mount quota cannot be bypassed by separate user namespaces/instances.
    std::vector<Tmpfs *> mounts;
    for (unsigned i = 0; i < 128; ++i)
        mounts.push_back(make());
    e = 0;
    assert(!TmpfsCreate(1000, 100, nullptr, 6, &e) && e == -28);
    for (auto *f : mounts)
        assert(!TmpfsDestroy(f));
    clean();
    puts("TMPFS_BACKEND_PASS sparse/metadata/ownership/rename/lifetime/rollback/append/depth/quota");
}
