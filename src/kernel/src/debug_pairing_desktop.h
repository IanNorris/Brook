#pragma once

#include <stdint.h>
#include "debug_pairing_sheet.h"
#include "../../shared/brook_debug_pairing_ui.h"

namespace brook {

struct InputEvent;
struct ChromeStyle;
struct ChromeTarget;

struct PairingTrayState {
    bool enabled = false, code = false;
    unsigned operators = 0;
};

PairingTrayState DebugPairingTray();
int DebugPairingOpen(const BrookDebugPairingUiRequest& request);
BrookDebugPairingUiStatus DebugPairingUiStatus();

// Provided by the compositor's capture exclusion for the attached output.
void WmSetPairingCaptureMask(DesktopRect rectangle);

// The compositor is the only reader of private pairing views and the only
// writer of modal state. Public actions can only request a confirmation.
PairingSheetLayout DebugPairingFrame(uint32_t width, uint32_t height, int32_t x, int32_t y,
                                     const DesktopMetrics& metrics, uint64_t now);
bool DebugPairingHandleInput(const InputEvent& event, bool localSeat, int32_t x, int32_t y);
void DebugPairingDesktopLocked();
uint64_t DebugPairingPaintKey();
void DebugPairingPaint(const PairingSheetLayout&, const ChromeStyle&, const ChromeTarget&);

} // namespace brook
