#ifndef BROOK_GENERIC_PAIRING_WORKER_H
#define BROOK_GENERIC_PAIRING_WORKER_H

#include <stdint.h>

enum {
    BROOK_SYS_DEBUG_PAIRING_WORKER = 0xB44,
    BROOK_PAIRING_WORKER_VERSION = 1,
    BROOK_PAIRING_WORKER_INFO = 0,
    BROOK_PAIRING_WORKER_STATUS = 1,
    BROOK_PAIRING_WORKER_POLICY = 2,
    BROOK_PAIRING_WORKER_FENCE = 3,
    BROOK_PAIRING_WORKER_LEGACY_MISSING = 4,
};

// Only the exact kernel-launched pairing process can use this interface.
// Local actions arrive on that process's read-only fd 0. No misc device or
// connection is open to untrusted callers.
struct BrookPairingWorkerInfo {
    uint32_t version, flags; // bit 0: existing usable legacy policy
    uint8_t boot[16], address[4], bridge_port[2], reserved[2];
};

enum BrookPairingWorkerAction {
    BROOK_PAIR_SHOW, BROOK_PAIR_NEW, BROOK_PAIR_DISMISS, BROOK_PAIR_DISABLE, BROOK_PAIR_REMOVE,
};

struct BrookPairingWorkerRequest {
    uint8_t action, index, reserved[6];
    uint64_t generation;
};

enum BrookPairingWorkerHealth {
    BROOK_PAIR_HEALTHY, BROOK_PAIR_NO_ADDRESS, BROOK_PAIR_STATE_ERROR,
    BROOK_PAIR_PORT_BUSY, BROOK_PAIR_BRIDGE_ERROR,
};

struct BrookPairingWorkerStatus {
    uint32_t version;
    uint8_t state, operator_count, error, reserved;
    uint64_t generation, code_generation, expires;
    uint8_t operator_fingerprints[2][32];
    // These are read by the native modal only, via the private kernel cache.
    char device_fingerprint[65], address[23], words[97], qr[321];
    uint8_t padding[6];
};

#endif
