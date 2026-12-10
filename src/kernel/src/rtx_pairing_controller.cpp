#include "rtx_pairing_controller.h"

#include "../../shared/update/debug_pairing_lifecycle.h"

namespace brook {
namespace {
// Time to read the local consent panel and press Enter once it is visible.
constexpr uint64_t PromptLifetimeMs=60000;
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
    return (event.type==InputEventType::KeyPress || event.type==InputEventType::MouseButtonDown ||
            (event.type==InputEventType::KeyRelease && event.scanCode==0x1c)) &&
        debug_pairing::IsLocalApproval(true,localSeat && event.origin==InputOrigin::LocalDevice,
                                      pressAfter_,event.sequence);
}

bool RtxPairingController::CurrentTime(uint64_t now) const { return now>=lastTime_ && now<deadline_; }

void RtxPairingController::Clear()
{
    phase_=Phase::Idle;
    proof_={};
    prompt_=pressAfter_=lastTime_=deadline_=guarded_=0;
    worker_=false;
}

uint64_t RtxPairingController::PromptShown(uint64_t visibleSequence,uint64_t now)
{
    if(!optedIn_ || phase_!=Phase::Idle || !CompleteOps() ||
       nextPrompt_==debug_pairing::MaxMonotonicValue ||
       now>debug_pairing::MaxMonotonicValue-PromptLifetimeMs)return 0;
    const auto proof=ops_.read(ops_.context);
    if(!proof.Valid())return 0;
    proof_=proof;
    prompt_=++nextPrompt_;
    pressAfter_=visibleSequence;
    lastTime_=now;
    deadline_=now+PromptLifetimeMs;
    phase_=Phase::Prompt;
    return prompt_;
}

bool RtxPairingController::Apply(const RtxPairingActionReceipt& receipt,uint64_t now)
{
    if(!receipt.prompt || receipt.prompt!=prompt_ || !Physical(receipt.input,receipt.localSeat))
        return false;
    if(receipt.input.type==InputEventType::KeyRelease && receipt.action==RtxPairingAction::Decline)
        return false;
    switch(receipt.action) {
    case RtxPairingAction::Confirm: return Confirm(receipt.input,now,false);
    case RtxPairingAction::ConfirmPersistent:
        return receipt.input.type==InputEventType::KeyRelease && Confirm(receipt.input,now,true);
    case RtxPairingAction::Decline: return Decline(now);
    }
    return false;
}

bool RtxPairingController::Confirm(const InputEvent& event,uint64_t now,bool persistent)
{
    if(phase_!=Phase::Prompt)return false;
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
    phase_=Phase::Starting;
    deadline_=now+debug_pairing::CodeLifetimeMs;
    if(!CurrentProof() || !ops_.start(ops_.context,proof_,guarded_,persistent)) {
        Abort();
        return false;
    }
    worker_=true;
    if(!CurrentProof() || !ops_.open(ops_.context,{prompt_,guarded_},deadline_) || !CurrentProof()) {
        Abort();
        return false;
    }
    phase_=Phase::Active;
    return true;
}

bool RtxPairingController::Decline(uint64_t now)
{
    if(phase_!=Phase::Prompt && phase_!=Phase::Active)return false;
    if(!CurrentTime(now) || !CurrentProof()) {
        Abort();
        return false;
    }
    Abort();
    return true;
}

bool RtxPairingController::VerifiedCandidate(RtxPairingCandidateToken token,uint64_t now)
{
    if(phase_!=Phase::Active || !(token==RtxPairingCandidateToken{prompt_,guarded_}))return false;
    if(!CurrentTime(now) || !CurrentProof()) {
        Abort();
        return false;
    }
    // Only one authenticated result can use this grant. Further results
    // remain rejected even if the display needs several passes to retire.
    Abort();
    return true;
}

bool RtxPairingController::VerifiedCandidateAfterFence(RtxPairingCandidateToken token,uint64_t now)
{
    if(phase_!=Phase::Active || !(token==RtxPairingCandidateToken{prompt_,guarded_}))return false;
    phase_=Phase::Hiding;
    return CurrentTime(now) && CurrentProof();
}

void RtxPairingController::Abort()
{
    if(phase_==Phase::Prompt)Clear();
    else if(phase_==Phase::Starting || phase_==Phase::Active) {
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
