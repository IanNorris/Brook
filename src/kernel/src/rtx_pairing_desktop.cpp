#include "rtx_pairing_desktop.h"

namespace brook {
namespace {
constexpr uint64_t PromptPresentLimit=10000;

bool ValidLayer(NvCeRect rect)
{
    return rect.x0>=0 && rect.y0>=0 && rect.x1>rect.x0 && rect.y1>rect.y0 &&
           rect.x1-rect.x0<=8192 && rect.y1-rect.y0<=8192;
}
bool ContainsLayer(NvCeRect bounds,NvCeRect control)
{
    return ValidLayer(control) && control.x0>=bounds.x0 && control.y0>=bounds.y0 &&
           control.x1<=bounds.x1 && control.y1<=bounds.y1;
}
} // namespace

RtxPairingDesktop::RtxPairingDesktop(RtxPairingCaptureFence& capture,RtxPairingDesktopOps ops,
                                     bool optedIn)
    : capture_(capture), ops_(ops), optedIn_(optedIn), controller_(ControllerOps(),optedIn) {}

RtxPairingControllerOps RtxPairingDesktop::ControllerOps()
{
    return {this,
        [](void* self) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.read(d.ops_.worker.context);
        },
        [](void* self,const RtxPairingStartupProof& proof) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.capture_.Holds(d.generation_,true) && !d.hiding_ &&
                   proof.heads==d.layoutHeads_ && proof.displayGeneration==d.display_ &&
                   proof.privacyGeneration==d.generation_ && d.Visible().Frame().generation
                ? d.generation_ : uint64_t{};
        },
        [](void* self,const RtxPairingStartupProof& proof,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.start(d.ops_.worker.context,proof,guard);
        },
        [](void* self,RtxPairingCandidateToken token,uint64_t deadline) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.open(d.ops_.worker.context,token,deadline);
        },
        [](void* self,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            d.ops_.worker.fence(d.ops_.worker.context,guard);
        },
        [](void* self,uint64_t guard) {
            return static_cast<RtxPairingDesktop*>(self)->Hide(guard);
        },
        [](void* self,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.withdraw(d.ops_.worker.context,guard);
        },
        [](void* self,uint64_t guard) {
            return static_cast<RtxPairingDesktop*>(self)->Retire(guard);
        },
        [](void* self,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.stop(d.ops_.worker.context,guard);
        },
    };
}

RtxPairingStartupProof RtxPairingDesktop::PreAttachProof() const
{
    if(!optedIn_ || Protected() || controller_.State()!=RtxPairingController::Phase::Idle ||
       !ops_.visible || !ops_.worker.read || !ops_.worker.start ||
       !ops_.worker.open || !ops_.worker.fence || !ops_.worker.withdraw || !ops_.worker.stop)return {};
    return ops_.worker.read(ops_.worker.context);
}

bool RtxPairingDesktop::PrepareInert(const RtxPairingDesktopLayout& layout,const RtxPairingStartupProof& proof)
{
    if(staged_.heads || !proof.displayGeneration || !proof.serviceGeneration ||
       !(PreAttachProof()==proof) || proof.heads!=layout.heads ||
       !layout.owner || !layout.scene || layout.scene==~uint64_t{0} || layout.primary>=2 ||
       !(layout.heads&(1u<<layout.primary)) || (layout.heads&~3u))return false;
    const auto bounds=layout.layers[layout.primary];
    const auto confirm=layout.confirm, decline=layout.decline;
    if(!ContainsLayer(bounds,confirm) || !ContainsLayer(bounds,decline) ||
       (confirm.x0<decline.x1 && decline.x0<confirm.x1 &&
        confirm.y0<decline.y1 && decline.y0<confirm.y1))return false;
    for(unsigned head=0;head<2;++head) {
        if((layout.heads&(1u<<head)) && (!layout.route[head] || !ValidLayer(layout.layers[head])))
            return false;
    }
    for(unsigned head=0;head<2;++head) {
        if(!(layout.heads&(1u<<head)))continue;
        const auto rect=layout.layers[head];
        const uint32_t width=uint32_t(rect.x1-rect.x0), height=uint32_t(rect.y1-rect.y0);
        if(!rasters_[head].Allocate(width,height)) {
            for(auto& raster:rasters_)(void)raster.Release();
            return false;
        }
        auto* pixels=rasters_[head].PaintBuffer();
        for(uint32_t i=0;i<width*height;++i)pixels[i]=0xff25344a;
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
        // A fixed high-contrast stripe makes this disposable panel easy to
        // recognize in local optical evidence. It contains no private view.
        for(uint32_t y=0;y<height && y<12;++y)
            for(uint32_t x=0;x<width;++x)pixels[y*width+x]=0xffdfae59;
#endif
    }
    staged_=layout;
    return true;
}

