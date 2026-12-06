#include "rtx_pairing_controller.h"

#include "../../shared/update/debug_pairing_lifecycle.h"

namespace brook {
namespace {
constexpr uint64_t PromptLifetimeMs=10000;
}

bool RtxPairingController::CompleteOps() const
{
    return ops_.read && ops_.guard && ops_.start && ops_.open && ops_.fence && ops_.hide &&
           ops_.withdraw && ops_.retire && ops_.stop;
}

bool RtxPairingController::CurrentProof() const
{
    return ops_.read(ops_.context)==proof_;
}

bool RtxPairingController::Physical(const InputEvent& event,bool localSeat) const
{
    return (event.type==InputEventType::KeyPress || event.type==InputEventType::MouseButtonDown) &&
        debug_pairing::IsLocalApproval(true,localSeat && event.origin==InputOrigin::LocalDevice,
                                      pressAfter_,event.sequence);
}

bool RtxPairingController::CurrentTime(uint64_t now) const { return now>=lastTime_ && now<deadline_; }

void RtxPairingController::Clear()
{
    phase_=Phase::Idle;
    proof_={};
    pressAfter_=lastTime_=deadline_=guarded_=0;
    worker_=false;
}

bool RtxPairingController::PromptShown(uint64_t visibleSequence,uint64_t now)
{
    if(!optedIn_ || phase_!=Phase::Idle || !CompleteOps() ||
       now>debug_pairing::MaxMonotonicValue-PromptLifetimeMs)return false;
    const auto proof=ops_.read(ops_.context);
    if(!proof.Valid())return false;
    proof_=proof;
    pressAfter_=visibleSequence;
    lastTime_=now;
    deadline_=now+PromptLifetimeMs;
    phase_=Phase::Prompt;
    return true;
}

bool RtxPairingController::Confirm(const InputEvent& event,bool localSeat,uint64_t now)
{
    if(phase_!=Phase::Prompt || !Physical(event,localSeat))return false;
    if(!CurrentTime(now) || !CurrentProof() || now>debug_pairing::MaxMonotonicValue-debug_pairing::CodeLifetimeMs) {
        Clear();
        return false;
    }
    pressAfter_=event.sequence;
    lastTime_=now;
    guarded_=ops_.guard(ops_.context,proof_);
    if(!guarded_) {
        Clear();
        return false;
    }
    phase_=Phase::Active;
    deadline_=now+debug_pairing::CodeLifetimeMs;
    if(!CurrentProof() || !ops_.start(ops_.context,proof_,guarded_)) {
        Abort();
        return false;
    }
    worker_=true;
    if(!CurrentProof() || !ops_.open(ops_.context,guarded_,deadline_)) {
        Abort();
        return false;
    }
    return true;
}

bool RtxPairingController::Decline(const InputEvent& event,bool localSeat,uint64_t now)
{
    if((phase_!=Phase::Prompt && phase_!=Phase::Active) || !Physical(event,localSeat))return false;
    if(!CurrentTime(now) || !CurrentProof()) {
        Abort();
        return false;
    }
    Abort();
    return true;
}

bool RtxPairingController::VerifiedCandidate(uint64_t guardedGeneration,uint64_t now)
{
    if(phase_!=Phase::Active || guardedGeneration!=guarded_)return false;
    if(!CurrentTime(now) || !CurrentProof()) {
        Abort();
        return false;
    }
    // Only one authenticated result can use this grant. Further results
    // remain rejected even if the display needs several passes to retire.
    Abort();
    return true;
}

void RtxPairingController::Abort()
{
    if(phase_==Phase::Prompt)Clear();
    else if(phase_==Phase::Active) {
        phase_=Phase::Hiding;
        ops_.fence(ops_.context,guarded_);
    }
}

void RtxPairingController::Service(uint64_t now)
{
    if(phase_==Phase::Prompt || phase_==Phase::Active) {
        if(!CurrentTime(now) || !CurrentProof())Abort();
        else lastTime_=now;
    }
    if(phase_==Phase::Hiding && ops_.hide(ops_.context,guarded_))
        phase_=worker_?Phase::Withdrawing:Phase::Retiring;
    if(phase_==Phase::Withdrawing && ops_.withdraw(ops_.context,guarded_))
        phase_=Phase::Retiring;
    if(phase_==Phase::Retiring && ops_.retire(ops_.context,guarded_)) {
        if(worker_)phase_=Phase::Stopping;
        else Clear();
    }
    if(phase_==Phase::Stopping && ops_.stop(ops_.context,guarded_))Clear();
}

} // namespace brook
