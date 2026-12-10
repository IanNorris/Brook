#include "rtx_pairing_desktop.h"

namespace brook {
namespace {
constexpr uint64_t PromptPresentLimit=10000;
// The protected display path needs an ordinary full present for each update.
constexpr uint64_t CountdownRefreshMs=1000;
using Phase=RtxPairingController::Phase;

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
bool Overlap(NvCeRect a,NvCeRect b)
{
    return a.x0<b.x1 && b.x0<a.x1 && a.y0<b.y1 && b.y0<a.y1;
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
            // Consent (or the inert fixture) only. The code stage never
            // accepts a new confirmation.
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            const uint64_t expected=d.Guard();
            return d.capture_.Holds(d.generation_,true) && !d.hiding_ && d.stage_!=RtxPairingStage::Code &&
                   proof.heads==d.layoutHeads_ && proof.displayGeneration==d.display_ &&
                   proof.privacyGeneration==expected && d.Visible().Frame().generation
                ? expected : uint64_t{};
        },
        [](void* self,const RtxPairingStartupProof& proof,uint64_t guard,bool persistent) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.start(d.ops_.worker.context,proof,guard,persistent);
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
            return static_cast<RtxPairingDesktop*>(self)->HideGuard(guard);
        },
        [](void* self,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.withdraw(d.ops_.worker.context,guard);
        },
        [](void* self,uint64_t guard) {
            return static_cast<RtxPairingDesktop*>(self)->RetireGuard(guard);
        },
        [](void* self,uint64_t guard) {
            const auto& d=*static_cast<RtxPairingDesktop*>(self);
            return d.ops_.worker.stop(d.ops_.worker.context,guard);
        },
    };
}

RtxPairingStartupProof RtxPairingDesktop::PreAttachProof() const
{
    if(!optedIn_ || Protected() || !ops_.visible || !ops_.worker.read || !ops_.worker.start ||
       !ops_.worker.open || !ops_.worker.fence || !ops_.worker.withdraw || !ops_.worker.stop)return {};
    const auto phase=controller_.State();
    // Between the two stages the controller stays Active: the worker is
    // running and only the code stage may attach.
    if(!(phase==Phase::Idle && !awaitingCode_) && !AwaitingCode())return {};
    return ops_.worker.read(ops_.worker.context);
}

RtxPairingStartupProof RtxPairingDesktop::AttachProof() const
{
    if(!opened_)return PreAttachProof();
    return awaitingCode_ && controller_.State()==Phase::Active
        ? ops_.worker.read(ops_.worker.context) : RtxPairingStartupProof{};
}