bool RtxPairingDesktop::CommitInert(const RtxPairingStartupProof& proof,uint64_t captureEpoch,uint64_t now,
                                    CheckAttach recheck,void* context)
{
    if(!staged_.heads || !proof.serviceGeneration || !(PreAttachProof()==proof) ||
       now>~uint64_t{0}-PromptPresentLimit || !recheck || !recheck(context))return false;
    generation_=capture_.BeginAt(staged_.heads,captureEpoch);
    if(!generation_)return false;

    // Set the failure disposition before sealing. Nothing is published for
    // Present until every head is sealed and the scanout/service proof holds.
    attachFailed_=true;
    for(unsigned head=0;head<2;++head) {
        if(!(staged_.heads&(1u<<head)))continue;
        const nvdisp::PairingCleanRaster frame{staged_.owner,generation_,staged_.scene,staged_.route[head],head};
        if(!rasters_[head].Seal(frame,staged_.layers[head]))return false;
        if(head==staged_.primary)native_.Prepare(frame,staged_.confirm,staged_.decline);
    }
    const auto current=ops_.worker.read(ops_.worker.context);
    if(current.displayGeneration!=proof.displayGeneration || current.serviceGeneration!=proof.serviceGeneration ||
       current.heads!=proof.heads || current.privacyGeneration!=generation_ ||
       !capture_.Holds(generation_,true) || !recheck(context))return false;
    layoutHeads_=heads_=staged_.heads;
    owner_=staged_.owner;
    primary_=staged_.primary;
    display_=proof.displayGeneration;
    service_=proof.serviceGeneration;
    scene_=staged_.scene;
    deadline_=now+PromptPresentLimit;
    shown_=hiding_=attachFailed_=false;
    staged_={};
    return true;
}

void RtxPairingDesktop::AbortPrepared()
{
    if(!staged_.heads)return;
    for(unsigned head=0;head<2;++head) {
        if(!(staged_.heads&(1u<<head)))continue;
        auto& raster=rasters_[head];
        if(attachFailed_)(void)raster.Lease().CancelUnsubmitted(generation_);
        (void)raster.Release();
    }
    // Once the capture fence opened, a failed attachment leaves it closed.
    // An unproven scanout or CE lifetime cannot be repaired by a retry here.
    staged_={};
    native_.Reset();
}

RtxPairingVisiblePrompt RtxPairingDesktop::Visible() const
{
    return OverlayAttached() && !hiding_ && capture_.Holds(generation_,true)
        ? ops_.visible(ops_.video,rasters_[primary_].Lease())
        : RtxPairingVisiblePrompt{};
}

bool RtxPairingDesktop::SeatKey(const InputEvent& event,bool localSeat,uint64_t now)
{
    if(!localSeat || event.origin!=InputOrigin::LocalDevice)return false;
    const bool down=event.type==InputEventType::KeyPress;
    if(!down && event.type!=InputEventType::KeyRelease)return false;
    bool* latch=event.scanCode==0x1c?&eatEnterRelease_:event.scanCode==0x01?&eatEscapeRelease_:nullptr;
    if(!latch)return false;
    const bool active=shown_ && !hiding_ && Protected();
    const bool eat=active || *latch;
    *latch=down && eat;
    if(!active)return eat;
    (void)native_.Input(controller_,event,localSeat,[](void* self) {
        return static_cast<RtxPairingDesktop*>(self)->Visible();
    },this,primary_,0,0,now);
    return true;
}

void RtxPairingDesktop::Service(uint64_t now,bool obstructed)
{
    if(attachFailed_)return;
    if(!Protected()) {
        controller_.Service(now); // a worker may still be stopping
        return;
    }
    if(obstructed)controller_.Abort();
    if(!shown_ && !obstructed && !hiding_ && now<deadline_)
        shown_=native_.Presented(controller_,Visible(),now);
    controller_.Service(now);
    if(controller_.State()==RtxPairingController::Phase::Idle &&
       (shown_ || obstructed || hiding_ || now>=deadline_) && Hide(generation_))
        (void)Retire(generation_);
}

