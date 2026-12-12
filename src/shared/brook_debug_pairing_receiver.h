#ifndef BROOK_DEBUG_PAIRING_RECEIVER_H
#define BROOK_DEBUG_PAIRING_RECEIVER_H

#include "update/bridge_v3.h"

enum {
    BROOK_SYS_DEBUG_PAIRING_RECEIVER = 0xB45,
    BROOK_PAIR_RECEIVER_CLAIM = 0,
    BROOK_PAIR_RECEIVER_CHALLENGE = 1,
    BROOK_PAIR_RECEIVER_CURRENT = 2,
    BROOK_PAIR_RECEIVER_PROVE = 3,
    BROOK_PAIR_RECEIVER_DELL_MANIFEST = 4,
    BROOK_PAIR_RECEIVER_DELL_STAGE = 5,
    BROOK_PAIR_RECEIVER_TYPED_DELL = 1,
};

struct BrookPairedReceiverLease {
    uint64_t generation;
    uint8_t protocol;
    uint8_t suite;
    uint8_t flags;
    uint8_t reserved[5];
};

struct BrookPairedReceiverChallenge {
    uint8_t client[BrookBridgeV3ClientBytes];
    uint8_t boot[16], nonce[32], ephemeral[32];
    uint8_t server[BrookBridgeV3DeviceServerBytes];
    uint8_t operator_key[32];
};

#endif