bool RtxPairingDesktop::PrepareInert(const RtxPairingDesktopLayout& layout,const RtxPairingStartupProof& proof)
{
    if(staged_.heads || opened_ || !proof.displayGeneration || !proof.serviceGeneration ||
       !(PreAttachProof()==proof) || proof.heads!=layout.heads ||
       !layout.owner || !layout.scene || layout.scene==~uint64_t{0} || layout.primary>=2 ||
       !(layout.heads&(1u<<layout.primary)) || (layout.heads&~3u))return false;
    const auto stage=layout.stage;
    switch(stage) {
    case RtxPairingStage::Inert:
        if(layout.privacy || privacy_ || awaitingCode_)return false;
        break;
    case RtxPairingStage::Consent:
        if(!layout.privacy || privacy_ || awaitingCode_ || proof.privacyGeneration!=layout.privacy ||
           !ops_.paint)return false;
        break;
    case RtxPairingStage::Code:
        if(!AwaitingCode() || !layout.privacy || layout.privacy!=privacy_ ||
           proof.privacyGeneration!=privacy_ || !ops_.paint)return false;
        break;
    default:
        return false;
    }
    const auto bounds=layout.layers[layout.primary];
    const auto confirm=layout.confirm, decline=layout.decline;
    if(!ContainsLayer(bounds,decline))return false;
    if(stage==RtxPairingStage::Code) {
        if(confirm.x1 || confirm.y1)return false; // nothing to confirm on the code stage
    } else if(!ContainsLayer(bounds,confirm) || Overlap(confirm,decline)) {
        return false;
    }
    for(unsigned head=0;head<2;++head) {
        if((layout.heads&(1u<<head)) && (!layout.route[head] || !ValidLayer(layout.layers[head])))
            return false;
    }
    for(unsigned head=0;head<2;++head) {
        if(!(layout.heads&(1u<<head)))continue;
        const auto rect=layout.layers[head];
        const uint32_t width=uint32_t(rect.x1-rect.x0), height=uint32_t(rect.y1-rect.y0);
        bool ready=rasters_[head].Allocate(width,height);
        if(ready && stage==RtxPairingStage::Consent)
            ready=ops_.paint(ops_.video,stage,rasters_[head],0);
        if(!ready) {
            for(auto& raster:rasters_)(void)raster.Release();
            return false;
        }
        if(stage==RtxPairingStage::Consent)continue;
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

bool RtxPairingDesktop::OpenCode(uint64_t captureEpoch)
{
    if(staged_.stage!=RtxPairingStage::Code || !staged_.heads || opened_ || generation_ ||
       !AwaitingCode() || !ops_.paint)return false;
    const uint64_t generation=capture_.BeginAt(staged_.heads,captureEpoch);
    if(!generation)return false;
    // Nothing is published for Present until commit. Until the first seal
    // the open generation can still be unwound without a scanout proof.
    generation_=generation;
    opened_=true;
    attachFailed_=true;
    sealed_=false;
    bool painted=generation==privacy_;
    for(unsigned head=0;painted && head<2;++head)
        if(staged_.heads&(1u<<head))
            painted=ops_.paint(ops_.video,RtxPairingStage::Code,rasters_[head],generation);
    if(!painted)UnwindOpened();
    return painted;
}

void RtxPairingDesktop::UnwindOpened()
{
    if(!opened_ || sealed_)return;
    for(unsigned head=0;head<2;++head) {
        if(!(staged_.heads&(1u<<head)))continue;
        rasters_[head].ClearPrepared();
        (void)rasters_[head].Release();
    }
    bool clean=capture_.Dismiss(generation_);
    for(unsigned head=0;clean && head<2;++head)
        if(staged_.heads&(1u<<head))clean=capture_.RetireHead(generation_,head);
    staged_={};
    native_.Reset();
    opened_=false;
    // The planned code generation is spent, so this session cannot show a
    // code any more. A fence that did not reopen stays closed for the boot.
    if(clean) {
        generation_=0;
        attachFailed_=false;
    }
    controller_.Abort();
}

bool RtxPairingDesktop::CommitInert(const RtxPairingStartupProof& proof,uint64_t captureEpoch,uint64_t now,
                                    CheckAttach recheck,void* context)
{
    const auto stage=staged_.stage;
    if(!staged_.heads || !proof.serviceGeneration || !(AttachProof()==proof) ||
       now>~uint64_t{0}-PromptPresentLimit || !recheck || !recheck(context))return false;
    if(stage==RtxPairingStage::Code) {
        if(!opened_ || !capture_.Holds(generation_,true) || generation_!=privacy_)return false;
    } else {
        generation_=capture_.BeginAt(staged_.heads,captureEpoch);
        if(!generation_)return false;
        if(stage==RtxPairingStage::Consent) {
            // Unsealed, so a refusal below still unwinds. The code stage
            // must be able to open the very next generation.
            opened_=true;
            sealed_=false;
            if(generation_+1!=staged_.privacy)return false;
        }
    }

    // Set the failure disposition before sealing. Nothing is published for
    // Present until every head is sealed and the scanout/service proof holds.
    attachFailed_=true;
    sealed_=true;
    for(unsigned head=0;head<2;++head) {
        if(!(staged_.heads&(1u<<head)))continue;
        const nvdisp::PairingCleanRaster frame{staged_.owner,generation_,staged_.scene,staged_.route[head],head};
        if(!rasters_[head].Seal(frame,staged_.layers[head]))return false;
        if(head!=staged_.primary)continue;
        if(stage==RtxPairingStage::Code)native_.PrepareDecline(frame,staged_.decline);
        else native_.Prepare(frame,staged_.confirm,staged_.decline);
    }
    const uint64_t expected=staged_.privacy?staged_.privacy:generation_;
    const auto current=ops_.worker.read(ops_.worker.context);
    if(current.displayGeneration!=proof.displayGeneration || current.serviceGeneration!=proof.serviceGeneration ||
       current.heads!=proof.heads || current.privacyGeneration!=expected ||
       !capture_.Holds(generation_,true) || !recheck(context))return false;
    layoutHeads_=heads_=staged_.heads;
    owner_=staged_.owner;
    primary_=staged_.primary;
    display_=proof.displayGeneration;
    service_=proof.serviceGeneration;
    scene_=staged_.scene;
    deadline_=now+PromptPresentLimit;
    shown_=hiding_=attachFailed_=false;
    stage_=stage;
    if(stage==RtxPairingStage::Consent)privacy_=staged_.privacy;
    awaitingCode_=swapping_=opened_=false;
    staged_={};
    return true;
}

void RtxPairingDesktop::AbortPrepared()
{
    if(!staged_.heads)return;
    if(opened_ && !sealed_) {
        UnwindOpened();
        return;
    }
    for(unsigned head=0;head<2;++head) {
        if(!(staged_.heads&(1u<<head)))continue;
        auto& raster=rasters_[head];
        if(attachFailed_)(void)raster.Lease().CancelUnsubmitted(generation_);
        (void)raster.Release();
    }
    // Once the capture fence opened, a failed attachment leaves it closed.
    // An unproven scanout or CE lifetime cannot be repaired by a retry here.
    staged_={};
    opened_=false;
    native_.Reset();
    if(attachFailed_ && privacy_)controller_.Abort();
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
    const bool active=shown_ && !hiding_ && Protected();
    if(event.scanCode==SC_LSUPER || event.scanCode==SC_RSUPER) {
        auto& consumed=eatSuperRelease_[event.scanCode==SC_RSUPER];
        const bool eat=consumed || (down && active && stage_==RtxPairingStage::Consent);
        consumed=down && eat;
        return eat;
    }
    bool* latch=event.scanCode==0x1c?&eatEnterRelease_:event.scanCode==0x01?&eatEscapeRelease_:nullptr;
    if(!latch)return false;
    const bool eat=active || *latch;
    *latch=down && eat;
    if(!active) {
        native_.ObserveUnshown(event,localSeat);
        if(Protected() && !hiding_)++keysUnshown_;
        return eat;
    }
    struct Read {
        RtxPairingDesktop* self;
        bool missed;
    } read{this,false};
    (void)native_.Input(controller_,event,localSeat,[](void* context) {
        auto& r=*static_cast<Read*>(context);
        const auto receipt=r.self->Visible();
        r.missed|=!receipt.Frame().generation;
        return receipt;
    },&read,primary_,0,0,now);
    if(read.missed)++keysOffPrompt_;
    return true;
}

bool RtxPairingDesktop::BeginSwap(uint64_t now)
{
    if(stage_!=RtxPairingStage::Consent || !privacy_ || !shown_ || hiding_ || swapping_ ||
       !OverlayAttached() || controller_.State()!=Phase::Active)return false;
    swapping_=true;
    deadline_=now; // the consent panel is no longer presented
    return Hide(generation_);
}

void RtxPairingDesktop::Service(uint64_t now,bool obstructed)
{
    if(attachFailed_)return;
    if(!Protected()) {
        // A worker may still be stopping, or the session is between stages.
        if(awaitingCode_ && obstructed)controller_.Abort();
        controller_.Service(now);
        if(controller_.State()==Phase::Idle) {
            awaitingCode_=swapping_=false;
            privacy_=0;
            stage_=RtxPairingStage::Inert;
        }
        return;
    }
    if(obstructed)controller_.Abort();
    if(!shown_ && !obstructed && !hiding_ && now<deadline_) {
        shown_=stage_==RtxPairingStage::Code
            ? native_.PresentedCode(controller_,Visible())
            : native_.Presented(controller_,Visible(),now);
        nextRefresh_=now+CountdownRefreshMs;
        countdownHeads_=0;
    }
    // The countdown is the only live part of the code panel. Each head's
    // presenting raster is repainted in place through the checked worker
    // view; a failed refresh leaves the last value and changes nothing else.
    if(stage_==RtxPairingStage::Code && shown_ && !hiding_ && !obstructed && ops_.refresh &&
       controller_.State()==Phase::Active && now>=nextRefresh_ && capture_.Holds(generation_,true)) {
        nextRefresh_=now+CountdownRefreshMs;
        for(unsigned head=0;head<2;++head)
            if((heads_&(1u<<head)) && ops_.refresh(ops_.video,rasters_[head],generation_))
                countdownHeads_|=1u<<head;
    }
    if(stage_==RtxPairingStage::Code && !shown_ && now>=deadline_)controller_.Abort();
    controller_.Service(now);
    if(swapping_ && controller_.State()!=Phase::Active)swapping_=false;
    if(swapping_ && Hide(generation_) && Retire(generation_)) {
        swapping_=false;
        awaitingCode_=true;
        return;
    }
    if(controller_.State()==Phase::Idle &&
       (shown_ || obstructed || hiding_ || now>=deadline_) && Hide(generation_))
        (void)Retire(generation_);
}

bool RtxPairingDesktop::ApproveFromFencedWorker(RtxPairingCandidateToken token,uint64_t now)
{
    // Never on the consent stage: the code is shown only on the next one.
    return shown_ && !hiding_ && Protected() && stage_!=RtxPairingStage::Consent &&
           controller_.VerifiedCandidateAfterFence(token,now);
}

RtxPairingNvLease* RtxPairingDesktop::Present(uint32_t head)
{
    return OverlayAttached() && head<2 && (heads_&(1u<<head))?&rasters_[head].Lease():nullptr;
}

bool RtxPairingDesktop::CleanupScope(RtxPairingCleanup& scope)
{
    const auto phase=controller_.State();
    const bool swap=swapping_ && stage_==RtxPairingStage::Consent && phase==Phase::Active;
    if(!OverlayAttached() || !hiding_ || !capture_.Holds(generation_,false) ||
       !heads_ || (phase!=Phase::Retiring && phase!=Phase::Idle && !swap))return false;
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

bool RtxPairingDesktop::HideGuard(uint64_t guard)
{
    if(!guard || guard!=Guard())return false;
    // Between the stages nothing protected is on screen.
    if(!Protected())return privacy_!=0;
    return Hide(generation_);
}

bool RtxPairingDesktop::RetireGuard(uint64_t guard)
{
    if(!guard || guard!=Guard())return false;
    if(!Protected())return privacy_!=0;
    return Retire(generation_);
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
