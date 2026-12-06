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
    RtxPairingWorkerIpc::Approve approve=nullptr;
};

// The owner must serialize IPC mutations through the private dispatcher lock
// and keep all callback storage alive until it uninstalls the service. No
// production source installs this transport yet.
bool RtxPairingInstallWorkerService(const RtxPairingWorkerService* service);
int64_t sys_brook_rtx_pairing_worker(uint64_t op,uint64_t address,uint64_t bytes,
                                     uint64_t a,uint64_t b,uint64_t c);
#endif

} // namespace brook
