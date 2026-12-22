#include "gpu_sync.h"
#include "intel_bdw_video.h"
#include "intel_bdw_buffer.h"
#include "intel_bdw_bootstrap_gate.h"
#include "intel_bdw_file.h"
#include "intel_bdw_fence.h"
#include "intel_bdw_handoff.h"
#include "intel_bdw_scanout_lifetime.h"
#include "intel_bdw_scanout_mapping.h"
#include "intel_bdw_ggtt_extent_mmio.h"
#include "intel_bdw_handoff_session.h"
#include "sync_file.h"
#include "intel_bdw_ioctl.h"
#include "intel_bdw_exec_snapshot.h"
#include "intel_bdw_exec_queue.h"
#include "intel_bdw_submission_queue.h"
#include "intel_bdw_submission_worker.h"
#include "intel_bdw_render_oneshot.h"
#include "intel_bdw_exec_tables.h"
#include "intel_bdw_scanout.h"
#include "intel_vtd_observe.h"
#include "intel_bdw_exec_address_space.h"
#include "memory/mapping_ranges.h"
#include "memory/virtual_memory.h"
#include "sync/kmutex.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <functional>
#include <initializer_list>
#include <atomic>
#include <thread>
#include <chrono>
#include <sys/wait.h>
#include <sys/mman.h>
#include <unistd.h>
using namespace brook;
struct Allocation {void* ptr;uint64_t pages,dma;};
// Large enough for 1 GiB of 256-page buffer chunks (the execbuffer page
// limit test). In sharedBacking mode every chunk maps the same 1 MiB memfd,
// so such sets cost address space, not memory.
static constexpr unsigned MaxAllocations=1100;
static Allocation allocations[MaxAllocations]{};
static bool sharedBacking=false;static int sharedBackingFd=-1;static unsigned lastAllocationHit=0;
static unsigned frees=0,allocated=0,failAt=0;
static bool failVmm=false,failBacking=false,badDma=false;
static bool resetArmed=true,translated=false,wrongOwner=false,changingVtd=false;
static unsigned vtdReads=0;
struct FakeUser {bool readable=true,writable=true,writeOk=true;unsigned reads=0,failRead=0;
    uint64_t now=0;unsigned sleeps=0,completeAt=0;bool interrupt=false;BdwGpuBuffer* waiting=nullptr;
    BdwExecQueue* queue=nullptr;uint64_t request=0;bool rejectSubmission=false;
    BdwGpuSync* transferSync=nullptr;BdwFence* transferFence=nullptr;
    BdwSubmissionWorker* handoffWorker=nullptr;BdwHandoffResources* handoff=nullptr;BdwGpuBuffer* handoffBuffer=nullptr;
    HandoffTicket handoffTicket{};uint64_t handoffOwner=0,handoffToken=0;unsigned handoffCalls=0;
    BdwHandoffSession* session=nullptr;};
static bool ReadUser(void* c,void* dst,uint64_t src,uint64_t n){auto* u=static_cast<FakeUser*>(c);++u->reads;if(!u->readable || !src || (u->failRead && u->reads==u->failRead))return false;std::memcpy(dst,reinterpret_cast<void*>(src),n);return true;}
static bool WritableUser(void* c,uint64_t dst,uint64_t){return static_cast<FakeUser*>(c)->writable && dst;}
static bool WriteUser(void* c,uint64_t dst,const void* src,uint64_t n){auto* u=static_cast<FakeUser*>(c);if(!u->writeOk || !dst)return false;std::memcpy(reinterpret_cast<void*>(dst),src,n);return true;}
static uint64_t UserNow(void* c){return static_cast<FakeUser*>(c)->now;}
static bool UserSleep(void* c,uint64_t n){auto* u=static_cast<FakeUser*>(c);u->now+=n;++u->sleeps;
    if(u->waiting && u->sleeps==u->completeAt)assert(BdwGpuBufferEndGpuUse(u->waiting));
    if(u->transferSync && u->sleeps==u->completeAt)assert(BdwIntelSyncReplaceAdmitted(u->transferSync,u->transferFence));return !u->interrupt;}
static int64_t UserSubmit(void* c,BdwExecSnapshot* snapshot){auto* u=static_cast<FakeUser*>(c);
    return u->queue && !u->rejectSubmission && u->queue->Enqueue(9,snapshot,u->request)?0:-16;}
