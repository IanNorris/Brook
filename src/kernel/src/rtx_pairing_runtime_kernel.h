#pragma once

#include "../../shared/brook_debug_pairing_ui.h"
#include "rtx_pairing_painter.h"
#include "rtx_pairing_runtime.h"
#include "rtx_pairing_worker_syscall.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)

// Constructed once by the compositor thread with its port; binds the
// checked worker service. Returns the same instance on later calls.
RtxPairingRuntime* RtxPairingRuntimeCreate(RtxPairingCaptureFence& capture, RtxNeutralRefresh& neutral,
                                           const RtxPairingRuntimePort& port);

// Polls the one-shot boot/disable worker outside the frame/geometry locks.
void RtxPairingRuntimeServiceMaintenance();
void RtxPairingRuntimeAbortIfDisabling(RtxPairingRuntime& runtime);
// Settings syscall 0xB43. OPEN queues a consent or disable request; QUERY returns
// public state only. Neither can start a worker or expose a code.
int RtxPairingRuntimeOpen(const BrookDebugPairingUiRequest& request);
BrookDebugPairingUiStatus RtxPairingRuntimeStatus();
// Stage 1 pixels in the WM's current scale and fonts.
bool RtxPairingRuntimePaintConsent(RtxPairingRaster& raster);

// Expected from the worker service owner (WP3), implemented under its
// private service lock in rtx_pairing_worker_syscall.cpp. Weak fail-closed
// defaults live in rtx_pairing_runtime_kernel.cpp until then.
//
// Public metadata of the current code view for the exact attachment and
// guard: state and code generations, never code bytes. False unless the
// worker reported CodeVisible for this guard and it has not expired.
bool RtxPairingWorkerCodeIdentity(const RtxPairingWorkerService& service, uint64_t incarnation,
                                  uint64_t serviceGeneration, uint64_t guarded, uint64_t now,
                                  RtxPairingPaintIdentity& identity);
// No admitted enrollment is pending or draining for this attachment.
bool RtxPairingWorkerServiceDrained(const RtxPairingWorkerService& service, uint64_t incarnation,
                                    uint64_t serviceGeneration);
#endif
} // namespace brook
