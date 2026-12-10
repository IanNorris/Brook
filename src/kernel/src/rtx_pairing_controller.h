#pragma once

#include "input.h"
#include "rtx_pairing_start.h"

namespace brook {

enum class RtxPairingAction : uint8_t { Confirm=1, Decline=2, ConfirmPersistent=3 };

// Issued only by the native modal after its action-specific hit test or
// release-latched keyboard activation. Raw seat input is not an action.
class RtxPairingActionReceipt {
    friend class RtxPairingNativeAction;
    friend class RtxPairingController;
#if defined(BROOK_RTX_PAIRING_INERT_TEST)
public:
#endif
    RtxPairingActionReceipt(RtxPairingAction which,uint64_t owner,const InputEvent& event,bool local)
        : action(which),prompt(owner),input(event),localSeat(local) {}
private:
    RtxPairingAction action;
    uint64_t prompt;
    InputEvent input;
    bool localSeat;
};

// The private listener binds this to the authenticated worker attempt when
// opened. A lease number by itself is not a candidate receipt.
struct RtxPairingCandidateToken {
    uint64_t prompt=0, lease=0;
    bool operator==(const RtxPairingCandidateToken& other) const {
        return prompt && lease && prompt==other.prompt && lease==other.lease;
    }
};

// Owned and called serially by the private desktop controller. The callbacks
// read real compositor/service state without re-entering the controller.
// Callbacks never carry a code or a public bridge operation. A failed guard
// or start leaves no partial resource owned by that callback.
struct RtxPairingControllerOps {
    void* context=nullptr;
    RtxPairingReadStartupProof read=nullptr;
    uint64_t (*guard)(void*,const RtxPairingStartupProof&)=nullptr;
    bool (*start)(void*,const RtxPairingStartupProof&,uint64_t,bool persistent)=nullptr;
    // Prepare a candidate channel. No callback may authorize enrollment.
    // The listener must enforce the cutoff when it dispatches an attempt.
    bool (*open)(void*,RtxPairingCandidateToken,uint64_t)=nullptr;
    void (*fence)(void*,uint64_t)=nullptr; // immediately refuses any new candidate dispatch
    bool (*hide)(void*,uint64_t)=nullptr;
    bool (*withdraw)(void*,uint64_t)=nullptr;
    bool (*retire)(void*,uint64_t)=nullptr;
    bool (*stop)(void*,uint64_t)=nullptr;
};

class RtxPairingController {
    friend class RtxPairingNativeAction;
    friend class RtxPairingDesktop;
public:
    enum class Phase : uint8_t { Idle, Prompt, Starting, Active, Hiding, Withdrawing, Retiring, Stopping };

    explicit RtxPairingController(RtxPairingControllerOps ops={},bool optedIn=false)
        : ops_(ops), optedIn_(optedIn) {}
    RtxPairingController(const RtxPairingController&)=delete;
    RtxPairingController& operator=(const RtxPairingController&)=delete;

#if !defined(BROOK_RTX_PAIRING_INERT_TEST)
private:
#endif
    // Notification from the compositor after the request's local prompt is
    // actually visible in an acknowledged presentation, with the input
    // cutoff sampled there. Layout, paint or a Settings request is insufficient.
    uint64_t PromptShown(uint64_t visibleSequence,uint64_t now);
    bool Apply(const RtxPairingActionReceipt& receipt,uint64_t now);
public:
    // Only an independently authenticated worker attempt can take this path.
    bool VerifiedCandidate(RtxPairingCandidateToken token,uint64_t now);
    void Abort(); // trusted local lock, shutdown or protected display failure
    void Service(uint64_t now);
    Phase State() const { return phase_; }

private:
    // The matching private IPC callback has already fenced this dispatch.
    bool VerifiedCandidateAfterFence(RtxPairingCandidateToken token,uint64_t now);
    bool CompleteOps() const;
    bool CurrentProof() const;
    bool Physical(const InputEvent&,bool localSeat) const;
    bool Confirm(const InputEvent&,uint64_t now,bool persistent);
    bool Decline(uint64_t now);
    bool CurrentTime(uint64_t now) const;
    void Clear();

    RtxPairingControllerOps ops_;
    bool optedIn_=false;
    Phase phase_=Phase::Idle;
    RtxPairingStartupProof proof_{};
    uint64_t nextPrompt_=0, prompt_=0;
    uint64_t pressAfter_=0, lastTime_=0, deadline_=0, guarded_=0;
    bool worker_=false;
};

} // namespace brook
