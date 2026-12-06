#include <cassert>
#include <cstdlib>
#include <cstring>

#include "pipe.h"
#include "chrome_style.h"
#include "debug_pairing_sheet.h"
#include "memory/physical_memory.h"
#include "process.h"
#include "rtx_pairing_process.h"
#include "rtx_pairing_start.h"
#include "rtx_pairing_worker_lease.h"
#include "rtx_pairing_worker_syscall.h"
#include "rtx_pairing_worker_image.h"
#include "vfs.h"

namespace {
alignas(4096) uint32_t paintPool[512*512];
bool allocatedPaint=false;
unsigned releasedPaint=0;
brook::Process task{};
brook::FdEntry slots[4]{};
brook::AddressSpaceState space{};
brook::Vnode* const root = reinterpret_cast<brook::Vnode*>(1);
unsigned releases = 0, childDisposals = 0, allocations = 0;
bool backing = true, revokedDuringCreate = false, refuseMemory = false;
int imageResult = 0;
bool bootReady = true, replaceBoot = false, replaceDisplay = false, birthAccepted = true;
unsigned births = 0;
uint8_t bootValue = 3;
uint64_t nextIncarnation = 9;
brook::RtxPairingStartupProof proof{1,2,3,3};
brook::RtxPairingWorkerAttachment* birthAttachment=nullptr;
uint64_t now=101;
unsigned clockReadsUntilExpiry=0;
bool allowApproval=false, locked=false;
unsigned approvals=0;
brook::RtxPairingWorkerIpc* ipcFixture=nullptr;
brook::RtxPairingStartupProof ReadProof(void*) { return proof; }
}

extern "C" void* kmalloc(uint64_t size)
{
    if (refuseMemory && size == sizeof(brook::OpenFile)) return nullptr;
    ++allocations;
    return std::malloc(size);
}
extern "C" void kfree(void* p) { --allocations; std::free(p); }

extern "C" void crypto_wipe(void* memory,size_t bytes) { std::memset(memory,0,bytes); }

namespace brook {
PhysicalAddress PmmAllocPagesBelow(uint64_t pages,uint64_t,MemTag,uint16_t,PmmOwner)
{
    assert(!allocatedPaint && pages<=sizeof(paintPool)/4096);
    allocatedPaint=true;
    return PhysicalAddress(reinterpret_cast<uint64_t>(paintPool));
}
void PmmFreePage(PhysicalAddress address)
{
    assert(allocatedPaint && address.raw()==reinterpret_cast<uint64_t>(paintPool)+4096*releasedPaint);
    ++releasedPaint;
    auto* page=reinterpret_cast<const uint32_t*>(address.raw());
    for(unsigned i=0;i<1024;++i)assert(!page[i]);
}
bool UsbSystemPairingBackingAvailable() { return backing; }
Vnode* UsbSystemPairingOpenRoot() { return backing ? root : nullptr; }
void VfsRelease(Vnode* node) { assert(node == root); ++releases; }
int RtxPairingReadWorker(ExecutableImage&) { return imageResult; }
void FreeExecutableImage(ExecutableImage*) {}
void KMutexInit(KMutex*) {}
void KMutexLock(KMutex*) { assert(!locked); locked=true; }
void KMutexUnlock(KMutex*) { assert(locked); locked=false; }
Process* ProcessCurrent() { return &task; }
uint64_t ApicTickCount()
{
    if(clockReadsUntilExpiry && !--clockReadsUntilExpiry)return 180;
    return now;
}
uint64_t CopyFromUserBytes(void* out,uint64_t in,uint64_t bytes) {
    assert(!locked);
    if(!in)return 0;
    std::memcpy(out,reinterpret_cast<const void*>(in),bytes);
    return bytes;
}
uint64_t CopyToUserBytes(uint64_t out,const void* in,uint64_t bytes) {
    assert(!locked);
    if(!out)return 0;
    std::memcpy(reinterpret_cast<void*>(out),in,bytes);
    return bytes;
}
void PipeReleaseEnd(PipeBuffer* end, bool write)
{
    assert(end);
    if (write) --end->writers;
    else --end->readers;
    if (!end->readers && !end->writers) PipeBufferDestroy(end);
}
void FdReleaseOwnedEntry(const FdEntry& entry)
{
    if (entry.type == FdType::Vnode) VfsRelease(static_cast<Vnode*>(entry.handle));
    if (entry.type == FdType::Pipe) PipeReleaseEnd(static_cast<PipeBuffer*>(entry.handle),false);
    OpenFileRelease(entry.file);
}
Process* ProcessCreateExecutable(const ExecutableImage&, int argc, const char* const* argv,
                                 int envc, const char* const*, const FdEntry* fds, uint32_t uid, uint32_t gid)
{
    assert(argc == 1 && !std::strcmp(argv[0], RtxPairingWorkerPath) && !envc && !uid && !gid);
    task.pid = 7;
    task.incarnation = nextIncarnation++;
    task.uid = task.euid = 0;
    task.addressSpace = &space;
    task.fds = slots;
    space.identity = 15;
    space.dumpable = true;
    for (unsigned i = 0; i < 3; ++i) slots[i] = fds[i];
    slots[3].type = FdType::DebugSerial;
    if (revokedDuringCreate) backing = false;
    if (replaceBoot) ++bootValue;
    if (replaceDisplay) ++proof.displayGeneration;
    return &task;
}
bool DebugBridgeV3ReadPairingBootId(uint8_t (&out)[16])
{
    if (!bootReady) return false;
    std::memset(out,bootValue,sizeof(out));
    return true;
}
static bool expectPublishedService=false;
bool SchedulerAddProcessWithSeccomp(Process* worker,Process* parent)
{
    assert(worker==&task && !parent && birthAttachment && birthAttachment->actions==slots[0].handle);
    assert(birthAttachment->proof==proof && birthAttachment->boot[0]==bootValue);
    assert(RtxPairingProcessMatches(birthAttachment->identity,worker) &&
           g_rtxPairingWorkerLease.Current(task.incarnation) && !space.dumpable);
    if(expectPublishedService) {
        BrookPairingWorkerInfo info{};
        assert(sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_INFO,
               reinterpret_cast<uint64_t>(&info),sizeof(info),0,0,0)==0);
        assert(info.boot[0]==bootValue && !info.guarded_generation);
    }
    ++births;
    return birthAccepted;
}
void ProcessDiscardUnpublished(Process* child)
{
    assert(child == &task && !space.dumpable);
    ++childDisposals;
    for (auto& entry : slots) {
        FdReleaseOwnedEntry(entry);
        entry = {};
    }
}
}

