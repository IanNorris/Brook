#pragma once

#include "debug_pairing.h"
#include "rtx_pairing_capture_fence.h"
#include "rtx_pairing_raster.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
struct ChromeStyle;
struct RtxPairingPaintIdentity {
    uint64_t guard=0, state=0, code=0;
};

// Only a checked worker view may reach this kernel-owned staging raster.
// Painting does not authorize sealing, presentation or capture.
bool RtxPairingPaintCheckedView(RtxPairingRaster& raster,const RtxPairingCaptureFence& capture,
                                RtxPairingPaintIdentity identity,const debug_pairing::LocalView& view,
                                const ChromeStyle& style,uint64_t now);
// Live countdown on a sealed, presenting code panel. The same identity and
// view checks as the full paint; writes only the countdown rectangle.
bool RtxPairingPaintCountdown(RtxPairingRaster& raster,const RtxPairingCaptureFence& capture,
                              RtxPairingPaintIdentity identity,const debug_pairing::LocalView& view,
                              const ChromeStyle& style,uint64_t now);
// Stage 1 of the protected panel. Static text only: no worker data, no code.
bool RtxPairingPaintConsent(RtxPairingRaster& raster,const ChromeStyle& style);
#endif
} // namespace brook
