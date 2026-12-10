#ifndef BROOK_DEBUG_PAIRING_WORKER_H
#define BROOK_DEBUG_PAIRING_WORKER_H

#include <stdint.h>

enum {
    BROOK_SYS_DEBUG_PAIRING_WORKER = 0xB44,
    BROOK_PAIRING_WORKER_VERSION = 4,
    BROOK_PAIRING_WORKER_ROOT_FD = 3,
    BROOK_PAIRING_WORKER_RTX = 2,
    BROOK_PAIRING_WORKER_INFO = 0,
    BROOK_PAIRING_WORKER_STATUS = 1,
    BROOK_PAIRING_WORKER_POLICY = 2,
    BROOK_PAIRING_WORKER_FENCE = 3,
    BROOK_PAIRING_WORKER_CODE_ACTIVE = 4,
    BROOK_PAIRING_WORKER_ENROLL_BEGIN = 5,
    BROOK_PAIRING_WORKER_ENROLL_END = 6,
    BROOK_PAIRING_WORKER_ENROLL_RELEASE = 7,
    BROOK_PAIRING_WORKER_RECOVERY = 8,
    BROOK_PAIRING_WORKER_REVOKE = 9,
};

// Only the exact kernel-launched pairing process can use this interface.
// Local actions arrive on read-only fd 0. The checked persistent root is
// inherited at BROOK_PAIRING_WORKER_ROOT_FD and may not be reopened by name.
enum BrookPairingWorkerPurpose {
    BROOK_PAIR_PURPOSE_ENROLL, BROOK_PAIR_PURPOSE_BOOT, BROOK_PAIR_PURPOSE_DISABLE,
};

enum BrookPairingWorkerRetention {
    BROOK_PAIR_RETENTION_LEGACY, BROOK_PAIR_RETENTION_SESSION, BROOK_PAIR_RETENTION_PERSISTENT,
};

struct BrookPairingWorkerInfo {
    uint32_t version;
    uint8_t purpose, retention, reserved[2];
    uint8_t boot[16], address[4], bridge_port[2], machine_kind, padding;
    uint64_t prompt_generation, guarded_generation, deadline;
};

struct BrookPairingWorkerGrant {
    uint64_t prompt_generation, guarded_generation, code_generation;
};

struct BrookPairingWorkerEnrollment {
    struct BrookPairingWorkerGrant grant;
    uint8_t persisted, reserved[7];
};

// RESTORE is written by the kernel only after a local Confirm of the exact
// dormant identity; its generation is that identity's record generation.
enum BrookPairingWorkerAction {
    BROOK_PAIR_SHOW, BROOK_PAIR_NEW, BROOK_PAIR_DISMISS, BROOK_PAIR_DISABLE, BROOK_PAIR_REMOVE,
    BROOK_PAIR_RESTORE,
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

// Paired Command publication. ENROLLED follows this boot's durable
// enrollment acknowledgement for the same grant. RESTORED follows a local
// Confirm of the reported dormant identity. state is the encoded 208-byte
// BRKPRST1 record; the kernel recomputes its fingerprints.
enum {
    BROOK_PAIR_POLICY_ENROLLED = 1,
    BROOK_PAIR_POLICY_RESTORED = 2,
    BROOK_PAIR_POLICY_STATE_BYTES = 208,
};

struct BrookPairingWorkerPolicy {
    struct BrookPairingWorkerGrant grant;
    uint64_t recovery_generation;
    uint8_t boot[16];
    uint8_t kind, reserved[7];
    uint8_t state[BROOK_PAIR_POLICY_STATE_BYTES];
};

// Dormant record identity reported by a worker started over an existing
// record. Fingerprints only: SHA-256 of the device public key and of each
// operator key, plus the SHA-256 of the exact record image.
struct BrookPairingWorkerRecovery {
    uint64_t generation;
    uint8_t count, retention, reserved[6];
    uint8_t device[32], operators[2][32], digest[32];
};

#endif
