#include "rtx_pairing_desktop.h"
#include "rtx_neutral_refresh.h"
#include "memory/physical_memory.h"

#include <cassert>
#include <cstring>

namespace {
alignas(4096) uint8_t pool[65536];
unsigned used=0;
bool unavailable=false;
unsigned allocations=0, freed=0;
}

namespace brook {
PhysicalAddress PmmAllocPagesBelow(uint64_t pages,uint64_t limit,MemTag tag,uint16_t pid,PmmOwner)
{
    assert(pages && pages<=2 && limit==(64ull<<30) && tag==MemTag::Device && pid==KernelPid);
    if(unavailable)return {};
    ++allocations;
    assert(used+pages<=sizeof(pool)/4096);
    const auto start=PhysicalAddress(reinterpret_cast<uint64_t>(pool)+used*4096);
    used+=unsigned(pages);
    return start;
}
void PmmFreePage(PhysicalAddress frame)
{
    assert(frame.raw()==reinterpret_cast<uint64_t>(pool)+freed*4096);
    ++freed;
    for(unsigned i=0;i<4096*freed;++i)assert(!pool[i]);
}
}

extern "C" void crypto_wipe(void* memory,size_t bytes) { std::memset(memory,0,bytes); }

namespace {
struct Flip {
    uint32_t head=1;
    uint64_t policyRoute=7;
    bool latched=false, connected=true, oldSlotRetired=true;
    brook::RtxNeutralFrame cleanNeutral{};
    brook::nvdisp::PairingCleanRaster clean{}, opaqueFrame{};
    int Present(int8_t) { return 0; }
    int PresentPairingRaster(int8_t,const brook::nvdisp::PairingCleanRaster& marker,
                             uint64_t owner,bool opaque) {
        assert(opaque && owner==marker.owner);
        opaqueFrame=marker;
        return Present(0);
    }
    int PresentPairingClean(int8_t,const brook::nvdisp::PairingCleanRaster& marker,uint64_t owner,
                            const brook::RtxNeutralFrame* neutral=nullptr) {
        assert(marker.owner==owner);
        clean=marker;
        cleanNeutral=neutral?*neutral:brook::RtxNeutralFrame{};
        return 0;
    }
    bool NeutralOnFront(const brook::RtxNeutralFrame& mark,uint64_t owner,bool hasLink) const {
        return latched && hasLink && owner==mark.owner && cleanNeutral==mark;
    }
    bool PairingOnFront(const brook::nvdisp::PairingCleanRaster& frame,uint64_t owner,
                        bool hasLink,bool opaque) const {
        return latched && opaque && hasLink && owner==frame.owner && opaqueFrame==frame;
    }
    bool PairingRetired(const brook::nvdisp::PairingCleanRaster& marker,uint64_t owner,bool connected) {
        return connected && latched && oldSlotRetired && marker.owner==owner && marker==clean;
    }
};
}

