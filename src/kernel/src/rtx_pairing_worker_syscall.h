#pragma once

#include "rtx_pairing_worker_ipc.h"

namespace brook {

#if defined(BROOK_RTX_PAIRING_RUNTIME)
struct RtxPairingWorkerService {
    RtxPairingWorkerIpc* ipc=nullptr;
    const RtxPairingWorkerAttachment* worker=nullptr;
    void* context=nullptr;
    RtxPairingReadStartupProof read=nullptr;
    BrookPairingWorkerInfo (*endpoint)(void*)=nullptr;
    // Invoked under the private IPC lock, after its dispatch fence. The
    // controller's admitted-candidate path must not re-enter service helpers.
    RtxPairingWorkerIpc::Approve approve=nullptr;
};

// Called by the controller, outside scheduler/IRQ locks. The same tuple
// identifies the registered service for bind, fence and post-exit cleanup.
RtxPairingWorkerPublication RtxPairingWorkerServicePublication(RtxPairingWorkerService& service);
bool RtxPairingOpenWorkerService(const RtxPairingWorkerService& service,uint64_t incarnation,
                                 uint64_t serviceGeneration,uint64_t prompt,uint64_t guarded,uint64_t deadline);
bool RtxPairingFenceWorkerService(const RtxPairingWorkerService& service,uint64_t incarnation,
                                  uint64_t serviceGeneration);
bool RtxPairingCollectWorkerExit(const RtxPairingWorkerService& service,uint64_t incarnation,
                                 uint64_t serviceGeneration);
int64_t sys_brook_rtx_pairing_worker(uint64_t op,uint64_t address,uint64_t bytes,
                                     uint64_t a,uint64_t b,uint64_t c);
#endif

} // namespace brook
