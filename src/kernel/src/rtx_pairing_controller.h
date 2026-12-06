#pragma once

#include "input.h"
#include "rtx_pairing_start.h"

namespace brook {

// Owned and called serially by the private desktop controller. The callbacks
// read real compositor/service state and never carry a code or a public
// bridge operation. A failed acquire/start owns no partial result.
struct RtxPairingControllerOps {
    void* context=nullptr;
    RtxPairingReadStartupProof read=nullptr;
    uint64_t (*guard)(void*,const RtxPairingStartupProof&)=nullptr;
    bool (*start)(void*,const RtxPairingStartupProof&,uint64_t)=nullptr;
    bool (*open)(void*,uint64_t,uint64_t)=nullptr;
    void (*fence)(void*,uint64_t)=nullptr; // immediately refuses any new candidate dispatch
    bool (*hide)(void*,uint64_t)=nullptr;
    bool (*withdraw)(void*,uint64_t)=nullptr;
    bool (*retire)(void*,uint64_t)=nullptr;
    bool (*stop)(void*,uint64_t)=nullptr;
};

class RtxPairingController {
public:
    enum class Phase : uint8_t { Idle, Prompt, Active, Hiding, Withdrawing, Retiring, Stopping };

    explicit RtxPairingController(RtxPairingControllerOps ops={},bool optedIn=false)
        : ops_(ops), optedIn_(optedIn) {}
    RtxPairingController(const RtxPairingController&)=delete;
    RtxPairingController& operator=(const RtxPairingController&)=delete;

    // Notification from the compositor after the request's local prompt is
    // actually visible. A Settings request only asks to display that prompt.
    bool PromptShown(uint64_t visibleSequence,uint64_t now);
    bool Confirm(const InputEvent& event,bool localSeat,uint64_t now);
    bool Decline(const InputEvent& event,bool localSeat,uint64_t now);
    // Only an independently authenticated worker result can take this path.
    bool VerifiedCandidate(uint64_t guardedGeneration,uint64_t now);
    void Abort(); // trusted local lock, shutdown or protected display failure
    void Service(uint64_t now);
    Phase State() const { return phase_; }

private:
    bool CompleteOps() const;
    bool CurrentProof() const;
    bool Physical(const InputEvent&,bool localSeat) const;
    bool CurrentTime(uint64_t now) const;
    void Clear();

    RtxPairingControllerOps ops_;
    bool optedIn_=false;
    Phase phase_=Phase::Idle;
    RtxPairingStartupProof proof_{};
    uint64_t pressAfter_=0, lastTime_=0, deadline_=0, guarded_=0;
    bool worker_=false;
};

} // namespace brook