bool RtxPairingDesktop::ApproveFromFencedWorker(RtxPairingCandidateToken token,uint64_t now)
{
    return shown_ && !hiding_ && Protected() &&
           controller_.VerifiedCandidateAfterFence(token,now);
}

RtxPairingNvLease* RtxPairingDesktop::Present(uint32_t head)
{
    return OverlayAttached() && head<2 && (heads_&(1u<<head))?&rasters_[head].Lease():nullptr;
}

bool RtxPairingDesktop::CleanupScope(RtxPairingCleanup& scope)
{
    const auto phase=controller_.State();
    if(!OverlayAttached() || !hiding_ || !capture_.Holds(generation_,false) ||
       !heads_ || (phase!=RtxPairingController::Phase::Retiring &&
                   phase!=RtxPairingController::Phase::Idle))return false;
    scope={owner_,display_,{service_,generation_,true},{heads_,{}},{}};
    for(unsigned head=0;head<2;++head) {
        if(!(heads_&(1u<<head)))continue;
        auto& lease=rasters_[head].Lease();
        if(lease.IsOpaque() || lease.Released() || lease.Frame().generation!=generation_)return false;
        scope.routes.route[head]=lease.Frame().route;
        scope.leases[head]=&lease;
    }
    return scope.routes.Valid();
}

bool RtxPairingDesktop::Hide(uint64_t generation)
{
    if(!generation || generation!=generation_)return false;
    if(hiding_)return true;
    if(!capture_.Dismiss(generation_))return false;
    native_.Reset();
    hiding_=true;
    for(unsigned head=0;head<2;++head)
        if((heads_&(1u<<head)) && !rasters_[head].Lease().Dismiss(generation_,scene_+1))
            return false;
    return true;
}

bool RtxPairingDesktop::Retire(uint64_t generation)
{
    if(!hiding_ || generation!=generation_)return false;
    for(unsigned head=0;head<2;++head) {
        if(!(heads_&(1u<<head)))continue;
        auto& raster=rasters_[head];
        if(!raster.Lease().Released())continue;
        if(!capture_.RetireHead(generation_,head))continue;
        heads_&=~(1u<<head);
        (void)raster.Release();
    }
    if(heads_)return false;
    generation_=0;
    shown_=hiding_=false;
    return true;
}

// ---- Renderer-loss recovery (WP2). Appended block. ----

bool RtxPairingDesktop::MarkOrphaned(uint64_t departed)
{
    if(!OverlayAttached() || !departed || departed!=owner_ || orphaned_)return false;
    orphaned_=departed;
    // Abort fences a Starting/Active worker and clears a Prompt. Normal
    // service then withdraws and stops it; none of that needs the renderer.
    controller_.Abort();
    (void)Hide(generation_);
    return true;
}

RtxPairingDesktop::AdoptResult RtxPairingDesktop::AdoptCleanupOwner(uint64_t departed,uint64_t successor,
                                                                    const SuccessorProof& proof)
{
    if(!orphaned_ || !OverlayAttached() || !hiding_)return AdoptResult::NotOrphaned;
    if(!departed || departed!=orphaned_ || departed!=owner_)return AdoptResult::StaleOwner;
    if(!successor || successor==departed || proof.current!=successor)return AdoptResult::NotCurrent;
    if(!proof.bootRenderer)return AdoptResult::Unauthorized;
    if(!display_ || proof.display!=display_)return AdoptResult::DisplayChanged;
    if(!capture_.Holds(generation_,false))return AdoptResult::CaptureOpen;
    const auto phase=controller_.State();
    if(phase!=RtxPairingController::Phase::Idle && phase!=RtxPairingController::Phase::Retiring)
        return AdoptResult::WorkerLive;
    RtxNeutralRoutes recorded{heads_,{}};
    for(unsigned head=0;head<2;++head) {
        if(!(heads_&(1u<<head)))continue;
        const auto& lease=rasters_[head].Lease();
        if(lease.Frame().generation!=generation_ || !lease.CanAdoptCleanup(departed,successor))
            return AdoptResult::LeaseBusy;
        recorded.route[head]=lease.Frame().route;
    }
    if(!recorded.Valid() || !(proof.routes==recorded))return AdoptResult::RoutesChanged;
    // Every check passed before any state changes, so a refusal leaves the
    // orphaned desktop exactly as it was.
    for(unsigned head=0;head<2;++head)
        if(heads_&(1u<<head))(void)rasters_[head].Lease().AdoptCleanup(departed,successor);
    owner_=successor;
    orphaned_=0;
    return AdoptResult::Adopted;
}
} // namespace brook