static void TestCheckedPainter(const brook::RtxPairingWorkerService& service,
                               brook::RtxPairingPaintIdentity identity)
{
    using namespace brook;
    const uint64_t incarnation=service.worker->identity.incarnation;
    const uint64_t generation=service.worker->proof.serviceGeneration;
    const auto& capture=g_rtxPairingCaptureFence;
    for(uint64_t epoch=1;epoch<=identity.guard;++epoch) {
        assert(g_rtxPairingCaptureFence.Begin(1)==epoch);
        if(epoch==identity.guard)break;
        assert(g_rtxPairingCaptureFence.Dismiss(epoch) &&
               g_rtxPairingCaptureFence.RetireHead(epoch,0));
    }
    RtxPairingRaster raster;
    assert(raster.Allocate(512,512));
    const FontAtlas dummy{};
    const ChromeFontSet fonts{{&dummy,&dummy,&dummy,&dummy,&dummy,&dummy,&dummy,&dummy}};
    const ChromeStyle style{{},&DesktopMetric100,&fonts,false,255,nullptr};
    assert(RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    unsigned white=0, black=0;
    for(auto pixel:paintPool) {
        assert(pixel>>24==255);
        if(pixel==0xffffffffu)++white;
        if(pixel==0xff000000u)++black;
    }
    assert(white>100 && black>100);
    auto bad=identity;
    ++bad.code;
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation,bad,raster,style));
    for(auto pixel:paintPool)assert(!pixel);
    assert(!RtxPairingPaintWorkerView(service,incarnation+1,generation,identity,raster,style));
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation+1,identity,raster,style));
    backing=false;
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    backing=true;
    now=180;
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    now=101;
    clockReadsUntilExpiry=2;
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    for(auto pixel:paintPool)assert(!pixel);
    assert(RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    assert(g_rtxPairingCaptureFence.Dismiss(identity.guard));
    assert(!RtxPairingPaintWorkerView(service,incarnation,generation,identity,raster,style));
    for(auto pixel:paintPool)assert(!pixel);
    assert(raster.Release() && releasedPaint==sizeof(paintPool)/4096);
    assert(g_rtxPairingCaptureFence.RetireHead(identity.guard,0));
    assert(!capture.Holds(identity.guard,true));
}

