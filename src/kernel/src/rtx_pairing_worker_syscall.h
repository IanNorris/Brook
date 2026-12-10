#pragma once

#include "rtx_pairing_worker_ipc.h"
#include "rtx_pairing_painter.h"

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
// Called by the native modal under its protected frame lifetime. No
// worker result can leave this function except through private raster pages.
bool RtxPairingPaintWorkerView(const RtxPairingWorkerService& service,uint64_t incarnation,
                               uint64_t serviceGeneration,RtxPairingPaintIdentity identity,
                               RtxPairingRaster& raster,const ChromeStyle& style);
// The live countdown of the sealed, presenting code panel. The same service,
// fence and private-view checks as the full paint; only the countdown
// rectangle of the presenting raster is written. A failure leaves the last
// value on screen.
bool RtxPairingRefreshWorkerCountdown(const RtxPairingWorkerService& service,uint64_t incarnation,
                                      uint64_t serviceGeneration,RtxPairingPaintIdentity identity,
                                      RtxPairingRaster& raster,const ChromeStyle& style);
bool RtxPairingCollectWorkerExit(const RtxPairingWorkerService& service,uint64_t incarnation,
                                 uint64_t serviceGeneration,bool* disableCommitted=nullptr);
// Narrow interface for the local runtime (WP1). The runtime shows the
// identity from RtxPairingRuntimeRecoveryIdentity on its protected panel and
// calls RtxPairingConfirmRestore with exactly that identity only after a
// fresh physical Confirm. RtxPairingRequestDisable revokes paired Command at
// once and asks the running worker to write the Revoked tombstone; it
// returns false when no worker took the action (start one, then retry).
// Under the worker lock, for the exact attachment. CodeIdentity reports the
// state/code generations of the current CodeVisible view for this guard
// (never code bytes); ServiceDrained is true when no admitted enrollment is
// pending or draining.
bool RtxPairingWorkerCodeIdentity(const RtxPairingWorkerService& service,uint64_t incarnation,
                                  uint64_t serviceGeneration,uint64_t guarded,uint64_t now,
                                  RtxPairingPaintIdentity& identity);
bool RtxPairingWorkerListenerClosed(const RtxPairingWorkerService& service,uint64_t incarnation,
                                     uint64_t serviceGeneration,uint64_t guarded);
bool RtxPairingWorkerServiceDrained(const RtxPairingWorkerService& service,uint64_t incarnation,
                                    uint64_t serviceGeneration);
bool RtxPairingRuntimeRecoveryIdentity(BrookPairingWorkerRecovery& out);
bool RtxPairingConfirmRestore(const BrookPairingWorkerRecovery& shown);
bool RtxPairingRequestDisable();
int64_t sys_brook_rtx_pairing_worker(uint64_t op,uint64_t address,uint64_t bytes,
                                     uint64_t a,uint64_t b,uint64_t c);
#endif

} // namespace brook
