#pragma once

#include "brook_debug_pairing_ui.h"
#include <sys/syscall.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

// Requests the native confirmation sheet. The call carries no credential and
// does not authorize any listener or code. The modal requires a fresh local key
// or click after it renders, independent of the requesting process.
static inline int BrookRequestLocalPairingPrompt(void) {
#ifdef __cplusplus
    struct BrookDebugPairingUiStatus status{};
#else
    struct BrookDebugPairingUiStatus status = {0};
#endif
    if (syscall(BROOK_SYS_DEBUG_PAIRING_UI, BROOK_DEBUG_PAIRING_QUERY,
                &status, sizeof(status), 0, 0, 0) ||
        status.version != BROOK_DEBUG_PAIRING_UI_VERSION) return -1;
    struct BrookDebugPairingUiRequest request = {
        BROOK_DEBUG_PAIRING_UI_VERSION, BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR, 0, 0, status.generation,
    };
    return (int)syscall(BROOK_SYS_DEBUG_PAIRING_UI, BROOK_DEBUG_PAIRING_OPEN,
                        &request, sizeof(request), 0, 0, 0);
}

#ifdef __cplusplus
}
#endif
