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
            ops.worker.start=[](void* ctx,const RtxPairingStartupProof&,uint64_t guard,bool persistent) {
                assert(guard==1 && !persistent);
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

// ---- Renderer-loss recovery (WP2) ----
namespace {
enum class LossAt { Prompt, ActiveWorker, OldCleanSubmitted };

struct LossRig {
    static constexpr uint64_t Old=11, Next=12, Third=13, Display=4;
    brook::RtxPairingCaptureFence privacy{};
    Flip flip[2]{};
    unsigned starts=0, opens=0, fences=0, withdrawals=0, stops=0;
    brook::RtxPairingCandidateToken token{};
    bool draining=true;
    uint64_t clock=100, epoch=0;
    brook::RtxNeutralRefresh refresh;
    brook::RtxNeutralRoutes routes{3,{7,7}};

    LossRig() { flip[0].head=0; }
    static LossRig& Get(void* pointer) { return *static_cast<LossRig*>(pointer); }
    brook::RtxPairingDesktopOps Ops() {
        using namespace brook;
        RtxPairingDesktopOps ops{};
        ops.worker.context=this;
        ops.worker.read=[](void* ctx) {
            auto& f=Get(ctx);
            return RtxPairingStartupProof{Display,f.privacy.Holds(1,true)?1u:0u,3,3};
        };
        ops.worker.start=[](void* ctx,const RtxPairingStartupProof&,uint64_t,bool persistent) {
            assert(!persistent);
            ++Get(ctx).starts;
            return true;
        };
        ops.worker.open=[](void* ctx,RtxPairingCandidateToken token,uint64_t) {
            auto& f=Get(ctx);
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
        ops.worker.stop=[](void* ctx,uint64_t) { ++Get(ctx).stops; return true; };
        ops.video=this;
        ops.visible=[](void* ctx,const RtxPairingNvLease& lease) {
            auto& f=Get(ctx);
            const auto& current=f.flip[lease.Frame().head];
            return lease.VisiblePrompt(current,Old,current.connected,[] { return uint64_t{20}; });
        };
        return ops;
    }

    // One CE copy through the protected lease, completed by `owner`.
    void Present(brook::RtxPairingDesktop& desktop,unsigned head,uint32_t tick,uint64_t owner,
                 bool opaque,const brook::RtxNeutralFrame* mark=nullptr) {
        using namespace brook;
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
        assert(raster->CompleteAndQueue(target,tick,1,true,owner,flip[head],mark));
    }

    // Attach the panel for Old and make it visible (controller in Prompt).
    void Show(brook::RtxPairingDesktop& desktop) {
        using namespace brook;
        assert(privacy.TryStamp(epoch));
        const RtxNeutralAuthority authority{3,epoch};
        const auto token=refresh.Begin(Old,Display,routes,authority,clock);
        assert(token && refresh.Submit(Old,Display,token,53,routes,authority,true,clock));
        refresh.Complete(3,clock);
        const auto proof=desktop.PreAttachProof();
        const RtxPairingDesktopLayout layout{Old,30,{7,7},{{0,0,16,16},{0,0,16,16}},3,0,{1,1,6,6},{8,1,14,6}};
        assert(desktop.PrepareInert(layout,proof));
        assert(refresh.Consume(token,Old,Display,routes,authority,[&] { return clock; },
            [](const RtxNeutralFrame (&)[2],uint32_t,auto& commit) { return commit(); },
            [&](uint64_t now,uint64_t) {
                return desktop.CommitInert(proof,epoch,now,[](void*) { return true; },nullptr);
            }));
        Present(desktop,0,31,Old,true);
        Present(desktop,1,32,Old,true);
        flip[0].latched=flip[1].latched=true;
        desktop.Service(clock,false);
        assert(desktop.OverlayAttached() && !desktop.Cleaning() && !privacy.TryStamp(epoch));
    }

    bool Key(brook::RtxPairingDesktop& desktop,brook::InputEventType type,uint64_t sequence) {
        brook::InputEvent event{};
        event.type=type;
        event.scanCode=0x1c;
        event.origin=brook::InputOrigin::LocalDevice;
        event.sequence=sequence;
        return desktop.SeatKey(event,true,clock+1);
    }

    brook::RtxPairingDesktop::SuccessorProof Proof(uint64_t current=Next) const {
        return {current,Display,true,routes};
    }

    void ExpectFailClosed(brook::RtxPairingDesktop& desktop) {
        uint64_t stamp=0;
        brook::RtxPairingCleanup cleanup{};
        assert(desktop.Orphaned() && desktop.Owner()==Old && desktop.Protected());
        assert(!privacy.TryStamp(stamp) && !privacy.CanExport(epoch) && !privacy.Holds(1,true));
        assert(desktop.Present(0) && desktop.Present(1)); // rasters and leases stay pinned
        // CleanupScope still names the departed owner, which the compositor
        // can never match again (DesktopNvRendererOwnedBy).
        assert(!desktop.CleanupScope(cleanup) || cleanup.owner==Old);
    }

    // Successor's neutral cleanup; capture reopens only after both LOADVs.
    void SuccessorRetires(brook::RtxPairingDesktop& desktop,uint64_t owner) {
        using namespace brook;
        RtxPairingCleanup cleanup{};
        clock+=4000;
        desktop.Service(clock,false);
        assert(desktop.CleanupScope(cleanup) && cleanup.owner==owner && cleanup.authority.cleanup &&
               cleanup.routes==routes && cleanup.display==Display);
        const auto ticket=refresh.Begin(owner,Display,routes,cleanup.authority,clock);
        assert(ticket && refresh.Submit(owner,Display,ticket,54,routes,cleanup.authority,true,clock));
        auto left=refresh.Frame(0), right=refresh.Frame(1);
        assert(left.owner==owner && left.cleanupEpoch==epoch+1);
        for(auto& f:flip) {
            f.latched=false;
            f.oldSlotRetired=false;
        }
        Present(desktop,0,41,owner,false,&left);
        Present(desktop,1,42,owner,false,&right);
        refresh.Complete(3,clock);
        const auto consume=[&] {
            return refresh.Consume(ticket,owner,Display,routes,cleanup.authority,[&] { return clock; },
                [&](const RtxNeutralFrame (&marks)[2],uint32_t heads,auto& commit) {
                    assert(heads==3);
                    for(unsigned head=0;head<2;++head)
                        if(!cleanup.leases[head]->CleanRetired(flip[head],owner,flip[head].connected,&marks[head]))
                            return false;
                    if(!commit())return false;
                    for(auto* lease:cleanup.leases)lease->FinishCleanRetirement();
                    return true;
                },[&](uint64_t,uint64_t) { return privacy.Holds(cleanup.authority.captureEpoch,false); });
        };
        uint64_t stamp=0;
        assert(!consume()); // CE done, no LOADV yet
        flip[0].latched=flip[0].oldSlotRetired=true;
        assert(!consume()); // one head only
        desktop.Service(clock,false);
        assert(desktop.Protected() && !privacy.TryStamp(stamp));
        flip[1].latched=true;
        assert(!consume()); // previous private slot on head 1 still held
        flip[1].oldSlotRetired=true;
        assert(consume() && !consume());
        desktop.Service(clock+1,false);
        assert(!desktop.Protected() && desktop.Drained() && !desktop.Orphaned());
        assert(privacy.TryStamp(stamp) && stamp>epoch); // capture reopened
    }
};
} // namespace

static void TestRendererLoss(LossAt when)
{
    using namespace brook;
    using Result=RtxPairingDesktop::AdoptResult;
    assert(used==freed);
    const unsigned freedBefore=freed;
    LossRig f;
    RtxPairingDesktop desktop(f.privacy,f.Ops(),true);
    f.Show(desktop);
    // Nothing to adopt before the renderer is lost.
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof())==Result::NotOrphaned);
    assert(!desktop.MarkOrphaned(LossRig::Next)); // only the panel's own renderer

    if(when!=LossAt::Prompt) {
        assert(f.Key(desktop,InputEventType::KeyPress,20)); // queued at the visibility cutoff
        assert(f.Key(desktop,InputEventType::KeyRelease,21) && !f.starts);
        assert(f.Key(desktop,InputEventType::KeyPress,22));
        assert(f.Key(desktop,InputEventType::KeyRelease,23) && f.starts==1 && f.opens==1);
    }
    if(when==LossAt::OldCleanSubmitted) {
        // The old renderer finishes the code normally and starts cleanup.
        assert(desktop.ApproveFromFencedWorker(f.token,f.clock+1));
        f.draining=false;
        desktop.Service(f.clock+2,false);
        RtxPairingCleanup cleanup{};
        assert(desktop.CleanupScope(cleanup) && cleanup.owner==LossRig::Old);
        const auto ticket=f.refresh.Begin(LossRig::Old,LossRig::Display,f.routes,cleanup.authority,f.clock+1500);
        assert(ticket && f.refresh.Submit(LossRig::Old,LossRig::Display,ticket,60,f.routes,cleanup.authority,true,f.clock+1500));
        auto left=f.refresh.Frame(0), right=f.refresh.Frame(1);
        for(auto& flip:f.flip)flip.latched=false;
        f.Present(desktop,0,35,LossRig::Old,false,&left);
        f.Present(desktop,1,36,LossRig::Old,false,&right);
        f.refresh.Complete(3,f.clock+1500);
        assert(desktop.Present(0)->CleanSubmitted());
    }

    // The renderer dies.
    const unsigned fencesBefore=f.fences;
    assert(desktop.MarkOrphaned(LossRig::Old) && !desktop.MarkOrphaned(LossRig::Old));
    assert(desktop.Cleaning() && !desktop.ApproveFromFencedWorker(f.token,f.clock+1));
    assert(f.fences==fencesBefore+(when==LossAt::ActiveWorker?1u:0u)); // a live code is fenced
    f.Key(desktop,InputEventType::KeyPress,40);
    f.Key(desktop,InputEventType::KeyRelease,41);
    assert(f.starts==(when==LossAt::Prompt?0u:1u)); // the orphaned panel takes no action
    f.ExpectFailClosed(desktop);

    if(when==LossAt::ActiveWorker) {
        desktop.Service(f.clock+2,false);
        assert(f.withdrawals>=1);
        assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof())==Result::WorkerLive);
        f.ExpectFailClosed(desktop);
        f.draining=false;
        desktop.Service(f.clock+3,false);
    }

    // Negatives: each refusal leaves the desktop exactly fail-closed.
    auto proof=f.Proof();
    proof.bootRenderer=false;
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,proof)==Result::Unauthorized);
    proof=f.Proof();
    proof.display=LossRig::Display+1;
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,proof)==Result::DisplayChanged);
    proof=f.Proof();
    ++proof.routes.route[1];
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,proof)==Result::RoutesChanged);
    proof=f.Proof();
    proof.routes={1,{7,0}};
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,proof)==Result::RoutesChanged);
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof(LossRig::Third))==Result::NotCurrent);
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Old,f.Proof(LossRig::Old))==Result::NotCurrent);
    assert(desktop.AdoptCleanupOwner(LossRig::Old,0,f.Proof(0))==Result::NotCurrent);
    assert(desktop.AdoptCleanupOwner(LossRig::Third,LossRig::Next,f.Proof())==Result::StaleOwner);
    f.ExpectFailClosed(desktop);

    // An outstanding CE copy keeps the lease busy until reset is confirmed.
    {
        auto* lease=desktop.Present(1);
        NvCeJob base{};
        base.video_src=0x1200000;
        base.video_pitch=512;
        base.dst_vram=0x4400000;
        base.dst_pitch=512;
        base.width=128;
        base.height=30;
        const RtxPairingCeTarget target{lease->Frame(),1,base.dst_vram,2,512,128,30};
        assert(lease->Reserve(base,target,true) && lease->NoteKick(1,50));
        assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof())==Result::LeaseBusy);
        assert(!lease->CompleteAndQueue(target,50,-1,false,LossRig::Old,f.flip[1]));
        assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof())==Result::LeaseBusy);
        assert(lease->ConfirmCeReset());
    }
    f.ExpectFailClosed(desktop);

    // The successor takes over cleanup only.
    assert(desktop.AdoptCleanupOwner(LossRig::Old,LossRig::Next,f.Proof())==Result::Adopted);
    assert(!desktop.Orphaned() && desktop.Owner()==LossRig::Next && desktop.Cleaning());
    assert(desktop.MatchesDisplay(LossRig::Next,LossRig::Display,3) && !desktop.MatchesDisplay(LossRig::Old,LossRig::Display,3));
    assert(desktop.AdoptCleanupOwner(LossRig::Next,LossRig::Third,f.Proof(LossRig::Third))==Result::NotOrphaned);
    assert(!desktop.PreAttachProof().displayGeneration); // never a new attach
    assert(desktop.Present(0)->Frame().owner==LossRig::Next && !desktop.Present(0)->CleanSubmitted());
    if(when==LossAt::OldCleanSubmitted) {
        // The departed renderer's clean proof is discarded with its ownership.
        for(auto& flip:f.flip)flip.latched=flip.oldSlotRetired=true;
        const auto mark=f.flip[0].cleanNeutral;
        assert(mark.owner==LossRig::Old);
        assert(!desktop.Present(0)->CleanRetired(f.flip[0],LossRig::Next,true,&mark));
        assert(!desktop.Present(0)->CleanRetired(f.flip[0],LossRig::Old,true,&mark));
    }
    uint64_t stamp=0;
    assert(!f.privacy.TryStamp(stamp)); // adoption alone does not reopen capture
    f.SuccessorRetires(desktop,LossRig::Next);
    assert(f.stops==(when==LossAt::Prompt?0u:1u));
    assert(freed==freedBefore+2);
}

// A display generation that changed cannot be recovered by any successor.
static void TestRendererLossDisplayChanged()
{
    using namespace brook;
    using Result=RtxPairingDesktop::AdoptResult;
    LossRig f;
    RtxPairingDesktop desktop(f.privacy,f.Ops(),true);
    f.Show(desktop);
    assert(desktop.MarkOrphaned(LossRig::Old));
    for(uint64_t successor=LossRig::Next;successor<LossRig::Next+4;++successor) {
        auto proof=f.Proof(successor);
        proof.display=LossRig::Display+1;
        assert(desktop.AdoptCleanupOwner(LossRig::Old,successor,proof)==Result::DisplayChanged);
        desktop.Service(f.clock+successor,true);
        f.ExpectFailClosed(desktop);
    }
    assert(!desktop.Drained());
}

int main()
{
    TestRaster();
    TestDesktop();
    TestRendererLoss(LossAt::Prompt);
    TestRendererLoss(LossAt::ActiveWorker);
    TestRendererLoss(LossAt::OldCleanSubmitted);
    TestRendererLossDisplayChanged(); // last: its rasters stay pinned by design
}
