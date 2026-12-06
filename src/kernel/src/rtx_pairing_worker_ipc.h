#pragma once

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
    bool Open(uint64_t prompt,uint64_t guarded,uint64_t deadline);
    void Fence();
    bool Clear(); // after worker/transactions drain
    bool Drained() const { return !pending_ && !draining_; }

    bool Info(const Process* task,const RtxPairingStartupProof& proof,
              const BrookPairingWorkerInfo& endpoint,uint64_t now,BrookPairingWorkerInfo& out) const;
    bool Report(const Process* task,const RtxPairingStartupProof& proof,
                const BrookPairingWorkerStatus& report,uint64_t now);
    bool CodeActive(const Process* task,const RtxPairingStartupProof& proof,
                    const BrookPairingWorkerGrant& grant,uint64_t now);
    bool Begin(const Process* task,const RtxPairingStartupProof& proof,
               const BrookPairingWorkerGrant& grant,uint64_t now,Approve approve,void* context);
    bool Finish(const Process* task,const RtxPairingStartupProof& proof,
                const BrookPairingWorkerEnrollment& report);
    bool Release(const Process* task,const BrookPairingWorkerGrant& grant);
    void WorkerEnded(uint64_t incarnation);

    debug_pairing::LocalStatus PublicStatus() const { return status_; }
    bool PrivateView(const RtxPairingStartupProof& proof,uint64_t guarded,uint64_t now,
                     debug_pairing::LocalView& out) const;

private:
    bool Owner(const Process*,const RtxPairingStartupProof&) const;
    void WipeView();

    RtxPairingWorkerAttachment attachment_{};
    debug_pairing::LocalStatus status_{};
    debug_pairing::LocalView view_{};
    BrookPairingWorkerGrant admitted_{};
    uint64_t prompt_=0,guarded_=0,deadline_=0,code_=0,lastTick_=0;
    bool active_=false,pending_=false,draining_=false,uncertain_=false;
};
#endif

} // namespace brook
