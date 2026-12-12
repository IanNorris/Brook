#ifndef BROOK_DELL_UPDATE_PROTOCOL_H
#define BROOK_DELL_UPDATE_PROTOCOL_H

#include <stdint.h>

#define BROOK_DELL_UPDATE_MAGIC "BRDELUP1"
#define BROOK_DELL_UPDATE_ACTIVATE "ACTIVATE"
#define BROOK_DELL_UPDATE_MANIFEST_BYTES 192u
#define BROOK_DELL_UPDATE_KERNEL_MAX (16u * 1024u * 1024u)
#define BROOK_DELL_UPDATE_CAPSULE_MAX (64u * 1024u * 1024u)
#define BROOK_DELL_UPDATE_TRANSFER_MS 300000u

enum {
    BROOK_DELL_UPDATE_REFUSED = 0,
    BROOK_DELL_UPDATE_UPDATED = 1,
    BROOK_DELL_UPDATE_NEEDS_INSPECTION = 2,
};

struct BrookDellUpdateManifest {
    uint64_t kernel_bytes, capsule_bytes;
    uint8_t pair[BROOK_DELL_UPDATE_MANIFEST_BYTES];
};

struct BrookDellUpdateStage {
    struct BrookDellUpdateManifest manifest;
    uint64_t kernel, capsule;
    uint64_t trial_id;
    uint8_t outcome, slot, publisher_status, reserved[5];
};
#endif