static void TestPrivateIpc(const brook::RtxPairingWorkerAttachment& attachment)
{
    using namespace brook;
    assert(sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_INFO,0,0,0,0,0)==-13);
    RtxPairingWorkerIpc ipc;
    ipcFixture=&ipc;
    RtxPairingWorkerService service{
        &ipc,&attachment,nullptr,ReadProof,
        [](void*) { BrookPairingWorkerInfo info{}; info.address[0]=192;return info; },
        [](void*,uint64_t prompt,uint64_t guarded,uint64_t tick) {
            assert(locked && prompt==44 && guarded>=11 && tick==now);
            ++approvals;
            ipcFixture->Fence();
            return allowApproval;
        },
    };
    const auto publication=RtxPairingWorkerServicePublication(service);
    assert(publication.bind(publication.context,attachment));
    assert(!publication.bind(publication.context,attachment));
    assert(!RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,proof.serviceGeneration));
    assert(!RtxPairingFenceWorkerService(service,attachment.identity.incarnation,proof.serviceGeneration+1));
    auto invoke=[](uint64_t op,auto& value) {
        return sys_brook_rtx_pairing_worker(op,reinterpret_cast<uint64_t>(&value),sizeof(value),0,0,0);
    };
    BrookPairingWorkerInfo info{};
    assert(invoke(BROOK_PAIRING_WORKER_INFO,info)==0 && !info.guarded_generation);
    assert(info.version==BROOK_PAIRING_WORKER_VERSION && info.boot[0]==bootValue);
    assert(!RtxPairingOpenWorkerService(service,attachment.identity.incarnation,
                                      proof.serviceGeneration+1,44,11,200));
    assert(!RtxPairingOpenWorkerService(service,attachment.identity.incarnation,
                                      proof.serviceGeneration,44,11,now));
    assert(RtxPairingOpenWorkerService(service,attachment.identity.incarnation,
                                     proof.serviceGeneration,44,11,200));
    assert(invoke(BROOK_PAIRING_WORKER_INFO,info)==0 && info.prompt_generation==44 &&
           info.guarded_generation==11 && info.deadline==200);
    BrookPairingWorkerStatus status{};
    status.version=BROOK_PAIRING_WORKER_VERSION;
    status.state=uint8_t(debug_pairing::LocalState::CodeVisible);
    status.generation=1;
    status.code_generation=2;
    status.expires=180;
    std::strcpy(status.address,"inert-address");
    std::strcpy(status.device_fingerprint,"inert-fingerprint");
    std::strcpy(status.words,"inert words");
    std::strcpy(status.qr,"inert-qr");
    BrookPairingWorkerGrant grant{44,11,2};
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13); // no published candidate
    assert(invoke(BROOK_PAIRING_WORKER_STATUS,status)==0);
    debug_pairing::LocalView view{};
    assert(ipc.PrivateView(proof,11,now,view) && !std::strcmp(view.words,status.words));
    TestCheckedPainter(service,{11,1,2});
    const auto publicStatus=ipc.PublicStatus();
    const auto* publicBytes=reinterpret_cast<const char*>(&publicStatus);
    for(size_t i=0;i+std::strlen(status.words)<=sizeof(publicStatus);++i)
        assert(std::memcmp(publicBytes+i,status.words,std::strlen(status.words)));
    auto wrong=grant;
    ++wrong.prompt_generation;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,wrong)==-13);
    ++space.identity;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    --space.identity;
    const auto reopen=[&] {
        assert(ipc.Open(44,++grant.guarded_generation,200));
        ++status.generation;
        grant.code_generation=++status.code_generation;
        assert(invoke(BROOK_PAIRING_WORKER_STATUS,status)==0);
    };
    ++bootValue;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    --bootValue;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    reopen();
    backing=false;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13 &&
           !ipc.PrivateView(proof,grant.guarded_generation,now,view) && !view.words[0]);
    backing=true;
    reopen();
    ++proof.serviceGeneration;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    --proof.serviceGeneration;
    reopen();
    now=180;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13 && !approvals);
    now=101;
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    reopen();
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==0);
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==-13 && approvals==1 && ipc.Drained());
    assert(!ipc.PrivateView(proof,grant.guarded_generation,now,view) && !view.words[0]);

    allowApproval=true;
    reopen();
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==0 && !ipc.Drained() && approvals==2);
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==-13 && approvals==2);
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    assert(!RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,proof.serviceGeneration));
    BrookPairingWorkerEnrollment durable{grant,1,{}};
    auto stale=durable;
    --stale.grant.code_generation;
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,stale)==-5 && !ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,durable)==0 && !ipc.Drained());
    assert(!RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,proof.serviceGeneration));
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,durable)==-5);
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,stale.grant)==-13 && !ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,grant)==0 && ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,grant)==-13);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,durable)==-95);
    reopen();
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==0);
    BrookPairingWorkerEnrollment uncertain{grant,0,{}};
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,uncertain)==-5);
    assert(ipc.Drained() && !ipc.Open(44,99,200) && !ipc.Clear());
    const uint64_t incarnation=attachment.identity.incarnation;
    assert(RtxPairingFenceWorkerService(service,incarnation,proof.serviceGeneration));
    g_rtxPairingWorkerLease.Retire(incarnation);
    assert(!RtxPairingCollectWorkerExit(service,incarnation+1,proof.serviceGeneration));
    assert(!RtxPairingCollectWorkerExit(service,incarnation,proof.serviceGeneration+1));
    assert(RtxPairingCollectWorkerExit(service,incarnation,proof.serviceGeneration));
    assert(!RtxPairingCollectWorkerExit(service,incarnation,proof.serviceGeneration));
}