static void TestRaster()
{
    using namespace brook;
    RtxPairingRaster raster;
    std::memset(pool,0xa5,sizeof(pool));
    assert(!raster.Release() && !raster.PaintBuffer());
    assert(!raster.Allocate(0,5) && !raster.Allocate(8192,8192) && !allocations);
    unavailable=true;
    assert(!raster.Allocate(64,17) && !raster.PaintBuffer());
    unavailable=false;
    assert(raster.Allocate(64,17) && allocations==1 && !raster.Allocate(64,17));
    auto* pixels=raster.PaintBuffer();
    assert(reinterpret_cast<void*>(pixels)==pool);
    for(unsigned i=0;i<8192;++i)assert(!pool[i]);
    pixels[0]=0x43211234;
    pixels[64*17-1]=0xff123456;

    const nvdisp::PairingCleanRaster first{11,5,19,7,1};
    assert(!raster.Seal(first,{2,3,67,20}));
    assert(raster.Seal(first,{2,3,66,20}) && !raster.PaintBuffer() && !raster.Release());
    auto& lease=raster.Lease();
    NvCeJob base{};
    base.video_src=0x1200000;
    base.video_pitch=512;
    base.dst_vram=0x4400000;
    base.dst_pitch=512;
    base.width=128;
    base.height=30;
    const RtxPairingCeTarget target{first,6,base.dst_vram,2,base.dst_pitch,base.width,base.height};
    const auto* job=lease.Reserve(base,target,true);
    assert(job && job->layer_phys==reinterpret_cast<uint64_t>(pool) && !base.layer_phys);
    assert(!lease.CancelUnsubmitted(first.generation)); // CE reservation already owns it
    assert(lease.NoteKick(1,10));
    Flip flip;
    assert(!lease.CompleteAndQueue(target,10,-1,false,11,flip));
    assert(!raster.Release() && !raster.PaintBuffer() && !freed);
    assert(lease.Dismiss(5,20) && lease.ConfirmCeReset() && !raster.Release());
    auto clean=target;
    clean.raster.scene=20;
    ++clean.channel;
    job=lease.Reserve(base,clean,true);
    assert(job && !job->layer_phys && lease.NoteKick(1,11));
    assert(lease.CompleteAndQueue(clean,11,1,true,11,flip));
    assert(!lease.RetireIfClean(flip,11,true) && !raster.Release());
    flip.latched=true;
    assert(!lease.RetireIfClean(flip,11,false) && !raster.Release());
    assert(lease.RetireIfClean(flip,11,true) && raster.Release() && freed==2);
    assert(!raster.Release() && !raster.PaintBuffer());
}

