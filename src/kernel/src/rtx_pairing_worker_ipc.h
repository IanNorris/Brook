#pragma once

#include "debug_bridge_v3.h"
#include "debug_pairing.h"
#include "rtx_pairing_start.h"
#include "../../shared/brook_debug_pairing_worker.h"

namespace brook {

#if defined(BROOK_RTX_PAIRING_RUNTIME)
// Trusted controller and IPC dispatcher serialize mutations with one private
// service lock. Fence is callable by the local controller while it accepts
// the exact candidate, and never touches an admitted transaction.
class RtxPairingWorkerIpc {
public:
    using Approve = bool(*)(void*,uint64_t prompt,uint64_t guarded,uint64_t now);

    bool Bind(const RtxPairingWorkerAttachment& attachment);
    bool Open(uint64_t prompt,uint64_t guarded,uint64_t deadline,uint64_t monotonicDeadline=0);
    void Fence();
    bool Clear(); // after worker/transactions drain
    bool Drained() const { return !pending_ && !draining_; }
    // The caller checks the attached worker incarnation under the service lock.
    bool ListenerClosed(uint64_t guarded) const;

    bool Info(const Process* task,const RtxPairingStartupProof& proof,
              const BrookPairingWorkerInfo& endpoint,uint64_t now,BrookPairingWorkerInfo& out) const;
    bool Report(const Process* task,const RtxPairingStartupProof& proof,
                const BrookPairingWorkerStatus& report,uint64_t now,uint64_t monotonicNow=~uint64_t{0});
    bool CodeActive(const Process* task,const RtxPairingStartupProof& proof,
                    const BrookPairingWorkerGrant& grant,uint64_t now);
    bool Begin(const Process* task,const RtxPairingStartupProof& proof,
               const BrookPairingWorkerGrant& grant,uint64_t now,Approve approve,void* context);
    bool Finish(const Process* task,const RtxPairingStartupProof& proof,
                const BrookPairingWorkerEnrollment& report);
    bool Release(const Process* task,const BrookPairingWorkerGrant& grant);
    void WorkerEnded(uint64_t incarnation);

    // Paired Command publication (boot-scoped owner, see debug_bridge_v3.h).
    // ENROLLED: only after this boot's durable Finish for the same grant,
    // once, with the device identity shown on the protected panel.
    // RESTORED: only after AuthorizeRestore of the exact reported identity.
    bool Policy(const Process* task,const RtxPairingStartupProof& proof,
                const BrookPairingWorkerPolicy& policy);
    // A worker started over an existing record reports its dormant identity
    // once; it never opens a code on this attachment.
    bool Recovery(const Process* task,const RtxPairingStartupProof& proof,
                  const BrookPairingWorkerRecovery& identity);
    bool RecoveryIdentity(BrookPairingWorkerRecovery& out) const;
    // The local controller calls this after a physical Confirm of exactly
    // the identity it displayed. Revoke before publication voids it.
    bool AuthorizeRestore(const BrookPairingWorkerRecovery& shown);

    debug_pairing::LocalStatus PublicStatus() const { return status_; }
    bool PrivateView(const RtxPairingStartupProof& proof,uint64_t guarded,uint64_t now,
                     debug_pairing::LocalView& out) const;
    // Same checks as PrivateView; returns the generations only, no code bytes.
    bool CodeGenerations(const RtxPairingStartupProof& proof,uint64_t guarded,uint64_t now,
                         uint64_t& state,uint64_t& code) const;

private:
    bool Owner(const Process*,const RtxPairingStartupProof&) const;
    void WipeView();

    RtxPairingWorkerAttachment attachment_{};
    debug_pairing::LocalStatus status_{};
    debug_pairing::LocalView view_{};
    BrookPairingWorkerGrant admitted_{};
    uint64_t prompt_=0,guarded_=0,deadline_=0,code_=0,lastTick_=0;
    uint64_t monotonicDeadline_=0,codeDeadline_=0;
    bool active_=false,pending_=false,draining_=false,uncertain_=false;
    bool listenerClosed_=false;
    // Device fingerprint captured from the protected view at Begin.
    uint8_t enrolledDevice_[32]{};
    DebugBridgeV3PairedOwner enrolledOwner_{}, restoreOwner_{};
    BrookPairingWorkerRecovery recovery_{};
    bool enrolledEligible_=false,recovered_=false,restoreAuthorized_=false;
};
#endif

} // namespace brook
