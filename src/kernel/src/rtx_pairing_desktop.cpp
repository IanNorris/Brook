#include "rtx_pairing_desktop.h"

namespace brook {
namespace {
constexpr uint64_t PromptPresentLimit=10000;

bool ValidLayer(NvCeRect rect)
{
    return rect.x0>=0 && rect.y0>=0 && rect.x1>rect.x0 && rect.y1>rect.y0 &&
           rect.x1-rect.x0<=8192 && rect.y1-rect.y0<=8192;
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

bool RtxPairingDesktop::BeginInert(const RtxPairingDesktopLayout& layout,uint64_t now)
{
    if(!optedIn_ || Protected() || controller_.State()!=RtxPairingController::Phase::Idle ||
       !ops_.visible || !ops_.retire || !ops_.worker.read || !ops_.worker.start ||
       !ops_.worker.open || !ops_.worker.fence || !ops_.worker.withdraw || !ops_.worker.stop ||
       !layout.owner || !layout.scene || layout.scene==~uint64_t{0} || layout.primary>=2 ||
       !(layout.heads&(1u<<layout.primary)) || (layout.heads&~3u) ||
       now>~uint64_t{0}-PromptPresentLimit)return false;
    const auto proof=ops_.worker.read(ops_.worker.context);
    if(!proof.displayGeneration || !proof.serviceGeneration || proof.heads!=layout.heads)return false;
    for(unsigned head=0;head<2;++head)
        if(layout.heads&(1u<<head))
            if(!layout.route[head] || !ValidLayer(layout.layers[head]))return false;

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
    }

    generation_=capture_.Begin(layout.heads);
    if(!generation_) {
        for(auto& raster:rasters_)(void)raster.Release();
        return false;
    }
    layoutHeads_=heads_=layout.heads;
    owner_=layout.owner;
    primary_=layout.primary;
    display_=proof.displayGeneration;
    scene_=layout.scene;
    deadline_=now+PromptPresentLimit;
    shown_=hiding_=false;
    for(unsigned head=0;head<2;++head) {
        if(!(heads_&(1u<<head)))continue;
        const nvdisp::PairingCleanRaster frame{layout.owner,generation_,scene_,layout.route[head],head};
        // Dimensions, state and provenance were checked before capture was
        // fenced. An unexpected failure stays fail-closed with the pages owned.
        if(!rasters_[head].Seal(frame,layout.layers[head]))return false;
        if(head==primary_)native_.Prepare(frame,layout.confirm,layout.decline);
    }
    return true;
}

RtxPairingVisiblePrompt RtxPairingDesktop::Visible() const
{
    return Protected() && !hiding_ && capture_.Holds(generation_,true)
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
    return head<2 && (heads_&(1u<<head))?&rasters_[head].Lease():nullptr;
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
        if(!raster.Lease().Released() && !ops_.retire(ops_.video,raster.Lease()))continue;
        if(!capture_.RetireHead(generation_,head))continue;
        heads_&=~(1u<<head);
        (void)raster.Release();
    }
    if(heads_)return false;
    generation_=0;
    shown_=hiding_=false;
    return true;
}
} // namespace brook