static void TestDesktop()
{
    using namespace brook;
    struct Fixture {
        RtxPairingCaptureFence privacy{};
        Flip flip[2]{};
        uint64_t cutoff=20, expectedEpoch=1;
        unsigned starts=0, opens=0, fences=0, withdrawals=0, stops=0;
        RtxPairingCandidateToken token{};
        bool draining=true;

        static Fixture& Get(void* pointer) { return *static_cast<Fixture*>(pointer); }
        RtxPairingDesktopOps Ops() {
            RtxPairingDesktopOps ops{};
            ops.worker.context=this;
            ops.worker.read=[](void* ctx) {
                auto& f=Get(ctx);
                return RtxPairingStartupProof{4,f.privacy.Holds(f.expectedEpoch,true)?f.expectedEpoch:0u,3,3};
            };
            ops.worker.start=[](void* ctx,const RtxPairingStartupProof&,uint64_t guard) {
                assert(guard==1);
                ++Get(ctx).starts;
                return true;
            };
            ops.worker.open=[](void* ctx,RtxPairingCandidateToken token,uint64_t) {
                auto& f=Get(ctx);
                assert(token.prompt && token.lease==1 && f.starts==1);
                f.token=token;
                ++f.opens;
                return true;
            };
            ops.worker.fence=[](void* ctx,uint64_t) { ++Get(ctx).fences; };
            ops.worker.withdraw=[](void* ctx,uint64_t) {
                auto& f=Get(ctx);
                ++f.withdrawals;
                return !f.draining;
            };
            ops.worker.stop=[](void* ctx,uint64_t) {
                ++Get(ctx).stops;
                return true;
            };
            ops.video=this;
            ops.visible=[](void* ctx,const RtxPairingNvLease& lease) {
                auto& f=Get(ctx);
                const auto& current=f.flip[lease.Frame().head];
                return lease.VisiblePrompt(current,11,current.connected,[&] { return f.cutoff; });
            };
            return ops;
        }
    } f;
    f.flip[0].head=0;
    RtxPairingDesktop off(f.privacy,f.Ops()), desktop(f.privacy,f.Ops(),true);
    RtxPairingDesktopLayout layout{11,30,{7,7},{{0,0,16,16},{0,0,16,16}},3,0,
                                        {1,1,6,6},{8,1,14,6}};
    uint64_t before=0;
    assert(f.privacy.TryStamp(before));
    assert(!off.PreAttachProof().displayGeneration);
    RtxNeutralRefresh refresh;
    RtxNeutralRoutes routes{3,{7,7}};
    RtxNeutralAuthority authority{3,before};
    uint64_t clock=100;
    const auto readClock=[&] { return clock; };
    auto submit=[&] {
        const uint64_t token=refresh.Begin(11,4,routes,authority,clock);
        assert(token && refresh.Submit(11,4,token,53,routes,authority,true,clock));
        refresh.Complete(3,clock);
        return token;
    };
    const auto checkFronts=[&](const RtxNeutralFrame (&marks)[2],uint32_t heads,auto& commit) {
        assert(heads==3 && marks[0].source==53 && marks[1].source==53);
        for(unsigned head=0;head<2;++head)
            if(marks[head].route!=f.flip[head].policyRoute || !f.flip[head].connected)return false;
        return commit();
    };
    const auto start=submit();
    const auto proof=desktop.PreAttachProof();
    const auto attach=[&](uint64_t now,uint64_t expiry) {
        assert(now<expiry);
        return desktop.CommitInert(proof,authority.captureEpoch,now,[](void*) { return true; },nullptr);
    };
    assert(!refresh.Ready(start+1,11,4,routes,authority,clock));
    assert(!refresh.Ready(start,11,4,routes,{authority.service+1,before},clock));
    assert(desktop.PrepareInert(layout,proof));
    f.flip[1].connected=false;
    ++f.flip[1].policyRoute; // loss after staging, followed by a different route on reconnect
    assert(!refresh.Consume(start,11,4,routes,authority,readClock,checkFronts,attach));
    assert(!desktop.Present(0) && f.privacy.TryStamp(before));
    desktop.AbortPrepared();
    assert(freed==4 && !desktop.Protected());

    f.flip[1].connected=true;
    routes.route[1]=layout.route[1]=f.flip[1].policyRoute;
    clock+=1500;
    const auto retry=submit();
    assert(retry>start && !refresh.Ready(start,11,4,routes,authority,clock));
    assert(desktop.PrepareInert(layout,proof));
    assert(refresh.Consume(retry,11,4,routes,authority,readClock,checkFronts,attach));
    assert(!refresh.Consume(retry,11,4,routes,authority,readClock,checkFronts,attach));
    assert(!f.privacy.TryStamp(before) && !f.privacy.CanExport(before));
    const uint64_t attachedAt=clock;
    const auto key=[&](InputEventType type,uint8_t scan,uint64_t seq,InputOrigin origin=InputOrigin::LocalDevice) {
        InputEvent event{};
        event.type=type;
        event.scanCode=scan;
        event.origin=origin;
        event.sequence=seq;
        return desktop.SeatKey(event,origin==InputOrigin::LocalDevice,attachedAt+1);
    };
    const auto present=[&](unsigned head,uint32_t tick,bool opaque,const RtxNeutralFrame* mark=nullptr) {
        auto* raster=desktop.Present(head);
        assert(raster && raster->IsOpaque()==opaque);
        NvCeJob base{};
        base.video_src=0x1200000;
        base.video_pitch=512;
        base.dst_vram=0x4400000;
        base.dst_pitch=512;
        base.width=128;
        base.height=30;
        const RtxPairingCeTarget target{raster->Frame(),1,base.dst_vram,2,512,128,30};
        const auto* job=raster->Reserve(base,target,true);
        assert(job && bool(job->layer_phys)==opaque && raster->NoteKick(1,tick));
        assert(raster->CompleteAndQueue(target,tick,1,true,11,f.flip[head],mark));
    };
    desktop.Service(attachedAt,false);
    assert(!key(InputEventType::KeyPress,0x1c,19) && f.starts==0);
    present(0,31,true);
    present(1,32,true);
    desktop.Service(attachedAt,false);
    assert(f.starts==0); // CE completion alone
    f.flip[0].latched=true;
    desktop.Service(attachedAt,false);
    assert(!key(InputEventType::KeyPress,0x22,21));
    assert(key(InputEventType::KeyPress,0x1c,22)); // possible held repeat
    assert(key(InputEventType::KeyRelease,0x1c,23));
    assert(key(InputEventType::KeyPress,0x1c,24));
    assert(!key(InputEventType::KeyRelease,0x1c,25,InputOrigin::Synthetic) && f.starts==0);
    assert(key(InputEventType::KeyRelease,0x1c,26) && f.starts==1 && f.opens==1);
    assert(!desktop.ApproveFromFencedWorker({f.token.prompt,f.token.lease+1},attachedAt+1));
    assert(desktop.ApproveFromFencedWorker(f.token,attachedAt+1) && !f.fences);
    assert(!desktop.ApproveFromFencedWorker(f.token,attachedAt+1));
    desktop.Service(attachedAt+2,false);
    assert(f.withdrawals==1 && !f.stops && !f.privacy.TryStamp(before));
    RtxPairingCleanup cleanup{};
    assert(!desktop.CleanupScope(cleanup)); // the admitted worker has not drained
    f.draining=false;
    desktop.Service(attachedAt+3,false);
    assert(desktop.CleanupScope(cleanup) && cleanup.authority.cleanup && cleanup.routes==routes);
    clock=attachedAt+3;
    const auto cleanTicket=refresh.Begin(cleanup.owner,cleanup.display,routes,cleanup.authority,clock);
    assert(cleanTicket>retry && !refresh.Request(cleanup.owner,cleanup.display,authority,clock));
    assert(!refresh.Submit(cleanup.owner,cleanup.display,retry,53,routes,cleanup.authority,true,clock));
    assert(refresh.Submit(cleanup.owner,cleanup.display,cleanTicket,54,routes,cleanup.authority,true,clock));
    auto leftMark=refresh.Frame(0), rightMark=refresh.Frame(1);
    for(auto& flip:f.flip) {
        flip.latched=false;
        flip.oldSlotRetired=false;
    }
    present(0,33,false,&leftMark);
    present(1,34,false,&rightMark);
    refresh.Complete(3,clock);
    const auto consumeCleanup=[&] {
        return refresh.Consume(cleanTicket,cleanup.owner,cleanup.display,routes,cleanup.authority,
            readClock,[&](const RtxNeutralFrame (&marks)[2],uint32_t heads,auto& commit) {
                assert(heads==3);
                for(unsigned head=0;head<2;++head)
                    if(!cleanup.leases[head]->CleanRetired(f.flip[head],11,f.flip[head].connected,&marks[head]))
                        return false;
                if(!commit())return false;
                for(auto* lease:cleanup.leases)lease->FinishCleanRetirement();
                return true;
            },[&](uint64_t,uint64_t) { return f.privacy.Holds(cleanup.authority.captureEpoch,false); });
    };
    assert(!consumeCleanup()); // CE completed, before LOADV
    for(auto& flip:f.flip)flip.latched=true;
    assert(!consumeCleanup()); // previous opaque slot has not retired
    for(auto& flip:f.flip)flip.oldSlotRetired=true;
    f.flip[1].connected=false;
    assert(!consumeCleanup());
    desktop.Service(attachedAt+4,false);
    assert(freed==4 && !f.stops && desktop.Present(0) && desktop.Present(1) && !f.privacy.TryStamp(before));
    f.flip[1].connected=true;
    assert(consumeCleanup() && !consumeCleanup()); // replay cannot repeat retirement
    desktop.Service(attachedAt+5,false);
    uint64_t after=0;
    assert(freed==6 && f.stops==1 && !f.fences && desktop.Drained());
    assert(f.privacy.TryStamp(after) && after>before && !f.privacy.CanExport(before));
    assert(!key(InputEventType::KeyPress,0x1c,27)); // normal desktop key delivery restored

    f.expectedEpoch=2;
    clock=attachedAt+20;
    authority.captureEpoch=after;
    const auto failed=submit();
    const auto again=desktop.PreAttachProof();
    assert(desktop.PrepareInert(layout,again));
    unsigned checks=0;
    const auto failAfterSeal=[&](uint64_t now,uint64_t) {
        return desktop.CommitInert(again,authority.captureEpoch,now,[](void* context) {
            return ++*static_cast<unsigned*>(context)==1;
        },&checks);
    };
    assert(!refresh.Consume(failed,11,4,routes,authority,readClock,checkFronts,failAfterSeal));
    assert(checks==2 && desktop.Protected() && !desktop.OverlayAttached() && !desktop.Present(0));
    desktop.AbortPrepared();
    assert(freed==8 && !f.privacy.TryStamp(after));
    assert(!refresh.Ready(failed,11,4,routes,authority,clock) && !desktop.PrepareInert(layout,again));
}

int main()
{
    TestRaster();
    TestDesktop();
}