struct FakeWorker {
    void (*entry)(void*)=nullptr;void* argument=nullptr;uint32_t cpu=~uint32_t{0};
    bool launchOk=true,safelyStopped=true,success=true;unsigned executions=0;
    static bool Launch(void* c,void (*entry)(void*),void* arg,uint32_t cpu){auto& f=*static_cast<FakeWorker*>(c);
        f.entry=entry;f.argument=arg;f.cpu=cpu;return f.launchOk;}
    static void Sleep(void*){}
    static BdwSubmissionOutcome Execute(void* c,BdwExecSnapshot*){auto& f=*static_cast<FakeWorker*>(c);++f.executions;return {f.success,f.safelyStopped};}
    static void Recover(void*){assert(false);}
    BdwSubmissionWorker::Hooks Hooks(){return {this,Launch,Sleep,Execute,Recover};}
};
static bool UserHandoffSubmit(void* context,BdwExecSnapshot* snapshot,int64_t* result){
    auto* u=static_cast<FakeUser*>(context);
    if(!u->handoffWorker || !u->handoff || !u->handoffBuffer)return false;
    if(!BdwExecSnapshotContainsBuffer(snapshot,u->handoffBuffer))return false;
    auto* fence=BdwExecSnapshotAcquireWriteSignal(snapshot,u->handoffBuffer);
    if(!fence){++u->handoffCalls;*result=-22;return true;}
    ++u->handoffCalls;*result=u->handoffWorker->SubmitHandoff(*u->handoff,u->handoffOwner,u->handoffTicket,snapshot,fence,u->handoffToken);
    BdwFenceUnref(fence);return true;
}
static bool UserSessionSubmit(void* context,BdwExecSnapshot* snapshot,int64_t* result){
    auto* u=static_cast<FakeUser*>(context);++u->handoffCalls;
    return u->session->Submit(u->handoffOwner,*u->handoffWorker,snapshot,*result);
}
static uint64_t ioctlCommand(uint32_t nr,uint32_t size){return 0xc0000000u|(uint64_t(size)<<16)|('d'<<8)|nr;}
struct RenderAllocator {
    unsigned allocated=0,freed=0;bool publishOk=true;
    bool alloc(BdwOwnedPage& page){void* p=nullptr;if(posix_memalign(&p,4096,4096))return false;
        page={0x40000000ull+uint64_t(allocated++)*4096,static_cast<uint8_t*>(p)};return true;}
    void free(BdwOwnedPage page){std::free(page.cpu);++freed;}
    bool publish(BdwOwnedPage*,unsigned n){return n==37 && publishOk;}
};
struct TableAllocator {
    unsigned allocated=0,freed=0,failAt=0;bool publishOk=true;uint32_t dmaStatus=0;
    bool alloc(BdwOwnedPage& page){if(failAt && allocated+1==failAt)return false;void* p=nullptr;
        if(posix_memalign(&p,4096,4096))return false;page={0x60000000ull+uint64_t(allocated++)*4096,static_cast<uint8_t*>(p)};return true;}
    void free(BdwOwnedPage p){std::free(p.cpu);++freed;}
    uint32_t inspectDma(const BdwOwnedPage*,unsigned count){return count?dmaStatus:1;}
    bool publish(BdwOwnedPage*,unsigned count){return count && publishOk;}
};
struct RenderBackend {
    BdwOwnedPage* pages=nullptr;uint64_t ptes[29]{};
    bool exclusiveHandoff(){return true;} bool renderStateReady(){return true;}
    bool admitPages(BdwOwnedPage* p,unsigned n){pages=p;return n==37;}
    bool admitExtraTables(BdwOwnedPage*,unsigned n){return n>=4 && n<=BdwPpgttMaxTables+4;}bool publishExtraTables(BdwOwnedPage*,unsigned n){return n>=4 && n<=BdwPpgttMaxTables+4;}
    bool gpuPatLease(){return true;} bool preparePrivatePat(uint64_t){return true;}
    bool readPrivatePat(uint32_t& lo,uint32_t& hi){lo=7;hi=11;return true;}
    bool publish(BdwOwnedPage* p,unsigned n){return p==pages && n==37;}
    bool validateLease(const BdwGgttLease& l){return l.token==42 && l.count==29;}
    bool validateTakeover(const BdwGgttLease& l,uint64_t scratch){return validateLease(l) && scratch==0x800000;}
    bool quiescent(){return true;}
    bool read(uint32_t i,uint64_t& v){if(i<65536 || i>=65565)return false;v=ptes[i-65536];return true;}
    bool write(uint32_t i,uint64_t v){if(i<65536 || i>=65565)return false;ptes[i-65536]=v;return true;}
    bool invalidate(){return true;}
    bool initializeExeclists(uint64_t,const BdwOwnedPage&){return true;}
    bool prepareSubmission(uint64_t){return true;} bool submitDword(uint32_t){return true;}
    bool waitCompletion(uint32_t nonce){std::memcpy(pages[25].cpu,&nonce,sizeof(nonce));return true;}
    bool cpuVisible(BdwOwnedPage* p,unsigned n){return p==pages && n==37;}
    bool csbReadTail(BdwOwnedPage&,uint32_t& tail){tail=1;return true;}
    bool csbReadEntry(BdwOwnedPage&,unsigned slot,uint64_t& event){event=slot?((uint64_t{1}<<32)|0x18):1;return true;}
    bool csbAcknowledge(unsigned){return true;}
};
static uint32_t renderStaging[20*1024];
alignas(4096) static uint8_t pageTables[8][4096];
namespace brook {
static bool failHeapOnce=false;
extern "C" void* kmalloc(uint64_t n){if(failHeapOnce){failHeapOnce=false;return nullptr;}return std::malloc(n);}
extern "C" void kfree(void* p){std::free(p);}
VirtualAddress VmmAllocPagesAccounted(uint64_t n,uint64_t flags,MemTag tag,uint16_t pid,PmmOwner) {
    return VmmAllocPages(n,flags,tag,pid);
}
VirtualAddress VmmAllocPages(uint64_t n,uint64_t,MemTag,uint16_t){
    if(failVmm || (failAt && allocated+1==failAt))return VirtualAddress{};
    assert(allocated<MaxAllocations && n<=256);auto& a=allocations[allocated];
    if(sharedBacking){
        if(sharedBackingFd<0){sharedBackingFd=memfd_create("bdw-exec-limit",0);assert(sharedBackingFd>=0 && !ftruncate(sharedBackingFd,256*4096));}
        a.ptr=mmap(nullptr,n*4096,PROT_READ|PROT_WRITE,MAP_SHARED,sharedBackingFd,0);assert(a.ptr!=MAP_FAILED);
    } else assert(!posix_memalign(&a.ptr,4096,n*4096));
    a.pages=n;a.dma=0x100000+uint64_t(allocated)*0x200000;
    ++allocated;if(!sharedBacking)std::memset(a.ptr,0xaa,n*4096);return VirtualAddress(reinterpret_cast<uint64_t>(a.ptr));
}
void PmmReassignOwner(PhysicalAddress,PmmOwner,PmmOwner) {}
void VmmFreePages(VirtualAddress address,uint64_t n){
    for(unsigned i=0;i<allocated;++i)if(address.raw()==reinterpret_cast<uint64_t>(allocations[i].ptr)){
        assert(n==allocations[i].pages);if(sharedBacking)munmap(allocations[i].ptr,n*4096);else std::free(allocations[i].ptr);
        allocations[i].ptr=nullptr;++frees;return;}
    assert(false);
}
PhysicalAddress VmmVirtToPhys(PageTable,VirtualAddress address){
    for(unsigned k=0;k<allocated;++k){const unsigned i=(lastAllocationHit+k)%allocated;
        const auto& a=allocations[i];const uint64_t base=reinterpret_cast<uint64_t>(a.ptr);
        if(a.ptr && address.raw()>=base && address.raw()-base<a.pages*4096){const uint64_t offset=address.raw()-base;lastAllocationHit=i;
            return PhysicalAddress(badDma && offset==4096 ? (uint64_t{16}<<30) : a.dma+offset);}}
    return PhysicalAddress{};
}
MappingBacking* MappingBackingCreate(void* object,void (*release)(void*)){
    if(failBacking)return nullptr;
    return new MappingBacking{1,object,release};
}
// The real mapping backing has atomic references. The host submission worker
// and clients retain/release concurrently, so the mock must keep that contract.
void MappingBackingRef(MappingBacking* backing){
    assert(backing);
    const auto before=__atomic_fetch_add(&backing->references,1,__ATOMIC_ACQ_REL);
    assert(before);
}
void MappingBackingUnref(MappingBacking* backing){
    assert(backing);
    const auto before=__atomic_fetch_sub(&backing->references,1,__ATOMIC_ACQ_REL);
    assert(before);
    if(before==1){backing->release(backing->object);delete backing;}
}
void KMutexInit(KMutex* m){*m={};}
void KMutexLock(KMutex* m){uint32_t expected=0;while(!__atomic_compare_exchange_n(&m->locked,&expected,1,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)){expected=0;std::this_thread::yield();}}
void KMutexUnlock(KMutex* m){assert(__atomic_load_n(&m->locked,__ATOMIC_RELAXED));__atomic_store_n(&m->locked,0,__ATOMIC_RELEASE);}
bool PanicRecoveryResetArmed(){return resetArmed;}
uint32_t SmpCurrentCpuIndex(){return 0;}
MemTag PmmGetTag(PhysicalAddress){return wrongOwner?MemTag::User:MemTag::Device;}
uint16_t PmmGetPid(PhysicalAddress){return KernelPid;}
const DellGpuVtdObservation& DellGpuVtdObserveRead(){
    static DellGpuVtdObservation o{};o.sampled=o.topology=o.inventory=o.bootMap=true;return o;
}
bool VmmDellGpuVtdCriticalRead(DellGpuVtdStatus& s){++vtdReads;s={0x10,translated?0x80000000u:0u,32,
    changingVtd && !(vtdReads&1)?2u:0u,true};return true;}
}
// Retain one owner across concurrent client/worker reference traffic. The
// backing must stay live until that final owner releases it exactly once.
static void TestConcurrentBackingReferences(){
    std::atomic<unsigned> releases{0};
    auto* backing=MappingBackingCreate(&releases,[](void* object){
        static_cast<std::atomic<unsigned>*>(object)->fetch_add(1,std::memory_order_relaxed);
    });
    assert(backing);
    std::atomic<bool> start{false};
    constexpr unsigned Threads=4,Iterations=2000;
    std::thread clients[Threads];
    for(auto& client:clients)client=std::thread([&]{
        while(!start.load(std::memory_order_acquire))std::this_thread::yield();
        for(unsigned i=0;i<Iterations;++i){
            MappingBackingRef(backing);
            MappingBackingUnref(backing);
        }
    });
    start.store(true,std::memory_order_release);
    for(auto& client:clients)client.join();
    assert(__atomic_load_n(&backing->references,__ATOMIC_ACQUIRE)==1);
    assert(releases.load(std::memory_order_relaxed)==0);
    MappingBackingUnref(backing);
    assert(releases.load(std::memory_order_relaxed)==1);
}
int main(){
    TestConcurrentBackingReferences();
    {
        BdwTimingObjectHints hints{};
        BdwTimingCountObjectHints(hints,0,3);
        BdwTimingCountObjectHints(hints,4,5);
        BdwTimingCountObjectHints(hints,64,7);
        BdwTimingCountObjectHints(hints,4|64,11);
        assert(hints.explicitWritePages==16 && hints.asyncPages==18);
        struct FakeBuffer {uint32_t pages;};
        FakeBuffer a{3},b{7},sameSizeDifferentObject{3};
        FakeBuffer* buffers[]={&a,&b,&a,&sameSizeDifferentObject,&b};
        uint64_t unique=0,repeated=0;
        BdwTimingCountBufferPages(buffers,5,[](FakeBuffer* item){return item->pages;},unique,repeated);
        assert(unique==13 && repeated==10);
        BdwTimingCountBufferPages(buffers,0,[](FakeBuffer* item){return item->pages;},unique,repeated);
        assert(unique==0 && repeated==0);
        BdwTimingSnapshot t{};t.owner=42;
        BdwTimingAccumulate(t,43,BdwTimingQueue,50,2);
        BdwTimingAccumulate(t,42,BdwTimingQueue,10,2);
        BdwTimingAccumulate(t,42,BdwTimingQueue,20,3);
        BdwTimingAccumulate(t,42,BdwTimingDevice,7,1);
        BdwTimingAccumulate(t,42,BdwTimingAdmissionWait,11,0);
        BdwTimingAccumulate(t,42,BdwTimingSnapshotBuild,17,0);
        BdwTimingAccumulate(t,42,BdwTimingStageCount,99,9);
        assert(t.stages[BdwTimingQueue].count==2 && t.stages[BdwTimingQueue].totalUs==30);
        assert(t.stages[BdwTimingQueue].maxUs==20 && t.stages[BdwTimingQueue].totalPages==5);
        assert(t.stages[BdwTimingDevice].count==1 && !t.saturated);
        assert(t.stages[BdwTimingAdmissionWait].totalUs==11 && t.stages[BdwTimingSnapshotBuild].totalUs==17);
        t.stages[BdwTimingQueue].totalUs=~uint64_t{0};
        BdwTimingAccumulate(t,42,BdwTimingQueue,1,0);
        assert(t.saturated && t.stages[BdwTimingQueue].count==2);
    }
    {
        SyncFileData completed{1,123,16};SyncFileInfo info{};SyncFenceInfo detail{};
        assert(SyncFileReady(completed,1)==1);SyncFileDescribe(completed,info,detail);
        assert(info.status==1 && detail.status==1 && detail.timestampNs==123);
        auto* fence=BdwFenceCreate();assert(fence);
        SyncFileData file{1,0,17,fence};
        assert(!SyncFileReady(file,1));SyncFileDescribe(file,info,detail);
        assert(info.status==0 && detail.status==0 && info.numFences==1 && !detail.timestampNs);
        assert(BdwFenceComplete(fence,true,321) && SyncFileReady(file,1)==1 && !SyncFileReady(file,4));
        SyncFileDescribe(file,info,detail);assert(info.status==1 && detail.status==1 && detail.timestampNs==321);
        BdwFenceUnref(fence);
        fence=BdwFenceCreate();assert(fence && BdwFenceComplete(fence,false));file.fence=fence;
        assert(SyncFileReady(file,1)==1);SyncFileDescribe(file,info,detail);
        assert(info.status==-5 && detail.status==-5);BdwFenceUnref(fence);
    }
    {
        auto* a=BdwFenceCreate();
        auto* b=BdwFenceCreate();
        auto* joined=BdwFenceCreate(true,a,0,b);
        assert(a && b && joined);
        uint64_t timestamp=1;
        assert(BdwFenceComplete(a,true,700));
        assert(BdwFenceState(joined,&timestamp)==0 && timestamp==0);
        assert(BdwFenceComplete(b,true,550));
        assert(BdwFenceState(joined,&timestamp)==1 && timestamp==700);
        assert(BdwFenceState(joined,&timestamp)==1 && timestamp==700);
        BdwFenceUnref(joined);BdwFenceUnref(b);BdwFenceUnref(a);
    }
    {   // M5.0: the GPU-neutral sync layer (gpu_sync.h) a second backend uses
        static GpuSyncTable<4> table;table.Init();
        const uint32_t a=table.Create(false),b=table.Create(true);
        assert(a==1 && b==2 && table.Create(false)==3 && table.Create(false)==4 && !table.Create(false));   // full
        GpuSync* sa=table.Get(a);GpuSync* sb=table.Get(b);assert(sa && sb && !table.Get(9));
        GpuFence* signaled=GpuSyncAcquire(sb);assert(signaled && GpuFenceState(signaled)==1);GpuFenceUnref(signaled);
        GpuFence* work=GpuFenceCreate();assert(work && GpuSyncReplace(sa,work));
        GpuFence* seen=GpuSyncAcquire(sa);assert(seen==work && GpuFenceState(seen)==0);
        SyncFileData nv{1,0,77,seen,SyncFileDriver::Nouveau};SyncFileInfo info{};SyncFenceInfo detail{};
        SyncFileDescribe(nv,info,detail);assert(!strcmp(info.name,"brook-nouveau") && !strcmp(detail.objectName,"nouveau-fence") && info.status==0);
        assert(GpuFenceComplete(work,true) && GpuFenceState(seen)==1 && SyncFileReady(nv,1)==1);
        SyncFileData intel{1,0,78,seen};SyncFileDescribe(intel,info,detail);assert(!strcmp(info.name,"brook-intel") && !strcmp(detail.objectName,"intel-fence"));
        const uint32_t imported=[&]{assert(table.Destroy(4));return table.Import(sa);}();
        assert(imported==5 && table.Destroy(a) && !table.Destroy(a));
        GpuSync* again=table.Get(imported);assert(again==sa);GpuSyncUnref(again);
        GpuFenceUnref(seen);GpuFenceUnref(work);GpuSyncUnref(sa);GpuSyncUnref(sb);table.CloseAll();assert(!table.Get(imported));
    }
    {
        auto* file=BdwGpuFileCreate();assert(file);const auto id=BdwGpuFileCreateSync(file,false);assert(id);
        auto* sync=BdwGpuFileGetSync(file,id);auto* old=BdwFenceCreate();auto* newer=BdwFenceCreate();
        assert(sync && old && newer && BdwIntelSyncReplaceAdmitted(sync,old));
        auto* exported=BdwGpuSyncAcquire(sync);assert(exported==old);
        SyncFileData snapshot{1,0,18,exported};
        assert(BdwIntelSyncReplaceAdmitted(sync,newer) && BdwFenceComplete(newer,true));
        assert(!SyncFileReady(snapshot,1));
        assert(BdwGpuFileDestroySync(file,id));BdwGpuSyncUnref(sync);BdwGpuFileUnref(file);
        assert(!SyncFileReady(snapshot,1) && BdwFenceComplete(old,true) && SyncFileReady(snapshot,1)==1);
        BdwFenceUnref(exported);BdwFenceUnref(old);BdwFenceUnref(newer);
    }
    {
        BdwBootstrapGate gate;std::atomic<unsigned> owners{0};std::thread contenders[8];
        for(auto& contender:contenders)contender=std::thread([&]{if(gate.TryStart())++owners;});
        for(auto& contender:contenders)contender.join();
        assert(owners==1 && gate.State()==1 && !gate.TryStart());
        gate.Finish(false);assert(gate.State()==3 && !gate.TryStart());
        BdwBootstrapGate ready;assert(ready.TryStart());ready.Finish(true);
        assert(ready.State()==2 && !ready.TryStart());
    }
    {
        auto* file=BdwGpuFileCreate();auto* other=BdwGpuFileCreate();assert(file && other);
        FakeUser fake;BdwI915UserAccess user{&fake,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        struct Sync {uint32_t handle,flags;} a{},b{0,1};
        struct Array {uint64_t handles;uint32_t count,pad;};
        struct Wait {uint64_t handles;int64_t timeout;uint32_t count,flags,first,pad;uint64_t deadline;};
        const auto create=ioctlCommand(0xbf,sizeof(a)),destroy=ioctlCommand(0xc0,sizeof(a));
        const auto signal=ioctlCommand(0xc5,sizeof(Array)),reset=ioctlCommand(0xc4,sizeof(Array));
        const auto waitCmd=ioctlCommand(0xc3,sizeof(Wait));
        fake.writeOk=false;for(unsigned i=0;i<260;++i)assert(BdwIntelRenderIoctl(file,create,reinterpret_cast<uint64_t>(&a),user)==-14);
        fake.writeOk=true;assert(!BdwIntelRenderIoctl(file,create,reinterpret_cast<uint64_t>(&a),user) && a.handle);
        assert(!BdwIntelRenderIoctl(file,create,reinterpret_cast<uint64_t>(&b),user) && b.handle && a.handle!=b.handle);
        assert(!BdwGpuFileGetSync(other,a.handle));
        uint32_t handles[]={a.handle,b.handle};Array list{reinterpret_cast<uint64_t>(handles),2,0};
        Wait w{reinterpret_cast<uint64_t>(handles),0,2,0,99,0,0};
        Wait empty{0,0,0,0,77,0,0};
        assert(!BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&empty),user) && empty.first==77);
        empty.flags=4;assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&empty),user)==-22);
        w.flags=4;assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user)==-22);w.flags=0;
        assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user)==-22);
        w.flags=2;assert(!BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user) && w.first==1);
        w.flags=3;w.timeout=1000000;assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user)==-62);
        assert(!BdwIntelRenderIoctl(file,signal,reinterpret_cast<uint64_t>(&list),user));
        w.flags=1;w.timeout=0;assert(!BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user));
        assert(!BdwIntelRenderIoctl(file,reset,reinterpret_cast<uint64_t>(&list),user));
        w.flags=2;assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user)==-62);
        const auto invalid=handles[1];handles[1]=999999;
        assert(BdwIntelRenderIoctl(file,signal,reinterpret_cast<uint64_t>(&list),user)==-2);handles[1]=invalid;
        w.flags=2;assert(BdwIntelRenderIoctl(file,waitCmd,reinterpret_cast<uint64_t>(&w),user)==-62);
        a.flags=0;b.flags=0;assert(!BdwIntelRenderIoctl(file,destroy,reinterpret_cast<uint64_t>(&a),user));
        assert(!BdwIntelRenderIoctl(file,destroy,reinterpret_cast<uint64_t>(&b),user));
        BdwGpuFileUnref(file);BdwGpuFileUnref(other);
    }
    {
        auto* file=BdwGpuFileCreate();auto* other=BdwGpuFileCreate();assert(file && other);
        FakeUser fake;BdwI915UserAccess user{&fake,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        struct CreateContext {uint32_t id,flags;} create{};
        struct Param {uint32_t id,size;uint64_t param,value;} param{};
        const auto createCmd=ioctlCommand(0x6d,sizeof(create)),destroyCmd=ioctlCommand(0x6e,sizeof(create));
        const auto getCmd=ioctlCommand(0x74,sizeof(param)),setCmd=ioctlCommand(0x75,sizeof(param));
        param.param=3;assert(!BdwIntelRenderIoctl(file,getCmd,reinterpret_cast<uint64_t>(&param),user) && param.value==(uint64_t{1}<<48));
        fake.writeOk=false;
        for(unsigned i=0;i<70;++i)assert(BdwIntelRenderIoctl(file,createCmd,reinterpret_cast<uint64_t>(&create),user)==-14);
        fake.writeOk=true;assert(!BdwIntelRenderIoctl(file,createCmd,reinterpret_cast<uint64_t>(&create),user) && create.id);
        param={create.id,0,8,0};assert(!BdwIntelRenderIoctl(file,setCmd,reinterpret_cast<uint64_t>(&param),user));
        param.value=1;assert(BdwIntelRenderIoctl(file,setCmd,reinterpret_cast<uint64_t>(&param),user)==-22);
        assert(!BdwIntelRenderIoctl(file,getCmd,reinterpret_cast<uint64_t>(&param),user) && !param.value);
        assert(BdwIntelRenderIoctl(other,getCmd,reinterpret_cast<uint64_t>(&param),user)==-2);
        create.flags=1;assert(BdwIntelRenderIoctl(file,destroyCmd,reinterpret_cast<uint64_t>(&create),user)==-22);
        create.flags=0;assert(!BdwIntelRenderIoctl(file,destroyCmd,reinterpret_cast<uint64_t>(&create),user));
        assert(BdwIntelRenderIoctl(file,destroyCmd,reinterpret_cast<uint64_t>(&create),user)==-2);
        struct CreateContextExt {uint32_t id,flags;uint64_t extensions;} ext{};
        const auto extCmd=ioctlCommand(0x6d,sizeof(ext));ext.extensions=1;
        assert(BdwIntelRenderIoctl(file,extCmd,reinterpret_cast<uint64_t>(&ext),user)==-22);
        ext.extensions=0;assert(!BdwIntelRenderIoctl(file,extCmd,reinterpret_cast<uint64_t>(&ext),user) && ext.id);
        create.id=ext.id;assert(!BdwIntelRenderIoctl(file,destroyCmd,reinterpret_cast<uint64_t>(&create),user));
        BdwGpuFileUnref(file);BdwGpuFileUnref(other);
    }
    {
        auto* file=BdwGpuFileCreate();auto* other=BdwGpuFileCreate();assert(file && other);
        const auto first=BdwGpuFileCreateContext(file),second=BdwGpuFileCreateContext(file);
        assert(first && second && first!=second && !BdwGpuFileGetContext(other,first));
        auto* defaultA=BdwGpuFileGetDefaultContext(file);auto* defaultAgain=BdwGpuFileGetDefaultContext(file);
        auto* defaultOther=BdwGpuFileGetDefaultContext(other);
        assert(defaultA && defaultA==defaultAgain && defaultOther && defaultOther!=defaultA);
        BdwGpuContextUnref(defaultA);BdwGpuContextUnref(defaultAgain);BdwGpuContextUnref(defaultOther);
        auto* a=BdwGpuFileGetContext(file,first);auto* b=BdwGpuFileGetContext(file,second);assert(a && b);
        static uint32_t saved[20*1024],next[20*1024];bool present=true;
        assert(BdwGpuContextBegin(a,saved,present) && !present);
        assert(!BdwGpuContextBegin(a,next,present));
        next[0]=0x12345678;next[20*1024-1]=0xabcdef01;
        assert(BdwGpuContextFinish(a,&next,true));
        assert(BdwGpuContextBegin(b,saved,present) && !present && BdwGpuContextFinish(b,nullptr,true));
        assert(BdwGpuFileDestroyContext(file,first) && !BdwGpuFileGetContext(file,first));
        BdwGpuFileUnref(file); // retained context outlives its handle and file
        assert(BdwGpuContextBegin(a,saved,present) && present && saved[0]==next[0] && saved[20*1024-1]==next[20*1024-1]);
        assert(!BdwGpuContextFinish(a,nullptr,false));
        assert(BdwGpuContextLoss(a)==1);BdwGpuContextMarkLost(a,true);assert(BdwGpuContextLoss(a)==3);
        assert(!BdwGpuContextBegin(a,saved,present));
        BdwGpuContextUnref(a);BdwGpuContextUnref(b);BdwGpuFileUnref(other);
    }
    assert(!BdwGpuBufferCreate(0) && !BdwGpuBufferCreate((uint64_t{65536}<<12)+1));
    failVmm=true;assert(!BdwGpuBufferCreate(1));failVmm=false;
    badDma=true;assert(!BdwGpuBufferCreate(8192) && frees==1);badDma=false;
    failBacking=true;assert(!BdwGpuBufferCreate(4096) && frees==2);failBacking=false;
    allocated=0;auto* b=BdwGpuBufferCreate(4097);assert(b && BdwGpuBufferBytes(b)==8192);
    assert(!BdwGpuBufferSyncCpuCachePages(nullptr,1));
    assert(!BdwGpuBufferSyncCpuCachePages(b,0) && !BdwGpuBufferSyncCpuCachePages(b,3));
    assert(BdwGpuBufferSyncCpuCachePages(b,1));
    {
        BdwBufferOwnerUsage owners[4]{};
        uint64_t live[8]{};
        BdwGpuBufferRecordCreator(b, 2, 90);
        live[2] = 90;
        auto usage = BdwGpuBufferMemorySnapshot(owners, 4, live, 8);
        assert(usage.buffers == 1 && usage.bytes == 8192 && usage.unusedBuffers == 1);
        assert(usage.exitedBuffers == 0);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::Prime, true);
        assert(BdwGpuBufferMemorySnapshot(nullptr, 0, live, 8).unusedBuffers == 0);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::Mapping, true);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::ImportedGem, true);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::Prime, false);
        live[2] = 91; // PID reuse must not make the original creator appear live.
        usage = BdwGpuBufferMemorySnapshot(nullptr, 0, live, 8);
        assert(usage.mappedBytes == 8192 && usage.importedBytes == 8192 &&
               usage.exitedBytes == 8192 && usage.unusedBuffers == 0);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::Mapping, false);
        BdwGpuBufferTrackUserRef(b, BdwBufferUserRef::ImportedGem, false);
        usage = BdwGpuBufferMemorySnapshot(nullptr, 0, live, 8);
        assert(usage.unusedBytes == 8192 && !usage.mappedBuffers && !usage.importedBuffers);
    }
    const uint64_t firstIdentity=BdwGpuBufferIdentity(b);assert(firstIdentity && !BdwGpuBufferIdentity(nullptr));
    assert(!BdwGpuBufferReserveHandoff(b,0));
    assert(BdwGpuBufferBeginGpuUse(b) && !BdwGpuBufferReserveHandoff(b,101) && BdwGpuBufferEndGpuUse(b));
    assert(BdwGpuBufferReserveHandoff(b,101));
    assert(!BdwGpuBufferReserveHandoff(b,102) && !BdwGpuBufferBeginGpuUse(b) && !BdwGpuBufferBeginCpuTransition(b));
    std::atomic<unsigned> admittedDuringLease{0};
    auto contender=[&](){for(unsigned i=0;i<10000;++i)if(BdwGpuBufferBeginGpuUse(b)){
        admittedDuringLease.fetch_add(1,std::memory_order_relaxed);assert(BdwGpuBufferEndGpuUse(b));}};
    std::thread contenderA(contender),contenderB(contender);contenderA.join();contenderB.join();assert(!admittedDuringLease.load());
    assert(!BdwGpuBufferBeginHandoffGpuUse(b,102) && BdwGpuBufferBeginHandoffGpuUse(b,101));
    assert(!BdwGpuBufferBeginHandoffGpuUse(b,101) && !BdwGpuBufferReleaseHandoff(b,101));
    assert(BdwGpuBufferEndGpuUse(b) && !BdwGpuBufferBeginHandoffGpuUse(b,101));
    assert(!BdwGpuBufferReleaseHandoff(b,102) && BdwGpuBufferReleaseHandoff(b,101));
    assert(BdwGpuBufferBeginGpuUse(b) && BdwGpuBufferEndGpuUse(b));
    uint32_t count=0;const auto* pages=BdwGpuBufferPages(b,count);
    assert(count==2 && pages[0]==0x100000 && pages[1]==0x101000);
    auto* bytes=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(b,0));
    for(unsigned i=0;i<8192;++i)assert(!bytes[i]);
    BdwPpgttPage scratch[4],tables[4];
    for(unsigned i=0;i<4;++i){scratch[i]={0x10000000+uint64_t(i)*4096,pageTables[i]};tables[i]={0x20000000+uint64_t(i)*4096,pageTables[i+4]};}
    BdwExecMemoryObject object{0x10000,pages,count,true};BdwPpgttMapping mappings[2]{};
    assert(BdwBuildExecAddressSpace(scratch,tables,4,&object,1,mappings,2));
    assert(mappings[0].dma==pages[0] && mappings[1].dma==pages[1] && mappings[1].writable);
    auto* vma=BdwGpuBufferBacking(b);MappingBackingRef(vma);
    BdwGpuBufferPin pin;assert(pin.Acquire(b) && !pin.Acquire(b));
    BdwGpuBufferUnref(b);MappingBackingUnref(vma);assert(frees==2);
    assert(!pin.Retire(false) && frees==2 && pin.Get());
    assert(pin.Retire(true) && !pin.Get() && frees==3 && !pin.Retire(true));
    {
        const unsigned freesBefore=frees;allocated=0;auto* racing=BdwGpuBufferCreate(4096);assert(racing);
        assert(BdwGpuBufferIdentity(racing) && BdwGpuBufferIdentity(racing)!=firstIdentity);
        std::atomic<bool> start{false},marked{false};std::atomic<unsigned> admittedAfterFailure{0};
        auto submit=[&](){while(!start.load(std::memory_order_acquire)){}
            for(unsigned i=0;i<100000;++i){
                const bool alreadyFailed=marked.load(std::memory_order_acquire);
                if(BdwGpuBufferBeginGpuUse(racing)){
                    if(alreadyFailed)admittedAfterFailure.fetch_add(1,std::memory_order_relaxed);
                    assert(BdwGpuBufferEndGpuUse(racing));
                }
            }};
        std::thread first(submit),second(submit);start.store(true,std::memory_order_release);
        for(unsigned i=0;i<1000;++i)std::this_thread::yield();
        BdwGpuBufferMarkGpuFailed(racing);marked.store(true,std::memory_order_release);
        first.join();second.join();uint32_t uses=0;bool failed=false;
        BdwGpuBufferGpuStatus(racing,uses,failed);
        assert(failed && !uses && !admittedAfterFailure.load() && !BdwGpuBufferBeginGpuUse(racing));
        BdwGpuBufferUnref(racing);assert(frees==freesBefore+1);frees=freesBefore;
    }
    allocated=0;failAt=3;assert(!BdwGpuBufferCreate(513ull*4096) && frees==5);failAt=0;
    allocated=0;b=BdwGpuBufferCreate(513ull*4096);assert(b && allocated==3);
    pages=BdwGpuBufferPages(b,count);assert(count==513 && pages[256]==0x300000 && pages[512]==0x500000);
    for(uint32_t i=0;i<count;++i){auto* page=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(b,i));assert(page && page[0]==0 && page[4095]==0);}
    assert(!BdwGpuBufferPageKernelAddress(b,513));BdwGpuBufferUnref(b);assert(frees==8);
    allocated=0;auto* f=BdwGpuFileCreate();auto* other=BdwGpuFileCreate();assert(f && other);
    uint64_t rounded=0;const uint32_t h=BdwGpuFileCreateBuffer(f,4097,rounded);assert(h==1 && rounded==8192);
    assert(!BdwGpuFileGetBuffer(other,h));const uint64_t token=BdwGpuFileMapToken(f,h);assert(token && token==BdwGpuFileMapToken(f,h));
    uint64_t offset=99;assert(!BdwGpuFileGetMapping(other,token,4096,offset));
    auto* mapped=BdwGpuFileGetMapping(f,token+4096,4096,offset);assert(mapped && offset==4096);
    assert(!BdwGpuFileGetMapping(f,token+4096,8192,offset));
    assert(BdwGpuFileCloseBuffer(f,h) && !BdwGpuFileCloseBuffer(f,h) && !BdwGpuFileGetMapping(f,token,4096,offset));
    // A PRIME-style import remains live independently of the original file,
    // and repeated imports into one file share a single GEM handle.
    const uint32_t imported=BdwGpuFileImportBuffer(other,mapped);assert(imported);
    assert(BdwGpuFileImportBuffer(other,mapped)==imported);
    auto* importedRef=BdwGpuFileGetBuffer(other,imported);assert(importedRef==mapped);
    BdwGpuBufferUnref(importedRef);
    assert(BdwGpuFileCloseBuffer(other,imported) && !BdwGpuFileCloseBuffer(other,imported));
    assert(BdwGpuBufferBytes(mapped)==8192);const uint32_t replacement=BdwGpuFileCreateBuffer(f,4096,rounded);
    assert(replacement==h && BdwGpuFileMapToken(f,replacement)!=token);
    const uint32_t next=BdwGpuFileCreateBuffer(f,8192,rounded);assert(next==2);
    BdwExecObjectInput exec[]={{replacement,0x20000,4096,16},{next,0x10000,4096,16|4}};
    auto* protectedOutput=BdwGpuBufferCreateHandoff(8192);assert(protectedOutput && !BdwGpuBufferAllowsUserMapping(protectedOutput));
    const uint32_t protectedHandle=BdwGpuFileImportBuffer(f,protectedOutput),protectedAlias=BdwGpuFileImportBuffer(other,protectedOutput);
    assert(protectedHandle && protectedAlias && !BdwGpuFileMapToken(f,protectedHandle) && !BdwGpuFileMapToken(other,protectedAlias));
    {BdwHandoffResources handoff{};HandoffTicket ticket{};assert(HandoffAttach(handoff.policy,72));
     assert(BdwGpuBufferAllowsUserMapping(mapped) && !BdwHandoffReserve(handoff,72,1,1,mapped,300,ticket));}
    BdwExecObjectInput protectedExec[]={{replacement,0x20000,4096,16},{protectedHandle,0x10000,4096,16|4}};
    protectedExec[1].flags=16|128;
    assert(!BdwExecSnapshotCreate(f,protectedExec,2,1,8,64));
    auto* protectedCapture=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
    assert(protectedCapture);
    BdwGpuCapture capture{};BdwExecSnapshotCapture(protectedCapture,capture);
    assert(capture.requested==1 && capture.count==0);
    assert(BdwExecSnapshotRelease(protectedCapture,false));
    protectedExec[1].flags=16|4;
    {
        BdwExecObjectInput reversed[]={{next,0x10000,4096,16|4},{replacement,0x20000,4096,16}};
        auto* output=BdwGpuFileGetBuffer(f,next);auto* busy=BdwGpuFileGetBuffer(f,replacement);
        auto* snapshot=BdwExecSnapshotCreate(f,reversed,2,1,8,64);auto* fence=BdwFenceCreate();
        assert(output && busy && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        assert(BdwGpuBufferReserveHandoff(output,200) && BdwExecSnapshotBindHandoff(snapshot,output,fence,200));
        assert(BdwGpuBufferBeginCpuTransition(busy) && !BdwExecSnapshotReserve(snapshot));
        assert(!BdwGpuBufferHandoffMatches(output,200) && !BdwExecSnapshotReserve(snapshot));
        assert(BdwGpuBufferEndCpuTransition(busy) && BdwGpuBufferReleaseHandoff(output,200));
        assert(BdwExecSnapshotRelease(snapshot,false));BdwFenceUnref(fence);BdwGpuBufferUnref(output);BdwGpuBufferUnref(busy);
    }
    // gen 401: a renderer job that failed after a verified engine reset must
    // only mark what it may have written. A client buffer it merely sampled
    // (created by another file and imported) stays usable, and the written
    // buffers' failure is recoverable and clears once their uses are gone.
    {
        uint64_t r=0;const uint32_t clientHandle=BdwGpuFileCreateBuffer(other,4096,r);assert(clientHandle);
        auto* client=BdwGpuFileGetBuffer(other,clientHandle);assert(client);
        const uint32_t sampled=BdwGpuFileImportBuffer(f,client);assert(sampled);
        BdwExecObjectInput mixed[]={{replacement,0x20000,4096,16},{next,0x10000,4096,16|4},{sampled,0x30000,4096,16}};
        auto* own=BdwGpuFileGetBuffer(f,next);auto* batch=BdwGpuFileGetBuffer(f,replacement);assert(batch);
        auto* snapshot=BdwExecSnapshotCreate(f,mixed,3,0,8,64);assert(snapshot && own);
        assert(BdwExecSnapshotReserve(snapshot));
        assert(BdwExecSnapshotScopeFailureToWritten(snapshot) && BdwExecSnapshotMarkFailed(snapshot));
        assert(BdwGpuBufferGpuFailed(own) && BdwGpuBufferGpuFailedRecoverable(own));
        assert(!BdwGpuBufferGpuFailed(client));
        assert(!BdwGpuBufferClearRecoverableFailure(own)); // still in use by the job
        assert(BdwExecSnapshotRetire(snapshot,false) && BdwExecSnapshotSignalFences(snapshot,false));
        assert(BdwExecSnapshotRelease(snapshot,false));
        assert(BdwGpuBufferClearRecoverableFailure(own) && !BdwGpuBufferGpuFailed(own));
        assert(BdwGpuBufferGpuFailedRecoverable(batch) && BdwGpuBufferClearRecoverableFailure(batch)); // own batch too
        assert(!BdwGpuBufferClearRecoverableFailure(own)); // nothing left to clear
        // An unscoped failure marks everything, including the sampled client
        // buffer, unrecoverably (fresh buffers: the fixtures above stay usable).
        {uint64_t r2=0;const uint32_t fb=BdwGpuFileCreateBuffer(f,4096,r2),c2=BdwGpuFileCreateBuffer(other,4096,r2);assert(fb && c2);
         auto* client2=BdwGpuFileGetBuffer(other,c2);const uint32_t s2=BdwGpuFileImportBuffer(f,client2);assert(client2 && s2);
         BdwExecObjectInput plainExec[]={{fb,0x40000,4096,16},{s2,0x50000,4096,16}};
         auto* plain=BdwExecSnapshotCreate(f,plainExec,2,0,8,64);assert(plain && BdwExecSnapshotReserve(plain));
         assert(BdwExecSnapshotMarkFailed(plain));
         assert(BdwGpuBufferGpuFailed(client2) && !BdwGpuBufferGpuFailedRecoverable(client2));
         assert(BdwExecSnapshotRetire(plain,false) && BdwExecSnapshotSignalFences(plain,false) && BdwExecSnapshotRelease(plain,false));
         assert(!BdwGpuBufferClearRecoverableFailure(client2) && BdwGpuBufferGpuFailed(client2));
         BdwGpuBufferUnref(client2);}
        // A later recoverable mark never weakens an unrecoverable failure.
        {auto* x=BdwGpuBufferCreate(4096);assert(x);BdwGpuBufferMarkGpuFailed(x);BdwGpuBufferMarkGpuFailedRecoverable(x);
         assert(BdwGpuBufferGpuFailed(x) && !BdwGpuBufferGpuFailedRecoverable(x) && !BdwGpuBufferClearRecoverableFailure(x));
         BdwGpuBufferUnref(x);}
        // Predicate: handoff outputs, zero-copy images and own buffers only.
        assert(BdwExecSnapshotFailureCovers(true,false,false) && BdwExecSnapshotFailureCovers(false,true,false) &&
               BdwExecSnapshotFailureCovers(false,false,true) && !BdwExecSnapshotFailureCovers(false,false,false));
        BdwGpuBufferUnref(own);BdwGpuBufferUnref(client);
    }
    {
        auto* output=BdwGpuFileGetBuffer(f,next);auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* rival=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* fence=BdwFenceCreate();auto* wrong=BdwFenceCreate();
        assert(output && snapshot && rival && fence && wrong && BdwExecSnapshotAddSignalFence(snapshot,fence));
        assert(BdwGpuBufferReserveHandoff(output,201) && BdwGpuBufferHandoffMatches(output,201));
        assert(!BdwExecSnapshotBindHandoff(snapshot,output,wrong,201));
        assert(!BdwExecSnapshotBindHandoff(snapshot,output,fence,202));
        assert(BdwExecSnapshotBindHandoff(snapshot,output,fence,201));
        assert(!BdwExecSnapshotBindHandoff(snapshot,output,fence,201));
        assert(!BdwExecSnapshotReserve(rival) && BdwExecSnapshotReserve(snapshot));
        assert(!BdwGpuBufferReleaseHandoff(output,201) && !BdwExecSnapshotReserve(rival));
        assert(BdwExecSnapshotRetire(snapshot,false) && BdwExecSnapshotSignalFences(snapshot,true));
        assert(!BdwExecSnapshotReserve(rival) && BdwGpuBufferReleaseHandoff(output,201));
        assert(BdwExecSnapshotReserve(rival) && BdwExecSnapshotRetire(rival,false));
        assert(BdwExecSnapshotRelease(snapshot,false) && BdwExecSnapshotRelease(rival,false));
        BdwFenceUnref(fence);BdwFenceUnref(wrong);BdwGpuBufferUnref(output);
    }
    {
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* readonly=BdwGpuFileGetBuffer(f,replacement);
        auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* fence=BdwFenceCreate();auto* wrong=BdwFenceCreate();
        assert(output && readonly && snapshot && fence && wrong);
        assert(BdwExecSnapshotAddSignalFence(snapshot,fence));
        assert(BdwExecSnapshotWritesWithSignal(snapshot,output,fence));
        assert(!BdwExecSnapshotWritesWithSignal(snapshot,readonly,fence));
        assert(!BdwExecSnapshotWritesWithSignal(snapshot,output,wrong));
        BdwHandoffResources handoff{};HandoffTicket ticket{};auto* backing=BdwGpuBufferBacking(output);
        const uint32_t baseline=backing->references;
        assert(HandoffAttach(handoff.policy,73) && BdwHandoffReserve(handoff,73,4,9,output,302,ticket));
        assert(!BdwGpuBufferBeginGpuUse(output) && !BdwGpuBufferBeginCpuTransition(output));
        assert(backing->references==baseline+1 && !BdwHandoffArm(handoff,73,ticket,snapshot,wrong,301));
        assert(BdwHandoffArm(handoff,73,ticket,snapshot,fence,302) && BdwExecSnapshotReserve(snapshot));
        assert(!BdwHandoffObserve(handoff,ticket));BdwHandoffDetach(handoff,73);
        assert(handoff.policy.slots[ticket.slot].state==HandoffSlotState::Quarantined && backing->references==baseline+1);
        assert(BdwExecSnapshotRetire(snapshot,false) && BdwExecSnapshotSignalFences(snapshot,true));
        assert(BdwHandoffObserve(handoff,ticket)==1 && backing->references==baseline);
        assert(!BdwExecSnapshotWritesWithSignal(snapshot,output,fence));
        assert(BdwExecSnapshotRelease(snapshot,false));BdwFenceUnref(fence);BdwFenceUnref(wrong);
        BdwGpuBufferUnref(output);BdwGpuBufferUnref(readonly);
    }
    {
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* fence=BdwFenceCreate();
        assert(output && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources handoff{};HandoffTicket ticket{};auto* backing=BdwGpuBufferBacking(output);const uint32_t baseline=backing->references;
        assert(HandoffAttach(handoff.policy,74) && BdwHandoffReserve(handoff,74,5,9,output,303,ticket));
        assert(BdwHandoffArm(handoff,74,ticket,snapshot,fence,303) && BdwExecSnapshotReserve(snapshot));
        assert(BdwExecSnapshotRetire(snapshot,false) && BdwExecSnapshotSignalFences(snapshot,true) && BdwHandoffObserve(handoff,ticket)==1);
        assert(BdwHandoffTake(handoff,ticket,5,9));BdwHandoffDetach(handoff,74);
        assert(!BdwGpuBufferBeginGpuUse(output) && !BdwGpuBufferBeginCpuTransition(output));
        assert(backing->references==baseline+1 && BdwHandoffFinish(handoff,ticket) && backing->references==baseline);
        assert(BdwGpuBufferBeginGpuUse(output) && BdwGpuBufferEndGpuUse(output));
        assert(BdwExecSnapshotRelease(snapshot,false));BdwFenceUnref(fence);BdwGpuBufferUnref(output);
    }
    {
        auto* first=BdwGpuBufferCreateHandoff(8192);auto* second=BdwGpuBufferCreateHandoff(8192);
        assert(first && second);uint32_t handles[]={BdwGpuFileImportBuffer(f,first),BdwGpuFileImportBuffer(f,second)};
        assert(handles[0] && handles[1]);BdwGpuBuffer* buffers[]={first,second};
        BdwHandoffResources handoff{};BdwScanoutResources scan{};assert(HandoffAttach(handoff.policy,900));
        auto prepare=[&](unsigned i,uint64_t token){
            BdwExecObjectInput objects[]={{replacement,0x20000,4096,16},{handles[i],0x10000,4096,16|4}};
            auto* snapshot=BdwExecSnapshotCreate(f,objects,2,0,8,64);auto* fence=BdwFenceCreate();HandoffTicket t{};
            assert(snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
            assert(BdwHandoffReserve(handoff,900,1,9,buffers[i],token,t));
            assert(!BdwScanoutAdopt(scan,handoff,t,9)); // not completed or taken
            assert(BdwHandoffArm(handoff,900,t,snapshot,fence,token) && BdwExecSnapshotReserve(snapshot));
            assert(BdwExecSnapshotRetire(snapshot,false) && BdwExecSnapshotSignalFences(snapshot,true));
            assert(BdwHandoffObserve(handoff,t)==1 && BdwHandoffTake(handoff,t,1,9));
            assert(!BdwScanoutAdopt(scan,handoff,t,10));
            assert(BdwScanoutAdopt(scan,handoff,t,9));
            assert(!BdwHandoffFinish(handoff,t) && BdwGpuBufferHandoffCompleted(buffers[i],token));
            assert(BdwExecSnapshotRelease(snapshot,false));BdwFenceUnref(fence);
        };
        struct MappingIo {
            alignas(4096) uint64_t pte[512]{};volatile uint64_t* pages[1]{pte};uint32_t flush=0;
            bool valid=true,idle=true,failInvalidate=false,takeover=false,guard=true;unsigned writes=0,failWrite=0;uint64_t prior[2]{};
            struct Owner {
                MappingIo* io;
                bool readable(){return io->valid;}bool owned(){return io->valid;}bool quiescent(){return io->idle;}
                bool validateLease(const BdwGgttExtentLease& l){return l.reservation.first==65536 && l.reservation.count==2;}
                bool validateTakeover(const BdwGgttExtentLease&,uint64_t scratch){return io->valid && io->takeover && scratch==0x400000;}
                bool auditPtePage(uint32_t index,volatile uint64_t* p){return index==128 && p==io->pte;}
                bool invalidateGpuTranslations(){return !io->failInvalidate;}
            } owner{this};
            BdwGgttExtentMmio<Owner>* accessor=nullptr;
            ~MappingIo(){delete accessor;}
            bool validateLease(const BdwGgttExtentLease& l){
                if(!accessor)accessor=new BdwGgttExtentMmio<Owner>(owner,l,pages,1,&flush,takeover?0x400000:0);
                return accessor && accessor->validateLease(l);
            }
            bool validateTakeover(const BdwGgttExtentLease& l,uint64_t scratch){return accessor && accessor->validateTakeover(l,scratch);}
            bool validateDisplayGuard(const BdwGgttReservation& full,const BdwGgttExtentLease& l){
                return guard && full.first==l.reservation.first && full.count==l.reservation.count+128 &&
                    full.token==l.reservation.token && !(full.first&63);
            }
            bool prepareTakeover(const BdwGgttExtentLease& l,const uint64_t*& before,uint64_t& scratch){
                if(!takeover || !validateLease(l))return false;
                prior[0]=pte[0];prior[1]=pte[1];before=prior;scratch=0x400000;return true;
            }
            bool quiescent(){return idle;}
            bool read(uint32_t i,uint64_t& v){return accessor && accessor->read(i,v);}
            bool write(uint32_t i,uint64_t v){if(!accessor || !accessor->write(i,v))return false;return ++writes!=failWrite;}
            bool invalidate(){return accessor && !failInvalidate && accessor->invalidate();}
        } io;
        static BdwGgttSpace scanSpace;assert(scanSpace.configure(262144));
        BdwScanoutGgttMapping<MappingIo> mapping(scanSpace,io);
        prepare(0,9001);
        assert(!BdwGpuBufferBeginScanoutMapping(first,9999));
        pid_t noGuard=fork();assert(noGuard>=0);
        if(!noGuard){io.guard=false;assert(mapping.Bind(scan,1)==BdwScanoutResult::Rejected && !mapping.Held());
            assert(io.writes==0 && scan.policy.pending==BdwGpuBufferIdentity(first));_exit(0);}
        int noGuardStatus=0;assert(waitpid(noGuard,&noGuardStatus,0)==noGuard && WIFEXITED(noGuardStatus) && WEXITSTATUS(noGuardStatus)==0);
        pid_t takeoverChild=fork();assert(takeoverChild>=0);
        if(!takeoverChild){
            io.takeover=true;io.pte[0]=0xdead0001;io.pte[1]=0xbeef0000;
            assert(mapping.BindTakenOver(scan,1)==BdwScanoutResult::Completed && mapping.Held());
            assert(BdwScanoutCancelUnissued(scan)==BdwScanoutResult::Retained);
            assert(mapping.Retire(scan)==BdwScanoutResult::Completed && !mapping.Held());
            assert(!io.pte[0] && !io.pte[1] && BdwScanoutCollectRetired(scan));_exit(0);
        }
        int takeoverStatus=0;assert(waitpid(takeoverChild,&takeoverStatus,0)==takeoverChild && WIFEXITED(takeoverStatus) && WEXITSTATUS(takeoverStatus)==0);
        pid_t takeoverFailure=fork();assert(takeoverFailure>=0);
        if(!takeoverFailure){
            io.takeover=true;io.pte[0]=0xdead0001;io.pte[1]=0xbeef0000;io.failWrite=2;io.failInvalidate=true;
            assert(mapping.BindTakenOver(scan,1)==BdwScanoutResult::Retained && mapping.Held());
            assert(scanSpace.owns(mapping.Reservation()) && !BdwGpuBufferReleaseHandoff(first,9001));
            assert(BdwScanoutCancelUnissued(scan)==BdwScanoutResult::Retained);
            assert(mapping.Retire(scan)==BdwScanoutResult::Retained && mapping.Held());_exit(0);
        }
        int takeoverFailureStatus=0;assert(waitpid(takeoverFailure,&takeoverFailureStatus,0)==takeoverFailure && WIFEXITED(takeoverFailureStatus) && WEXITSTATUS(takeoverFailureStatus)==0);
        pid_t mappingChild=fork();assert(mappingChild>=0);
        if(!mappingChild){
            io.failWrite=2;io.failInvalidate=true;
            assert(mapping.Bind(scan,1)==BdwScanoutResult::Retained && mapping.Held());
            assert(scanSpace.owns(mapping.Reservation()) && !BdwGpuBufferReleaseHandoff(first,9001));
            assert(BdwScanoutCancelUnissued(scan)==BdwScanoutResult::Retained);
            assert(mapping.Retire(scan)==BdwScanoutResult::Retained && mapping.Held());_exit(0);
        }
        int mappingStatus=0;assert(waitpid(mappingChild,&mappingStatus,0)==mappingChild && WIFEXITED(mappingStatus) && WEXITSTATUS(mappingStatus)==0);
        assert(mapping.Bind(scan,1)==BdwScanoutResult::Completed && mapping.Held());
        assert(mapping.Reservation().count==130 && !(mapping.Reservation().first&63));
        BdwGgttReservation neighbor{};assert(scanSpace.reserve(1,neighbor));
        assert(neighbor.first>=mapping.Reservation().first+mapping.Reservation().count && scanSpace.release(neighbor));
        uint32_t pageCount=0;const auto* pages=BdwGpuBufferPages(first,pageCount);
        assert(pageCount==2 && io.pte[0]==(pages[0]|1) && io.pte[1]==(pages[1]|1));
        assert(mapping.Retire(scan)==BdwScanoutResult::Rejected && ScanoutIssue(scan.policy));
        assert(BdwScanoutComplete(scan,9,BdwGpuBufferIdentity(first))==BdwScanoutResult::Completed);
        BdwHandoffDetach(handoff,900);assert(BdwGpuFileCloseBuffer(f,handles[0]));
        assert(BdwGpuBufferBacking(first)->references>=2 && !BdwGpuBufferBeginGpuUse(first));
        assert(HandoffAttach(handoff.policy,900));prepare(1,9002);assert(ScanoutIssue(scan.policy));
        assert(BdwScanoutComplete(scan,9,123)==BdwScanoutResult::Rejected);
        assert(!BdwGpuBufferBeginGpuUse(first) && !BdwGpuBufferBeginGpuUse(second));
        // Failure during retirement must leave the old reference quarantined;
        // isolate the deliberately unrecoverable sticky GPU failure.
        pid_t child=fork();assert(child>=0);
        if(!child){
            BdwGpuBufferMarkGpuFailed(first);
            assert(BdwScanoutComplete(scan,9,BdwGpuBufferIdentity(second))==BdwScanoutResult::Retained);
            assert(scan.policy.active==BdwGpuBufferIdentity(second) && !BdwScanoutCollectRetired(scan));
            assert(BdwGpuBufferBacking(first)->references>=2 && !BdwGpuBufferBeginGpuUse(first));
            assert(BdwScanoutQuiesced(scan)==BdwScanoutResult::Retained);
            assert(BdwGpuBufferBacking(first)->references>=2);_exit(0);
        }
        int childStatus=0;assert(waitpid(child,&childStatus,0)==child && WIFEXITED(childStatus) && WEXITSTATUS(childStatus)==0);
        assert(!BdwGpuBufferBeginScanoutMapping(first,9001) && !BdwGpuBufferReleaseHandoff(first,9001));
        assert(BdwScanoutComplete(scan,9,BdwGpuBufferIdentity(second))==BdwScanoutResult::Retained);
        assert(!BdwGpuBufferBeginGpuUse(first) && !BdwGpuBufferEndScanoutMapping(first,9999));
        assert(mapping.Retire(scan)==BdwScanoutResult::Completed && !mapping.Held() && !io.pte[0] && !io.pte[1]);
        assert(!BdwGpuBufferEndScanoutMapping(first,9001));
        assert(BdwScanoutCollectRetired(scan));
        assert(BdwGpuBufferBeginGpuUse(first) && BdwGpuBufferEndGpuUse(first));
        assert(!BdwGpuBufferBeginGpuUse(second));ScanoutUncertain(scan.policy);
        assert(BdwScanoutQuiesced(scan)==BdwScanoutResult::Completed);
        assert(BdwGpuBufferBeginGpuUse(second) && BdwGpuBufferEndGpuUse(second));
        BdwHandoffDetach(handoff,900);assert(BdwGpuFileCloseBuffer(f,handles[1]));
        BdwGpuBufferUnref(first);BdwGpuBufferUnref(second);
    }
    // A blocked dependency may not stall a separate owner with a distinct
    // context and disjoint buffers. Unknown identity, a shared context, a
    // shared buffer, or the same owner preserve admission order.
    for(unsigned mode=0;mode<5;++mode){
        auto* ca=BdwGpuFileGetDefaultContext(f);auto* cb=BdwGpuFileGetDefaultContext(other);assert(ca && cb && ca!=cb);
        BdwExecObjectInput firstObject{replacement,0x10000,4096,16};
        BdwExecObjectInput secondObject{mode==2?replacement:next,0x20000,4096,16};
        auto* first=BdwExecSnapshotCreate(f,&firstObject,1,0,0,8);auto* second=BdwExecSnapshotCreate(f,&secondObject,1,0,0,8);
        auto* wait=BdwFenceCreate();assert(first && second && wait);
        assert(BdwExecSnapshotBindContext(first,ca) && BdwExecSnapshotBindContext(second,mode==1?ca:cb));
        BdwExecSnapshotSetOrigin(first,123,0,76);BdwExecSnapshotSetOrigin(second,124,0,mode==3?76:mode==4?0:77);
        assert(BdwExecSnapshotAddWaitFence(first,wait));BdwExecQueue queue;uint64_t a=0,b=0,id=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(1,first,a) && queue.Enqueue(1,second,b));
        if(mode==0){assert(queue.StartNext(id,item) && id==b && item==second && queue.Finish(id,true,true));
            assert(!queue.StartNext(id,item));assert(BdwFenceComplete(wait,true));assert(queue.StartNext(id,item) && id==a);}
        else {assert(!queue.StartNext(id,item));assert(BdwFenceComplete(wait,true));assert(queue.StartNext(id,item) && id==a);}
        assert(queue.Finish(a,true,true));BdwExecRequestState state{};
        assert(queue.Reap(1,a,state)==first && BdwExecSnapshotRelease(first,false));
        if(mode!=0)assert(queue.StartNext(id,item) && id==b && queue.Finish(id,true,true));
        assert(queue.Reap(1,b,state)==second && BdwExecSnapshotRelease(second,false));
        BdwFenceUnref(wait);BdwGpuContextUnref(ca);BdwGpuContextUnref(cb);
    }
    {
        auto* thirdFile=BdwGpuFileCreate();assert(thirdFile);
        auto* aCtx=BdwGpuFileGetDefaultContext(f);auto* bCtx=BdwGpuFileGetDefaultContext(other);
        auto* cCtx=BdwGpuFileGetDefaultContext(thirdFile);assert(aCtx && bCtx && cCtx);
        BdwExecObjectInput aObj{replacement,0x10000,4096,16},bObj{next,0x20000,4096,16};
        auto* a=BdwExecSnapshotCreate(f,&aObj,1,0,0,8);auto* b=BdwExecSnapshotCreate(f,&bObj,1,0,0,8);
        auto* c=BdwExecSnapshotCreate(f,&bObj,1,0,0,8);auto* wait=BdwFenceCreate();assert(a && b && c && wait);
        assert(BdwExecSnapshotBindContext(a,aCtx) && BdwExecSnapshotBindContext(b,bCtx) && BdwExecSnapshotBindContext(c,cCtx));
        BdwExecSnapshotSetOrigin(a,1,0,76);BdwExecSnapshotSetOrigin(b,2,0,76);BdwExecSnapshotSetOrigin(c,3,0,77);
        assert(BdwExecSnapshotAddWaitFence(a,wait));BdwExecQueue queue;uint64_t aid=0,bid=0,cid=0,id=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(1,a,aid) && queue.Enqueue(1,b,bid) && queue.Enqueue(1,c,cid));
        assert(!queue.StartNext(id,item)); // c cannot pass b's shared buffer
        assert(BdwFenceComplete(wait,true));BdwExecRequestState state{};
        const uint64_t expectedIds[]={aid,bid,cid};
        for(auto expected:expectedIds){assert(queue.StartNext(id,item) && id==expected && queue.Finish(id,true,true));
            auto* retired=queue.Reap(1,id,state);assert(retired && BdwExecSnapshotRelease(retired,false));}
        BdwFenceUnref(wait);BdwGpuContextUnref(aCtx);BdwGpuContextUnref(bCtx);BdwGpuContextUnref(cCtx);BdwGpuFileUnref(thirdFile);
    }
    {   // VA-API phase 4: a parked (in-flight VCS) request admits only
        // independent later work and no second video job; finishing it by id
        // releases the order.
        auto* thirdFile=BdwGpuFileCreate();auto* fourthFile=BdwGpuFileCreate();assert(thirdFile && fourthFile);
        auto* vCtx=BdwGpuFileGetDefaultContext(f);auto* rCtx=BdwGpuFileGetDefaultContext(other);
        auto* dCtx=BdwGpuFileGetDefaultContext(thirdFile);auto* v2Ctx=BdwGpuFileGetDefaultContext(fourthFile);
        assert(vCtx && rCtx && dCtx && v2Ctx);
        BdwExecObjectInput vObj{replacement,0x10000,4096,16},rObj{next,0x20000,4096,16};
        auto* video=BdwExecSnapshotCreate(f,&vObj,1,0,0,8);auto* render=BdwExecSnapshotCreate(f,&rObj,1,0,0,8);
        auto* dependent=BdwExecSnapshotCreate(f,&vObj,1,0,0,8);
        uint64_t v2bytes=0;const uint32_t v2buf=BdwGpuFileCreateBuffer(f,4096,v2bytes);assert(v2buf);
        BdwExecObjectInput v2Obj{v2buf,0x30000,4096,16};auto* video2=BdwExecSnapshotCreate(f,&v2Obj,1,0,0,8);
        assert(video && render && dependent && video2);
        assert(BdwExecSnapshotBindContext(video,vCtx) && BdwExecSnapshotBindContext(render,rCtx) &&
               BdwExecSnapshotBindContext(dependent,dCtx) && BdwExecSnapshotBindContext(video2,v2Ctx));
        BdwExecSnapshotSetOrigin(video,1,0,80);BdwExecSnapshotSetOrigin(render,2,0,81);
        BdwExecSnapshotSetOrigin(dependent,3,0,82);BdwExecSnapshotSetOrigin(video2,4,0,83);
        assert(BdwExecSnapshotSetEngine(video,BdwExecEngineVideo) && BdwExecSnapshotSetEngine(video2,BdwExecEngineVideo));
        BdwExecQueue queue;uint64_t vid=0,rid=0,did=0,v2id=0,id=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
        assert(queue.Enqueue(1,video,vid) && queue.Enqueue(1,dependent,did) && queue.Enqueue(1,video2,v2id) && queue.Enqueue(1,render,rid));
        assert(queue.StartNext(id,item) && id==vid && !queue.Park(rid) && queue.Park(vid) && queue.Parked()==vid && !queue.Park(vid));
        assert(queue.ActiveSnapshot(vid)==video);
        // dependent shares the parked job's buffer; video2 is a second video job.
        assert(queue.StartNext(id,item) && id==rid && item==render);
        assert(!queue.Reap(1,vid,state)); // a parked request is still active
        assert(queue.Finish(rid,true,true));
        assert(!queue.StartNext(id,item));
        assert(queue.Finish(vid,true,true) && !queue.Parked());
        const uint64_t order[]={did,v2id};
        for(auto expected:order){assert(queue.StartNext(id,item) && id==expected && queue.Finish(id,true,true));}
        for(auto r:{vid,rid,did,v2id}){auto* retired=queue.Reap(1,r,state);assert(retired && BdwExecSnapshotRelease(retired,false));}
        BdwGpuContextUnref(vCtx);BdwGpuContextUnref(rCtx);BdwGpuContextUnref(dCtx);BdwGpuContextUnref(v2Ctx);
        BdwGpuFileUnref(thirdFile);BdwGpuFileUnref(fourthFile);assert(BdwGpuFileCloseBuffer(f,v2buf));
    }
    {   // VA-API phase 4: the worker parks a VCS job, runs independent work
        // meanwhile, and finishes the parked job once pollParked reports it.
        struct ParkHost {
            BdwExecSnapshot* video=nullptr;unsigned polls=0,doneAt=3,executed=0;
            static bool Launch(void*,void (*)(void*),void*,uint32_t){return true;}
            static void Sleep(void*){}
            static BdwSubmissionOutcome Execute(void* c,BdwExecSnapshot* s){auto& h=*static_cast<ParkHost*>(c);++h.executed;
                return s==h.video?BdwSubmissionOutcome{false,true,false,true}:BdwSubmissionOutcome{true,true};}
            static void Recover(void*){assert(false);}
            static bool Poll(void* c,BdwExecSnapshot* s,BdwSubmissionOutcome& out){auto& h=*static_cast<ParkHost*>(c);
                assert(s==h.video);if(++h.polls<h.doneAt)return false;out={true,true};return true;}
        } park;
        BdwSubmissionWorker::Hooks hooks{&park,ParkHost::Launch,ParkHost::Sleep,ParkHost::Execute,ParkHost::Recover};
        hooks.pollParked=ParkHost::Poll;
        BdwSubmissionWorker worker;assert(worker.Start(hooks,0));
        auto* thirdFile=BdwGpuFileCreate();assert(thirdFile);
        auto* vCtx=BdwGpuFileGetDefaultContext(f);auto* rCtx=BdwGpuFileGetDefaultContext(thirdFile);assert(vCtx && rCtx);
        BdwExecObjectInput vObj{replacement,0x10000,4096,16},rObj{next,0x20000,4096,16};
        auto* video=BdwExecSnapshotCreate(f,&vObj,1,0,0,8);auto* render=BdwExecSnapshotCreate(f,&rObj,1,0,0,8);
        assert(video && render && BdwExecSnapshotBindContext(video,vCtx) && BdwExecSnapshotBindContext(render,rCtx));
        BdwExecSnapshotSetOrigin(video,1,0,90);BdwExecSnapshotSetOrigin(render,2,0,91);
        assert(BdwExecSnapshotSetEngine(video,BdwExecEngineVideo));park.video=video;
        assert(!worker.Submit(video) && !worker.Submit(render));
        assert(worker.Step()==BdwSubmissionStep::Finished && worker.HasParked() && park.executed==1);
        assert(worker.Step()==BdwSubmissionStep::Finished && worker.HasParked() && park.executed==2 && park.polls==1);
        assert(worker.Step()==BdwSubmissionStep::Idle && worker.HasParked() && park.polls==2);
        assert(worker.Step()==BdwSubmissionStep::Finished && !worker.HasParked() && park.polls==3);
        uint64_t parked=0,overlapped=0;worker.ParkedCounts(parked,overlapped);assert(parked==1 && overlapped==1);
        assert(worker.Step()==BdwSubmissionStep::Idle);
        BdwGpuContextUnref(vCtx);BdwGpuContextUnref(rCtx);BdwGpuFileUnref(thirdFile);
    }
    {
        // gen 375: a job skipped because a wait dependency failed (a client's
        // failed frame) must fail its own fences without poisoning its
        // context or buffers; an executed failure still poisons both.
        // Own file and buffer: the executed-failure contrast poisons both.
        auto* own=BdwGpuFileCreate();uint64_t ownRounded=0;assert(own);
        const uint32_t ownBuffer=BdwGpuFileCreateBuffer(own,4096,ownRounded);assert(ownBuffer);
        auto* ctx=BdwGpuFileGetDefaultContext(own);assert(ctx && !BdwGpuContextLoss(ctx));
        BdwExecObjectInput object{ownBuffer,0x10000,4096,16};
        auto* skipped=BdwExecSnapshotCreate(own,&object,1,0,0,8);auto* wait=BdwFenceCreate();auto* out=BdwFenceCreate();
        assert(skipped && wait && out && BdwExecSnapshotBindContext(skipped,ctx));
        BdwExecSnapshotSetOrigin(skipped,9,0,76);
        assert(BdwExecSnapshotAddWaitFence(skipped,wait) && BdwExecSnapshotAddSignalFence(skipped,out));
        BdwExecQueue queue;uint64_t sid=0,id=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
        assert(queue.Enqueue(1,skipped,sid) && BdwFenceComplete(wait,false));
        assert(BdwExecSnapshotDependencies(skipped)==2);
        assert(queue.StartNext(id,item) && id==sid);
        assert(!queue.Finish(id,true,true,true));         // skipped requires a failure outcome
        assert(queue.Finish(id,false,true,true));
        assert(BdwFenceState(out)==2);                     // error propagates to dependents
        assert(BdwGpuContextLoss(ctx)==0);                 // the context is still usable
        assert(queue.Reap(1,sid,state)==skipped && state==BdwExecRequestState::Failed && BdwExecSnapshotRelease(skipped,false));
        // The same buffer and context still run the next job.
        auto* next=BdwExecSnapshotCreate(own,&object,1,0,0,8);assert(next && BdwExecSnapshotBindContext(next,ctx));
        BdwExecSnapshotSetOrigin(next,9,0,76);uint64_t nid=0;
        assert(queue.Enqueue(1,next,nid) && queue.StartNext(id,item) && id==nid && queue.Finish(id,true,true));
        assert(queue.Reap(1,nid,state)==next && state==BdwExecRequestState::Complete && BdwExecSnapshotRelease(next,false));
        // gen 376/377: a compositor job sampling a client buffer while another
        // process's TRY_CPU_READ holds its CPU-transition gate was refused at
        // admission, which Mesa reports as VK_ERROR_DEVICE_LOST. The ioctl now
        // waits the transition out; the refusal reason names the state.
        {auto* buffer=BdwGpuFileGetBuffer(own,ownBuffer);assert(buffer);
         auto* job=BdwExecSnapshotCreate(own,&object,1,0,0,8);assert(job && BdwExecSnapshotBindContext(job,ctx));
         BdwExecSnapshotSetOrigin(job,9,0,76);
         assert(!BdwExecSnapshotInCpuTransition(job) && !BdwExecSnapshotUseRefusal(job));
         assert(BdwGpuBufferBeginCpuTransition(buffer));            // another process flushing it for a CPU read
         assert(BdwGpuBufferInCpuTransition(buffer) && BdwExecSnapshotInCpuTransition(job));
         const char* why=BdwExecSnapshotUseRefusal(job);assert(why && strstr(why,"CPU transition"));
         uint64_t jid=0;
         assert(!queue.Enqueue(1,job,jid));                          // the refusal Mesa saw as device loss
         assert(BdwGpuBufferEndCpuTransition(buffer) && !BdwExecSnapshotInCpuTransition(job));
         assert(queue.Enqueue(1,job,jid) && queue.StartNext(id,item) && id==jid && queue.Finish(id,true,true));
         assert(queue.Reap(1,jid,state)==job && BdwExecSnapshotRelease(job,false));
         BdwGpuBufferUnref(buffer);}
        // Contrast: an executed failure poisons the context (hasvk then reports
        // the device lost) - the path that parked the renderer.
        auto* failed=BdwExecSnapshotCreate(own,&object,1,0,0,8);assert(failed && BdwExecSnapshotBindContext(failed,ctx));
        BdwExecSnapshotSetOrigin(failed,9,0,76);uint64_t fid=0;
        assert(queue.Enqueue(1,failed,fid) && queue.StartNext(id,item) && id==fid && queue.Finish(id,false,true));
        assert(BdwGpuContextLoss(ctx)==1);
        assert(queue.Reap(1,fid,state)==failed && BdwExecSnapshotRelease(failed,false));
        {auto* again=BdwExecSnapshotCreate(own,&object,1,0,0,8);assert(again);  // the buffer is now sticky-failed
         const char* why=BdwExecSnapshotUseRefusal(again);assert(why && strstr(why,"failed"));
         uint64_t aid=0;assert(!queue.Enqueue(1,again,aid) && BdwExecSnapshotRelease(again,false));}
        BdwFenceUnref(wait);BdwFenceUnref(out);BdwGpuContextUnref(ctx);BdwGpuFileUnref(own);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* fence=BdwFenceCreate();
        assert(output && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources h{};HandoffTicket ticket{};assert(HandoffAttach(h.policy,75));
        assert(BdwHandoffReserve(h,75,6,9,output,304,ticket) && BdwHandoffArm(h,75,ticket,snapshot,fence,304));
        assert(BdwExecSnapshotReserve(snapshot) && BdwExecSnapshotRetire(snapshot,false));
        assert(BdwExecSnapshotSignalFences(snapshot,true) && BdwHandoffObserve(h,ticket)==1 && BdwHandoffTake(h,ticket,6,9));
        BdwGpuBufferMarkGpuFailed(output);assert(!BdwHandoffFinish(h,ticket));
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Quarantined && h.buffers[ticket.slot]==output && h.tokens[ticket.slot]==304);
        _exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    // Race a dependency becoming ready and worker admission against an
    // owner-bound cancellation. Exactly one side may acquire the snapshot.
    for(unsigned iteration=0;iteration<32;++iteration){pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && snapshot && wait && signal);
        assert(BdwExecSnapshotAddWaitFence(snapshot,wait) && BdwExecSnapshotAddSignalFence(snapshot,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,310,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,snapshot,signal,310));
        std::atomic<bool> go{false};bool admitted=false;uint64_t active=0;BdwExecSnapshot* item=nullptr;int64_t cancelled=-99;
        std::thread admission([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            assert(BdwFenceComplete(wait,true));admitted=service.Take(active,item);});
        std::thread cancellation([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            cancelled=service.CancelBlockedHandoff(h,76,ticket);});
        go.store(true,std::memory_order_release);admission.join();cancellation.join();
        if(!cancelled){assert(!admitted && BdwFenceState(signal)==2 && h.policy.slots[ticket.slot].state==HandoffSlotState::Free);}
        else {assert(cancelled==-11 && admitted && item==snapshot && service.Finish(active,true,true));
            assert(BdwHandoffObserve(h,ticket)==1 && BdwHandoffTake(h,ticket,7,9) && BdwHandoffFinish(h,ticket));}
        _exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* fence=BdwFenceCreate();
        assert(output && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources handoff{};HandoffTicket ticket{};FakeWorker host;BdwSubmissionWorker worker;
        assert(HandoffAttach(handoff.policy,76) && BdwHandoffReserve(handoff,76,7,9,output,305,ticket) && worker.Start(host.Hooks(),0));
        assert(!worker.SubmitHandoff(handoff,76,ticket,snapshot,fence,305));
        assert(worker.CancelBlockedHandoff(handoff,76,ticket)==-11); // ready is not dependency-blocked
        assert(!BdwGpuBufferBeginGpuUse(output));BdwHandoffDetach(handoff,76);
        assert(handoff.policy.slots[ticket.slot].state==HandoffSlotState::Quarantined);
        assert(worker.Step()==BdwSubmissionStep::Finished && BdwHandoffObserve(handoff,ticket)==1);
        assert(handoff.policy.slots[ticket.slot].state==HandoffSlotState::Free && BdwGpuBufferBeginGpuUse(output));
        assert(BdwGpuBufferEndGpuUse(output));BdwFenceUnref(fence);BdwGpuBufferUnref(output);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && snapshot && wait && signal);
        assert(BdwExecSnapshotAddWaitFence(snapshot,wait) && BdwExecSnapshotAddSignalFence(snapshot,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};FakeWorker host;BdwSubmissionWorker worker;
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,308,ticket) && worker.Start(host.Hooks(),0));
        assert(!worker.SubmitHandoff(h,76,ticket,snapshot,signal,308));
        assert(worker.Step()==BdwSubmissionStep::Idle && !host.executions);
        assert(worker.CancelBlockedHandoff(h,77,ticket)==-2);
        assert(!worker.CancelBlockedHandoff(h,76,ticket) && BdwFenceState(signal)==2);
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Free);
        assert(BdwGpuBufferBeginGpuUse(output) && BdwGpuBufferEndGpuUse(output));
        HandoffTicket replacementTicket{};assert(BdwHandoffReserve(h,76,7,9,output,310,replacementTicket));
        assert(replacementTicket.ticket!=ticket.ticket && BdwHandoffCancel(h,76,replacementTicket));
        for(uint64_t n=0;n<4;++n){
            auto* again=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* dependency=BdwFenceCreate();auto* completion=BdwFenceCreate();
            HandoffTicket nextTicket{};assert(again && dependency && completion);
            assert(BdwExecSnapshotAddWaitFence(again,dependency) && BdwExecSnapshotAddSignalFence(again,completion));
            assert(BdwHandoffReserve(h,76,7,9,output,320+n,nextTicket));
            assert(!worker.SubmitHandoff(h,76,nextTicket,again,completion,320+n));
            assert(!worker.CancelBlockedHandoff(h,76,nextTicket) && BdwFenceState(completion)==2);
            assert(h.policy.slots[nextTicket.slot].state==HandoffSlotState::Free && BdwGpuBufferBeginGpuUse(output));
            assert(BdwGpuBufferEndGpuUse(output));BdwFenceUnref(dependency);BdwFenceUnref(completion);
        }
        auto* next=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(next && !worker.Submit(next));
        assert(worker.Step()==BdwSubmissionStep::Finished && host.executions==1);
        _exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* fence=BdwFenceCreate();assert(output && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,309,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,snapshot,fence,309));
        uint64_t active=0;BdwExecSnapshot* item=nullptr;assert(service.Take(active,item) && item==snapshot);
        assert(service.CancelBlockedHandoff(h,76,ticket)==-11 && !BdwFenceState(fence));
        assert(service.Finish(active,true,true) && BdwHandoffObserve(h,ticket)==1);
        assert(BdwHandoffTake(h,ticket,7,9) && BdwHandoffFinish(h,ticket));
        BdwHandoffDetach(h,76);BdwFenceUnref(fence);BdwGpuBufferUnref(output);
    }
    {
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* busy=BdwGpuFileGetBuffer(f,replacement);
        BdwExecObjectInput reversed[]={{protectedHandle,0x10000,4096,16|4},{replacement,0x20000,4096,16}};
        auto* snapshot=BdwExecSnapshotCreate(f,reversed,2,1,8,64);auto* fence=BdwFenceCreate();
        assert(output && busy && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources handoff{};HandoffTicket ticket{};FakeWorker host;BdwSubmissionWorker worker;
        assert(HandoffAttach(handoff.policy,77) && BdwHandoffReserve(handoff,77,8,9,output,306,ticket) && worker.Start(host.Hooks(),0));
        assert(BdwGpuBufferBeginCpuTransition(busy));
        assert(worker.SubmitHandoff(handoff,77,ticket,snapshot,fence,306)==-16);
        assert(handoff.policy.slots[ticket.slot].state==HandoffSlotState::Free && !BdwFenceState(fence));
        assert(BdwGpuBufferEndCpuTransition(busy) && BdwGpuBufferBeginGpuUse(output) && BdwGpuBufferEndGpuUse(output));
        assert(BdwExecSnapshotRelease(snapshot,false));BdwFenceUnref(fence);BdwGpuBufferUnref(output);BdwGpuBufferUnref(busy);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* snapshot=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* fence=BdwFenceCreate();
        assert(output && snapshot && fence && BdwExecSnapshotAddSignalFence(snapshot,fence));
        BdwHandoffResources h{};HandoffTicket ticket{};FakeWorker host;host.success=false;host.safelyStopped=false;BdwSubmissionWorker worker;
        assert(HandoffAttach(h.policy,78) && BdwHandoffReserve(h,78,9,9,output,307,ticket) && worker.Start(host.Hooks(),0));
        assert(!worker.SubmitHandoff(h,78,ticket,snapshot,fence,307));
        assert(worker.Step()==BdwSubmissionStep::Recover);BdwHandoffDetach(h,78);
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Quarantined && h.buffers[ticket.slot]==output);
        assert(!BdwHandoffObserve(h,ticket) && BdwGpuBufferGpuFailed(output) && !BdwGpuBufferBeginGpuUse(output));
        _exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawFence {uint32_t handle,flags;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);assert(output);
        const auto syncId=BdwGpuFileCreateSync(f,false);assert(syncId);
        RawObject objects[]={{replacement,0,0,4096,0x20000,16,0,0},{protectedHandle,0,0,4096,0x10000,20,0,0}};
        RawFence signal{syncId,2};RawExec request{reinterpret_cast<uint64_t>(objects),2,0,8,0,0,1,
            reinterpret_cast<uint64_t>(&signal),(1u<<11)|(1u<<18)|(1u<<19),0,0};
        BdwHandoffResources handoff{};HandoffTicket ticket{};FakeWorker host;BdwSubmissionWorker worker;
        assert(HandoffAttach(handoff.policy,79) && BdwHandoffReserve(handoff,79,10,9,output,308,ticket) && worker.Start(host.Hooks(),0));
        FakeUser userState{};userState.handoffWorker=&worker;userState.handoff=&handoff;userState.handoffBuffer=output;
        userState.handoffTicket=ticket;userState.handoffOwner=79;userState.handoffToken=308;
        BdwI915UserAccess user{&userState,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        user.submit=UserSubmit;user.renderExperiment=true;user.handoffSubmit=UserHandoffSubmit;
        request.clipCount=0;request.clips=0;request.flags&=~(1u<<19);
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user)==-22);
        assert(userState.handoffCalls==1 && !userState.request && handoff.policy.slots[ticket.slot].state==HandoffSlotState::Reserved);
        request.clipCount=1;request.clips=reinterpret_cast<uint64_t>(&signal);request.flags|=1u<<19;
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user));
        assert(userState.handoffCalls==2 && !userState.request && !BdwGpuBufferBeginGpuUse(output));
        auto* sync=BdwGpuFileGetSync(f,syncId);assert(sync);auto* submitted=BdwGpuSyncAcquire(sync);assert(submitted && !BdwFenceState(submitted));
        BdwHandoffDetach(handoff,79);assert(worker.Step()==BdwSubmissionStep::Finished);
        assert(BdwFenceState(submitted)==1 && BdwHandoffObserve(handoff,ticket)==1);
        assert(handoff.policy.slots[ticket.slot].state==HandoffSlotState::Free && BdwGpuBufferBeginGpuUse(output));
        assert(BdwGpuBufferEndGpuUse(output));BdwFenceUnref(submitted);BdwGpuSyncUnref(sync);
        assert(BdwGpuFileDestroySync(f,syncId));BdwGpuBufferUnref(output);
    }
    {
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawFence {uint32_t handle,flags;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);assert(output);
        BdwHandoffSession session;FakeWorker host;BdwSubmissionWorker worker;assert(worker.Start(host.Hooks(),0));
        assert(session.Attach(80) && !session.Attach(81));
        assert(BdwGpuBufferBeginGpuUse(output));assert(session.Reserve(80,output)==-16);assert(BdwGpuBufferEndGpuUse(output));
        auto ticket=session.Reserve(80,output);assert(ticket>0 && !BdwGpuBufferBeginGpuUse(output));
        assert(session.Observe(81,ticket)==-2 && session.Release(81,ticket)==-2);
        const auto syncId=BdwGpuFileCreateSync(f,false);assert(syncId);
        RawObject objects[]={{replacement,0,0,4096,0x20000,16,0,0},{protectedHandle,0,0,4096,0x10000,20,0,0}};
        RawFence signal{syncId,2};RawExec request{reinterpret_cast<uint64_t>(objects),2,0,8,0,0,1,
            reinterpret_cast<uint64_t>(&signal),(1u<<11)|(1u<<18)|(1u<<19),0,0};
        FakeUser userState{};userState.handoffWorker=&worker;userState.session=&session;userState.handoffOwner=81;
        BdwI915UserAccess user{&userState,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        user.submit=UserSubmit;user.renderExperiment=true;user.handoffSubmit=UserSessionSubmit;
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user)==-16);
        userState.handoffOwner=80;request.clipCount=0;request.clips=0;request.flags&=~(1u<<19);
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user)==-22);
        request.clipCount=1;request.clips=reinterpret_cast<uint64_t>(&signal);request.flags|=1u<<19;
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user));
        assert(session.Observe(80,ticket)==0 && session.Release(80,ticket)==-16);
        session.Detach(80);assert(session.Attach(81));
        assert(!BdwGpuBufferBeginGpuUse(output));assert(worker.Step()==BdwSubmissionStep::Finished);
        session.Detach(81);assert(session.Attach(82)); // reaps retired orphan
        assert(BdwGpuBufferBeginGpuUse(output) && BdwGpuBufferEndGpuUse(output));
        assert(session.OwnedBy(82) && session.Idle());
        auto nextTicket=session.Reserve(82,output,17,23);assert(nextTicket>ticket && !session.Idle());
        userState.handoffOwner=82;
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user));
        bool called=false;auto present=[&](BdwGpuBuffer* b,uint64_t token,uint64_t scene,uint64_t display)->int64_t{
            called=true;assert(scene==17 && display==23 && b==output && !BdwGpuBufferBeginGpuUse(b));
            assert(!BdwGpuBufferPrepareHandoffRead(b,token+1,0,4));
            assert(!BdwGpuBufferPrepareHandoffRead(b,token,BdwGpuBufferBytes(b)-1,2));
            assert(BdwGpuBufferPrepareHandoffRead(b,token,5,97));
            session.Detach(82);return 7;
        };
        assert(session.PresentProbe(82,nextTicket,present)==-16 && !called);
        assert(worker.Step()==BdwSubmissionStep::Finished && session.Observe(82,nextTicket)==1);
        assert(session.PresentProbe(81,nextTicket,present)==-2 && !called);
        assert(session.PresentProbe(82,nextTicket,present)==7 && called);
        assert(session.Attach(82));
        assert(BdwGpuBufferBeginGpuUse(output) && BdwGpuBufferEndGpuUse(output));
        auto cancelled=session.Reserve(82,output);assert(cancelled>nextTicket && session.Release(82,cancelled)==0);
        session.Detach(82);assert(BdwGpuFileDestroySync(f,syncId));BdwGpuBufferUnref(output);
    }
    {
        // Two independently completed outputs may arrive out of order. A
        // later successful presentation must prevent an older frame replacing
        // it, while a rejected later presentation must not advance the order.
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawFence {uint32_t handle,flags;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        auto* a=BdwGpuFileGetBuffer(f,protectedHandle);auto* b=BdwGpuBufferCreateHandoff(8192);assert(a && b);
        const auto handleB=BdwGpuFileImportBuffer(f,b);assert(handleB);
        const auto syncA=BdwGpuFileCreateSync(f,false),syncB=BdwGpuFileCreateSync(f,false);assert(syncA && syncB);
        RawObject objectsA[]={{replacement,0,0,4096,0x20000,16,0,0},{protectedHandle,0,0,4096,0x10000,20,0,0}};
        RawObject objectsB[]={{replacement,0,0,4096,0x20000,16,0,0},{handleB,0,0,4096,0x10000,20,0,0}};
        RawFence signals[]={{syncA,2},{syncB,2}};
        RawExec requests[]={{reinterpret_cast<uint64_t>(objectsA),2,0,8,0,0,1,reinterpret_cast<uint64_t>(&signals[0]),(1u<<11)|(1u<<18)|(1u<<19),0,0},
                            {reinterpret_cast<uint64_t>(objectsB),2,0,8,0,0,1,reinterpret_cast<uint64_t>(&signals[1]),(1u<<11)|(1u<<18)|(1u<<19),0,0}};
        BdwHandoffSession session;FakeWorker host;BdwSubmissionWorker worker;assert(worker.Start(host.Hooks(),0) && session.Attach(90));
        FakeUser userState{};userState.handoffWorker=&worker;userState.session=&session;userState.handoffOwner=90;
        BdwI915UserAccess user{&userState,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        user.submit=UserSubmit;user.renderExperiment=true;user.handoffSubmit=UserSessionSubmit;
        for(unsigned round=0;round<2;++round){
            auto older=session.Reserve(90,a,11+round,1),newer=session.Reserve(90,b,12+round,1);assert(older>0 && newer>older);
            for(auto& request:requests)assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user));
            assert(worker.Step()==BdwSubmissionStep::Finished && worker.Step()==BdwSubmissionStep::Finished);
            assert(session.Observe(90,newer)==1);
            unsigned presentations=0;
            auto accept=[&](BdwGpuBuffer* output,uint64_t token,uint64_t,uint64_t)->int64_t{
                assert(BdwGpuBufferPrepareHandoffRead(output,token,4093,32));
                ++presentations;return 0;
            };
            auto reject=[](BdwGpuBuffer*,uint64_t,uint64_t,uint64_t)->int64_t{return -5;};
            if(!round){assert(session.PresentProbe(90,newer,accept)==0 && presentations==1);
                assert(session.PresentProbe(90,older,accept)==-16 && presentations==1);
                assert(session.Observe(90,older)==1);
                assert(session.PresentProbe(90,older,accept)==-116 && presentations==1);}
            else {assert(session.PresentProbe(90,newer,reject)==-5);
                assert(session.Observe(90,older)==1);
                assert(session.PresentProbe(90,older,accept)==0 && presentations==1);}
            assert(session.Idle());
        }
        assert(session.Detach(90) && BdwGpuFileDestroySync(f,syncA) && BdwGpuFileDestroySync(f,syncB));
        assert(BdwGpuFileCloseBuffer(f,handleB));BdwGpuBufferUnref(a);BdwGpuBufferUnref(b);
    }
    {
        BdwSubmissionQueue service;assert(service.Init());BdwExecOwnerWork work{};
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* fence=BdwFenceCreate();assert(output && s && fence && BdwExecSnapshotAddSignalFence(s,fence));
        BdwExecSnapshotSetOrigin(s,123,0,100);BdwHandoffResources h{};HandoffTicket ticket{};
        assert(HandoffAttach(h.policy,100) && BdwHandoffReserve(h,100,7,9,output,311,ticket));
        assert(service.FreezeOwner(100,work) && service.SubmitHandoff(h,100,ticket,s,fence,311)==-16);
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Reserved && !BdwFenceState(fence));
        assert(service.ThawOwner(100) && !service.SubmitHandoff(h,100,ticket,s,fence,311));
        uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && item==s && service.Finish(id,true,true));
        assert(BdwHandoffObserve(h,ticket)==1 && BdwHandoffTake(h,ticket,7,9) && BdwHandoffFinish(h,ticket));
        BdwHandoffDetach(h,100);BdwFenceUnref(fence);BdwGpuBufferUnref(output);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && s && wait && signal);
        BdwExecSnapshotSetOrigin(s,123,0,76);
        assert(BdwExecSnapshotAddWaitFence(s,wait) && BdwExecSnapshotAddSignalFence(s,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,312,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,s,signal,312));
        auto* priorUnknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(priorUnknown && !service.Submit(priorUnknown));
        assert(service.FreezeAndCancelBlockedHandoff(h,77,ticket)==-2);
        assert(!service.FreezeAndCancelBlockedHandoff(h,76,ticket) && BdwFenceState(signal)==2);
        BdwExecOwnerWork work{};assert(!service.FrozenOwnerWork(77,work));
        assert(service.FrozenOwnerWork(76,work) && !work.queued && !work.active && !work.quarantined && work.unknown==1);
        uint64_t id=0;BdwExecSnapshot* item=nullptr;
        assert(service.Take(id,item) && item==priorUnknown && service.Finish(id,true,true));
        assert(service.FrozenOwnerWork(76,work) && !work.unknown);
        auto* same=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* unknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* other=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(same && unknown && other);
        BdwExecSnapshotSetOrigin(same,123,0,76);BdwExecSnapshotSetOrigin(other,123,0,77);
        assert(service.Submit(same)==-16 && service.Submit(unknown)==-16 && !service.Submit(other));
        assert(BdwExecSnapshotRelease(same,false) && BdwExecSnapshotRelease(unknown,false));
        assert(service.Take(id,item) && item==other && service.Finish(id,true,true));
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Free);
        assert(!service.ThawOwner(77) && service.ThawOwner(76));_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && s && wait && signal);
        BdwExecSnapshotSetOrigin(s,123,0,77);
        assert(BdwExecSnapshotAddWaitFence(s,wait) && BdwExecSnapshotAddSignalFence(s,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,313,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,s,signal,313));
        assert(service.FreezeAndCancelBlockedHandoff(h,76,ticket)==-11);
        BdwExecOwnerWork work{};assert(!service.FrozenOwnerWork(76,work) && !BdwFenceState(signal));
        _exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && s && wait && signal);
        assert(BdwExecSnapshotAddWaitFence(s,wait) && BdwExecSnapshotAddSignalFence(s,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,315,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,s,signal,315));
        ++h.tokens[ticket.slot]; // simulate a violated release invariant
        assert(service.CancelBlockedHandoff(h,76,ticket)==-5 && BdwFenceState(signal)==2);
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Quarantined && h.buffers[ticket.slot]==output);
        assert(!BdwGpuBufferBeginGpuUse(output));_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    // Feed a real i915 exec ioctl through fence publication, handoff routing,
    // blocked cancellation, frozen inspection and owner exit. Seed the wait
    // fence directly because userspace cannot create an unsignaled fence with
    // this backend without another pending GPU submission.
    {pid_t child=fork();assert(child>=0);if(!child){
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawFence {uint32_t handle,flags;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);assert(output);
        const auto waitId=BdwGpuFileCreateSync(f,false),signalId=BdwGpuFileCreateSync(f,false);assert(waitId && signalId);
        auto* waitSync=BdwGpuFileGetSync(f,waitId);auto* signalSync=BdwGpuFileGetSync(f,signalId);auto* dependency=BdwFenceCreate();
        assert(waitSync && signalSync && dependency && BdwGpuSyncReplace(waitSync,dependency));
        BdwHandoffSession session;FakeWorker host;BdwSubmissionWorker worker;assert(worker.Start(host.Hooks(),0,true));
        assert(session.Attach(80));const auto ticket=session.Reserve(80,output);assert(ticket>0);
        RawObject objects[]={{replacement,0,0,4096,0x20000,16,0,0},{protectedHandle,0,0,4096,0x10000,20,0,0}};
        RawFence fences[]={{waitId,1},{signalId,2}};
        RawExec request{reinterpret_cast<uint64_t>(objects),2,0,8,0,0,2,reinterpret_cast<uint64_t>(fences),
            (1u<<11)|(1u<<18)|(1u<<19),0,0};
        FakeUser state{};state.session=&session;state.handoffWorker=&worker;state.handoffOwner=80;
        BdwI915UserAccess access{&state,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        access.submit=UserSubmit;access.renderExperiment=true;access.handoffSubmit=UserSessionSubmit;
        access.submitterPid=42;access.submitterIncarnation=80;
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),access));
        auto* published=BdwGpuSyncAcquire(signalSync);assert(published && !BdwFenceState(published));
        assert(session.Observe(80,ticket)==0 && worker.Step()==BdwSubmissionStep::Idle && !host.executions);
        assert(!session.BeginBlockedRecovery(80,ticket,worker) && BdwFenceState(published)==2);
        BdwExecOwnerWork work{};assert(session.RecoveryWork(80,worker,work));
        assert(!work.queued && !work.active && !work.quarantined && !work.unknown && !work.retiring && !work.preparing);
        session.OwnerExit(80,worker);assert(session.Attach(81) && !worker.IsFrozenOwner(80));
        const auto next=session.Reserve(81,output);assert(next>ticket && !session.Release(81,next));
        session.Detach(81);_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    // The session owns the recovery freeze through detach attempts and thaws
    // it on owner exit, allowing a replacement renderer to attach.
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();assert(output && s && wait && signal);
        BdwExecSnapshotSetOrigin(s,123,0,76);
        assert(BdwExecSnapshotAddWaitFence(s,wait) && BdwExecSnapshotAddSignalFence(s,signal));
        BdwHandoffSession session;FakeWorker host;BdwSubmissionWorker worker;assert(worker.Start(host.Hooks(),0));
        assert(session.Attach(76));const auto ticket=session.Reserve(76,output);assert(ticket>0);
        int64_t submitted=-1;assert(session.Submit(76,worker,s,submitted) && !submitted);
        auto* extra=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* ready=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* foreign=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* extraWait=BdwFenceCreate();
        auto* extraSignal=BdwFenceCreate();auto* readySignal=BdwFenceCreate();
        assert(extra && ready && foreign && extraWait && extraSignal && readySignal);
        BdwExecSnapshotSetOrigin(extra,123,0,76);BdwExecSnapshotSetOrigin(ready,123,0,76);
        BdwExecSnapshotSetOrigin(foreign,124,0,77);
        assert(BdwExecSnapshotAddWaitFence(extra,extraWait) && BdwExecSnapshotAddSignalFence(extra,extraSignal));
        assert(BdwExecSnapshotAddSignalFence(ready,readySignal));
        assert(!worker.Submit(extra) && !worker.Submit(ready) && !worker.Submit(foreign));
        auto* output2=BdwGpuBufferCreateHandoff(4096);assert(output2);
        const auto handle2=BdwGpuFileImportBuffer(f,output2);assert(handle2);
        BdwExecObjectInput objects2[]={{replacement,0x20000,4096,16},{handle2,0x10000,4096,20}};
        auto* handoff2=BdwExecSnapshotCreate(f,objects2,2,0,8,64);auto* signal2=BdwFenceCreate();assert(handoff2 && signal2);
        BdwExecSnapshotSetOrigin(handoff2,123,0,76);assert(BdwExecSnapshotAddSignalFence(handoff2,signal2));
        const auto ticket2=session.Reserve(76,output2);assert(ticket2>ticket);
        assert(session.Submit(76,worker,handoff2,submitted) && !submitted);
        assert(session.BeginBlockedRecovery(77,ticket,worker)==-2);
        assert(!session.BeginBlockedRecovery(76,ticket,worker) && BdwFenceState(signal)==2);
        assert(BdwFenceState(extraSignal)==2 && BdwFenceState(readySignal)==2 && BdwFenceState(signal2)==2);
        const auto reused=session.Reserve(76,output2);assert(reused>ticket2 && !session.Release(76,reused));
        BdwExecOwnerWork work{};assert(session.RecoveryWork(76,worker,work) && !work.queued && !work.active && !work.unknown && !work.retiring && !work.preparing);
        assert(worker.Step()==BdwSubmissionStep::Finished); // foreign submission still runs
        assert(!session.RecoveryWork(77,worker,work) && !session.AbandonRecovery(77,worker));
        session.Detach(76);assert(session.OwnedBy(76) && !session.Attach(77));
        session.OwnerExit(77,worker);assert(worker.IsFrozenOwner(76));
        session.OwnerExit(76,worker);assert(!worker.IsFrozenOwner(76) && session.Attach(77));
        auto* replacement=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(replacement && !worker.Submit(replacement));
        assert(worker.Step()==BdwSubmissionStep::Finished);
        auto* abandoned=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* pending=BdwFenceCreate();auto* completion=BdwFenceCreate();
        assert(abandoned && pending && completion);BdwExecSnapshotSetOrigin(abandoned,124,0,77);
        assert(BdwExecSnapshotAddWaitFence(abandoned,pending) && BdwExecSnapshotAddSignalFence(abandoned,completion));
        const auto next=session.Reserve(77,output);assert(next>ticket);
        assert(session.Submit(77,worker,abandoned,submitted) && !submitted && !session.BeginBlockedRecovery(77,next,worker));
        assert(session.AbandonRecovery(77,worker) && !worker.IsFrozenOwner(77));
        assert(session.Detach(77));_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    // Production application worker rejects unknown origins even before a
    // freeze, and cannot misattribute a protected handoff to another owner.
    {
        BdwSubmissionQueue service;assert(service.Init(true));BdwSubmissionPreparation prep{};
        assert(service.BeginPreparation(0,prep)==-22 && !service.BeginPreparation(76,prep));service.EndPreparation(prep);
        auto* unknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(unknown && service.Submit(unknown)==-22);
        assert(BdwExecSnapshotRelease(unknown,false));
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);auto* s=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* signal=BdwFenceCreate();assert(output && s && signal && BdwExecSnapshotAddSignalFence(s,signal));
        BdwExecSnapshotSetOrigin(s,123,0,77);BdwHandoffResources h{};HandoffTicket ticket{};
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,316,ticket));
        assert(service.SubmitHandoff(h,76,ticket,s,signal,316)==-22 && h.policy.slots[ticket.slot].state==HandoffSlotState::Reserved);
        assert(BdwExecSnapshotRelease(s,false) && BdwHandoffCancel(h,76,ticket));BdwHandoffDetach(h,76);
        BdwFenceUnref(signal);BdwGpuBufferUnref(output);
        BdwExecOwnerWork work{};assert(service.FreezeOwner(76,work));
        auto* other=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(other);BdwExecSnapshotSetOrigin(other,124,0,77);
        assert(!service.Submit(other));uint64_t id=0;BdwExecSnapshot* item=nullptr;
        assert(service.Take(id,item) && item==other && service.Finish(id,true,true) && service.ThawOwner(76));
    }
    // Freezing and draining queued work never cancels the active snapshot.
    {
        BdwSubmissionQueue service;assert(service.Init());
        auto* active=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* queued=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* foreign=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* completion=BdwFenceCreate();assert(active && queued && foreign && completion);
        BdwExecSnapshotSetOrigin(active,123,0,76);BdwExecSnapshotSetOrigin(queued,123,0,76);BdwExecSnapshotSetOrigin(foreign,124,0,77);
        assert(BdwExecSnapshotAddSignalFence(queued,completion));
        assert(!service.Submit(active) && !service.Submit(queued) && !service.Submit(foreign));
        uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && item==active);
        BdwExecOwnerWork work{};assert(service.FreezeOwner(76,work) && work.active==1 && work.queued==1);
        BdwHandoffResources unused{};
        assert(service.CancelFrozenOwnerQueued(unused,77)==-2 && service.CancelFrozenOwnerQueued(unused,76)==1);
        assert(BdwFenceState(completion)==2 && service.FrozenOwnerWork(76,work) && work.active==1 && !work.queued);
        assert(service.Finish(id,true,true) && service.Take(id,item) && item==foreign && service.Finish(id,true,true));
        assert(service.FrozenOwnerWork(76,work) && !work.active && !work.queued && service.ThawOwner(76));
        BdwFenceUnref(completion);
    }
    // A second GPU file can share a buffer with the renderer. Closing the
    // renderer's file must not revoke either queued snapshot or its context,
    // and an owner-only drain must not be mistaken for a global buffer drain.
    {
        auto* shared=BdwGpuFileGetBuffer(f,replacement);auto* renderer=BdwGpuFileCreate();auto* peer=BdwGpuFileCreate();
        assert(shared && renderer && peer);
        auto rh=BdwGpuFileImportBuffer(renderer,shared),ph=BdwGpuFileImportBuffer(peer,shared);assert(rh && ph);
        BdwExecObjectInput ri{rh,0x10000,4096,16},pi{ph,0x10000,4096,16};
        auto* a=BdwExecSnapshotCreate(renderer,&ri,1,0,0,8);auto* b=BdwExecSnapshotCreate(peer,&pi,1,0,0,8);
        auto* context=BdwGpuFileGetDefaultContext(renderer);assert(a && b && context && BdwExecSnapshotBindContext(a,context));
        BdwGpuContextUnref(context);BdwExecSnapshotSetOrigin(a,123,0,76);BdwExecSnapshotSetOrigin(b,124,0,77);
        BdwSubmissionQueue service;assert(service.Init() && !service.Submit(a) && !service.Submit(b));
        BdwGpuFileUnref(renderer);assert(BdwExecSnapshotContext(a) && BdwGpuBufferGpuUses(shared)==2);
        BdwExecOwnerWork work{};assert(service.FreezeOwner(76,work) && work.queued==1);
        uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && item==a && service.Finish(id,true,true));
        assert(service.FrozenOwnerWork(76,work) && !work.queued && !work.active && !work.retiring && !work.unknown);
        assert(BdwGpuBufferGpuUses(shared)==1); // peer work still owns the same storage
        assert(service.Take(id,item) && item==b && service.Finish(id,true,true));
        assert(!BdwGpuBufferGpuUses(shared) && service.ThawOwner(76));
        BdwGpuFileUnref(peer);BdwGpuBufferUnref(shared);
    }
    // Retained references remain visible between reaping and actual release,
    // including unknown-origin work and overlapping releases by other owners.
    {
        BdwRetirementLedger ledger;BdwRetirementLedger::Node same{},other{},unknown{};
        ledger.Add(same,76);ledger.Add(other,77);ledger.Add(unknown,0);
        BdwExecOwnerWork work{};ledger.Count(76,work);assert(work.retiring==1 && work.unknown==1);
        assert(ledger.Remove(other) && ledger.Remove(same));work={};ledger.Count(76,work);
        assert(!work.retiring && work.unknown==1 && ledger.Remove(unknown));
        assert(!ledger.Remove(unknown));
    }
    // Exercise the real ioctl guard while user copying is stalled, before a
    // snapshot exists. Freeze must see it and reject a later ioctl.
    {
        struct PrepFixture {BdwSubmissionQueue* queue;std::atomic<bool> entered{false},resume{false};};
        BdwSubmissionQueue service;assert(service.Init());PrepFixture fixture{&service};
        BdwI915UserAccess user{};user.context=&fixture;user.submitterIncarnation=76;
        user.read=[](void* c,void*,uint64_t,uint64_t){auto& f=*static_cast<PrepFixture*>(c);
            f.entered.store(true,std::memory_order_release);while(!f.resume.load(std::memory_order_acquire)){} return false;};
        user.writable=[](void*,uint64_t,uint64_t){return true;};
        user.write=[](void*,uint64_t,const void*,uint64_t){return true;};
        user.submit=[](void*,BdwExecSnapshot*)->int64_t{return -16;};
        user.beginExec=[](void* c,uint64_t owner,BdwSubmissionPreparation& entry)->int64_t{
            return static_cast<PrepFixture*>(c)->queue->BeginPreparation(owner,entry);};
        user.endExec=[](void* c,BdwSubmissionPreparation& entry){static_cast<PrepFixture*>(c)->queue->EndPreparation(entry);};
        BdwSubmissionPreparation priorUnknown{};assert(!service.BeginPreparation(0,priorUnknown));
        int64_t result=0;std::thread first([&]{result=BdwIntelRenderIoctl(f,ioctlCommand(0x69,64),1,user);});
        while(!fixture.entered.load(std::memory_order_acquire)){}
        BdwExecOwnerWork work{};assert(service.FreezeOwner(76,work) && work.preparing==1 && work.unknown==1);
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,64),1,user)==-16);
        BdwSubmissionPreparation unknown{},other{};assert(service.BeginPreparation(0,unknown)==-16);
        assert(!service.BeginPreparation(77,other));
        assert(service.FrozenOwnerWork(76,work) && work.preparing==1 && work.unknown==1);
        service.EndPreparation(other);service.EndPreparation(priorUnknown);
        fixture.resume.store(true,std::memory_order_release);first.join();
        assert(result==-14 && service.FrozenOwnerWork(76,work) && !work.preparing && service.ThawOwner(76));
    }
    // Cancellation and the admission freeze must be one atomic boundary:
    // concurrent work is either visible in the frozen snapshot or refused.
    for(unsigned iteration=0;iteration<32;++iteration){
        pid_t child=fork();assert(child>=0);if(!child){
            auto* output=BdwGpuFileGetBuffer(f,protectedHandle);
            auto* blocked=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
            auto* next=BdwExecSnapshotCreate(f,exec,2,0,8,64);
            auto* wait=BdwFenceCreate();auto* signal=BdwFenceCreate();
            assert(output && blocked && next && wait && signal);
            BdwExecSnapshotSetOrigin(blocked,123,0,76);BdwExecSnapshotSetOrigin(next,123,0,76);
            assert(BdwExecSnapshotAddWaitFence(blocked,wait) && BdwExecSnapshotAddSignalFence(blocked,signal));
            BdwHandoffResources h{};HandoffTicket ticket{};BdwSubmissionQueue service;assert(service.Init());
            assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,314,ticket));
            assert(!service.SubmitHandoff(h,76,ticket,blocked,signal,314));
            std::atomic<bool> go{false};int64_t cancel=-99,submit=-99;
            std::thread a([&]{while(!go.load(std::memory_order_acquire)){} cancel=service.FreezeAndCancelBlockedHandoff(h,76,ticket);});
            std::thread b([&]{while(!go.load(std::memory_order_acquire)){} submit=service.Submit(next);});
            go.store(true,std::memory_order_release);a.join();b.join();
            assert(!cancel && (submit==0 || submit==-16));
            BdwExecOwnerWork work{};assert(service.FrozenOwnerWork(76,work));
            assert(work.queued==(submit==0?1u:0u) && !work.active && !work.quarantined && !work.unknown && !work.retiring);
            if(!submit){uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && item==next && service.Finish(id,true,true));}
            else assert(BdwExecSnapshotRelease(next,false));
            assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Free);
            _exit(0);
        }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    {
        // A protected compositor handoff cannot be selected by the fair
        // application-only path, nor may later work from its owner pass it.
        BdwSubmissionQueue service;assert(service.Init());
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);
        auto* protectedWork=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);
        auto* app=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* signal=BdwFenceCreate();
        assert(output && protectedWork && app && signal);
        BdwExecSnapshotSetOrigin(protectedWork,123,0,76);BdwExecSnapshotSetOrigin(app,123,0,76);
        assert(BdwExecSnapshotAddSignalFence(protectedWork,signal));
        BdwHandoffResources h{};HandoffTicket ticket{};
        assert(HandoffAttach(h.policy,76) && BdwHandoffReserve(h,76,7,9,output,317,ticket));
        assert(!service.SubmitHandoff(h,76,ticket,protectedWork,signal,317) && !service.Submit(app));
        uint64_t id=0;BdwExecSnapshot* item=nullptr;
        assert(!service.Take(id,item,true));
        assert(service.Take(id,item) && item==protectedWork && service.Finish(id,true,true));
        assert(BdwHandoffObserve(h,ticket)==1 && BdwHandoffTake(h,ticket,7,9) && BdwHandoffFinish(h,ticket));
        assert(service.Take(id,item,true) && item==app && service.Finish(id,true,true));
        BdwHandoffDetach(h,76);BdwFenceUnref(signal);BdwGpuBufferUnref(output);
    }
    // Queue-space back-pressure: a full queue makes execbuffer wait instead
    // of failing (Mesa aborts on a failed execbuffer). Reservations are
    // consumed only by their own snapshot, clients are capped, and the
    // present owner keeps a reserved slice.
    {
        constexpr unsigned Cap=BdwExecQueue::Capacity,Shared=Cap-BdwSubmissionQueue::PresentReserve,Client=BdwSubmissionQueue::ClientLimit;
        BdwSubmissionQueue service;assert(service.Init(true));
        std::vector<BdwExecSnapshot*> queued;
        auto make=[&](uint64_t owner){auto* s=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(s);BdwExecSnapshotSetOrigin(s,123,0,owner);return s;};
        // Reserve, publish and admit one snapshot the way the ioctl does.
        auto admit=[&](uint64_t owner,uint64_t present)->int64_t{
            BdwSubmissionPreparation entry{};const auto r=service.ReservePreparation(owner,present,entry);
            if(r){if(r==-11)service.EndPreparation(entry);return r;}
            auto* s=make(owner);__atomic_store_n(&entry.snapshot,s,__ATOMIC_RELEASE);
            const auto submitted=service.Submit(s);service.EndPreparation(entry);
            if(submitted)assert(BdwExecSnapshotRelease(s,false));else queued.push_back(s);
            return submitted;
        };
        auto drainOne=[&]{uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && service.Finish(id,true,true));};
        // One client alone is capped at ClientLimit even with no present owner.
        for(unsigned i=0;i<Client;++i)assert(!admit(76,0));
        assert(admit(76,0)==-11);
        auto stats=service.SpaceStats();
        assert(stats.occupied==Client && !stats.reserved && !stats.waiters && stats.waits==1 && stats.abandoned==1);
        // A second client fills the shared slice; the third is held back.
        for(unsigned i=0;i<Shared-Client;++i)assert(!admit(77,50));
        assert(admit(77,50)==-11 && admit(78,50)==-11);
        // Without an attached present owner nothing is held back...
        assert(!admit(78,0));
        // ...and the present owner may use the reserved slice.
        for(unsigned i=Shared+1;i<Cap;++i)assert(!admit(50,50));
        assert(service.SpaceStats().occupied==Cap && admit(50,50)==-11);
        // Unreserved (kernel-internal) admission fails as before when full.
        auto* extra=make(50);(void)BdwTakeRefusal();
        assert(service.Submit(extra)==-16 && BdwTakeRefusal());assert(BdwExecSnapshotRelease(extra,false));
        // A registered waiter is woken only by a freed slot. Finish with no
        // waiter issues no Space signal (no added per-job cost).
        BdwSubmissionPreparation waiter{};
        uint64_t seen=BdwGpuEventGeneration(BdwGpuEvent::Space);
        assert(service.ReservePreparation(50,50,waiter)==-11 && waiter.waiting && service.SpaceStats().waiters==1);
        assert(BdwGpuEventGeneration(BdwGpuEvent::Space)==seen);
        drainOne();assert(BdwGpuEventGeneration(BdwGpuEvent::Space)!=seen && service.SpaceStats().signals==1);
        assert(!service.ReservePreparation(50,50,waiter) && waiter.reserved && !waiter.waiting);
        stats=service.SpaceStats();assert(stats.reserved==1 && !stats.waiters && stats.granted==1 && stats.occupied==Cap-1);
        // The reserved slot is not available to an unreserved caller, but is
        // to the snapshot its entry publishes.
        extra=make(50);assert(service.Submit(extra)==-16);(void)BdwTakeRefusal();
        __atomic_store_n(&waiter.snapshot,extra,__ATOMIC_RELEASE);
        assert(!service.Submit(extra) && !waiter.reserved);queued.push_back(extra);
        service.EndPreparation(waiter);
        stats=service.SpaceStats();assert(!stats.reserved && stats.occupied==Cap);
        // An unconsumed reservation is returned (and wakes waiters) on end.
        seen=BdwGpuEventGeneration(BdwGpuEvent::Space);drainOne();
        assert(BdwGpuEventGeneration(BdwGpuEvent::Space)==seen); // nobody waiting
        BdwSubmissionPreparation held{},blocked{};
        assert(!service.ReservePreparation(50,50,held) && service.ReservePreparation(50,50,blocked)==-11);
        seen=BdwGpuEventGeneration(BdwGpuEvent::Space);service.EndPreparation(held);
        assert(BdwGpuEventGeneration(BdwGpuEvent::Space)!=seen);
        assert(!service.ReservePreparation(50,50,blocked));service.EndPreparation(blocked);
        // Frozen and poisoned refusals end a wait immediately.
        BdwSubmissionPreparation frozen{};assert(service.ReservePreparation(77,50,frozen)==-11);
        BdwExecOwnerWork work{};assert(service.FreezeOwner(77,work) && work.queued==Shared-Client);
        assert(service.ReservePreparation(77,50,frozen)==-16 && !frozen.waiting && !frozen.reserved);
        assert(service.SpaceStats().refused==1 && service.ThawOwner(77));(void)BdwTakeRefusal();
        // Drain; afterwards every counter balances.
        for(unsigned i=0;i<Cap-1;++i)drainOne();
        uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(!service.Take(id,item));
        stats=service.SpaceStats();assert(!stats.occupied && !stats.reserved && !stats.waiters);
        assert(stats.waits==stats.granted+stats.refused+stats.abandoned);
    }
    // A handoff (present) submission: a full queue refuses before arming the
    // ticket, so it stays Reserved; a reservation always admits it.
    {
        BdwSubmissionQueue service;assert(service.Init(true));
        auto* output=BdwGpuFileGetBuffer(f,protectedHandle);assert(output);
        BdwHandoffResources h{};HandoffTicket ticket{};
        assert(HandoffAttach(h.policy,50) && BdwHandoffReserve(h,50,7,9,output,331,ticket));
        BdwSubmissionPreparation reservation{};assert(!service.ReservePreparation(50,50,reservation));
        std::vector<BdwExecSnapshot*> fill;
        for(unsigned i=0;i+1<BdwExecQueue::Capacity;++i){auto* s=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(s);
            BdwExecSnapshotSetOrigin(s,123,0,77);assert(!service.Submit(s));fill.push_back(s);}
        auto* present=BdwExecSnapshotCreate(f,protectedExec,2,0,8,64);auto* signal=BdwFenceCreate();assert(present && signal);
        BdwExecSnapshotSetOrigin(present,123,0,50);assert(BdwExecSnapshotAddSignalFence(present,signal));
        auto* other=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(other);BdwExecSnapshotSetOrigin(other,123,0,77);
        assert(service.Submit(other)==-16);assert(BdwExecSnapshotRelease(other,false));(void)BdwTakeRefusal();
        // Without its reservation the present job is refused unarmed.
        assert(service.SubmitHandoff(h,50,ticket,present,signal,331)==-16);
        assert(h.policy.slots[ticket.slot].state==HandoffSlotState::Reserved);(void)BdwTakeRefusal();
        __atomic_store_n(&reservation.snapshot,present,__ATOMIC_RELEASE);
        assert(!service.SubmitHandoff(h,50,ticket,present,signal,331) && !reservation.reserved);
        service.EndPreparation(reservation);
        uint64_t id=0;BdwExecSnapshot* item=nullptr;
        for(unsigned i=0;i<BdwExecQueue::Capacity;++i){assert(service.Take(id,item) && service.Finish(id,true,true));}
        assert(BdwHandoffObserve(h,ticket)==1 && BdwHandoffTake(h,ticket,7,9) && BdwHandoffFinish(h,ticket));
        BdwHandoffDetach(h,50);BdwFenceUnref(signal);BdwGpuBufferUnref(output);
        assert(!service.SpaceStats().occupied);
    }
    // The real execbuffer path: it sleeps (with no reservation or snapshot
    // held) until a slot frees, returns EINTR on a signal without leaking,
    // and reports a queue that frees nothing for 10 s.
    {
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        RawObject objects[]={{replacement,0,0,4096,0x20000,16,0,0},{next,0,0,4096,0x10000,20,0,0}};
        RawExec request{reinterpret_cast<uint64_t>(objects),2,8,64,0,0,0,0,(1u<<11)|(1u<<18),0,0}; // batch first
        struct SpaceUser {BdwSubmissionQueue queue;uint64_t present=0,now=0;unsigned sleeps=0,drainAt=0,interruptAt=0;};
        static SpaceUser space{};assert(space.queue.Init(true));
        BdwI915UserAccess user{&space,
            [](void*,void* dst,uint64_t src,uint64_t n){std::memcpy(dst,reinterpret_cast<void*>(src),n);return true;},
            [](void*,uint64_t,uint64_t){return true;},
            [](void*,uint64_t dst,const void* src,uint64_t n){std::memcpy(reinterpret_cast<void*>(dst),src,n);return true;},
            [](void* c){return static_cast<SpaceUser*>(c)->now;},
            [](void* c,uint64_t n){auto& s=*static_cast<SpaceUser*>(c);s.now+=n;++s.sleeps;
                if(s.drainAt && s.sleeps==s.drainAt){uint64_t id=0;BdwExecSnapshot* item=nullptr;
                    assert(s.queue.Take(id,item) && s.queue.Finish(id,true,true));}
                return !(s.interruptAt && s.sleeps>=s.interruptAt);}};
        user.submit=[](void* c,BdwExecSnapshot* s)->int64_t{return static_cast<SpaceUser*>(c)->queue.Submit(s);};
        user.beginExec=[](void* c,uint64_t owner,BdwSubmissionPreparation& e)->int64_t{
            auto& s=*static_cast<SpaceUser*>(c);return s.queue.ReservePreparation(owner,s.present,e);};
        user.endExec=[](void* c,BdwSubmissionPreparation& e){static_cast<SpaceUser*>(c)->queue.EndPreparation(e);};
        user.renderExperiment=true;user.submitterIncarnation=76;
        auto ioctl=[&]{return BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user);};
        for(unsigned i=0;i<BdwSubmissionQueue::ClientLimit;++i)assert(!ioctl());
        assert(!space.sleeps);
        // Full for this client: one sleep, the worker frees a slot, admitted.
        space.drainAt=1;assert(!ioctl() && space.sleeps==1);space.drainAt=0;
        auto stats=space.queue.SpaceStats();
        assert(stats.waits==1 && stats.granted==1 && stats.signals==1 && !stats.reserved && !stats.waiters);
        assert(stats.occupied==BdwSubmissionQueue::ClientLimit);
        // A signal while waiting: EINTR, nothing reserved, nothing logged.
        (void)BdwTakeRefusal();space.sleeps=0;space.interruptAt=3;
        assert(ioctl()==-4 && space.sleeps==3 && !BdwTakeRefusal());space.interruptAt=0;
        stats=space.queue.SpaceStats();
        assert(stats.abandoned==1 && !stats.reserved && !stats.waiters && stats.occupied==BdwSubmissionQueue::ClientLimit);
        // A wedged queue (no slot freed for 10 s) is reported, not waited on forever.
        space.sleeps=0;assert(ioctl()==-16 && space.sleeps==10000);
        const char* why=BdwTakeRefusal();assert(why && std::strstr(why,"freed no slot"));
        stats=space.queue.SpaceStats();assert(stats.abandoned==2 && !stats.reserved && !stats.waiters);
        // Drained, the queue holds no stale reservation and the buffers are idle.
        for(unsigned i=0;i<BdwSubmissionQueue::ClientLimit;++i){uint64_t id=0;BdwExecSnapshot* item=nullptr;
            assert(space.queue.Take(id,item) && space.queue.Finish(id,true,true));}
        stats=space.queue.SpaceStats();assert(!stats.occupied && !stats.reserved && !stats.waiters);
        auto* batch=BdwGpuFileGetBuffer(f,next);assert(batch && !BdwGpuBufferGpuUses(batch));BdwGpuBufferUnref(batch);
    }
    // Concurrent submitters against a real worker thread: every execbuffer
    // eventually succeeds, and the accounting balances.
    {
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        RawObject objects[]={{replacement,0,0,4096,0x20000,16,0,0},{next,0,0,4096,0x10000,20,0,0}};
        RawExec request{reinterpret_cast<uint64_t>(objects),2,8,64,0,0,0,0,(1u<<11)|(1u<<18),0,0}; // batch first
        struct Shared {BdwSubmissionQueue queue;std::atomic<bool> stop{false};std::atomic<uint64_t> done{0};};
        static Shared shared{};assert(shared.queue.Init(true));
        std::thread worker([&]{while(!shared.stop.load(std::memory_order_acquire)){uint64_t id=0;BdwExecSnapshot* item=nullptr;
            if(shared.queue.Take(id,item)){std::this_thread::sleep_for(std::chrono::microseconds(20));assert(shared.queue.Finish(id,true,true));
                shared.done.fetch_add(1,std::memory_order_relaxed);}else std::this_thread::yield();}});
        constexpr unsigned Threads=4,PerThread=60;std::atomic<unsigned> failures{0};
        std::vector<std::thread> clients;
        for(unsigned t=0;t<Threads;++t)clients.emplace_back([&,t]{
            BdwI915UserAccess user{&shared,
                [](void*,void* dst,uint64_t src,uint64_t n){std::memcpy(dst,reinterpret_cast<void*>(src),n);return true;},
                [](void*,uint64_t,uint64_t){return true;},
                [](void*,uint64_t dst,const void* src,uint64_t n){std::memcpy(reinterpret_cast<void*>(dst),src,n);return true;},
                [](void*){return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());},
                [](void*,uint64_t){std::this_thread::sleep_for(std::chrono::microseconds(50));return true;}};
            user.submit=[](void* c,BdwExecSnapshot* s)->int64_t{return static_cast<Shared*>(c)->queue.Submit(s);};
            user.beginExec=[](void* c,uint64_t owner,BdwSubmissionPreparation& e)->int64_t{
                return static_cast<Shared*>(c)->queue.ReservePreparation(owner,90,e);};
            user.endExec=[](void* c,BdwSubmissionPreparation& e){static_cast<Shared*>(c)->queue.EndPreparation(e);};
            user.renderExperiment=true;user.submitterIncarnation=t==0?90:80+t; // thread 0 is the present owner
            for(unsigned i=0;i<PerThread;++i)
                if(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(request)),reinterpret_cast<uint64_t>(&request),user))failures.fetch_add(1);
        });
        for(auto& c:clients)c.join();
        while(shared.done.load(std::memory_order_relaxed)<Threads*PerThread)std::this_thread::yield();
        shared.stop.store(true,std::memory_order_release);worker.join();
        const auto stats=shared.queue.SpaceStats();
        assert(!failures.load() && !stats.occupied && !stats.reserved && !stats.waiters && stats.waits>0);
        assert(stats.waits==stats.granted+stats.refused+stats.abandoned && !stats.refused && !stats.abandoned);
    }
    assert(BdwGpuFileCloseBuffer(f,protectedHandle) && BdwGpuFileCloseBuffer(other,protectedAlias));
    BdwGpuBufferUnref(protectedOutput);
    {
        auto* buffer=BdwGpuFileGetBuffer(f,next);assert(buffer);
        auto* p0=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(buffer,0));
        auto* p1=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(buffer,1));assert(p0 && p1);
        for(unsigned i=0;i<8;++i)p0[4088+i]=uint8_t(i+1);
        for(unsigned i=0;i<24;++i)p1[i]=uint8_t(i+9);
        BdwExecObjectInput input{next,0x10000,4096,16};
        auto* sampleSnapshot=BdwExecSnapshotCreate(f,&input,1,0,4088,19);assert(sampleSnapshot);
        auto sample=BdwExecSnapshotBatchSample(sampleSnapshot);
        assert(sample.bytes==19 && sample.words[0]==0x04030201 && sample.words[1]==0x08070605 &&
               sample.words[2]==0x0c0b0a09 && sample.words[4]==0x00131211 && !sample.words[5]);
        p0[4088]=0xff;p1[0]=0xff;auto retained=BdwExecSnapshotBatchSample(sampleSnapshot);
        assert(retained.words[0]==sample.words[0] && retained.words[2]==sample.words[2]);
        auto current=BdwExecSnapshotCurrentBatchSample(sampleSnapshot);
        assert(current.bytes==19 && current.words[0]==0x040302ff && current.words[2]==0x0c0b0aff);
        assert(!BdwExecSnapshotCurrentBatchSample(nullptr).bytes);
        assert(BdwExecSnapshotRelease(sampleSnapshot,false));BdwGpuBufferUnref(buffer);
    }
    {
        auto* buffer=BdwGpuFileGetBuffer(f,replacement);assert(buffer);
        auto* data=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(buffer,0));assert(data);
        data[0]=0x43;data[127]=0x9a;
        BdwExecObjectInput inputs[]={{replacement,0x20000,4096,16|128},{next,0x10000,4096,16|4}};
        auto* snapshot=BdwExecSnapshotCreate(f,inputs,2,0,0,8);assert(snapshot);
        data[0]=0xa5;BdwGpuCapture capture{};BdwExecSnapshotCapture(snapshot,capture);
        assert(capture.version==4 && capture.requested==1 && capture.count==1 && capture.entries[0].address==0x20000 &&
               capture.entries[0].size==4096 && capture.entries[0].bytes==4096 && capture.entries[0].data[0]==0xa5 && capture.entries[0].data[127]==0x9a);
        assert(BdwExecSnapshotRelease(snapshot,false));BdwGpuBufferUnref(buffer);
    }
    {
        auto* buffer=BdwGpuFileGetBuffer(f,next);assert(buffer);
        auto* p0=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(buffer,0));
        auto* p1=reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(buffer,1));assert(p0 && p1);
        p0[4095]=0x3c;p1[0]=0x5a;p1[4095]=0xa7;
        BdwExecObjectInput input{next,0x10000,4096,16|128};
        auto* snapshot=BdwExecSnapshotCreate(f,&input,1,0,0,8);assert(snapshot);
        BdwGpuCapture capture{};BdwExecSnapshotCapture(snapshot,capture);
        assert(capture.count==1 && capture.entries[0].bytes==8192 && capture.entries[0].data[4095]==0x3c &&
               capture.entries[0].data[4096]==0x5a && capture.entries[0].data[8191]==0xa7);
        assert(BdwExecSnapshotRelease(snapshot,false));BdwGpuBufferUnref(buffer);
    }
    {
        // A transferred timeline point waits for both the original destination
        // point and the immutable source, even after either object is reset.
        BdwTimelineSync timeline;assert(timeline.Init());
        auto* prior=timeline.Prepare(1);assert(prior && timeline.Publish(prior));
        auto* source=BdwFenceCreate();assert(source);
        auto* joined=timeline.Prepare(2,source);assert(joined && BdwFenceComplete(joined,true) && timeline.Publish(joined));
        assert(!BdwFenceState(joined) && !timeline.Query(false) && timeline.Query(true)==2);
        assert(BdwFenceComplete(source,true) && !BdwFenceState(joined));
        assert(BdwFenceComplete(prior,true) && BdwFenceState(joined)==1 && timeline.Query(false)==2);
        timeline.Close();BdwFenceUnref(prior);BdwFenceUnref(source);BdwFenceUnref(joined);
        BdwTimelineSync failures;assert(failures.Init());source=BdwFenceCreate();assert(source);
        joined=failures.Prepare(7,source);assert(joined && BdwFenceComplete(joined,true) && failures.Publish(joined));
        assert(BdwFenceComplete(source,false) && BdwFenceState(joined)==2 && failures.Query(false)==7);
        failures.Close();BdwFenceUnref(source);BdwFenceUnref(joined);
        auto* leaf=BdwFenceCreate();assert(leaf);BdwFenceRef(leaf);auto* chain=leaf;
        for(unsigned i=0;i<256;++i){auto* nextFence=BdwFenceCreate(true,nullptr,0,chain);assert(nextFence);BdwFenceUnref(chain);chain=nextFence;}
        assert(!BdwFenceState(chain));assert(BdwFenceComplete(leaf,true));
        failHeapOnce=true;assert(!BdwFenceState(chain) && !failHeapOnce);
        assert(BdwFenceState(chain)==1);BdwFenceUnref(chain);BdwFenceUnref(leaf);
        leaf=BdwFenceCreate();assert(leaf);BdwFenceRef(leaf);chain=leaf;
        for(unsigned i=0;i<128;++i){auto* prior=BdwFenceCreate(true);assert(prior);
            auto* nextFence=BdwFenceCreate(true,prior,0,chain);assert(nextFence);
            BdwFenceUnref(prior);BdwFenceUnref(chain);chain=nextFence;}
        assert(!BdwFenceState(chain));assert(BdwFenceComplete(leaf,false));
        assert(BdwFenceState(chain)==2);BdwFenceUnref(chain);BdwFenceUnref(leaf);
        // Each node shares both edges with the prior node. Checking a finished
        // graph must reuse resolved subgraphs rather than visit 2^80 paths.
        chain=BdwFenceCreate(true);assert(chain);
        for(unsigned i=0;i<80;++i){auto* nextFence=BdwFenceCreate(true,chain,0,chain);assert(nextFence);
            BdwFenceUnref(chain);chain=nextFence;}
        assert(BdwFenceState(chain)==1);BdwFenceUnref(chain);
    }
    {
        // A later timeline point cannot complete while its predecessor is
        // pending, even if the later GPU operation retires first.
        auto* first=BdwFenceCreate();auto* later=BdwFenceCreate(false,first);assert(first && later);
        assert(BdwFenceComplete(later,true) && BdwFenceState(later)==0);
        assert(BdwFenceComplete(first,true) && BdwFenceState(later)==1);
        BdwFenceUnref(first);BdwFenceUnref(later);
        first=BdwFenceCreate();later=BdwFenceCreate(false,first);assert(first && later);
        assert(BdwFenceComplete(first,false) && BdwFenceState(later)==0);
        assert(BdwFenceComplete(later,true) && BdwFenceState(later)==2);
        BdwFenceUnref(first);BdwFenceUnref(later);
    }
    {
        // Lookup returns the earliest submitted point satisfying a wait;
        // a racing preparation must not overwrite the published chain.
        BdwTimelineSync timeline;assert(timeline.Init());
        auto* five=timeline.Prepare(5);auto* stale=timeline.Prepare(7);assert(five && stale);
        assert(timeline.Publish(five) && !timeline.Publish(stale));BdwFenceUnref(stale);
        auto* ten=timeline.Prepare(10);assert(ten && timeline.Publish(ten));
        assert(timeline.Query(true)==10 && timeline.Query(false)==0);
        auto* current=timeline.Find(0);assert(current==ten);BdwFenceUnref(current);
        assert(!timeline.Find(11));
        auto* found=timeline.Find(4);assert(found==five);BdwFenceUnref(found);
        found=timeline.Find(6);assert(found==ten);BdwFenceUnref(found);
        assert(BdwFenceComplete(ten,true) && BdwFenceState(ten)==0);
        assert(timeline.Query(false)==0);
        assert(BdwFenceComplete(five,true) && BdwFenceState(ten)==1 && timeline.Query(false)==10);
        auto* eleven=timeline.Prepare(11);assert(eleven && timeline.Publish(eleven));
        found=timeline.Find(4);assert(found && BdwFenceState(found)==1);BdwFenceUnref(found);
        BdwFenceUnref(eleven);
        timeline.Close();assert(BdwFenceState(ten)==1);BdwFenceUnref(five);BdwFenceUnref(ten);
    }
    {
        // An out-of-order insertion starts a new chain context; it must not
        // resolve a wait using the older fence even if its point is larger.
        BdwTimelineSync timeline;assert(timeline.Init());
        auto* old=timeline.Prepare(9);assert(old && timeline.Publish(old));
        auto* next=timeline.Prepare(3);assert(next && next->point==9 && timeline.Publish(next));
        auto* found=timeline.Find(3);assert(found==next);BdwFenceUnref(found);
        assert(BdwFenceComplete(old,true) && timeline.Query(false)==0 && !BdwFenceState(next));
        assert(BdwFenceComplete(next,true) && timeline.Query(false)==9);
        timeline.Close();BdwFenceUnref(old);BdwFenceUnref(next);
    }
    {
        // Destroying a sync handle does not revoke timeline references held
        // by an already admitted operation or a caller retaining the object.
        const auto id=BdwGpuFileCreateSync(f,false);assert(id);
        auto* sync=BdwGpuFileGetSync(f,id);assert(sync);
        const auto alias=BdwGpuFileImportSync(f,sync);assert(alias && alias!=id);
        auto* point=BdwGpuSyncPrepareTimeline(sync,9);assert(point && BdwGpuSyncPublishTimeline(sync,point));
        auto* binary=BdwGpuSyncAcquire(sync);assert(binary==point);BdwFenceUnref(binary);
        assert(BdwGpuFileDestroySync(f,id) && !BdwGpuFileGetSync(f,id));
        auto* aliasRef=BdwGpuFileGetSync(f,alias);assert(aliasRef==sync);BdwGpuSyncUnref(aliasRef);
        assert(BdwGpuFileDestroySync(f,alias));
        auto* held=BdwGpuSyncFindTimeline(sync,9);assert(held==point);
        BdwGpuSyncUnref(sync);assert(BdwFenceComplete(point,true) && BdwFenceState(held)==1);
        BdwFenceUnref(point);BdwFenceUnref(held);
    }
    {
        const auto id=BdwGpuFileCreateSync(f,true);auto* sync=BdwGpuFileGetSync(f,id);assert(sync);
        auto* point=BdwGpuSyncPrepareTimeline(sync,3);assert(point && BdwGpuSyncPublishTimeline(sync,point));
        auto* binary=BdwGpuSyncAcquire(sync);assert(binary==point);BdwFenceUnref(binary);
        assert(BdwGpuSyncReplace(sync,nullptr) && !BdwGpuSyncAcquire(sync) && !BdwGpuSyncFindTimeline(sync,3));
        BdwFenceUnref(point);BdwGpuSyncUnref(sync);assert(BdwGpuFileDestroySync(f,id));
    }
    {
        // The exported snapshot joins existing producer work only. A later
        // consumer waiting on it must not become its own dependency.
        auto* buffer=BdwGpuFileGetBuffer(f,next);assert(buffer);
        BdwExecQueue queue;auto* idle=queue.AcquireBufferFence(buffer);assert(idle && BdwFenceState(idle)==1);BdwFenceUnref(idle);
        auto* a=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* b=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* consumer=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(a && b && consumer);
        uint64_t aid=0,bid=0,cid=0,current=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(1,a,aid) && queue.Enqueue(1,b,bid));
        auto* fence=queue.AcquireBufferFence(buffer);assert(fence && !BdwFenceState(fence));
        assert(BdwExecSnapshotAddWaitFence(consumer,fence) && queue.Enqueue(1,consumer,cid));
        assert(queue.StartNext(current,item) && current==aid && queue.Finish(aid,true,true));
        assert(!BdwFenceState(fence));
        assert(queue.StartNext(current,item) && current==bid && queue.Finish(bid,true,true));
        assert(BdwFenceState(fence)==1);
        assert(queue.StartNext(current,item) && current==cid && queue.Finish(cid,true,true));
        BdwExecRequestState state{};
        assert(queue.Reap(1,aid,state)==a && BdwExecSnapshotRelease(a,false));
        assert(queue.Reap(1,bid,state)==b && BdwExecSnapshotRelease(b,false));
        assert(queue.Reap(1,cid,state)==consumer && BdwExecSnapshotRelease(consumer,false));
        BdwFenceUnref(fence);
        assert(BdwGpuBufferBeginGpuUse(buffer) && !queue.AcquireBufferFence(buffer));
        assert(BdwGpuBufferEndGpuUse(buffer));
        auto* cancelled=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(cancelled);
        uint64_t cancelledId=0;assert(queue.Enqueue(1,cancelled,cancelledId));
        auto* failed=queue.AcquireBufferFence(buffer);assert(failed && !BdwFenceState(failed));
        assert(queue.Cancel(1,cancelledId) && BdwFenceState(failed)==2);
        assert(queue.Reap(1,cancelledId,state)==cancelled && BdwExecSnapshotRelease(cancelled,false));
        BdwFenceUnref(failed);BdwGpuBufferUnref(buffer);
    }
    {
        auto* buffer=BdwGpuFileGetBuffer(f,next);assert(buffer);
        BdwSubmissionQueue queue;BdwSubmissionPreparation preparing{};
        assert(queue.Init(true) && !queue.BeginPreparation(7,preparing));
        assert(!queue.AcquireBufferFence(buffer));
        queue.EndPreparation(preparing);
        auto* fence=queue.AcquireBufferFence(buffer);assert(fence && BdwFenceState(fence)==1);
        BdwFenceUnref(fence);BdwGpuBufferUnref(buffer);
    }
    {
        BdwBinarySync sync;assert(sync.Init() && !sync.Acquire());
        auto* a=BdwFenceCreate();auto* b=BdwFenceCreate();assert(a && b && sync.Replace(a));
        auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(snapshot);
        assert(BdwExecSnapshotObjectCount(snapshot)==2 && BdwExecSnapshotPageCount(snapshot)==3 &&
               BdwExecSnapshotBatchAddress(snapshot)==0x20008 && BdwExecSnapshotBatchLength(snapshot)==64);
        assert(BdwExecSnapshotAddSignalFence(snapshot,a) && !BdwExecSnapshotAddSignalFence(snapshot,a));
        BdwExecQueue queue;uint64_t id=0,active=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(1,snapshot,id) && sync.Replace(b));
        auto* current=sync.Acquire();assert(current==b && !BdwFenceState(current));BdwFenceUnref(current);
        assert(queue.StartNext(active,item) && active==id && queue.Finish(id,true,true));
        assert(BdwFenceState(a)==1 && BdwFenceState(b)==0 && !BdwFenceComplete(a,true));
        BdwExecRequestState state{};assert(queue.Reap(1,id,state)==snapshot && BdwExecSnapshotRelease(snapshot,false));
        assert(sync.Replace(nullptr) && !sync.Acquire());sync.Close();BdwFenceUnref(a);BdwFenceUnref(b);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* a=BdwFenceCreate();auto* b=BdwFenceCreate();assert(a && b);
        auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(first && second);
        assert(BdwExecSnapshotAddSignalFence(first,a) && BdwExecSnapshotAddSignalFence(second,b));
        BdwExecQueue queue;uint64_t one=0,two=0,active=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(1,first,one) && queue.Enqueue(1,second,two) && queue.StartNext(active,item));
        auto* buffer=BdwGpuFileGetBuffer(f,next);assert(buffer);
        auto* joined=queue.AcquireBufferFence(buffer);assert(joined && !BdwFenceState(joined));
        assert(queue.Finish(one,false,false) && queue.Poisoned());
        assert(!BdwFenceState(joined) && !queue.AcquireBufferFence(buffer));
        assert(BdwFenceState(a)==0 && BdwFenceState(b)==2); // uncertain active work stays pending
        BdwExecRequestState state{};assert(queue.Reap(1,two,state)==second && BdwExecSnapshotRelease(second,false));
        // Active quarantined snapshot intentionally remains owned until recovery.
        BdwFenceUnref(joined);BdwGpuBufferUnref(buffer);BdwFenceUnref(a);BdwFenceUnref(b);_exit(0);}
        int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    }
    {
        auto* batch=BdwGpuFileGetBuffer(f,replacement);assert(batch);
        auto* words=reinterpret_cast<uint32_t*>(BdwGpuBufferPageKernelAddress(batch,0));assert(words);
        words[0]=0x10000002;words[1]=0x10000;words[2]=0;words[3]=0x12345678;words[4]=0x05000000;words[5]=0;
        auto* s=BdwExecSnapshotCreate(f,exec,2,0,0,24);assert(s);
        words[0]=0x11000002;assert(!BdwExecSnapshotShadowStoreProbe(s));words[0]=0x10000002;
        words[1]=0x20000;assert(!BdwExecSnapshotShadowStoreProbe(s));words[1]=0x10001;
        assert(!BdwExecSnapshotShadowStoreProbe(s));words[1]=0x10000;
        words[2]=1;assert(!BdwExecSnapshotShadowStoreProbe(s));words[2]=0;
        words[5]=1;assert(!BdwExecSnapshotShadowStoreProbe(s));words[5]=0;
        assert(BdwExecSnapshotShadowStoreProbe(s) && !BdwExecSnapshotShadowStoreProbe(s));
        auto* shadow=reinterpret_cast<const uint32_t*>(BdwExecSnapshotTestBatchKernelAddress(s));
        assert(shadow && shadow!=words && shadow[0]==0x10000002 && shadow[1]==0x10000 && shadow[3]==0x12345678);
        auto batchSample=BdwExecSnapshotBatchSample(s);
        assert(batchSample.bytes==24 && batchSample.words[0]==shadow[0] && batchSample.words[3]==shadow[3]);
        words[0]=0xdeadbeef;words[1]=0xfeed0000;words[3]=0;
        assert(shadow[0]==0x10000002 && shadow[1]==0x10000 && shadow[3]==0x12345678);
        assert(BdwExecSnapshotRelease(s,false));BdwGpuBufferUnref(batch);
    }
    {
        struct FairWorker {
            bool pending=true;unsigned calls=0;char order[10]{};
            static bool Launch(void*,void (*)(void*),void*,uint32_t){return true;}
            static void Sleep(void*){}
            static void Recover(void*){assert(false);}
            static BdwSubmissionOutcome Execute(void* p,BdwExecSnapshot*){auto& h=*static_cast<FairWorker*>(p);h.order[h.calls++]='R';return {true,true};}
            static bool Pending(void* p){return static_cast<FairWorker*>(p)->pending;}
            static bool Service(void* p,BdwSubmissionQueue&){auto& h=*static_cast<FairWorker*>(p);if(!h.pending)return false;h.pending=false;h.order[h.calls++]='B';return true;}
        } host;
        BdwSubmissionWorker worker;BdwSubmissionWorker::Hooks hooks{&host,FairWorker::Launch,FairWorker::Sleep,FairWorker::Execute,FairWorker::Recover,FairWorker::Service,FairWorker::Pending};
        assert(worker.Start(hooks,0) && !worker.ServiceFairness());
        auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(first);BdwExecSnapshotSetOrigin(first,123,0,101);
        assert(!worker.Submit(first));
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[0]=='B'); // default remains BCS-first
        assert(worker.SetServiceFairness(true) && worker.ServiceFairness());host.pending=true;
        auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(second);BdwExecSnapshotSetOrigin(second,123,0,101);
        assert(!worker.Submit(second));
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[1]=='R');
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[2]=='B'); // one bypass at most
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[3]=='R');
        assert(worker.Step()==BdwSubmissionStep::Idle && worker.SetServiceFairness(false) && !worker.ServiceFairness());
        // An unknown-origin submission must not bypass a waiting scanout.
        auto* unknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(unknown && !worker.Submit(unknown));
        host.pending=true;assert(worker.SetServiceFairness(true));
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[4]=='B');
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[5]=='R');
        // A known application is not ready until its input fence signals.
        auto* blocked=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* wait=BdwFenceCreate();
        assert(blocked && wait);BdwExecSnapshotSetOrigin(blocked,123,0,101);
        assert(BdwExecSnapshotAddWaitFence(blocked,wait) && !worker.Submit(blocked));
        host.pending=true;
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[6]=='B');
        assert(worker.Step()==BdwSubmissionStep::Idle && BdwFenceComplete(wait,true));
        assert(worker.Step()==BdwSubmissionStep::Finished && host.order[7]=='R');BdwFenceUnref(wait);
        uint64_t pending=0,bypass=0,noEligible=0,forced=0;
        worker.ServiceFairnessCounts(pending,bypass,noEligible,forced);
        assert(pending==5 && bypass==1 && noEligible==2 && forced==1);
    }
    {
        struct ContextWorker {
            unsigned calls=0;
            static bool Launch(void*,void (*)(void*),void*,uint32_t){return true;}
            static void Sleep(void*){}
            static void Recover(void*){assert(false);}
            static BdwSubmissionOutcome Execute(void* opaque,BdwExecSnapshot* snapshot){
                auto& self=*static_cast<ContextWorker*>(opaque);static uint32_t image[20*1024];bool present=false;
                auto* context=BdwExecSnapshotContext(snapshot);assert(context && BdwGpuContextBegin(context,image,present));
                if(self.calls==0){assert(!present);image[0]=11;}
                else if(self.calls==1){assert(!present);image[0]=22;}
                else {assert(present && image[0]==11);image[0]=33;}
                ++self.calls;assert(BdwGpuContextFinish(context,&image,true));return {true,true};
            }
        } host;
        auto idA=BdwGpuFileCreateContext(f),idB=BdwGpuFileCreateContext(f);assert(idA && idB);
        auto* a=BdwGpuFileGetContext(f,idA);auto* b=BdwGpuFileGetContext(f,idB);assert(a && b);
        BdwSubmissionWorker worker;BdwSubmissionWorker::Hooks hooks{&host,ContextWorker::Launch,ContextWorker::Sleep,ContextWorker::Execute,ContextWorker::Recover};
        assert(worker.Start(hooks,0));
        for(unsigned i=0;i<3;++i){auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(snapshot);
            assert(BdwExecSnapshotBindContext(snapshot,i==1?b:a) && worker.Submit(snapshot)==0);}
        assert(BdwGpuFileDestroyContext(f,idA) && BdwGpuFileDestroyContext(f,idB));
        BdwGpuContextUnref(a);BdwGpuContextUnref(b);
        assert(worker.Step()==BdwSubmissionStep::Finished && worker.Step()==BdwSubmissionStep::Finished &&
               worker.Step()==BdwSubmissionStep::Finished && host.calls==3);
    }
    {
        const pid_t child=fork();assert(child>=0);
        if(!child){
            struct ThreadHost {
                std::atomic<unsigned> executed{0};
                static bool Launch(void*,void (*entry)(void*),void* arg,uint32_t cpu){
                    if(cpu!=0)return false;std::thread([=](){entry(arg);}).detach();return true;}
                static void Sleep(void*){std::this_thread::sleep_for(std::chrono::milliseconds(1));}
                static BdwSubmissionOutcome Execute(void* c,BdwExecSnapshot*){
                    static_cast<ThreadHost*>(c)->executed.fetch_add(1,std::memory_order_release);return {true,true};}
                static void Recover(void*){_exit(2);}
            } host;
            BdwSubmissionWorker worker;BdwSubmissionWorker::Hooks hooks{&host,ThreadHost::Launch,ThreadHost::Sleep,ThreadHost::Execute,ThreadHost::Recover};
            auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);
            auto* watched=BdwGpuFileGetBuffer(f,replacement);
            assert(first && second && watched && worker.Start(hooks,0) && worker.Submit(first)==0 && worker.Submit(second)==0);
            for(unsigned i=0;i<5000 && (host.executed.load(std::memory_order_acquire)!=2 || BdwGpuBufferGpuUses(watched));++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(host.executed.load(std::memory_order_acquire)==2 && !BdwGpuBufferGpuUses(watched));
            _exit(0);
        }
        int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    }
    {
        FakeWorker host;BdwSubmissionWorker worker;auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(first && second);
        assert(worker.Submit(first)==-19 && worker.Start(host.Hooks(),0) && host.entry && host.argument==&worker && host.cpu==0);
        assert(!worker.Start(host.Hooks(),0) && worker.Submit(first)==0 && worker.Submit(second)==0);
        assert(worker.Step()==BdwSubmissionStep::Finished && worker.Step()==BdwSubmissionStep::Finished && host.executions==2);
        assert(worker.Step()==BdwSubmissionStep::Idle);
        FakeWorker failedHost;failedHost.launchOk=false;BdwSubmissionWorker failedWorker;
        assert(!failedWorker.Start(failedHost.Hooks(),0));
        auto* rejected=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(rejected);
        assert(failedWorker.Submit(rejected)==-19 && BdwExecSnapshotRelease(rejected,false));
    }
    {
        // Prompt wake: admitted work, a thaw and an explicit Wake signal the
        // worker; rejected work and a worker that never started do not.
        static unsigned wakes=0;wakes=0;
        FakeWorker host;BdwSubmissionWorker worker;auto hooks=host.Hooks();
        hooks.wakeGeneration=[](void*){return uint64_t{wakes};};
        hooks.idle=[](void*,uint64_t){};hooks.wake=[](void*){++wakes;};
        worker.Wake();assert(wakes==0);
        assert(worker.Start(hooks,0,true));
        auto* unowned=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(unowned);
        assert(worker.Submit(unowned)==-22 && wakes==0 && BdwExecSnapshotRelease(unowned,false));
        auto* owned=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(owned);
        BdwExecSnapshotSetOrigin(owned,7,0,41);assert(BdwExecSnapshotOwner(owned)==41);
        assert(worker.Submit(owned)==0 && wakes==1);
        BdwExecOwnerWork work{};assert(worker.FreezeOwner(41,work) && wakes==1);
        assert(worker.ThawOwner(41) && wakes==2 && !worker.ThawOwner(41) && wakes==2);
        worker.Wake();assert(wakes==3);
        assert(worker.Step()==BdwSubmissionStep::Finished && host.executions==1 && worker.Step()==BdwSubmissionStep::Idle);
    }
    {
        FakeWorker host;BdwSubmissionWorker worker;auto* wait=BdwFenceCreate();auto* done=BdwFenceCreate();
        auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(wait && done && snapshot);
        assert(BdwExecSnapshotAddWaitFence(snapshot,wait) && BdwExecSnapshotAddWaitFence(snapshot,wait));
        assert(BdwExecSnapshotAddSignalFence(snapshot,done) && worker.Start(host.Hooks(),0) && !worker.Submit(snapshot));
        assert(worker.Step()==BdwSubmissionStep::Idle && !host.executions && !BdwFenceState(done));
        assert(BdwFenceComplete(wait,true) && worker.Step()==BdwSubmissionStep::Finished);
        assert(host.executions==1 && BdwFenceState(done)==1);BdwFenceUnref(wait);BdwFenceUnref(done);
    }
    {
        auto* wait=BdwFenceCreate();auto* done=BdwFenceCreate();assert(wait && done);
        auto* blocked=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* ready=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(blocked && ready);
        assert(BdwExecSnapshotAddWaitFence(blocked,wait) && BdwExecSnapshotAddSignalFence(blocked,done));
        BdwExecQueue queue;uint64_t first=0,second=0,active=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(7,blocked,first) && queue.Enqueue(8,ready,second));
        assert(!queue.StartNext(active,item) && !queue.CancelBlocked(8,first) && !queue.CancelBlocked(8,second));
        assert(queue.CancelBlocked(7,first) && BdwFenceState(done)==2);
        assert(!queue.CancelBlocked(7,first) && queue.StartNext(active,item) && active==second && item==ready);
        assert(!queue.CancelBlocked(8,second) && queue.Finish(second,true,true));
        BdwExecRequestState state{};
        assert(queue.Reap(7,first,state)==blocked && state==BdwExecRequestState::Cancelled && BdwExecSnapshotRelease(blocked,false));
        assert(queue.Reap(8,second,state)==ready && state==BdwExecRequestState::Complete && BdwExecSnapshotRelease(ready,false));
        BdwFenceUnref(wait);BdwFenceUnref(done);
    }
    {pid_t child=fork();assert(child>=0);if(!child){
        auto* wait=BdwFenceCreate();auto* done=BdwFenceCreate();auto* s=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        assert(wait && done && s && BdwExecSnapshotAddWaitFence(s,wait) && BdwExecSnapshotAddSignalFence(s,done));
        BdwExecQueue queue;uint64_t id=0,active=0;BdwExecSnapshot* item=nullptr;
        assert(queue.Enqueue(7,s,id) && BdwFenceComplete(done,true));
        assert(!queue.CancelBlocked(7,id) && queue.Poisoned() && !queue.StartNext(active,item));
        BdwExecRequestView view{};assert(queue.Observe(7,id,view) && view.state==BdwExecRequestState::Quarantined);
        BdwExecRequestState state{};assert(!queue.Reap(7,id,state));_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
    {pid_t child=fork();assert(child>=0);if(!child){
        FakeWorker host;BdwSubmissionWorker worker;auto* wait=BdwFenceCreate();auto* done=BdwFenceCreate();
        auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(wait && done && snapshot);
        assert(BdwExecSnapshotAddWaitFence(snapshot,wait) && BdwExecSnapshotAddSignalFence(snapshot,done));
        assert(worker.Start(host.Hooks(),0) && !worker.Submit(snapshot) && BdwFenceComplete(wait,false));
        assert(worker.Step()==BdwSubmissionStep::Finished && !host.executions && BdwFenceState(done)==2);
        BdwFenceUnref(wait);BdwFenceUnref(done);_exit(0);}
        int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    }
    {
        BdwSubmissionQueue service;assert(service.Init() && !service.Init());
        auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(first && second);
        auto* watched=BdwGpuFileGetBuffer(f,replacement);assert(watched);
        assert(service.Submit(first)==0 && service.Submit(second)==0 && BdwGpuBufferGpuUses(watched)==2);
        uint64_t id=0;BdwExecSnapshot* item=nullptr;
        assert(service.Take(id,item) && item==first && !service.Take(id,item));
        assert(service.Finish(id,true,true) && BdwGpuBufferGpuUses(watched)==1);
        assert(service.Take(id,item) && item==second && service.Finish(id,true,true));
        assert(!BdwGpuBufferGpuUses(watched) && !service.Take(id,item));BdwGpuBufferUnref(watched);
    }
    {
        BdwSubmissionQueue service;assert(service.Init());
        auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* reused=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* unknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(first && reused && unknown);
        BdwExecSnapshotSetOrigin(first,123,0,100);BdwExecSnapshotSetOrigin(reused,123,0,101);
        assert(!service.Submit(first) && !service.Submit(reused) && !service.Submit(unknown));
        BdwExecOwnerWork work{};assert(!service.InspectOwner(0,work));
        assert(service.InspectOwner(100,work) && work.queued==1 && !work.active && work.unknown==1);
        assert(service.InspectOwner(101,work) && work.queued==1 && work.unknown==1);
        uint64_t id=0;BdwExecSnapshot* item=nullptr;assert(service.Take(id,item) && item==first);
        assert(service.InspectOwner(100,work) && !work.queued && work.active==1 && work.unknown==1);
        assert(service.Finish(id,true,true) && service.InspectOwner(100,work) && !work.queued && !work.active && work.unknown==1);
        assert(service.Take(id,item) && item==reused && service.Finish(id,true,true));
        assert(service.Take(id,item) && item==unknown && service.Finish(id,true,true));
        assert(service.InspectOwner(100,work) && !work.queued && !work.active && !work.unknown);
    }
    {
        BdwSubmissionQueue service;assert(service.Init());BdwExecOwnerWork work{};
        auto* existing=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(existing);
        BdwExecSnapshotSetOrigin(existing,123,0,100);assert(!service.Submit(existing));
        assert(service.FreezeOwner(100,work) && work.queued==1 && !service.FreezeOwner(101,work));
        auto* blocked=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* unknown=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* other=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(blocked && unknown && other);
        BdwExecSnapshotSetOrigin(blocked,123,0,100);BdwExecSnapshotSetOrigin(other,123,0,101);
        assert(service.Submit(blocked)==-16 && service.Submit(unknown)==-16 && !service.Submit(other));
        assert(BdwExecSnapshotRelease(blocked,false) && BdwExecSnapshotRelease(unknown,false));
        assert(!service.ThawOwner(101) && service.ThawOwner(100) && !service.ThawOwner(100));
        uint64_t id=0;BdwExecSnapshot* item=nullptr;
        assert(service.Take(id,item) && item==existing && service.Finish(id,true,true));
        assert(service.Take(id,item) && item==other && service.Finish(id,true,true));
    }
    for(unsigned iteration=0;iteration<32;++iteration){
        BdwSubmissionQueue service;assert(service.Init());auto* s=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(s);
        BdwExecSnapshotSetOrigin(s,123,0,100);std::atomic<bool> go{false};int64_t submitted=-99;bool frozen=false;BdwExecOwnerWork work{};
        std::thread submit([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();submitted=service.Submit(s);});
        std::thread freeze([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();frozen=service.FreezeOwner(100,work);});
        go.store(true,std::memory_order_release);submit.join();freeze.join();assert(frozen);
        if(!submitted){assert(work.queued==1);uint64_t id=0;BdwExecSnapshot* item=nullptr;
            assert(service.Take(id,item) && item==s && service.Finish(id,true,true));}
        else {assert(submitted==-16 && !work.queued && BdwExecSnapshotRelease(s,false));}
        assert(service.ThawOwner(100));
    }
    {
        BdwExecQueue full;BdwExecSnapshot* snapshots[32]{};uint64_t ids[32]{},unused=99;
        for(unsigned i=0;i<32;++i){snapshots[i]=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(snapshots[i] && full.Enqueue(1,snapshots[i],ids[i]));}
        auto* extra=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(extra);
        assert(!full.Enqueue(1,snapshots[0],unused) && unused==99);
        assert(!full.Enqueue(1,extra,unused) && unused==99);
        assert(full.Cancel(1,ids[0]));BdwExecRequestState status{};
        assert(full.Reap(1,ids[0],status)==snapshots[0] && status==BdwExecRequestState::Cancelled);
        assert(BdwExecSnapshotRelease(snapshots[0],false));
        assert(full.Enqueue(1,extra,unused) && unused>ids[31]);
        for(unsigned i=1;i<32;++i){assert(full.Cancel(1,ids[i]));assert(full.Reap(1,ids[i],status)==snapshots[i]);assert(BdwExecSnapshotRelease(snapshots[i],false));}
        assert(full.Cancel(1,unused) && full.Reap(1,unused,status)==extra && BdwExecSnapshotRelease(extra,false));
    }
    {
        BdwExecQueue queue;auto* first=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        auto* second=BdwExecSnapshotCreate(f,exec,2,0,8,64);auto* third=BdwExecSnapshotCreate(f,exec,2,0,8,64);
        assert(first && second && third);uint64_t a=0,b=0,c=0,active=0;BdwExecSnapshot* current=nullptr;
        assert(queue.Enqueue(7,first,a) && queue.Enqueue(8,second,b) && queue.Enqueue(7,third,c) && a<b && b<c);
        auto* queued=BdwGpuFileGetBuffer(f,replacement);assert(queued && BdwGpuBufferGpuUses(queued)==3);
        FakeUser waitUser;BdwI915UserAccess waitAccess{&waitUser,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        struct WaitQueued {uint32_t handle,flags;int64_t timeout;} wait{replacement,0,0};
        struct Busy {uint32_t handle,busy;} busy{replacement,0};
        const auto busyCmd=ioctlCommand(0x57,sizeof(busy));
        assert(!BdwIntelRenderIoctl(f,busyCmd,reinterpret_cast<uint64_t>(&busy),waitAccess) && busy.busy==0x10001);
        struct Advice {uint32_t handle,advice,retained;} advice{replacement,1,0};
        const auto adviceCmd=ioctlCommand(0x66,sizeof(advice));
        assert(!BdwIntelRenderIoctl(f,adviceCmd,reinterpret_cast<uint64_t>(&advice),waitAccess) && advice.retained==1);
        advice.advice=0;advice.retained=0;
        assert(!BdwIntelRenderIoctl(f,adviceCmd,reinterpret_cast<uint64_t>(&advice),waitAccess) && advice.retained==1);
        advice.advice=2;assert(BdwIntelRenderIoctl(f,adviceCmd,reinterpret_cast<uint64_t>(&advice),waitAccess)==-22);
        busy.handle=0;assert(BdwIntelRenderIoctl(f,busyCmd,reinterpret_cast<uint64_t>(&busy),waitAccess)==-2);busy.handle=replacement;
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x6c,sizeof(wait)),reinterpret_cast<uint64_t>(&wait),waitAccess)==-62);
        BdwExecRequestView view{};assert(!queue.Observe(8,a,view) && !queue.Cancel(8,a));
        assert(queue.Cancel(8,b) && queue.StartNext(active,current) && active==a && current==first);
        assert(!queue.StartNext(active,current) && !queue.Cancel(7,a));
        BdwExecRequestState state{};assert(!queue.Reap(7,a,state));
        assert(queue.Finish(a,true,true) && BdwGpuBufferGpuUses(queued)==1);
        assert(queue.Reap(7,a,state)==first && state==BdwExecRequestState::Complete);
        assert(BdwExecSnapshotRelease(first,false));
        assert(queue.Reap(8,b,state)==second && state==BdwExecRequestState::Cancelled && BdwExecSnapshotRelease(second,false));
        assert(queue.StartNext(active,current) && active==c && current==third && queue.Finish(c,true,true));
        assert(!BdwGpuBufferGpuUses(queued));
        assert(!BdwIntelRenderIoctl(f,busyCmd,reinterpret_cast<uint64_t>(&busy),waitAccess) && !busy.busy);
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x6c,sizeof(wait)),reinterpret_cast<uint64_t>(&wait),waitAccess)==0);
        assert(queue.Reap(7,c,state)==third && BdwExecSnapshotRelease(third,false));
        assert(!BdwGpuBufferGpuUses(queued));BdwGpuBufferUnref(queued);
    }
    {
        auto* failureFile=BdwGpuFileCreate();assert(failureFile);
        const auto activeHandle=BdwGpuFileCreateBuffer(failureFile,4096,rounded);
        const auto queuedHandle=BdwGpuFileCreateBuffer(failureFile,4096,rounded);
        BdwExecObjectInput activeObject{activeHandle,0x10000,4096,16};
        BdwExecObjectInput queuedObject{queuedHandle,0x20000,4096,16};
        auto* activeSnapshot=BdwExecSnapshotCreate(failureFile,&activeObject,1,0,0,8);
        auto* queuedSnapshot=BdwExecSnapshotCreate(failureFile,&queuedObject,1,0,0,8);
        const auto activeContextId=BdwGpuFileCreateContext(failureFile),queuedContextId=BdwGpuFileCreateContext(failureFile);
        auto* activeContext=BdwGpuFileGetContext(failureFile,activeContextId);auto* queuedContext=BdwGpuFileGetContext(failureFile,queuedContextId);
        assert(activeContext && queuedContext && BdwExecSnapshotBindContext(activeSnapshot,activeContext) && BdwExecSnapshotBindContext(queuedSnapshot,queuedContext));
        BdwExecQueue queue;uint64_t activeId=0,queuedId=0,currentId=0;BdwExecSnapshot* current=nullptr;
        assert(activeSnapshot && queuedSnapshot && queue.Enqueue(7,activeSnapshot,activeId) && queue.Enqueue(8,queuedSnapshot,queuedId));
        assert(queue.StartNext(currentId,current) && currentId==activeId && current==activeSnapshot);
        assert(queue.Finish(activeId,false,false) && queue.Poisoned());
        assert(BdwGpuContextLoss(activeContext)==1 && BdwGpuContextLoss(queuedContext)==2);
        BdwGpuContextUnref(activeContext);BdwGpuContextUnref(queuedContext);
        FakeUser waiter;BdwI915UserAccess access{&waiter,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        struct WaitFailed {uint32_t handle,flags;int64_t timeout;} wait{activeHandle,0,0};
        const auto waitCmd=ioctlCommand(0x6c,sizeof(wait));
        assert(BdwIntelRenderIoctl(failureFile,waitCmd,reinterpret_cast<uint64_t>(&wait),access)==-5);
        wait.handle=queuedHandle;assert(BdwIntelRenderIoctl(failureFile,waitCmd,reinterpret_cast<uint64_t>(&wait),access)==-5);
        BdwExecRequestView view{};BdwExecRequestState state{};
        assert(queue.Observe(8,queuedId,view) && view.state==BdwExecRequestState::Failed);
        assert(!queue.Reap(7,activeId,state) && !queue.StartNext(currentId,current));
        assert(queue.Reap(8,queuedId,state)==queuedSnapshot && BdwExecSnapshotRelease(queuedSnapshot,false));
        // Test teardown models out-of-band recovery; the ledger still
        // quarantines the active snapshot and never claims it was stopped.
        assert(BdwExecSnapshotRelease(activeSnapshot,true));BdwGpuFileUnref(failureFile);
    }
    {
        auto* failureFile=BdwGpuFileCreate();assert(failureFile);
        const auto a=BdwGpuFileCreateBuffer(failureFile,4096,rounded),b=BdwGpuFileCreateBuffer(failureFile,4096,rounded);
        BdwExecObjectInput inputs[]={{a,0x10000,4096,16},{b,0x20000,4096,16}};
        auto* first=BdwExecSnapshotCreate(failureFile,&inputs[0],1,0,0,8);
        auto* second=BdwExecSnapshotCreate(failureFile,&inputs[1],1,0,0,8);
        auto* firstBuffer=BdwGpuFileGetBuffer(failureFile,a);auto* secondBuffer=BdwGpuFileGetBuffer(failureFile,b);
        BdwSubmissionQueue service;assert(first && second && firstBuffer && secondBuffer && service.Init());
        assert(service.Submit(first)==0 && service.Submit(second)==0);
        uint64_t id=0;BdwExecSnapshot* active=nullptr;assert(service.Take(id,active) && active==first);
        assert(!service.Finish(id,false,false));
        assert(BdwGpuBufferGpuFailed(firstBuffer) && BdwGpuBufferGpuUses(firstBuffer)==1);
        assert(BdwGpuBufferGpuFailed(secondBuffer) && !BdwGpuBufferGpuUses(secondBuffer));
        auto* denied=BdwExecSnapshotCreate(failureFile,&inputs[1],1,0,0,8);assert(denied);
        assert(service.Submit(denied)==-5 && BdwExecSnapshotRelease(denied,false));
        // Out-of-band recovery is modeled only for teardown of the quarantined request.
        assert(BdwExecSnapshotRelease(first,true));BdwGpuBufferUnref(firstBuffer);BdwGpuBufferUnref(secondBuffer);BdwGpuFileUnref(failureFile);
    }
    {
        auto* failureFile=BdwGpuFileCreate();assert(failureFile);
        const auto a=BdwGpuFileCreateBuffer(failureFile,4096,rounded),b=BdwGpuFileCreateBuffer(failureFile,4096,rounded);
        BdwExecObjectInput inputs[]={{a,0x10000,4096,16},{b,0x20000,4096,16}};
        auto* first=BdwExecSnapshotCreate(failureFile,&inputs[0],1,0,0,8);
        auto* second=BdwExecSnapshotCreate(failureFile,&inputs[1],1,0,0,8);
        auto* queuedBuffer=BdwGpuFileGetBuffer(failureFile,b);FakeWorker host;host.success=host.safelyStopped=false;
        BdwSubmissionWorker worker;assert(first && second && queuedBuffer && worker.Start(host.Hooks(),0));
        assert(worker.Submit(first)==0 && worker.Submit(second)==0 && worker.Step()==BdwSubmissionStep::Recover);
        assert(BdwGpuBufferGpuFailed(queuedBuffer) && !BdwGpuBufferGpuUses(queuedBuffer));
        auto* rejected=BdwExecSnapshotCreate(failureFile,&inputs[1],1,0,0,8);assert(rejected);
        assert(worker.Submit(rejected)==-5 && BdwExecSnapshotRelease(rejected,false));
        assert(BdwExecSnapshotRelease(first,true));BdwGpuBufferUnref(queuedBuffer);BdwGpuFileUnref(failureFile);
    }
    {
        BdwExecObjectInput spaced[]={{replacement,0x20000,4096,16},{next,0x40010000,4096,16|64}};
        auto* snapshot=BdwExecSnapshotCreate(f,spaced,2,0,8,64);assert(snapshot);
        uint32_t count=0;assert(BdwExecSnapshotTableCount(snapshot,count) && count==6);
        TableAllocator failed;failed.failAt=4;BdwExecTables failedTables;
        assert(!failedTables.Prepare(failed,snapshot) && failed.freed==3);
        TableAllocator alloc,wrong;BdwExecTables tables;BdwPpgttMapping workspace[3]{};uint32_t ring[56]{};
        assert(tables.Prepare(alloc,snapshot) && tables.RootDma()==0x60000000ull);
        assert(tables.Inspect(alloc,[](const BdwOwnedPage* p,uint32_t n){return p && n==6;}));
        assert(!tables.Publish(alloc) && !tables.BeginUse(alloc));
        assert(tables.Build(alloc,snapshot,scratch,workspace,3,0x30000000,99,false,ring));
        assert(!workspace[0].writable && workspace[1].writable && workspace[2].writable);
        assert(!tables.Build(alloc,snapshot,scratch,workspace,2,0x30000000,99,false,ring));
        assert(!tables.Publish(alloc));
        assert(tables.Build(alloc,snapshot,scratch,workspace,3,0x30000000,99,false,ring));
        uint32_t status=99;assert(!tables.Publish(alloc));alloc.dmaStatus=3;
        assert(!tables.InspectDma(alloc,status) && status==3 && !tables.Publish(alloc));
        alloc.dmaStatus=0;assert(tables.InspectDma(alloc,status) && status==0);
        alloc.publishOk=false;assert(!tables.Publish(alloc));alloc.publishOk=true;
        assert(tables.Publish(alloc) && !tables.BeginUse(wrong) && tables.BeginUse(alloc));
        assert(!tables.ReleaseUnsubmitted(alloc) && !tables.ReleaseStopped(alloc,false));
        assert(tables.ReleaseStopped(alloc,true) && alloc.freed==6 && !tables.RootDma());
        assert(BdwExecSnapshotRelease(snapshot,false));
    }
    {
        // PPGTT table-set reuse (M5 part 1): exact-match adoption, mismatch,
        // invalidation of changed backing, checksum, eviction and kill switch.
        struct TrackingAllocator:TableAllocator {
            std::vector<BdwOwnedPage> live;
            bool alloc(BdwOwnedPage& p){if(!TableAllocator::alloc(p))return false;live.push_back(p);return true;}
            void free(BdwOwnedPage p){for(size_t i=0;i<live.size();++i)if(live[i].dma==p.dma){live.erase(live.begin()+long(i));break;}
                TableAllocator::free(p);}
            uint8_t* cpu(uint64_t dma){for(auto& p:live)if(p.dma==dma)return p.cpu;return nullptr;}
        };
        uint64_t r2=0;
        const uint32_t ha=BdwGpuFileCreateBuffer(f,8192,r2),hb=BdwGpuFileCreateBuffer(f,4096,r2),hc=BdwGpuFileCreateBuffer(f,4096,r2);
        assert(ha && hb && hc);
        auto make=[&](uint32_t first,uint64_t at){BdwExecObjectInput in[]={{first,at,4096,16},{hb,0x40010000,4096,16|64}};
            auto* s=BdwExecSnapshotCreate(f,in,2,0,8,64);assert(s);return s;};
        TrackingAllocator alloc;BdwExecTables tables;
        tables.SetCacheEnabled(true,[](BdwPpgttMapping* p){std::free(p);});
        uint64_t lastRoot=0;
        // Walk every present PTE of the prepared image and require it to map
        // either a page of this snapshot or the image's own scratch.
        auto onlyOwnPages=[&](BdwExecSnapshot* s,std::initializer_list<uint32_t> handles)->bool{
            std::vector<uint64_t> allowed;
            for(uint32_t h:handles){auto* b=BdwGpuFileGetBuffer(f,h);uint32_t n=0;const auto* pg=BdwGpuBufferPages(b,n);
                for(uint32_t i=0;i<n;++i)allowed.push_back(pg[i]);BdwGpuBufferUnref(b);}
            (void)s;
            // Each table page is visited once, so shared scratch tables are cheap.
            std::vector<uint64_t> seen;bool fine=true;
            std::function<void(uint64_t,unsigned)> walk=[&](uint64_t dma,unsigned level){
                for(auto v:seen)if(v==dma)return;seen.push_back(dma);
                uint8_t* page=alloc.cpu(dma);for(auto& sp:scratch)if(sp.dma==dma)page=sp.cpu;
                auto* w=reinterpret_cast<uint64_t*>(page);if(!w){fine=false;return;}
                for(unsigned i=0;i<512 && fine;++i){const uint64_t e=w[i];if(!(e&1))continue;
                    const uint64_t child=e&~uint64_t{4095}&((uint64_t{1}<<39)-1);
                    if(level>1){walk(child,level-1);continue;}
                    bool ok=false;for(auto v:allowed)if(v==child)ok=true;
                    // Otherwise only the image's own (read-only) scratch data page.
                    bool scratchPage=alloc.cpu(child)!=nullptr;for(auto& sp:scratch)if(sp.dma==child)scratchPage=true;
                    if(!ok && scratchPage && !(e&2))ok=true;
                    if(!ok)fine=false;}
            };
            walk(tables.RootDma(),4);if(!fine)return false;
            return true;
        };
        auto cycle=[&](BdwExecSnapshot* s,std::initializer_list<uint32_t> handles)->bool{
            if(!tables.Prepare(alloc,s))return false;
            const bool reused=tables.Reused();const uint32_t n=BdwExecSnapshotPageCount(s);
            BdwPpgttMapping* ws=reused?nullptr:static_cast<BdwPpgttMapping*>(std::malloc(n*sizeof(BdwPpgttMapping)));
            uint32_t ring[56]{};
            const bool built=tables.Build(alloc,s,scratch,ws,reused?0:n,0x30000000,99,false,ring);
            if(ws && !tables.KeepsWorkspace())std::free(ws);
            if(!built)return false;
            assert(onlyOwnPages(s,handles));
            lastRoot=tables.RootDma();uint32_t st=9;
            return tables.InspectDma(alloc,st) && st==0 && tables.Publish(alloc) && tables.BeginUse(alloc) &&
                tables.ReleaseStopped(alloc,true) && tables.Recycle();
        };
        auto* s1=make(ha,0x20000);assert(cycle(s1,{ha,hb}));
        auto st=tables.Stats();assert(st.builds==1 && st.hits==0 && st.missEmpty==1 && tables.CachedSets()==1);
        const uint64_t firstRoot=lastRoot;
        // Same objects, same backing: adopted without a build.
        auto* s2=make(ha,0x20000);assert(cycle(s2,{ha,hb}));
        st=tables.Stats();assert(st.builds==1 && st.hits==1 && lastRoot==firstRoot && tables.CachedSets()==1);
        // A different address is a different buffer set: fresh build, second slot.
        auto* s3=make(ha,0x80000);assert(cycle(s3,{ha,hb}));
        st=tables.Stats();assert(st.builds==2 && st.missSignature==1 && tables.CachedSets()==2);
        auto* s4=make(ha,0x20000);assert(cycle(s4,{ha,hb}));
        st=tables.Stats();assert(st.hits==2 && lastRoot==firstRoot);
        // Different backing at the same address (a freed and replaced
        // buffer): the cached set that maps ha's pages must not be adopted.
        auto* s5=make(hc,0x20000);assert(cycle(s5,{hc,hb}));
        st=tables.Stats();assert(st.builds==3 && st.hits==2 && lastRoot!=firstRoot);
        // A changed word in a cached set forces a rebuild, never adoption.
        auto* corrupt=reinterpret_cast<uint64_t*>(alloc.cpu(firstRoot));assert(corrupt);corrupt[7]^=0x1000;
        auto* s6=make(ha,0x20000);assert(cycle(s6,{ha,hb}));
        st=tables.Stats();assert(st.missChecksum==1 && st.builds==4 && st.hits==2);
        // Eviction keeps at most CacheSlots sets.
        for(uint64_t at:{0xa0000ull,0xc0000ull,0xe0000ull}){auto* s=make(ha,at);assert(cycle(s,{ha,hb}));assert(BdwExecSnapshotRelease(s,false));}
        st=tables.Stats();assert(tables.CachedSets()==BdwExecTables::CacheSlots && st.evictions>=1);
        // Kill switch: the next preparation drops every cached set (no leak).
        tables.SetCacheEnabled(false,nullptr);
        auto* s7=make(ha,0x20000);assert(cycle(s7,{ha,hb}));
        st=tables.Stats();assert(st.dropped==1 && st.missDisabled==1 && tables.CachedSets()==0);
        assert(alloc.live.empty() && alloc.allocated==alloc.freed);
        for(auto* s:{s1,s2,s3,s4,s5,s6,s7})assert(BdwExecSnapshotRelease(s,false));
        assert(BdwGpuFileCloseBuffer(f,ha) && BdwGpuFileCloseBuffer(f,hb) && BdwGpuFileCloseBuffer(f,hc));
    }
    {
        // More than 128 tables (gen 396): 43 one-page buffers in separate
        // 512 GiB regions need 1 + 3*43 = 130 tables. They prepare, attach,
        // inspect and publish through the table owner and the render image.
        static uint32_t hs[43];static BdwExecObjectInput wide[43];uint64_t r4=0;
        for(unsigned i=0;i<43;++i){hs[i]=BdwGpuFileCreateBuffer(f,4096,r4);assert(hs[i]);wide[i]={hs[i],uint64_t(i+1)<<39,4096,16|8};}
        auto* job=BdwExecSnapshotCreate(f,wide,43,0,8,64);assert(job);
        uint32_t count=0;assert(BdwExecSnapshotTableCount(job,count) && count==130);
        RenderAllocator renderAlloc;TableAllocator tableAlloc;BdwRenderOneShot shot;BdwExecTables tables;
        static BdwPpgttMapping workspace[43]{};
        assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging) && tables.Prepare(tableAlloc,job));
        assert(tables.Inspect(tableAlloc,[](const BdwOwnedPage*,uint32_t n){return n==130;}));
        assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,job,workspace,43));
        uint32_t status=9;assert(tables.InspectDma(tableAlloc,status) && status==0 && tables.Publish(tableAlloc) && shot.PublishPrepared(renderAlloc));
        RenderBackend backend;assert(backend.admitExtraTables(nullptr,130) && !backend.admitExtraTables(nullptr,BdwPpgttMaxTables+5));
        assert(shot.DetachSnapshot(renderAlloc)==job && tables.AbandonUnsubmitted(tableAlloc) && shot.ReleasePrepared(renderAlloc));
        assert(BdwExecSnapshotRelease(job,false));for(unsigned i=0;i<43;++i)assert(BdwGpuFileCloseBuffer(f,hs[i]));
    }
    {
        // Worker refusal unwinding (gen 386 panic): a preparation abandoned
        // before arming leaves the render image and tables Released, so the
        // next job's reprepare recycles them and runs normally.
        uint64_t r3=0;const uint32_t ua=BdwGpuFileCreateBuffer(f,4096,r3),ub=BdwGpuFileCreateBuffer(f,4096,r3);assert(ua && ub);
        BdwExecObjectInput in[]={{ua,0x20000,4096,16},{ub,0x40010000,4096,16|64}};
        auto* job=BdwExecSnapshotCreate(f,in,2,0,8,64);assert(job);
        RenderAllocator renderAlloc;TableAllocator tableAlloc;BdwRenderOneShot shot;BdwExecTables tables;
        BdwPpgttMapping workspace[2]{};
        // Refused before the tables were prepared (too large, say).
        assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging));
        assert(!shot.DetachSnapshot(renderAlloc) && tables.AbandonUnsubmitted(tableAlloc) && shot.ReleasePrepared(renderAlloc));
        assert(tables.Released() && shot.Recycle(renderAlloc) && tables.Recycle());
        // Refused after the image was attached (the builder rejected it).
        assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging) && tables.Prepare(tableAlloc,job));
        assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,job,workspace,2));
        assert(shot.DetachSnapshot(renderAlloc)==job && tables.AbandonUnsubmitted(tableAlloc) && shot.ReleasePrepared(renderAlloc));
        assert(shot.Recycle(renderAlloc) && tables.Recycle() && tableAlloc.freed==tableAlloc.allocated);
        // The next job prepares and publishes normally.
        assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging) && tables.Prepare(tableAlloc,job));
        assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,job,workspace,2));
        uint32_t status=9;assert(tables.InspectDma(tableAlloc,status) && status==0 && tables.Publish(tableAlloc) && shot.PublishPrepared(renderAlloc));
        // Device-visible tables are never abandoned.
        assert(tables.BeginUse(tableAlloc) && !tables.AbandonUnsubmitted(tableAlloc));
        assert(tables.ReleaseStopped(tableAlloc,true));
        assert(shot.DetachSnapshot(renderAlloc)==job && shot.ReleasePrepared(renderAlloc) && shot.Recycle(renderAlloc) && tables.Recycle());
        assert(BdwExecSnapshotRelease(job,false) && BdwGpuFileCloseBuffer(f,ua) && BdwGpuFileCloseBuffer(f,ub));
    }
    {
        BdwExecObjectInput spaced[]={{replacement,0x20000,4096,16},{next,0x40010000,4096,16|4}};
        struct ExecObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct ExecBuffer {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        const ExecObject objects[]={{next,0,0,4096,0x40010000,16|4,0,0},{replacement,0,0,4096,0x20000,16,0,0}};
        const ExecBuffer request{reinterpret_cast<uint64_t>(objects),2,8,64,0,0,0,0,1u<<11,0,0};
        FakeUser input;BdwI915UserAccess user{&input,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        BdwExecSnapshot* snapshot=nullptr;
        assert(BdwIntelCopyExecSnapshot(f,reinterpret_cast<uint64_t>(&request),user,&snapshot)==0 && snapshot);
        RenderAllocator renderAlloc;TableAllocator tableAlloc;BdwRenderOneShot shot;BdwExecTables tables;
        BdwPpgttMapping workspace[3]{};
        assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging) && tables.Prepare(tableAlloc,snapshot));
        assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,snapshot,workspace,3));
        assert(shot.InspectPrepared(renderAlloc,[&](const BdwOwnedPage* p,unsigned,const BdwRenderPlan&){
            const auto* regs=reinterpret_cast<const uint32_t*>(p[1].cpu);
            const auto* ring=reinterpret_cast<const uint32_t*>(p[20].cpu);
            assert(regs[49]==uint32_t(tables.RootDma()>>32) && regs[51]==uint32_t(tables.RootDma()));
            assert(ring[39]==0x18800101 && ring[40]==0x20008);return true;}));
        uint32_t status=99;assert(tables.InspectDma(tableAlloc,status) && status==0);
        assert(tables.Publish(tableAlloc) && shot.PublishPrepared(renderAlloc));
        assert(!shot.ArmSnapshot(renderAlloc));RenderBackend backend;
        assert(!shot.Recycle(renderAlloc) && !tables.Recycle());
        const bool flushSupported=BdwExecSnapshotSyncForDevice(snapshot);
        assert(BdwExecSnapshotInspectDma(snapshot)==BdwDmaSnapshotOk);
        if(flushSupported){
            assert(shot.ArmExternalSnapshot(renderAlloc,tableAlloc));
            assert(!tables.ReleaseUnsubmitted(tableAlloc) && !tables.ReleaseStopped(tableAlloc,false));
            assert(shot.ExecuteTakenOver(renderAlloc,backend,0x800000));
            assert(shot.PollContextSwitch(backend)==BdwCsbPoll::Complete && shot.RetireAfterReset(backend,true));
            assert(shot.ReleaseStoppedSnapshot(renderAlloc) && shot.ReleaseStopped(renderAlloc));
            assert(!shot.Recycle(renderAlloc));
            assert(tables.ReleaseStopped(tableAlloc,true) && tableAlloc.freed==6);
            assert(shot.Recycle(renderAlloc) && tables.Recycle());
            auto* second=BdwExecSnapshotCreate(f,spaced,2,0,8,64);assert(second);
            BdwExecQueue queue;uint64_t request=0,active=0;BdwExecSnapshot* activeSnapshot=nullptr;
            assert(queue.Enqueue(42,second,request) && queue.StartNext(active,activeSnapshot) && active==request && activeSnapshot==second);
            assert(shot.Prepare(renderAlloc,65536,42,100,renderStaging) && tables.Prepare(tableAlloc,second));
            assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,second,workspace,3));
            assert(tables.InspectDma(tableAlloc,status) && tables.Publish(tableAlloc) && shot.PublishPrepared(renderAlloc));
            assert(BdwExecSnapshotSyncForDevice(second) && BdwExecSnapshotInspectDma(second)==BdwDmaSnapshotOk);
            assert(shot.ArmExternalSnapshot(renderAlloc,tableAlloc));RenderBackend secondBackend;
            assert(!shot.DetachStoppedSnapshot(renderAlloc,second));
            assert(shot.ExecuteTakenOver(renderAlloc,secondBackend,0x800000));
            assert(shot.PollContextSwitch(secondBackend)==BdwCsbPoll::Complete && shot.RetireAfterReset(secondBackend,true));
            assert(!shot.DetachStoppedSnapshot(renderAlloc,nullptr));
            assert(shot.DetachStoppedSnapshot(renderAlloc,second) && shot.ReleaseStopped(renderAlloc));
            assert(tables.ReleaseStopped(tableAlloc,true) && tableAlloc.freed==12 && renderAlloc.freed==74);
            assert(queue.Finish(request,true,true));BdwExecRequestState state{};
            assert(queue.Reap(42,request,state)==second && state==BdwExecRequestState::Complete);
            assert(BdwExecSnapshotRelease(second,false));
        } else {
            assert(shot.DetachSnapshot(renderAlloc)==snapshot && shot.ReleasePrepared(renderAlloc));
            assert(tables.ReleaseUnsubmitted(tableAlloc) && BdwExecSnapshotRelease(snapshot,false));
        }
    }
    {
        auto* imageSnapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(imageSnapshot);
        RenderAllocator allocator;BdwRenderOneShot shot;
        assert(shot.Prepare(allocator,65536,42,99,renderStaging));
        BdwPpgttMapping workspace[3]{};
        assert(shot.AttachSnapshot(allocator,imageSnapshot,workspace,3));
        assert(!shot.ReleasePrepared(allocator) && !shot.ArmSnapshot(allocator));
        assert(shot.InspectPrepared(allocator,[](const BdwOwnedPage* p,unsigned,const BdwRenderPlan&){
            const auto* ring=reinterpret_cast<const uint32_t*>(p[20].cpu);
            const auto* leaf=reinterpret_cast<const uint64_t*>(p[35].cpu);
            assert(ring[39]==0x18800101 && ring[40]==0x20008 && (leaf[16]&3)==3 && (leaf[32]&3)==1);return true;}));
        allocator.publishOk=false;assert(!shot.PublishPrepared(allocator) && !shot.ArmSnapshot(allocator));
        allocator.publishOk=true;assert(shot.PublishPrepared(allocator) && !shot.ArmSnapshot(allocator));
        assert(shot.DetachSnapshot(allocator)==imageSnapshot);
        assert(!shot.AttachSnapshot(allocator,imageSnapshot,workspace,3));
        assert(shot.ReleasePrepared(allocator) && allocator.freed==37);
        assert(BdwExecSnapshotRelease(imageSnapshot,false));
    }
    {
        auto* snapshot=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(snapshot);
        auto* batch=BdwGpuFileGetBuffer(f,replacement);auto* data=BdwGpuFileGetBuffer(f,next);
        RenderAllocator allocator;RenderBackend backend;BdwRenderOneShot shot;BdwPpgttMapping workspace[3]{};
        assert(batch && data && shot.Prepare(allocator,65536,42,99,renderStaging));
        assert(BdwExecSnapshotReserve(snapshot) && !BdwExecSnapshotReserve(snapshot));
        assert(BdwGpuBufferGpuUses(batch)==1 && BdwGpuBufferGpuUses(data)==1);
        assert(shot.AttachSnapshot(allocator,snapshot,workspace,3) && shot.PublishPrepared(allocator));
        const bool flushSupported=BdwExecSnapshotSyncForDevice(snapshot);
        assert(BdwExecSnapshotInspectDma(snapshot)==BdwDmaSnapshotOk);
        if(flushSupported){
            assert(shot.ArmSnapshot(allocator) && BdwGpuBufferGpuUses(batch)==1 && BdwGpuBufferGpuUses(data)==1);
            assert(shot.ExecuteTakenOver(allocator,backend,0x800000));
            assert(shot.PollContextSwitch(backend)==BdwCsbPoll::Complete);
            assert(!shot.ReleaseStoppedSnapshot(allocator) && !shot.ReleaseStopped(allocator));
            assert(shot.RetireAfterReset(backend,true));
            for(auto pte:backend.ptes)assert(!pte);
            assert(shot.ReleaseStoppedSnapshot(allocator));
            assert(!BdwGpuBufferGpuUses(batch) && !BdwGpuBufferGpuUses(data));
            assert(shot.ReleaseStopped(allocator) && allocator.freed==37);
        } else {
            assert(shot.DetachSnapshot(allocator)==snapshot && shot.ReleasePrepared(allocator));
            assert(BdwExecSnapshotRelease(snapshot,false));
        }
        BdwGpuBufferUnref(batch);BdwGpuBufferUnref(data);
    }
    {
        auto* retired=BdwExecSnapshotCreate(f,exec,2,0,8,64);assert(retired);
        BdwPpgttMapping work[3]{};uint32_t ring[56]{};
        assert(BdwExecSnapshotBuildRenderImage(retired,scratch,tables,4,work,3,0x30000000,99,false,ring));
        const bool flushed=BdwExecSnapshotSyncForDevice(retired);
        assert(BdwExecSnapshotInspectDma(retired)==BdwDmaSnapshotOk);
        if(flushed){
            auto* watched=BdwGpuFileGetBuffer(f,replacement);assert(watched && BdwExecSnapshotArm(retired,true));
            assert(BdwGpuBufferGpuUses(watched)==1 && !BdwExecSnapshotRetire(retired,false));
            assert(BdwExecSnapshotRetire(retired,true) && !BdwGpuBufferGpuUses(watched));
            assert(!BdwExecSnapshotRetire(retired,true));BdwGpuBufferUnref(watched);
        }
        assert(BdwExecSnapshotRelease(retired,false));
    }
    auto* submission=BdwExecSnapshotCreate(f,exec,2,0,8,0);assert(submission);
    auto* watchedBatch=BdwGpuFileGetBuffer(f,replacement);auto* watchedData=BdwGpuFileGetBuffer(f,next);
    assert(watchedBatch && watchedData && !BdwGpuBufferGpuUses(watchedBatch) && !BdwGpuBufferGpuUses(watchedData));
    assert(BdwExecSnapshotPageCount(submission)==3 && BdwExecSnapshotBatchAddress(submission)==0x20008 && BdwExecSnapshotBatchLength(submission)==4088);
    uint32_t neededTables=0;assert(BdwExecSnapshotTableCount(submission,neededTables) && neededTables==4);
    assert(!BdwExecSnapshotArm(submission,true));
    vtdReads=0;assert(BdwExecSnapshotInspectDma(submission)==BdwDmaSnapshotOk && vtdReads==2);
    translated=true;assert(BdwExecSnapshotInspectDma(submission)==BdwDmaFirstVtdRestricted);translated=false;
    wrongOwner=true;assert(BdwExecSnapshotInspectDma(submission)==BdwDmaPageOwner);wrongOwner=false;
    vtdReads=0;changingVtd=true;assert(BdwExecSnapshotInspectDma(submission)==BdwDmaVtdChanged);changingVtd=false;
    resetArmed=false;assert(BdwExecSnapshotInspectDma(submission)==BdwDmaResetUnarmed);resetArmed=true;
    BdwPpgttMapping execMaps[3]{};uint32_t execRing[56]{};
    assert(!BdwExecSnapshotBuildRenderImage(submission,scratch,tables,4,execMaps,3,0,99,false,execRing));
    auto& aliasedRing=*reinterpret_cast<uint32_t (*)[56]>(pageTables[7]);
    assert(!BdwExecSnapshotBuildRenderImage(submission,scratch,tables,4,execMaps,3,0x30000000,99,false,aliasedRing));
    assert(BdwExecSnapshotBuildRenderImage(submission,scratch,tables,4,execMaps,3,0x30000000,99,false,execRing));
    assert(execRing[39]==0x18800101 && execRing[40]==0x20008 && execRing[41]==0 &&
           execRing[50]==0x30000000 && execRing[52]==99);
    assert(execMaps[0].address==0x10000 && execMaps[0].writable && execMaps[2].address==0x20000 && !execMaps[2].writable);
    const auto* leaf=reinterpret_cast<const uint64_t*>(pageTables[7]);
    assert(leaf[16]==(execMaps[0].dma|0x83) && leaf[32]==(execMaps[2].dma|0x81));
    uint32_t a,ebx,c,d;__asm__ volatile("cpuid":"=a"(a),"=b"(ebx),"=c"(c),"=d"(d):"a"(1),"c"(0));
    const uint32_t line=((ebx>>8)&255)*8;
    const bool flushSupported=(d&(1u<<19)) && line>=16 && line<=4096 && !(line&(line-1)) && !(4096%line);
    assert(BdwExecSnapshotSyncForDevice(submission)==flushSupported && !BdwExecSnapshotSyncForCpu(submission,true));
    assert(!BdwExecSnapshotArm(submission,true)); // failed later DMA observation cleared its proof
    assert(BdwExecSnapshotInspectDma(submission)==BdwDmaSnapshotOk);
    if(flushSupported){
        assert(!BdwExecSnapshotBuildRenderImage(submission,scratch,tables,4,execMaps,3,0,99,false,execRing));
        assert(!BdwExecSnapshotArm(submission,true)); // failed rebuild revokes the image proof
        assert(BdwExecSnapshotBuildRenderImage(submission,scratch,tables,4,execMaps,3,0x30000000,99,false,execRing));
        assert(!BdwExecSnapshotArm(submission,false));
        assert(BdwExecSnapshotArm(submission,true) && !BdwExecSnapshotArm(submission,true) && !BdwExecSnapshotRelease(submission,false));
        assert(BdwGpuBufferGpuUses(watchedBatch)==1 && BdwGpuBufferGpuUses(watchedData)==1);
        assert(BdwGpuBufferBeginGpuUse(watchedData) && BdwGpuBufferGpuUses(watchedData)==2);
        assert(BdwExecSnapshotMarkFailed(submission) && BdwGpuBufferGpuFailed(watchedBatch) && BdwGpuBufferGpuFailed(watchedData));
        assert(!BdwGpuBufferBeginGpuUse(watchedBatch));
        assert(BdwExecSnapshotInspectDma(submission)==BdwDmaNotPrepared);
        assert(!BdwExecSnapshotSyncForDevice(submission) && !BdwExecSnapshotSyncForCpu(submission,false));
        assert(BdwExecSnapshotSyncForCpu(submission,true));
        assert(!BdwExecSnapshotBuildPpgtt(submission,scratch,tables,4,execMaps,3));
    } else assert(!BdwExecSnapshotArm(submission,true));
    exec[1].address=0x20000;assert(!BdwExecSnapshotCreate(f,exec,2,0,0,0));exec[1].address=0x10000;
    exec[0].flags|=4;assert(!BdwExecSnapshotCreate(f,exec,2,0,0,0));exec[0].flags&=~uint64_t{4};
    exec[0].address=uint64_t{1}<<48;assert(!BdwExecSnapshotCreate(f,exec,2,0,0,0));exec[0].address=0x20000;
    assert(!BdwExecSnapshotCreate(f,exec,2,0,4096,0));
    exec[1].handle=replacement;assert(!BdwExecSnapshotCreate(f,exec,2,0,0,0));exec[1].handle=next;
    uint32_t handles[]={replacement,next};BdwGpuBuffer* resolved[2]{};
    assert(BdwGpuFileResolveBuffers(f,handles,2,resolved) && resolved[0] && resolved[1]);
    assert(BdwGpuFileCloseBuffer(f,replacement) && BdwGpuFileCloseBuffer(f,next));
    assert(BdwGpuBufferBytes(resolved[0])==4096 && BdwGpuBufferBytes(resolved[1])==8192);
    assert(BdwExecSnapshotRelease(submission,true));
    assert(!BdwGpuBufferGpuUses(watchedBatch));
    if(flushSupported){assert(BdwGpuBufferGpuUses(watchedData)==1 && BdwGpuBufferEndGpuUse(watchedData));}
    assert(!BdwGpuBufferGpuUses(watchedData));
    assert(!BdwGpuBufferEndGpuUse(watchedBatch));
    BdwGpuBufferUnref(watchedBatch);BdwGpuBufferUnref(watchedData);
    BdwGpuBufferUnref(resolved[0]);BdwGpuBufferUnref(resolved[1]);
    handles[0]=BdwGpuFileCreateBuffer(f,4096,rounded);handles[1]=handles[0];
    resolved[0]=resolved[1]=nullptr;assert(!BdwGpuFileResolveBuffers(f,handles,2,resolved));
    assert(!resolved[0] && !resolved[1] && !BdwGpuFileResolveBuffers(other,handles,1,resolved));
    BdwGpuFileUnref(f);BdwGpuFileUnref(other);assert(BdwGpuBufferBytes(mapped)==8192);BdwGpuBufferUnref(mapped);
    allocated=0;f=BdwGpuFileCreate();assert(f);FakeUser fake{};BdwI915UserAccess user{&fake,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
    {
        auto* manyFile=BdwGpuFileCreate();assert(manyFile);uint32_t many[brook::BdwMaxSubmissionFences]{};
        for(auto& id:many){id=BdwGpuFileCreateSync(manyFile,false);assert(id);}
        struct TimelineArray {uint64_t handles,points;uint32_t count,flags;};
        TimelineArray signal{reinterpret_cast<uint64_t>(many),0,brook::BdwMaxSubmissionFences,0};
        const auto cmd=ioctlCommand(0xcd,sizeof(signal)),arg=reinterpret_cast<uint64_t>(&signal);
        assert(!BdwIntelRenderIoctl(manyFile,cmd,arg,user));signal.count++;
        assert(BdwIntelRenderIoctl(manyFile,cmd,arg,user)==-22);
        for(auto id:many)assert(BdwGpuFileDestroySync(manyFile,id));BdwGpuFileUnref(manyFile);
    }
    struct Version {int32_t major,minor,patch,pad;uint64_t nameLen,name,dateLen,date,descLen,desc;};
    char driver[8]{};Version version{};version.nameLen=sizeof(driver);version.name=reinterpret_cast<uint64_t>(driver);
    assert(BdwIntelRenderIoctl(f,ioctlCommand(0,sizeof(version)),reinterpret_cast<uint64_t>(&version),user)==0);
    assert(version.major==1 && version.minor==6 && version.nameLen==4 && !std::memcmp(driver,"i915",4));
    fake.writeOk=false;assert(BdwIntelRenderIoctl(f,ioctlCommand(0,sizeof(version)),reinterpret_cast<uint64_t>(&version),user)==-14);fake.writeOk=true;
    struct Capability {uint64_t id,value;} capability{5,99};
    const auto capCmd=ioctlCommand(0x0c,sizeof(capability)),capArg=reinterpret_cast<uint64_t>(&capability);
    assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==0);
    capability.id=0x13;assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==0);capability.id=5;
    struct GetParam {int32_t param,pad;uint64_t value;};
    int32_t parameter=-1;GetParam get{4,0,reinterpret_cast<uint64_t>(&parameter)};
    const auto getCmd=ioctlCommand(0x46,sizeof(get)),getArg=reinterpret_cast<uint64_t>(&get);
    assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0x1616);
    get.param=32;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==9);
    get.param=9;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0);
    get.param=37;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0);
    get.param=55;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0);
    user.renderExperiment=true;get.param=9;
    assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0); // no owner, no capability
    user.submit=UserSubmit;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    get.param=55;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    get.param=45;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0);
    // Exec capture is reported only on the explicit hint (generic Dell stock HasVK).
    user.execCaptureHint=true;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    user.execCaptureHint=false;
    assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==3);
    capability.id=0x13;assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==1);
    capability.id=0x14;assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==0);
    capability.id=0x13;auto* savedSleep=user.sleepNs;user.sleepNs=nullptr;
    assert(BdwIntelRenderIoctl(f,capCmd,capArg,user)==0 && capability.value==0);user.sleepNs=savedSleep;
    get.param=37;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    get.param=40;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==4);
    get.param=49;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    get.param=50;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    user.submit=nullptr;user.renderExperiment=false;
    assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==0);
    get.param=19;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==0 && parameter==1);
    get.param=999;parameter=-1;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==-22 && parameter==-1);
    get.param=4;fake.readable=false;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==-14);fake.readable=true;
    fake.writeOk=false;assert(BdwIntelRenderIoctl(f,getCmd,getArg,user)==-14);fake.writeOk=true;
    struct Create {uint64_t size;uint32_t handle,pad;} create{4097,0,0};
    const auto createCmd=ioctlCommand(0x5b,sizeof(create)),createArg=reinterpret_cast<uint64_t>(&create);
    fake.readable=false;assert(BdwIntelRenderIoctl(f,createCmd,createArg,user)==-14);fake.readable=true;
    fake.writable=false;assert(BdwIntelRenderIoctl(f,createCmd,createArg,user)==-14);fake.writable=true;
    const unsigned oldFrees=frees;fake.writeOk=false;assert(BdwIntelRenderIoctl(f,createCmd,createArg,user)==-14 && frees==oldFrees+1);fake.writeOk=true;
    create={4097,0,0};assert(BdwIntelRenderIoctl(f,createCmd,createArg,user)==0 && create.handle==1 && create.size==8192);
    {   // VA-API phase 2a: truthful GETPARAMs and the legacy GEM ioctls libdrm_intel uses.
        auto param=[&](int32_t id){int32_t v=-1;GetParam g{id,0,reinterpret_cast<uint64_t>(&v)};
            return BdwIntelRenderIoctl(f,ioctlCommand(0x46,sizeof(g)),reinterpret_cast<uint64_t>(&g),user)==0?v:-100;};
        assert(param(5)==1 && param(6)==0 && param(10)==0 && param(11)==0 && param(17)==1 && param(18)==3);
        assert(param(22)==0 && param(30)==1 && param(31)==0 && param(33)==3 && param(34)==24 && param(12)==1 && param(15)==1);
        __atomic_store_n(&BdwVideoUserSubmissionStorage(),1u,__ATOMIC_RELEASE);assert(param(10)==1);
        __atomic_store_n(&BdwVideoUserSubmissionStorage(),0u,__ATOMIC_RELEASE);
        uint64_t r2=0;const uint32_t h=BdwGpuFileCreateBuffer(f,3*4096,r2);assert(h);
        struct Tiling {uint32_t handle,mode,stride,swizzle;} t{h,2,512,7};
        struct GetTiling {uint32_t handle,mode,swizzle,phys;} gt{h,9,9,9};
        const auto setT=ioctlCommand(0x61,sizeof(t)),getT=ioctlCommand(0x62,sizeof(gt));
        assert(!BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user) && t.mode==2 && t.swizzle==0);
        assert(!BdwIntelRenderIoctl(f,getT,reinterpret_cast<uint64_t>(&gt),user) && gt.mode==2 && !gt.swizzle && !gt.phys);
        t={h,1,128,0};assert(BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user)==-22);   // X needs 512-byte strides
        t={h,2,0,0};assert(BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user)==-22);
        t={h,3,512,0};assert(BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user)==-22);
        t={999,0,0,0};assert(BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user)==-2);
        // GTT mmap: refused while tiled, the WB token once linear.
        struct Gtt {uint32_t handle,pad;uint64_t offset;} gtt{h,0,0};const auto gttCmd=ioctlCommand(0x64,sizeof(gtt));
        assert(BdwIntelRenderIoctl(f,gttCmd,reinterpret_cast<uint64_t>(&gtt),user)==-19);
        t={h,0,4096,0};assert(!BdwIntelRenderIoctl(f,setT,reinterpret_cast<uint64_t>(&t),user) && t.stride==0);
        assert(!BdwIntelRenderIoctl(f,gttCmd,reinterpret_cast<uint64_t>(&gtt),user) && gtt.offset==BdwGpuFileMapToken(f,h));
        // GEM_MMAP maps the token (+offset) through the caller's mmap.
        struct Mmap {uint32_t handle,pad;uint64_t offset,size,addr,flags;} mm{h,0,4096,8192,0,1};
        const auto mmCmd=ioctlCommand(0x5e,sizeof(mm));
        assert(BdwIntelRenderIoctl(f,mmCmd,reinterpret_cast<uint64_t>(&mm),user)==-25);              // no mapper
        static uint64_t mappedToken=0,mappedBytes=0;
        user.mapBuffer=[](void*,uint64_t token,uint64_t bytes,uint64_t& address)->int64_t{mappedToken=token;mappedBytes=bytes;address=0x7f0000001000;return 0;};
        assert(!BdwIntelRenderIoctl(f,mmCmd,reinterpret_cast<uint64_t>(&mm),user) && mm.addr==0x7f0000001000);
        assert(mappedToken==BdwGpuFileMapToken(f,h)+4096 && mappedBytes==8192);
        mm.size=3*4096;assert(BdwIntelRenderIoctl(f,mmCmd,reinterpret_cast<uint64_t>(&mm),user)==-22);  // past the end
        mm.size=4096;mm.offset=100;assert(BdwIntelRenderIoctl(f,mmCmd,reinterpret_cast<uint64_t>(&mm),user)==-22);
        mm.offset=0;mm.flags=2;assert(BdwIntelRenderIoctl(f,mmCmd,reinterpret_cast<uint64_t>(&mm),user)==-22);
        user.mapBuffer=nullptr;
        struct Aperture {uint64_t size,available;} ap{};
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x63,sizeof(ap)),reinterpret_cast<uint64_t>(&ap),user) && ap.size==(uint64_t{256}<<20) && ap.available==ap.size);
        uint32_t fin=h;assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x60,4),reinterpret_cast<uint64_t>(&fin),user));
        fin=999;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x60,4),reinterpret_cast<uint64_t>(&fin),user)==-2);
        struct Caching {uint32_t handle,caching;} c{h,0};
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x6f,sizeof(c)),reinterpret_cast<uint64_t>(&c),user));
        c.caching=5;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x6f,sizeof(c)),reinterpret_cast<uint64_t>(&c),user)==-22);
        c.caching=0;assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x70,sizeof(c)),reinterpret_cast<uint64_t>(&c),user) && c.caching==1);
        // PWRITE across a page boundary, then PREAD it back; out of range refused.
        uint8_t out[6000],in[6000]{};for(unsigned i=0;i<sizeof(out);++i)out[i]=uint8_t(i*7+1);
        struct Rw {uint32_t handle,pad;uint64_t offset,size,data;} w{h,0,1000,sizeof(out),reinterpret_cast<uint64_t>(out)};
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x5d,sizeof(w)),reinterpret_cast<uint64_t>(&w),user));
        Rw rd{h,0,1000,sizeof(in),reinterpret_cast<uint64_t>(in)};
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x5c,sizeof(rd)),reinterpret_cast<uint64_t>(&rd),user) && !std::memcmp(in,out,sizeof(in)));
        auto* rb=BdwGpuFileGetBuffer(f,h);assert(rb);
        assert(reinterpret_cast<uint8_t*>(BdwGpuBufferPageKernelAddress(rb,1))[6000+1000-4096-1]==out[5999]);
        rd.offset=3*4096-10;rd.size=11;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x5c,sizeof(rd)),reinterpret_cast<uint64_t>(&rd),user)==-22);
        // A GPU use in progress blocks the copy until it retires (here: interrupted).
        assert(BdwGpuBufferBeginGpuUse(rb));fake.interrupt=true;rd.offset=0;rd.size=4;
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x5c,sizeof(rd)),reinterpret_cast<uint64_t>(&rd),user)==-4);
        fake.interrupt=false;assert(BdwGpuBufferEndGpuUse(rb));BdwGpuBufferUnref(rb);
        // SET_DOMAIN accepts the GTT domain libdrm uses for map_gtt.
        struct Domain {uint32_t handle,read,write;} dm{h,0x40,0x40};
        assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x5f,sizeof(dm)),reinterpret_cast<uint64_t>(&dm),user));
        dm={h,0x40,1};assert(BdwIntelRenderIoctl(f,ioctlCommand(0x5f,sizeof(dm)),reinterpret_cast<uint64_t>(&dm),user)==-22);
        assert(BdwGpuFileCloseBuffer(f,h));
    }
    struct Wait {uint32_t handle,flags;int64_t timeout;} wait{create.handle,0,5000000};
    const auto waitCmd=ioctlCommand(0x6c,sizeof(wait)),waitArg=reinterpret_cast<uint64_t>(&wait);
    assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==0 && wait.timeout==5000000);
    auto* waited=BdwGpuFileGetBuffer(f,create.handle);assert(waited && BdwGpuBufferBeginGpuUse(waited));
    wait.timeout=0;assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-62);
    wait.timeout=2000000;fake.now=0;fake.sleeps=0;
    assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-62 && !wait.timeout && fake.sleeps==2);
    wait.timeout=5000000;fake.now=0;fake.sleeps=0;fake.completeAt=2;fake.waiting=waited;
    assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==0 && wait.timeout==3000000);
    assert(BdwGpuBufferBeginGpuUse(waited));wait.timeout=-1;fake.completeAt=0;fake.interrupt=true;
    assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-4 && wait.timeout==-1);
    fake.interrupt=false;fake.waiting=nullptr;assert(BdwGpuBufferEndGpuUse(waited));
    assert(BdwGpuBufferBeginCpuTransition(waited) && !BdwGpuBufferBeginCpuTransition(waited));
    assert(BdwGpuBufferTryCpuTransition(waited)==BdwCpuTransitionResult::Busy);
    assert(!BdwGpuBufferBeginGpuUse(waited) && BdwGpuBufferEndCpuTransition(waited));
    assert(BdwGpuBufferTryCpuTransition(nullptr)==BdwCpuTransitionResult::Failed);
    assert(BdwGpuBufferBeginGpuUse(waited));
    assert(BdwGpuBufferTryCpuTransition(waited)==BdwCpuTransitionResult::Busy && BdwGpuBufferGpuUses(waited)==1);
    assert(BdwGpuBufferEndGpuUse(waited));
    assert(BdwGpuBufferTryCpuTransition(waited)==(flushSupported?BdwCpuTransitionResult::Ready:BdwCpuTransitionResult::Failed));
    struct SetDomain {uint32_t handle,read,write;} domain{create.handle,1,0};
    const auto domainCmd=ioctlCommand(0x5f,sizeof(domain));
    assert(BdwGpuBufferBeginGpuUse(waited));fake.sleeps=0;fake.completeAt=1;fake.waiting=waited;
    assert(BdwIntelRenderIoctl(f,domainCmd,reinterpret_cast<uint64_t>(&domain),user)==(flushSupported?0:-5));
    assert(fake.sleeps==1 && !BdwGpuBufferGpuUses(waited));fake.waiting=nullptr;
    assert(BdwGpuBufferBeginGpuUse(waited));fake.interrupt=true;
    assert(BdwIntelRenderIoctl(f,domainCmd,reinterpret_cast<uint64_t>(&domain),user)==-4);
    fake.interrupt=false;assert(BdwGpuBufferEndGpuUse(waited));
    domain.read=2;assert(BdwIntelRenderIoctl(f,domainCmd,reinterpret_cast<uint64_t>(&domain),user)==-22);domain.read=1;
    wait.flags=1;assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-22);wait.flags=0;
    wait.handle=999;assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-2);wait.handle=create.handle;
    assert(BdwGpuBufferBeginGpuUse(waited));BdwGpuBufferMarkGpuFailed(waited);
    assert(BdwGpuBufferTryCpuTransition(waited)==BdwCpuTransitionResult::Failed);
    uint32_t sampledUses=0;bool sampledFailed=false;
    BdwGpuBufferGpuStatus(waited,sampledUses,sampledFailed);assert(sampledUses==1 && sampledFailed);
    struct FailedBusy {uint32_t handle,busy;} failedBusy{create.handle,0};
    assert(BdwIntelRenderIoctl(f,ioctlCommand(0x57,sizeof(failedBusy)),reinterpret_cast<uint64_t>(&failedBusy),user)==-5);
    assert(!BdwGpuBufferBeginGpuUse(waited));
    assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-5 && BdwGpuBufferGpuUses(waited)==1);
    assert(BdwGpuBufferEndGpuUse(waited));
    BdwGpuBufferGpuStatus(waited,sampledUses,sampledFailed);assert(!sampledUses && sampledFailed);
    BdwGpuBufferUnref(waited);
    struct ExecObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
    struct ExecBuffer {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
    ExecObject eo{create.handle,0,0,4096,0x20000,16,0,0};
    ExecBuffer eb{reinterpret_cast<uint64_t>(&eo),1,8,64,0,0,0,0,1u<<11,0,0};
    BdwExecSnapshot* decoded=nullptr;auto execArg=reinterpret_cast<uint64_t>(&eb);
    assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-25);
    assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==0 && decoded);
    assert(BdwExecSnapshotBatchAddress(decoded)==0x20008 && BdwExecSnapshotBatchLength(decoded)==64);
    assert(BdwExecSnapshotRelease(decoded,false));decoded=nullptr;
    user.renderExperiment=true;
    assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&decoded) && BdwExecSnapshotContext(decoded));
    assert(BdwExecSnapshotRelease(decoded,false));decoded=nullptr;user.renderExperiment=false;
    eb.context=1;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-2 && !decoded);
    const uint32_t contextId=BdwGpuFileCreateContext(f);assert(contextId);
    {
        struct ResetStats {uint32_t id,flags,resets,active,pending,pad;} stats{contextId,0,99,99,99,0};
        const auto command=ioctlCommand(0x72,sizeof(stats)),arg=reinterpret_cast<uint64_t>(&stats);
        assert(!BdwIntelRenderIoctl(f,command,arg,user) && !stats.resets && !stats.active && !stats.pending);
        const auto lostId=BdwGpuFileCreateContext(f);auto* lost=BdwGpuFileGetContext(f,lostId);assert(lost);
        BdwGpuContextMarkLost(lost,false);BdwGpuContextMarkLost(lost,true);BdwGpuContextUnref(lost);
        stats.id=lostId;assert(!BdwIntelRenderIoctl(f,command,arg,user) && stats.active==1 && stats.pending==1);
        assert(BdwGpuFileDestroyContext(f,lostId));
    }
    user.submitterPid=1234;user.submitterIncarnation=987654;eb.context=contextId;assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&decoded) && decoded);
    uint32_t recordedPid=0,recordedContext=0;BdwExecSnapshotOrigin(decoded,recordedPid,recordedContext);
    assert(recordedPid==1234 && recordedContext==contextId && BdwExecSnapshotOwner(decoded)==987654);
    BdwExecSnapshot* reusedPid=nullptr;user.submitterIncarnation=987655;
    assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&reusedPid) && reusedPid && BdwExecSnapshotOwner(reusedPid)==987655);
    assert(BdwExecSnapshotOwner(decoded)==987654 && BdwExecSnapshotRelease(reusedPid,false));user.submitterPid=0;user.submitterIncarnation=0;
    auto* retainedContext=BdwExecSnapshotContext(decoded);assert(retainedContext && BdwGpuFileDestroyContext(f,contextId));
    static uint32_t snapshotContext[20*1024];bool contextPresent=true;
    assert(BdwGpuContextBegin(retainedContext,snapshotContext,contextPresent) && !contextPresent);
    assert(BdwGpuContextFinish(retainedContext,nullptr,true) && BdwExecSnapshotRelease(decoded,false));decoded=nullptr;
    eb.context=0x100000000ull;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eb.context=0;
    {
        const auto secondHandle=BdwGpuFileCreateBuffer(f,4096,rounded);assert(secondHandle);
        ExecObject pair[]={{create.handle,0,0,4096,0x20000,16|64|128,0,0},{secondHandle,0,0,4096,0x40000,16|4,0,0}};
        const auto originalObjects=eb.objects;eb.objects=reinterpret_cast<uint64_t>(pair);eb.count=2;
        eb.flags=(1u<<11)|(1u<<12)|(1u<<18);
        assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&decoded) && decoded && BdwExecSnapshotBatchAddress(decoded)==0x20008);
        assert(BdwExecSnapshotRelease(decoded,false));decoded=nullptr;
        eb.flags=(1u<<12)|(1u<<18);assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);
        eb.objects=originalObjects;eb.count=1;eb.flags=1u<<11;
        assert(BdwGpuFileCloseBuffer(f,secondHandle));
    }
    eb.flags|=1u<<17;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eb.flags=1u<<11;
    // I915_EXEC_BSD (2): refused until the VCS executor is ready; then tagged
    // for the VCS worker path. Other engine selectors (BLT 3, VEBOX 4) stay refused.
    eb.flags=(1u<<11)|2u;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);
    __atomic_store_n(&BdwVideoUserSubmissionStorage(),1u,__ATOMIC_RELEASE);
    assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&decoded) && decoded && BdwExecSnapshotEngine(decoded)==BdwExecEngineVideo);
    assert(!BdwExecSnapshotSetEngine(decoded,3) && BdwExecSnapshotEngine(decoded)==BdwExecEngineVideo);
    assert(BdwExecSnapshotRelease(decoded,false));decoded=nullptr;
    eb.flags=(1u<<11)|1u;assert(!BdwIntelCopyExecSnapshot(f,execArg,user,&decoded) && decoded && BdwExecSnapshotEngine(decoded)==0);
    assert(BdwExecSnapshotRelease(decoded,false));decoded=nullptr;
    eb.flags=(1u<<11)|3u;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);
    eb.flags=(1u<<11)|4u;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);
    __atomic_store_n(&BdwVideoUserSubmissionStorage(),0u,__ATOMIC_RELEASE);eb.flags=1u<<11;
    eb.start=1;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eb.start=8;
    eo.relocCount=1;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eo.relocCount=0;
    eo.reserved1=1;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eo.reserved1=0;
    eo.flags=0;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-22 && !decoded);eo.flags=16;
    eb.objects=~uint64_t{0}-1;assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-14 && !decoded);
    eb.objects=reinterpret_cast<uint64_t>(&eo);fake.readable=false;
    assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-14 && !decoded);fake.readable=true;
    fake.failRead=fake.reads+2;
    assert(BdwIntelCopyExecSnapshot(f,execArg,user,&decoded)==-14 && !decoded);fake.failRead=0;
    {
        const auto fresh=BdwGpuFileCreateBuffer(f,4096,rounded);assert(fresh);
        eo.handle=fresh;BdwExecQueue queue;fake.queue=&queue;user.submit=UserSubmit;
        {
            const auto inputId=BdwGpuFileCreateSync(f,true),outputId=BdwGpuFileCreateSync(f,false);assert(inputId && outputId);
            struct Fence {uint32_t handle,flags;} entries[]={{inputId,1},{outputId,2}};
            eb.flags=(1u<<11)|(1u<<19);eb.clipCount=2;eb.clips=reinterpret_cast<uint64_t>(entries);
            auto* output=BdwGpuFileGetSync(f,outputId);assert(output && !BdwGpuSyncAcquire(output));
            fake.rejectSubmission=true;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-16);
            assert(!BdwGpuSyncAcquire(output));fake.rejectSubmission=false;
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user));
            auto* fence=BdwGpuSyncAcquire(output);assert(fence && !BdwFenceState(fence));
            struct Wait {uint64_t handles;int64_t timeout;uint32_t count,flags,first,pad;uint64_t deadline;};
            Wait pending{reinterpret_cast<uint64_t>(&outputId),0,1,1,99,0,0};
            const auto waitCmd=ioctlCommand(0xc3,sizeof(pending)),waitArg=reinterpret_cast<uint64_t>(&pending);
            assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-62);
            uint64_t active=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
            assert(queue.StartNext(active,item) && active==fake.request && queue.Finish(active,true,true));
            assert(!BdwIntelRenderIoctl(f,waitCmd,waitArg,user));
            assert(BdwFenceState(fence)==1 && queue.Reap(9,active,state)==item && BdwExecSnapshotRelease(item,false));
            BdwFenceUnref(fence);BdwGpuSyncUnref(output);
            assert(BdwGpuFileDestroySync(f,inputId) && BdwGpuFileDestroySync(f,outputId));
            eb.flags=1u<<11;eb.clipCount=0;eb.clips=0;fake.request=0;
        }
        {
            // A buffer set the worker cannot map (more than 512 page tables)
            // is refused at execbuffer with ENOSPC, before anything is queued;
            // the largest set that fits (511 tables) is admitted.
            static uint32_t handles[170];static ExecObject many[171];
            for(unsigned i=0;i<170;++i){handles[i]=BdwGpuFileCreateBuffer(f,4096,rounded);assert(handles[i]);
                many[i]={handles[i],0,0,4096,uint64_t(i+1)<<39,16|8,0,0};}
            many[170]={fresh,0,0,4096,0x20000,16,0,0};
            ExecBuffer big{reinterpret_cast<uint64_t>(many),171,8,64,0,0,0,0,1u<<11,0,0};
            const auto bigArg=reinterpret_cast<uint64_t>(&big);
            fake.request=0;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(big)),bigArg,user)==-28 && !fake.request);
            auto* first=BdwGpuFileGetBuffer(f,handles[0]);assert(first && BdwGpuBufferGpuUses(first)==0);BdwGpuBufferUnref(first);
            many[169]=many[170];big.count=170;
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(big)),bigArg,user) && fake.request);
            uint64_t active=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
            assert(queue.StartNext(active,item) && active==fake.request);
            uint32_t tables=0;assert(BdwExecSnapshotTableCount(item,tables) && tables==511);
            assert(queue.Finish(active,true,true) && queue.Reap(9,active,state)==item && BdwExecSnapshotRelease(item,false));
            for(unsigned i=0;i<170;++i)assert(BdwGpuFileCloseBuffer(f,handles[i]));
            fake.request=0;
        }
        {
            const auto syncId=BdwGpuFileCreateSync(f,false);assert(syncId);
            auto* sync=BdwGpuFileGetSync(f,syncId);assert(sync);
            struct Fence {uint32_t handle,flags;} entry{syncId,2};uint64_t point=5;
            struct Extension {uint64_t next;uint32_t name,flags,reserved[4];uint64_t count,handles,points;};
            Extension extension{0,0,0,{0,0,0,0},1,reinterpret_cast<uint64_t>(&entry),reinterpret_cast<uint64_t>(&point)};
            eb.flags=(1u<<11)|(1u<<21);eb.clipCount=0;eb.clips=reinterpret_cast<uint64_t>(&extension);
            fake.rejectSubmission=true;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-16);
            assert(!BdwGpuSyncFindTimeline(sync,5));fake.rejectSubmission=false;
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user));
            auto* fence=BdwGpuSyncFindTimeline(sync,5);assert(fence && !BdwFenceState(fence));
            const auto destId=BdwGpuFileCreateSync(f,false);auto* dest=BdwGpuFileGetSync(f,destId);assert(dest);
            struct Transfer {uint32_t source,destination;uint64_t sourcePoint,destinationPoint;uint32_t flags,pad;};
            Transfer transfer{syncId,destId,5,0,0,0};const auto transferCmd=ioctlCommand(0xcc,sizeof(transfer)),transferArg=reinterpret_cast<uint64_t>(&transfer);
            assert(!BdwIntelRenderIoctl(f,transferCmd,transferArg,user));auto* copied=BdwGpuSyncAcquire(dest);
            assert(copied==fence && !BdwFenceState(copied));BdwFenceUnref(copied);
            transfer.destinationPoint=1;assert(!BdwIntelRenderIoctl(f,transferCmd,transferArg,user));transfer.destinationPoint=0;
            transfer.flags=1;assert(BdwIntelRenderIoctl(f,transferCmd,transferArg,user)==-22);transfer.flags=0;
            transfer.sourcePoint=6;assert(BdwIntelRenderIoctl(f,transferCmd,transferArg,user)==-22);
            transfer.source=destId;transfer.sourcePoint=0;transfer.destination=destId;assert(!BdwIntelRenderIoctl(f,transferCmd,transferArg,user));
            const auto timelineDestId=BdwGpuFileCreateSync(f,false);auto* timelineDest=BdwGpuFileGetSync(f,timelineDestId);assert(timelineDest);
            transfer.source=syncId;transfer.sourcePoint=5;transfer.destination=timelineDestId;transfer.destinationPoint=10;
            assert(!BdwIntelRenderIoctl(f,transferCmd,transferArg,user));auto* joined=BdwGpuSyncFindTimeline(timelineDest,10);
            assert(joined && !BdwFenceState(joined) && BdwGpuSyncQueryTimeline(timelineDest,false)==0);
            transfer.destinationPoint=0;
            const auto waitId=BdwGpuFileCreateSync(f,false);auto* waitSync=BdwGpuFileGetSync(f,waitId);assert(waitSync);
            transfer.source=waitId;transfer.destination=destId;transfer.sourcePoint=0;transfer.flags=2;
            fake.now=0;fake.sleeps=0;fake.completeAt=2;fake.transferSync=waitSync;fake.transferFence=fence;
            assert(!BdwIntelRenderIoctl(f,transferCmd,transferArg,user) && fake.sleeps==2);
            fake.transferSync=nullptr;assert(BdwGpuSyncReplace(waitSync,nullptr));fake.interrupt=true;
            assert(BdwIntelRenderIoctl(f,transferCmd,transferArg,user)==-4);fake.interrupt=false;fake.now=0;
            assert(BdwIntelRenderIoctl(f,transferCmd,transferArg,user)==-62);
            BdwGpuSyncUnref(waitSync);assert(BdwGpuFileDestroySync(f,waitId));
            BdwGpuSyncUnref(dest);assert(BdwGpuFileDestroySync(f,destId));
            struct TimelineWait {uint64_t handles,points;int64_t timeout;uint32_t count,flags,first,pad;uint64_t deadline;};
            TimelineWait tw{reinterpret_cast<uint64_t>(&syncId),reinterpret_cast<uint64_t>(&point),0,1,0,99,0,0};
            const auto twCmd=ioctlCommand(0xca,sizeof(tw)),twArg=reinterpret_cast<uint64_t>(&tw);
            TimelineWait emptyTimeline{0,0,0,0,4,77,0,0};
            assert(!BdwIntelRenderIoctl(f,twCmd,reinterpret_cast<uint64_t>(&emptyTimeline),user) && emptyTimeline.first==77);
            emptyTimeline.flags=16;assert(BdwIntelRenderIoctl(f,twCmd,reinterpret_cast<uint64_t>(&emptyTimeline),user)==-22);
            assert(BdwIntelRenderIoctl(f,twCmd,twArg,user)==-62);
            tw.flags=1;assert(BdwIntelRenderIoctl(f,twCmd,twArg,user)==-62);
            tw.flags=4;assert(!BdwIntelRenderIoctl(f,twCmd,twArg,user));
            tw.flags=8;tw.deadline=123;assert(BdwIntelRenderIoctl(f,twCmd,twArg,user)==-62);
            tw.flags=0;tw.deadline=0;
            struct TimelineArray {uint64_t handles,points;uint32_t count,flags;};uint64_t queryPoint=99;
            TimelineArray query{reinterpret_cast<uint64_t>(&syncId),reinterpret_cast<uint64_t>(&queryPoint),1,0};
            const auto queryCmd=ioctlCommand(0xcb,sizeof(query)),queryArg=reinterpret_cast<uint64_t>(&query);
            assert(!BdwIntelRenderIoctl(f,queryCmd,queryArg,user) && queryPoint==0);
            query.flags=1;assert(!BdwIntelRenderIoctl(f,queryCmd,queryArg,user) && queryPoint==5);query.flags=0;
            const auto zeroId=BdwGpuFileCreateSync(f,false);auto* zeroSync=BdwGpuFileGetSync(f,zeroId);assert(zeroSync);
            assert(BdwIntelSyncReplaceAdmitted(zeroSync,fence));
            TimelineArray zeroSignal{reinterpret_cast<uint64_t>(&zeroId),0,1,0};
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0xcd,sizeof(zeroSignal)),reinterpret_cast<uint64_t>(&zeroSignal),user));
            auto* zeroFence=BdwGpuSyncAcquire(zeroSync);assert(zeroFence && !BdwFenceState(zeroFence));
            uint64_t active=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
            assert(queue.StartNext(active,item) && active==fake.request && queue.Finish(active,true,true));
            assert(BdwFenceState(fence)==1 && queue.Reap(9,active,state)==item && BdwExecSnapshotRelease(item,false));
            assert(BdwFenceState(zeroFence)==1);BdwFenceUnref(zeroFence);BdwGpuSyncUnref(zeroSync);assert(BdwGpuFileDestroySync(f,zeroId));
            assert(BdwFenceState(joined)==1 && BdwGpuSyncQueryTimeline(timelineDest,false)==10);
            BdwFenceUnref(joined);BdwGpuSyncUnref(timelineDest);assert(BdwGpuFileDestroySync(f,timelineDestId));
            assert(!BdwIntelRenderIoctl(f,twCmd,twArg,user) && tw.first==0);
            assert(!BdwIntelRenderIoctl(f,queryCmd,queryArg,user) && queryPoint==5);
            point=6;assert(BdwIntelRenderIoctl(f,twCmd,twArg,user)==-22);
            tw.flags=4;assert(BdwIntelRenderIoctl(f,twCmd,twArg,user)==-62);tw.flags=0;
            TimelineArray signal{reinterpret_cast<uint64_t>(&syncId),reinterpret_cast<uint64_t>(&point),1,0};
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0xcd,sizeof(signal)),reinterpret_cast<uint64_t>(&signal),user));
            assert(!BdwIntelRenderIoctl(f,twCmd,twArg,user));
            assert(!BdwIntelRenderIoctl(f,queryCmd,queryArg,user) && queryPoint==6);point=5;
            BdwFenceUnref(fence);
            extension.reserved[0]=1;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-22);
            BdwGpuSyncUnref(sync);assert(BdwGpuFileDestroySync(f,syncId));
            eb.flags=1u<<11;eb.clipCount=0;eb.clips=0;fake.request=0;
        }
        {
            // A real submission with more than the previous 16-fence limit:
            // all timeline outputs must be published and retire together.
            constexpr uint32_t count=32;struct Fence {uint32_t handle,flags;} entries[count]{};
            uint64_t points[count]{};
            for(uint32_t i=0;i<count;++i){entries[i]={BdwGpuFileCreateSync(f,false),2};assert(entries[i].handle);points[i]=i+1;}
            struct Extension {uint64_t next;uint32_t name,flags,reserved[4];uint64_t count,handles,points;};
            Extension extension{0,0,0,{0,0,0,0},count,reinterpret_cast<uint64_t>(entries),reinterpret_cast<uint64_t>(points)};
            eb.flags=(1u<<11)|(1u<<21);eb.clips=reinterpret_cast<uint64_t>(&extension);eb.clipCount=0;
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user));
            uint64_t active=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
            assert(queue.StartNext(active,item) && active==fake.request && queue.Finish(active,true,true));
            assert(queue.Reap(9,active,state)==item && BdwExecSnapshotRelease(item,false));
            uint32_t handles[count];for(uint32_t i=0;i<count;++i)handles[i]=entries[i].handle;
            struct TimelineWait {uint64_t handles,points;int64_t timeout;uint32_t count,flags,first,pad;uint64_t deadline;};
            TimelineWait waitAll{reinterpret_cast<uint64_t>(handles),0,0,count,1,99,0,0};
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0xca,sizeof(waitAll)),reinterpret_cast<uint64_t>(&waitAll),user));
            for(uint32_t i=0;i<count;++i){auto* object=BdwGpuFileGetSync(f,entries[i].handle);assert(object);
                auto* fence=BdwGpuSyncFindTimeline(object,points[i]);assert(fence && BdwFenceState(fence)==1);
                BdwFenceUnref(fence);BdwGpuSyncUnref(object);assert(BdwGpuFileDestroySync(f,entries[i].handle));}
            eb.flags=1u<<11;eb.clips=0;fake.request=0;
        }
        {
            // Distinct handles can alias one sync object; repeated wait/signal
            // entries must publish in order and remain atomic on rejection.
            const auto id=BdwGpuFileCreateSync(f,true);auto* sync=BdwGpuFileGetSync(f,id);assert(sync);
            const auto alias=BdwGpuFileImportSync(f,sync);assert(alias && alias!=id);
            struct Fence {uint32_t handle,flags;} entries[]={{id,1},{alias,1},{alias,2},{id,2}};
            uint64_t points[]={0,0,2,3};
            struct Extension {uint64_t next;uint32_t name,flags,reserved[4];uint64_t count,handles,points;};
            Extension extension{0,0,0,{0,0,0,0},4,reinterpret_cast<uint64_t>(entries),reinterpret_cast<uint64_t>(points)};
            eb.flags=(1u<<11)|(1u<<21);eb.clips=reinterpret_cast<uint64_t>(&extension);eb.clipCount=0;
            fake.rejectSubmission=true;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-16);
            assert(!BdwGpuSyncFindTimeline(sync,2));fake.rejectSubmission=false;
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user));
            auto* two=BdwGpuSyncFindTimeline(sync,2);auto* three=BdwGpuSyncFindTimeline(sync,3);
            assert(two && three && two!=three && !BdwFenceState(two) && !BdwFenceState(three));
            uint64_t active=0;BdwExecSnapshot* item=nullptr;BdwExecRequestState state{};
            assert(queue.StartNext(active,item) && active==fake.request && queue.Finish(active,true,true));
            assert(BdwFenceState(two)==1 && BdwFenceState(three)==1 && queue.Reap(9,active,state)==item && BdwExecSnapshotRelease(item,false));
            BdwFenceUnref(two);BdwFenceUnref(three);BdwGpuSyncUnref(sync);
            assert(BdwGpuFileDestroySync(f,id) && BdwGpuFileDestroySync(f,alias));
            eb.flags=1u<<11;eb.clips=0;fake.request=0;
        }
        {
            const auto id=BdwGpuFileCreateSync(f,false);auto* sync=BdwGpuFileGetSync(f,id);assert(sync);
            const auto alias=BdwGpuFileImportSync(f,sync);assert(alias);uint32_t handles[]={id,alias,id};uint64_t points[]={2,4,3};
            struct TimelineArray {uint64_t handles,points;uint32_t count,flags;};
            TimelineArray signal{reinterpret_cast<uint64_t>(handles),reinterpret_cast<uint64_t>(points),3,0};
            assert(!BdwIntelRenderIoctl(f,ioctlCommand(0xcd,sizeof(signal)),reinterpret_cast<uint64_t>(&signal),user));
            auto* point=BdwGpuSyncFindTimeline(sync,4);assert(point && BdwFenceState(point)==1 && BdwGpuSyncQueryTimeline(sync,true)==4);
            BdwFenceUnref(point);BdwGpuSyncUnref(sync);assert(BdwGpuFileDestroySync(f,id) && BdwGpuFileDestroySync(f,alias));
        }
        eb.context=contextId;assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-2 && !fake.request);eb.context=0;
        fake.rejectSubmission=true;
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==-16);
        auto* buffer=BdwGpuFileGetBuffer(f,fresh);assert(buffer && !BdwGpuBufferGpuUses(buffer));
        fake.rejectSubmission=false;
        assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==0 && fake.request);
        assert(BdwGpuBufferGpuUses(buffer)==1);
        wait.handle=fresh;wait.timeout=0;assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==-62);
        assert(queue.Cancel(9,fake.request));BdwExecRequestState state{};
        assert(!BdwGpuBufferGpuUses(buffer) && BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==0);
        auto* cancelled=queue.Reap(9,fake.request,state);assert(cancelled && state==BdwExecRequestState::Cancelled);
        assert(BdwExecSnapshotRelease(cancelled,false));
        if(flushSupported){
            assert(BdwIntelRenderIoctl(f,ioctlCommand(0x69,sizeof(eb)),execArg,user)==0);
            uint64_t active=0;BdwExecSnapshot* job=nullptr;
            assert(queue.StartNext(active,job) && active==fake.request && job);
            RenderAllocator renderAlloc;TableAllocator tableAlloc;BdwRenderOneShot shot;BdwExecTables tables;
            BdwPpgttMapping workspace[1]{};RenderBackend backend;uint32_t dma=99;
            assert(shot.Prepare(renderAlloc,65536,42,99,renderStaging) && tables.Prepare(tableAlloc,job));
            assert(shot.AttachExternalSnapshot(renderAlloc,tables,tableAlloc,job,workspace,1));
            assert(tables.InspectDma(tableAlloc,dma) && tables.Publish(tableAlloc) && shot.PublishPrepared(renderAlloc));
            assert(BdwExecSnapshotSyncForDevice(job) && BdwExecSnapshotInspectDma(job)==BdwDmaSnapshotOk);
            assert(shot.ArmExternalSnapshot(renderAlloc,tableAlloc) && shot.ExecuteTakenOver(renderAlloc,backend,0x800000));
            assert(shot.PollContextSwitch(backend)==BdwCsbPoll::Complete && shot.RetireAfterReset(backend,true));
            assert(shot.DetachStoppedSnapshot(renderAlloc,job) && shot.ReleaseStopped(renderAlloc) && tables.ReleaseStopped(tableAlloc,true));
            assert(queue.Finish(active,true,true) && !BdwGpuBufferGpuUses(buffer));
            assert(BdwIntelRenderIoctl(f,waitCmd,waitArg,user)==0);
            assert(queue.Reap(9,active,state)==job && state==BdwExecRequestState::Complete && BdwExecSnapshotRelease(job,false));
        }
        BdwGpuBufferUnref(buffer);
        assert(BdwGpuFileCloseBuffer(f,fresh));user.submit=nullptr;fake.queue=nullptr;
    }
    struct Offset {uint32_t handle,pad;uint64_t offset,flags,extensions;} map{create.handle,0,0,2,0};
    const auto mapCmd=ioctlCommand(0x64,sizeof(map));assert(BdwIntelRenderIoctl(f,mapCmd,reinterpret_cast<uint64_t>(&map),user)==0 && map.offset);
    auto* pinMapping=BdwGpuFileGetMapping(f,map.offset+4096,4096,offset);assert(pinMapping && offset==4096);
    {const uint64_t wb=map.offset;map.flags=1;map.offset=0;assert(BdwIntelRenderIoctl(f,mapCmd,reinterpret_cast<uint64_t>(&map),user)==0 && map.offset==wb);}
    for(uint64_t bad:{uint64_t{0},uint64_t{3},uint64_t{4}}){map.flags=bad;assert(BdwIntelRenderIoctl(f,mapCmd,reinterpret_cast<uint64_t>(&map),user)==-22);}
    struct Close {uint32_t handle,pad;} close{create.handle,0};
    assert(BdwIntelRenderIoctl(f,ioctlCommand(9,sizeof(close)),reinterpret_cast<uint64_t>(&close),user)==0);
    assert(BdwIntelRenderIoctl(f,ioctlCommand(9,sizeof(close)),reinterpret_cast<uint64_t>(&close),user)==-2);
    assert(BdwGpuBufferBytes(pinMapping)==8192);BdwGpuFileUnref(f);BdwGpuBufferUnref(pinMapping);
    assert(BdwIntelRenderIoctl(nullptr,createCmd,createArg,user)==-9);
    // Execbuffer decode limits and per-check refusal reasons (STK Cornfield
    // Crossing, int88: a scene of more than 256 MiB was refused as
    // "execbuffer decode" EINVAL). Forked: shared backing and allocation
    // indices stay private to this child.
    {pid_t child=fork();assert(child>=0);if(!child){
        sharedBacking=true;allocated=0;
        struct RawObject {uint32_t handle,relocCount;uint64_t relocs,alignment,offset,flags,reserved1,reserved2;};
        struct RawExec {uint64_t objects;uint32_t count,start,length,dr1,dr4,clipCount;uint64_t clips,flags,context,fences;};
        auto* lf=BdwGpuFileCreate();assert(lf);
        struct Seen {uint32_t pages=0,objects=0;unsigned calls=0;} seen;
        FakeUser fake2{};BdwI915UserAccess lu{&fake2,ReadUser,WritableUser,WriteUser,UserNow,UserSleep};
        // Records what decode admitted, then refuses: the ioctl releases it.
        static Seen* seenPtr=nullptr;seenPtr=&seen;
        lu.submit=[](void*,BdwExecSnapshot* s)->int64_t{seenPtr->pages=BdwExecSnapshotPageCount(s);
            seenPtr->objects=BdwExecSnapshotObjectCount(s);++seenPtr->calls;BdwNoteRefusal("test submit");return -16;};
        uint64_t r=0;const uint64_t big=uint64_t{65536}*4096;
        uint32_t h[6]{};for(unsigned i=0;i<4;++i){h[i]=BdwGpuFileCreateBuffer(lf,big,r);assert(h[i] && r==big);}
        h[4]=BdwGpuFileCreateBuffer(lf,4096,r);h[5]=BdwGpuFileCreateBuffer(lf,4096,r);assert(h[4] && h[5]);
        constexpr uint64_t base=uint64_t{1}<<32,pinned=16|8; // above 4 GiB, PINNED|48B like iris
        // Object i of a dense set at base; the 1-page batch last.
        auto exec=[&](std::initializer_list<uint32_t> handles,RawObject* objs,uint64_t flags=(1u<<11)|(1u<<12)){
            uint32_t n=0;uint64_t at=base;
            for(uint32_t handle:handles){objs[n]={handle,0,0,0,at,pinned,0,0};
                at+=(handle==h[4]||handle==h[5])?4096:big;++n;}
            RawExec e{reinterpret_cast<uint64_t>(objs),n,0,8,0,0,0,0,flags,0,0};return e;};
        auto run=[&](RawExec& e){return BdwIntelRenderIoctl(lf,ioctlCommand(0x69,sizeof(e)),reinterpret_cast<uint64_t>(&e),lu);};
        auto expect=[&](int64_t result,BdwExecReject why,uint64_t value,uint64_t limit,uint32_t object){
            const char* got=BdwTakeRefusal();BdwRefusalDetail d{};
            // Own the expected text so literal pooling cannot hide an address comparison.
            const std::string expectedName=BdwExecRejectName(why);
            const bool detailFound=BdwRefusalDetailFor(got,d);
            if(!got || expectedName!=got || !detailFound || d.value!=value || d.limit!=limit || d.object!=object){
                fprintf(stderr,"refusal mismatch: got %s value=%lu limit=%lu object=%u, want %s value=%lu limit=%lu object=%u result=%ld\n",
                    got?got:"(none)",(unsigned long)d.value,(unsigned long)d.limit,d.object,expectedName.c_str(),
                    (unsigned long)value,(unsigned long)limit,object,(long)result);
                assert(false);}
            assert(result==-22 || result==-2 || result==-14);};
        RawObject objs[8]{};
        // 65537 pages: refused before (the old 65536-page decode limit),
        // admitted now. The fake submit sees the whole set.
        {auto e=exec({h[0],h[4]},objs);assert(run(e)==-16 && seen.calls==1 && seen.pages==65537 && seen.objects==2);
         const char* why=BdwTakeRefusal();assert(why && !std::strcmp(why,"test submit"));}
        // 3x65536+1 pages (768 MiB): admitted.
        {auto e=exec({h[0],h[1],h[2],h[4]},objs);assert(run(e)==-16 && seen.calls==2 && seen.pages==196609);(void)BdwTakeRefusal();}
        // Exactly the page limit, densely: decoded, but 1 GiB needs 515
        // page tables > 512, so ENOSPC with its own reason.
        {auto e=exec({h[0],h[1],h[2],h[3]},objs);e.length=8;assert(run(e)==-28 && seen.calls==2);
         const char* why=BdwTakeRefusal();BdwRefusalDetail d{};
         assert(why && std::strstr(why,"512 page tables") && BdwRefusalDetailFor(why,d) && d.value==262144 && d.limit==512);}
        // Limit + 1 page: decode refuses with the page limit and its values.
        {auto e=exec({h[0],h[1],h[2],h[3],h[4]},objs);const auto before=BdwExecRejectCount(BdwExecReject::PageLimit);
         expect(run(e),BdwExecReject::PageLimit,262145,BdwExecMaxPages,4);
         assert(BdwExecRejectCount(BdwExecReject::PageLimit)==before+1 && seen.calls==2);}
        // Genuinely invalid submissions stay refused, each with its reason.
        {auto e=exec({h[4],h[4]},objs);objs[1].offset=base+8192;expect(run(e),BdwExecReject::HandleDuplicate,h[4],8192,1);}
        {auto e=exec({h[5],h[4]},objs);objs[0].handle=4000;expect(run(e),BdwExecReject::HandleInvalid,4000,8192,0);}
        {auto e=exec({h[5],h[4]},objs);objs[1].offset=base;expect(run(e),BdwExecReject::ObjectOverlap,base,base+4096,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);objs[0].flags=8;expect(run(e),BdwExecReject::ObjectNotPinned,8,16,0);}
        {auto e=exec({h[5],h[4]},objs);objs[0].flags|=uint64_t{1}<<9;expect(run(e),BdwExecReject::ObjectFlags,pinned|(1u<<9),4|8|16|64|128,0);}
        {auto e=exec({h[5],h[4]},objs);objs[0].relocCount=1;expect(run(e),BdwExecReject::Relocations,1,0,0);}
        {auto e=exec({h[5],h[4]},objs);objs[1].reserved1=5;expect(run(e),BdwExecReject::ObjectReserved,5,0,1);}
        {auto e=exec({h[5],h[4]},objs);objs[0].offset=base+12;expect(run(e),BdwExecReject::ObjectAddressAlignment,base+12,4096,0);}
        {auto e=exec({h[5],h[4]},objs);objs[0].alignment=2048;expect(run(e),BdwExecReject::ObjectAlignment,2048,4096,0);}
        {auto e=exec({h[0],h[4]},objs);objs[0].offset=(uint64_t{1}<<48)-4096;
         expect(run(e),BdwExecReject::ObjectBeyond48,(uint64_t{1}<<48)-4096+big,uint64_t{1}<<48,0);}
        {auto e=exec({h[5],h[4]},objs);objs[0].offset=uint64_t{1}<<48;expect(run(e),BdwExecReject::ObjectAddress,uint64_t{1}<<48,uint64_t{1}<<48,0);}
        {auto e=exec({h[5],h[4]},objs);objs[0].flags=16;objs[0].offset=uint64_t{1}<<32;
         expect(run(e),BdwExecReject::ObjectBeyond4G,(uint64_t{1}<<32)+4096,uint64_t{1}<<32,0);}
        {auto e=exec({h[5],h[4]},objs);objs[1].flags|=4;expect(run(e),BdwExecReject::BatchProtected,pinned|4,0,1);}
        {auto e=exec({h[5],h[4]},objs);e.length=8192;expect(run(e),BdwExecReject::BatchRange,8192,4096,1);}
        {auto e=exec({h[5],h[4]},objs,1u<<12);expect(run(e),BdwExecReject::NoRelocMissing,1u<<12,1u<<11,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs,(1u<<11)|(1u<<30));expect(run(e),BdwExecReject::Flags,(1u<<11)|(1u<<30),
            (1u<<11)|(1u<<12)|(1u<<18)|(1u<<19)|(1u<<21)|63,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);e.count=8193;expect(run(e),BdwExecReject::ObjectCount,8193,8192,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);e.length=12;expect(run(e),BdwExecReject::BatchAlignment,12,8,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);e.fences=1;expect(run(e),BdwExecReject::InOutFence,1,0,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);e.clipCount=1;expect(run(e),BdwExecReject::Cliprects,1,0,BdwRefusalNoObject);}
        {auto e=exec({h[5],h[4]},objs);e.flags|=1u<<19;expect(run(e),BdwExecReject::FenceArrayShape,0,BdwMaxSubmissionFences,BdwRefusalNoObject);}
        // A valid small submission still reaches submit.
        {auto e=exec({h[5],h[4]},objs);assert(run(e)==-16 && seen.calls==3 && seen.pages==2);(void)BdwTakeRefusal();}
        BdwGpuFileUnref(lf);_exit(0);
    }int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));}
}