int main()
{
    using namespace brook;
    RtxPairingProcess worker{};
    backing = false;
    assert(RtxPairingPrepareProcess(worker) == -19 && !worker.task && !releases);
    backing = true;
    imageResult = -13;
    assert(RtxPairingPrepareProcess(worker) == -13 && !worker.task && releases == 1);
    imageResult = 0;
    refuseMemory = true;
    assert(RtxPairingPrepareProcess(worker) == -12 && !worker.task && releases == 2 && !allocations);
    refuseMemory = false;
    revokedDuringCreate = true;
    assert(RtxPairingPrepareProcess(worker) == -19 && !worker.task && releases == 3 &&
           !allocations && childDisposals == 1);
    backing = true;
    revokedDuringCreate = false;
    assert(RtxPairingPrepareProcess(worker) == 0 && worker.task == &task && worker.actions && allocations == 3);
    assert(RtxPairingPrepareProcess(worker) == -22 && RtxPairingProcessMatches(worker.identity,&task));
    assert(!space.dumpable && slots[0].flags == 0 && slots[0].fdFlags == 1 && slots[3].fdFlags == 1);
    assert(slots[3].handle == root && slots[3].type == FdType::Vnode && !FdStatus(slots+3));
    ++space.identity; // exec with identical PID and incarnation
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    --space.identity;
    ++task.incarnation; // PID reuse
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    --task.incarnation;
    task.isThread = true;
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    task.isThread = false;
    task.euid = 1000;
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    ProcessDiscardUnpublished(worker.task);
    PipeReleaseEnd(worker.actions,true);
    assert(releases == 4 && !allocations && childDisposals == 2);

    RtxPairingWorkerAttachment attachment{};
    birthAttachment=&attachment;
    const auto admitted=proof;
    proof.displayGeneration=0;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    proof=admitted;
    proof.privacyGeneration=0;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    proof=admitted;
    proof.serviceGeneration=0;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    proof=admitted;
    proof.heads=4;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    proof=admitted;
    backing=false;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    backing=true;
    bootReady=false;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births);
    bootReady=true;
    replaceBoot=true;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-116 && !births && !allocations);
    replaceBoot=false;
    replaceDisplay=true;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-116 && !births && !allocations);
    replaceDisplay=false;
    revokedDuringCreate=true;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-19 && !births && !allocations);
    revokedDuringCreate=false;
    backing=true;
    birthAccepted=false;
    RtxPairingWorkerIpc unpublished;
    RtxPairingWorkerService birthService{&unpublished,&attachment,nullptr,ReadProof,
        [](void*) { return BrookPairingWorkerInfo{}; },
        [](void*,uint64_t,uint64_t,uint64_t) { return false; }};
    expectPublishedService=true;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr,
           RtxPairingWorkerServicePublication(birthService))==-11 && !attachment.actions &&
           !g_rtxPairingWorkerLease.Owner() && !allocations && births==1);
    assert(sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_INFO,0,0,0,0,0)==-13);
    expectPublishedService=false;
    birthAccepted=true;
    proof.privacyGeneration=11;
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==0 && attachment.actions && births==2);
    assert(!g_rtxPairingWorkerLease.Arm(task.incarnation+1));
    assert(RtxPairingStartWorker(attachment,ReadProof,nullptr)==-22 && births==2);
    TestPrivateIpc(attachment);
    g_rtxPairingWorkerLease.Retire(task.incarnation);
    ProcessDiscardUnpublished(&task); // teardown of the fake scheduler's task
    PipeReleaseEnd(attachment.actions,true);
    assert(!allocations);
}
