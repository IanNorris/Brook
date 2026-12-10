#ifndef BROOK_DEBUG_PAIRING_UI_H
#define BROOK_DEBUG_PAIRING_UI_H

#include <stdint.h>

enum {
    BROOK_SYS_DEBUG_PAIRING_UI = 0xB43,
    BROOK_DEBUG_PAIRING_UI_VERSION = 1,
    BROOK_DEBUG_PAIRING_OPERATORS = 2
};

enum {
    BROOK_DEBUG_PAIRING_QUERY = 0,
    BROOK_DEBUG_PAIRING_OPEN = 1
};

enum BrookDebugPairingUiState {
    BROOK_DEBUG_PAIRING_UNAVAILABLE = 0,
    BROOK_DEBUG_PAIRING_OFF,
    BROOK_DEBUG_PAIRING_READY,
    BROOK_DEBUG_PAIRING_CODE,
    BROOK_DEBUG_PAIRING_ENROLLING,
    BROOK_DEBUG_PAIRING_PAIRED
};

enum {
    BROOK_DEBUG_PAIRING_PERSISTENT = 1,
    BROOK_DEBUG_PAIRING_DISABLE_PENDING = 2,
    BROOK_DEBUG_PAIRING_DISABLE_FAILED = 4,
    BROOK_DEBUG_PAIRING_CONNECTED = 8,
};

enum BrookDebugPairingUiAction {
    BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR = 1,
    BROOK_DEBUG_PAIRING_DISABLE,
    BROOK_DEBUG_PAIRING_REMOVE
};

// Only public status crosses this ABI. OPEN queues a native confirmation
// request. It cannot enable debugging or expose any pairing code.
struct BrookDebugPairingUiStatus {
    uint32_t version, state, operator_count, flags;
    uint64_t generation;
    char fingerprint[BROOK_DEBUG_PAIRING_OPERATORS][65];
    uint8_t padding[6];
};

struct BrookDebugPairingUiRequest {
    uint32_t version, action, operator_index, reserved;
    uint64_t generation;
};

#endif
