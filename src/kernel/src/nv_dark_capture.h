#pragma once
// nv_dark_capture.h -- screenshots while the display is deliberately dark
// (DP standby or the older nv-dp-idle blanking). The retained NV scanout slot
// stops updating once a head is held (no flips), so it would return a stale
// image. A desktop capture instead composes the current frame in software
// without lighting the panel or queuing a flip on the held head, and is
// tagged BROOK_DEBUG_FRAME_SOURCE_COMPOSED_DARK so the host knows it is not
// the visible scanout. An explicit-head or pairing-exact capture promises the
// exact pixels on that panel; a dark panel shows none, so it fails.
// Link loss (a paused head) is not "dark": the existing recovery path stays.
//
// Pure: host-tested in src/tests/test_nv_dark_capture.
#include <stdint.h>

namespace brook {

enum class DarkCapture : uint8_t { Visible, Compose, Refuse };

// requestedHeads: the explicit head's bit, else every NV head the desktop
// spans. darkHeads: NvGlassBlankedHeadMask().
inline DarkCapture DarkCaptureDecision(uint32_t requestedHeads, uint32_t darkHeads, bool exactHead,
                                       bool pairingExact) {
    if (!(requestedHeads & darkHeads)) return DarkCapture::Visible;
    if (exactHead || pairingExact) return DarkCapture::Refuse;
    return DarkCapture::Compose;
}

} // namespace brook
