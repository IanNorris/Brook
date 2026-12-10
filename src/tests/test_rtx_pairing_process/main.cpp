#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "pipe.h"
#include "chrome_style.h"
#include "debug_bridge_v3.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "update/debug_pairing_state.h"
#include "update/payload.h"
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
uint64_t monotonicOffset=0;
bool KvmClockAvailable() { return monotonicOffset!=0; }
uint64_t KvmClockReadNs() { return (now+monotonicOffset)*1000000; }
bool TscClockAvailable() { return false; }
uint64_t TscClockReadNs() { return 0; }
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
uint64_t bridgeRevocations=0;
unsigned bridgePublications=0, bridgeRevokes=0;
bool bridgeDrained=true;
bool DebugBridgeV3ReadPairedOwner(DebugBridgeV3PairedOwner& out)
{
    out={};
    if (!bootReady || !backing) return false;
    std::memset(out.boot,bootValue,sizeof(out.boot));
    out.volume=5;
    out.revocations=bridgeRevocations;
    return true;
}
bool DebugBridgeV3PublishPairedPolicy(const debug_pairing::StoreState& state,const DebugBridgeV3PairedOwner& owner,bool)
{
    assert(state.enabled && state.count);
    if (owner.revocations!=bridgeRevocations || owner.volume!=5 || owner.boot[0]!=bootValue) return false;
    ++bridgePublications;
    return true;
}
void DebugBridgeV3RevokeLocalPairing() { ++bridgeRevocations; ++bridgeRevokes; }
bool DebugBridgeV3LocalCommandsDrained() { return bridgeDrained; }
void PipePollNotify(PipeBuffer*,uint32_t) {}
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

