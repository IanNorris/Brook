#pragma once
#include <stdint.h>
#include "update/bridge_v3.h"
#include "update/stick_set.h"

enum {
    BROOK_SYS_PAIRED_HELPER = 0xB45,
    BROOK_PAIRED_HELPER_PREPARE = 0,
    BROOK_PAIRED_HELPER_AUTHENTICATE,
    BROOK_PAIRED_HELPER_CHECK,
    BROOK_PAIRED_HELPER_DISPATCH,
    BROOK_PAIRED_HELPER_STATUS,
};

enum { BROOK_PAIRED_STICK_TRIAL_PENDING=1, BROOK_PAIRED_STICK_TRIAL_RUNNING=2 };
typedef struct {
    uint32_t set, trial, markers;
    char root[BROOK_STICK_PAYLOAD_ID_BYTES];
    char previous[BROOK_STICK_PAYLOAD_ID_BYTES];
} BrookPairedStickStatus;

typedef struct {
    uint8_t boot[16];
    uint8_t transaction[16];
    uint8_t protocol;
    uint8_t operation;
    uint8_t reserved[6];
} BrookPairedHelperRequest;

// Only the first-record stream secrets cross into the authenticated helper.
typedef struct {
    uint8_t key[32];
    uint8_t nonce_prefix[4];
    uint8_t transcript[32];
} BrookPairedHelperStream;

typedef struct {
    BrookPairedHelperStream incoming;
    BrookPairedHelperStream outgoing;
} BrookPairedHelperStreams;