// The sealed code panel repaints only its countdown rectangle, through the
// same checked worker view, and never before seal or with a stale identity.
static void TestCountdownRefresh(const brook::RtxPairingWorkerService& service,
                                 brook::RtxPairingPaintIdentity identity,brook::RtxPairingRaster& raster,
                                 const brook::ChromeStyle& style)
{
    using namespace brook;
    const uint64_t incarnation=service.worker->identity.incarnation;
    const uint64_t generation=service.worker->proof.serviceGeneration;
    // Unsealed: the staging buffer is not a presenting buffer.
    assert(!RtxPairingRefreshWorkerCountdown(service,incarnation,generation,identity,raster,style));
    static uint32_t painted[512*512];
    __builtin_memcpy(painted,paintPool,sizeof(painted));
    const nvdisp::PairingCleanRaster frame{7,identity.guard,9,11,0};
    assert(raster.Seal(frame,{0,0,512,512}) && raster.Lease().IsOpaque() && !raster.PaintBuffer());
    constexpr uint32_t poison=0x12345678u;
    for(auto& pixel:paintPool)pixel=poison;
    auto bad=identity;
    ++bad.code;
    assert(!RtxPairingRefreshWorkerCountdown(service,incarnation,generation,bad,raster,style));
    assert(!RtxPairingRefreshWorkerCountdown(service,incarnation+1,generation,identity,raster,style));
    for(auto pixel:paintPool)assert(pixel==poison);
    assert(RtxPairingRefreshWorkerCountdown(service,incarnation,generation,identity,raster,style));
    // Exactly one rectangle changed, back to the first paint's pixels.
    int x0=512,y0=512,x1=-1,y1=-1;
    unsigned changed=0;
    for(int y=0;y<512;++y)for(int x=0;x<512;++x) {
        if(paintPool[y*512+x]==poison)continue;
        ++changed;
        assert(paintPool[y*512+x]==painted[y*512+x]);
        x0=x<x0?x:x0; y0=y<y0?y:y0; x1=x>x1?x:x1; y1=y>y1?y:y1;
    }
    assert(changed && changed==unsigned((x1-x0+1)*(y1-y0+1)));
    assert(changed<512u*512u/8u); // the countdown line, not the QR or words

    // Give each digit a distinct one-pixel glyph so advancing the code clock
    // proves the repaint changes the displayed value, not only the fill.
    uint8_t alpha[10]{};
    GlyphInfo digits[10]{};
    for(unsigned i=0;i<10;++i) {
        alpha[i]=uint8_t(25*(i+1));
        digits[i]={int16_t(i),0,int16_t(i+1),1,0,1,2};
    }
    const FontAtlas digitFont{alpha,10,1,digits,10,'0',1,0,2};
    const ChromeFontSet digitFonts{{&digitFont,&digitFont,&digitFont,&digitFont,
                                    &digitFont,&digitFont,&digitFont,&digitFont}};
    ChromeStyle digitStyle=style;
    digitStyle.fonts=&digitFonts;
    debug_pairing::LocalView view{};
    assert(service.ipc->PrivateView(service.worker->proof,identity.guard,now,view));
    view.expiryMs=10000;
    assert(RtxPairingPaintCountdown(raster,g_rtxPairingCaptureFence,identity,view,digitStyle,8000));
    static uint32_t earlier[512*512];
    __builtin_memcpy(earlier,paintPool,sizeof(earlier));
    assert(RtxPairingPaintCountdown(raster,g_rtxPairingCaptureFence,identity,view,digitStyle,9000));
    unsigned different=0;
    for(int y=0;y<512;++y)for(int x=0;x<512;++x) {
        if(paintPool[y*512+x]==earlier[y*512+x])continue;
        assert(x>=x0 && x<=x1 && y>=y0 && y<=y1);
        ++different;
    }
    assert(different==1);
    __builtin_memcpy(paintPool,painted,sizeof(painted));
    assert(raster.Lease().CancelUnsubmitted(identity.guard) && raster.PaintBuffer());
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
    TestCountdownRefresh(service,identity,raster,style);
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

namespace {
brook::debug_pairing::StoreState EnrolledState(uint8_t seedByte)
{
    brook::debug_pairing::StoreState state{};
    state.enabled=true;
    state.count=1;
    std::memset(state.deviceSeed,seedByte,sizeof(state.deviceSeed));
    uint8_t seed[32],secret[64];
    std::memset(seed,67,sizeof(seed));
    crypto_ed25519_key_pair(secret,state.operatorKey[0],seed);
    return state;
}

void DeviceFingerprint(const brook::debug_pairing::StoreState& state,uint8_t (&out)[32])
{
    uint8_t seed[32],secret[64],publicKey[32];
    std::memcpy(seed,state.deviceSeed,sizeof(seed));
    crypto_ed25519_key_pair(secret,publicKey,seed);
    BrookUpdateHash(publicKey,sizeof(publicKey),out);
}

void FingerprintHex(const brook::debug_pairing::StoreState& state,char (&out)[65])
{
    uint8_t raw[32];
    DeviceFingerprint(state,raw);
    for(unsigned i=0;i<32;++i)std::snprintf(out+2*i,3,"%02x",raw[i]);
}

BrookPairingWorkerPolicy Policy(const brook::debug_pairing::StoreState& state,uint8_t kind,
                                const BrookPairingWorkerGrant& grant,uint64_t recovery=0)
{
    BrookPairingWorkerPolicy policy{};
    policy.grant=grant;
    policy.recovery_generation=recovery;
    std::memset(policy.boot,bootValue,sizeof(policy.boot));
    policy.kind=kind;
    uint8_t bytes[brook::debug_pairing::StoreStateBytes];
    assert(brook::debug_pairing::EncodeStoreState(bytes,state));
    std::memcpy(policy.state,bytes,sizeof(bytes));
    return policy;
}

BrookPairingWorkerRecovery Identity(const brook::debug_pairing::StoreState& state,uint64_t generation)
{
    BrookPairingWorkerRecovery identity{};
    identity.generation=generation;
    identity.count=state.count;
    DeviceFingerprint(state,identity.device);
    for(unsigned i=0;i<state.count;++i)BrookUpdateHash(state.operatorKey[i],32,identity.operators[i]);
    std::memset(identity.digest,0x5a,sizeof(identity.digest));
    return identity;
}

void TestBootRestoreIpc(brook::RtxPairingWorkerAttachment attachment)
{
    using namespace brook;
    attachment.proof={0,0,12,0,BROOK_PAIR_PURPOSE_BOOT};
    RtxPairingWorkerIpc ipc;
    assert(ipc.Bind(attachment));
    const auto state=EnrolledState(93);
    auto identity=Identity(state,4);
    const auto restored=Policy(state,BROOK_PAIR_POLICY_RESTORED,{},4);
    assert(!ipc.Open(1,1,200));
    assert(!ipc.Policy(&task,attachment.proof,restored)); // no record report
    identity.retention=BROOK_PAIR_RETENTION_SESSION;
    assert(!ipc.Recovery(&task,attachment.proof,identity));
    identity.retention=BROOK_PAIR_RETENTION_PERSISTENT;
    assert(ipc.Recovery(&task,attachment.proof,identity));
    auto changed=state;
    changed.operatorKey[0][0]^=1;
    assert(!ipc.Policy(&task,attachment.proof,Policy(changed,BROOK_PAIR_POLICY_RESTORED,{},4)));
    assert(!ipc.Policy(&task,attachment.proof,Policy(EnrolledState(94),BROOK_PAIR_POLICY_RESTORED,{},4)));
    assert(ipc.Policy(&task,attachment.proof,restored));
    assert(!ipc.Policy(&task,attachment.proof,restored));

    RtxPairingWorkerIpc revoked;
    assert(revoked.Bind(attachment));
    DebugBridgeV3RevokeLocalPairing(); // user disables before boot restore completes
    assert(revoked.Recovery(&task,attachment.proof,identity));
    assert(!revoked.Policy(&task,attachment.proof,restored));
}

// A worker started over an existing dormant record: identity only, no code,
// restore only after the local controller authorizes the exact identity.
void TestRecoveryIpc(const brook::RtxPairingWorkerAttachment& attachment)
{
    using namespace brook;
    RtxPairingWorkerIpc ipc;
    assert(ipc.Bind(attachment));
    const auto state=EnrolledState(93);
    auto identity=Identity(state,4);
    BrookPairingWorkerRecovery out{};
    assert(!ipc.RecoveryIdentity(out));
    auto invalid=identity;
    std::memset(invalid.operators[1],1,32); // count says one operator
    assert(!ipc.Recovery(&task,proof,invalid));
    assert(ipc.Recovery(&task,proof,identity));
    assert(!ipc.Recovery(&task,proof,identity)); // once per worker
    assert(ipc.RecoveryIdentity(out) && !std::memcmp(&out,&identity,sizeof(out)));
    assert(!ipc.Open(44,11,200)); // a recovery worker never opens a code

    const uint64_t before=bridgePublications;
    const auto restored=Policy(state,BROOK_PAIR_POLICY_RESTORED,{},4);
    assert(!ipc.Policy(&task,proof,restored)); // no local Confirm yet
    auto shown=identity;
    shown.device[0]^=1;
    assert(!ipc.AuthorizeRestore(shown)); // a different fingerprint was confirmed
    shown=identity;
    ++shown.generation;
    assert(!ipc.AuthorizeRestore(shown));
    assert(ipc.AuthorizeRestore(identity));
    assert(!ipc.AuthorizeRestore(identity));
    auto enrolled=Policy(state,BROOK_PAIR_POLICY_ENROLLED,{1,2,3});
    assert(!ipc.Policy(&task,proof,enrolled)); // no enrollment on this attachment
    auto stale=Policy(state,BROOK_PAIR_POLICY_RESTORED,{},3);
    assert(!ipc.Policy(&task,proof,stale));
    assert(!ipc.Policy(&task,proof,Policy(EnrolledState(94),BROOK_PAIR_POLICY_RESTORED,{},4)));
    ++bootValue;
    assert(!ipc.Policy(&task,proof,Policy(state,BROOK_PAIR_POLICY_RESTORED,{},4))); // wrong boot
    --bootValue;
    assert(bridgePublications==before);
    assert(ipc.Policy(&task,proof,restored) && bridgePublications==before+1);
    assert(!ipc.Policy(&task,proof,restored)); // the authorization is consumed

    // The runtime may open the code channel before the worker reports a
    // dormant record; the report closes it, and no code opens afterwards.
    RtxPairingWorkerIpc early;
    assert(early.Bind(attachment) && early.Open(44,12,200));
    assert(early.Recovery(&task,proof,identity));
    BrookPairingWorkerInfo info{};
    assert(early.Info(&task,proof,{},now,info) && !info.guarded_generation);
    assert(!early.Open(44,13,200));
    debug_pairing::LocalView none{};
    assert(!early.PrivateView(proof,12,now,none));

    // A revoke between the local Confirm and the publication voids it.
    RtxPairingWorkerIpc second;
    assert(second.Bind(attachment) && second.Recovery(&task,proof,identity));
    assert(second.AuthorizeRestore(identity));
    DebugBridgeV3RevokeLocalPairing();
    assert(!second.Policy(&task,proof,restored) && bridgePublications==before+1);
}
} // namespace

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
    monotonicOffset=507;
    assert(RtxPairingOpenWorkerService(service,attachment.identity.incarnation,
                                     proof.serviceGeneration,44,11,200));
    assert(invoke(BROOK_PAIRING_WORKER_INFO,info)==0 && info.prompt_generation==44 &&
           info.guarded_generation==11 && info.deadline==200+monotonicOffset);
    BrookPairingWorkerStatus status{};
    status.version=BROOK_PAIRING_WORKER_VERSION;
    status.state=uint8_t(debug_pairing::LocalState::CodeVisible);
    status.generation=1;
    status.code_generation=2;
    status.expires=180+monotonicOffset;
    std::strcpy(status.address,"inert-address");
    const auto enrolledState=EnrolledState(93);
    FingerprintHex(enrolledState,status.device_fingerprint);
    std::strcpy(status.words,"inert words");
    std::strcpy(status.qr,"inert-qr");
    BrookPairingWorkerGrant grant{44,11,2};
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13); // no published candidate
    assert(invoke(BROOK_PAIRING_WORKER_STATUS,status)==0);
    debug_pairing::LocalView view{};
    assert(ipc.PrivateView(proof,11,now,view) && !std::strcmp(view.words,status.words));
    {
        const uint64_t inc=attachment.identity.incarnation, gen=proof.serviceGeneration;
        RtxPairingPaintIdentity code{};
        assert(RtxPairingWorkerCodeIdentity(service,inc,gen,11,now,code) &&
               code.guard==11 && code.state==1 && code.code==2);
        assert(!RtxPairingWorkerCodeIdentity(service,inc,gen,12,now,code) && !code.code);
        assert(!RtxPairingWorkerCodeIdentity(service,inc+1,gen,11,now,code));
        assert(!RtxPairingWorkerCodeIdentity(service,inc,gen,11,180,code)); // expired
        assert(RtxPairingWorkerServiceDrained(service,inc,gen) &&
               !RtxPairingWorkerServiceDrained(service,inc,gen+1));
    }
    TestCheckedPainter(service,{11,1,2});
    {
        const uint64_t inc=attachment.identity.incarnation, gen=proof.serviceGeneration;
        assert(!RtxPairingWorkerListenerClosed(service,inc,gen,11));
        BrookPairingWorkerStatus closed{};
        closed.version=BROOK_PAIRING_WORKER_VERSION;
        closed.generation=2;
        closed.state=uint8_t(debug_pairing::LocalState::Ready);
        assert(invoke(BROOK_PAIRING_WORKER_STATUS,closed)==0);
        assert(RtxPairingWorkerListenerClosed(service,inc,gen,11));
        assert(!RtxPairingWorkerListenerClosed(service,inc+1,gen,11) &&
               !RtxPairingWorkerListenerClosed(service,inc,gen+1,11) &&
               !RtxPairingWorkerListenerClosed(service,inc,gen,12));
        assert(ipc.Open(44,12,200,200+monotonicOffset));
        assert(!ipc.ListenerClosed(12));
        status.generation=3;
        grant.guarded_generation=12;
        assert(invoke(BROOK_PAIRING_WORKER_STATUS,status)==0);
    }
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
        assert(ipc.Open(44,++grant.guarded_generation,200,200+monotonicOffset));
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
    assert(!RtxPairingWorkerServiceDrained(service,attachment.identity.incarnation,proof.serviceGeneration));
    assert(!ipc.ListenerClosed(grant.guarded_generation));
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==-13 && approvals==2);
    assert(invoke(BROOK_PAIRING_WORKER_CODE_ACTIVE,grant)==-13);
    assert(!RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,proof.serviceGeneration));
    BrookPairingWorkerEnrollment durable{grant,1,{}};
    auto stale=durable;
    --stale.grant.code_generation;
    auto policy=Policy(enrolledState,BROOK_PAIR_POLICY_ENROLLED,grant);
    const uint64_t published=bridgePublications;
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,policy)==-13); // before the durable acknowledgement
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,stale)==-5 && !ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,durable)==0 && !ipc.Drained());
    assert(!RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,proof.serviceGeneration));
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,durable)==-5);
    auto wrongPolicy=policy;
    ++wrongPolicy.boot[3];
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,wrongPolicy)==-13); // wrong boot
    wrongPolicy=Policy(EnrolledState(94),BROOK_PAIR_POLICY_ENROLLED,grant);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,wrongPolicy)==-13); // not the device shown
    wrongPolicy=Policy(enrolledState,BROOK_PAIR_POLICY_ENROLLED,stale.grant);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,wrongPolicy)==-13);
    wrongPolicy=Policy(enrolledState,BROOK_PAIR_POLICY_RESTORED,{},1);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,wrongPolicy)==-13);
    wrongPolicy=policy;
    wrongPolicy.reserved[0]=1;
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,wrongPolicy)==-13);
    assert(bridgePublications==published);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,policy)==0 && bridgePublications==published+1);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,policy)==-13); // once per enrollment
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,stale.grant)==-13 && !ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,grant)==0 && ipc.Drained());
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,grant)==-13);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,policy)==-13);

    // Revoke (worker op) between the durable acknowledgement and POLICY.
    reopen();
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_BEGIN,grant)==0);
    durable.grant=grant;
    policy=Policy(enrolledState,BROOK_PAIR_POLICY_ENROLLED,grant);
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_END,durable)==0);
    bridgeDrained=false;
    assert(sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_REVOKE,0,0,0,0,0)==-11);
    bridgeDrained=true;
    assert(sys_brook_rtx_pairing_worker(BROOK_PAIRING_WORKER_REVOKE,0,0,0,0,0)==0);
    assert(invoke(BROOK_PAIRING_WORKER_POLICY,policy)==-13 && bridgePublications==published+1);
    assert(invoke(BROOK_PAIRING_WORKER_ENROLL_RELEASE,grant)==0 && ipc.Drained());

    // The runtime's disable path revokes and hands the worker its action.
    BrookPairingWorkerRecovery none{};
    assert(!RtxPairingRuntimeRecoveryIdentity(none) && !RtxPairingConfirmRestore(none));
    const unsigned revokes=bridgeRevokes;
    assert(RtxPairingRequestDisable() && bridgeRevokes==revokes+1);
    BrookPairingWorkerRequest request{};
    assert(attachment.actions->read(reinterpret_cast<char*>(&request),sizeof(request))==sizeof(request));
    assert(request.action==BROOK_PAIR_DISABLE && !request.generation);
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
    TestRecoveryIpc(attachment);
    TestBootRestoreIpc(attachment);
    TestPrivateIpc(attachment);
    g_rtxPairingWorkerLease.Retire(task.incarnation);
    ProcessDiscardUnpublished(&task); // teardown of the fake scheduler's task
    PipeReleaseEnd(attachment.actions,true);
    assert(!allocations);
}
