#pragma once
#include <stdint.h>

/* Settings API, independent of the Clearwater shell render wire. */
#define BROOK_SYS_FEATURE_CONTROL 0xB32
#define BROOK_FEATURE_HIGHRES_NAME "highres-deadline"
enum { BROOK_FEATURE_CONTROL_VERSION = 1, BROOK_FEATURE_NAME = 48, BROOK_FEATURE_VALUE = 257 };
enum {
    BROOK_FEATURE_STATUS, BROOK_FEATURE_ROW, BROOK_FEATURE_HISTORY,
    BROOK_FEATURE_REQUEST, BROOK_FEATURE_RESULT, BROOK_FEATURE_CANCEL,
    BROOK_FEATURE_GLASS_KEEP_REQUEST, BROOK_FEATURE_GLASS_KEEP_STATUS,
    BROOK_FEATURE_GLASS_KEEP_RESULT, BROOK_FEATURE_GLASS_KEEP_LOOKUP,
    BROOK_FEATURE_GLASS_KEEP_RECONCILE,
    BROOK_FEATURE_HIGHRES_STATUS = 16, BROOK_FEATURE_HIGHRES_REQUEST,
    BROOK_FEATURE_HIGHRES_RESULT,
    /* Name addressing (12 Dec). Row indices are this kernel's registry
     * positions and differ between builds; names do not. LOOKUP takes index 0
     * and a BrookFeatureName and returns the row index (-ENOENT when this
     * kernel has no such flag). REQUEST_NAMED takes index 0 (ordinary) or 1
     * (Glass keep) and a BrookFeatureNamedEdit; it returns the confirmation
     * token like REQUEST. A kernel without these returns -EINVAL. */
    BROOK_FEATURE_LOOKUP = 19, BROOK_FEATURE_REQUEST_NAMED,
};
enum { BROOK_FEATURE_BOOT, BROOK_FEATURE_RUNTIME };
enum { BROOK_FEATURE_REBOOT, BROOK_FEATURE_LIVE, BROOK_FEATURE_RESTART, BROOK_FEATURE_UNAVAILABLE };
enum { BROOK_FEATURE_SWITCH, BROOK_FEATURE_CHOICE, BROOK_FEATURE_UNSIGNED, BROOK_FEATURE_PROGRAMS };
enum { BROOK_FEATURE_EMPTY, BROOK_FEATURE_PENDING, BROOK_FEATURE_BOOTING, BROOK_FEATURE_KEPT, BROOK_FEATURE_REVERTED };
enum {
    BROOK_FEATURE_SUPPORTED = 1 << 0, BROOK_FEATURE_EDITABLE = 1 << 1,
    BROOK_FEATURE_REQUESTED = 1 << 2, BROOK_FEATURE_APPLIED = 1 << 3,
    BROOK_FEATURE_ADMITTED = 1 << 4, BROOK_FEATURE_CHANGED = 1 << 5,
    BROOK_FEATURE_IMAGE_DEFAULT = 1 << 6,
    BROOK_FEATURE_GLASS_KEEP_CAPABLE = 1 << 7,
};

typedef struct {
    uint64_t revision, selected, known_good, proposal, requested_at;
    uint32_t count, phase, safe, has_history, runtime_commit;
    char actor[32];
} BrookFeatureStatus;

typedef struct {
    uint64_t revision;
    uint32_t index, kind, storage, application, limit, flags;
    char name[BROOK_FEATURE_NAME], description[128], choices[64], process[32];
    char registry_default[BROOK_FEATURE_VALUE], rtx_default[BROOK_FEATURE_VALUE], image_default[BROOK_FEATURE_VALUE];
    char requested[BROOK_FEATURE_VALUE], applied[BROOK_FEATURE_VALUE];
} BrookFeatureRow;

typedef struct {
    uint64_t revision;
    uint32_t index, reset;
    char value[BROOK_FEATURE_VALUE];
} BrookFeatureEdit;

typedef struct {
    char name[BROOK_FEATURE_NAME];
} BrookFeatureName;

typedef struct {
    uint64_t revision;
    uint32_t reset, reserved;
    char name[BROOK_FEATURE_NAME];
    char value[BROOK_FEATURE_VALUE];
} BrookFeatureNamedEdit;

enum {
    BROOK_GLASS_KEEP_IDLE, BROOK_GLASS_KEEP_PENDING, BROOK_GLASS_KEEP_KEPT,
    BROOK_GLASS_KEEP_REVERTING, BROOK_GLASS_KEEP_RESTORED, BROOK_GLASS_KEEP_UNPUBLISHED,
    BROOK_GLASS_KEEP_UNKNOWN, BROOK_GLASS_KEEP_CONFLICT,
};
typedef struct {
    uint64_t generation, renderer_revision, previous_journal, proposed_journal;
    uint32_t index, phase, enabled, applied_known;
} BrookGlassFeatureReceipt;

/* RESULT takes the owner's confirmation token. On success it returns only
 * the admitted ID, not a promise that the worker kept the desired value.
 * LOOKUP takes an ID (0 discovers the latest admitted receipt).
 * RECONCILE requires the exact nonzero ID of an unknown receipt. */
typedef struct { uint64_t id; } BrookGlassFeatureAdmission;
typedef struct {
    uint64_t id;
    BrookGlassFeatureReceipt receipt;
} BrookGlassFeatureTransaction;
/* The live timer generation is independent of the persistent feature journal.
 * STATUS takes the registry index. REQUEST takes index 0 and a revision/epoch
 * compare-and-set. RESULT takes the visible confirmation token and returns
 * the exact admitted epoch, which may precede local LAPIC acknowledgements. */
typedef struct {
    uint64_t epoch;
    uint32_t requested, participants, periodic, one_shot, pending, clock_fallback;
    uint32_t can_enable, can_disable;
} BrookFeatureHighresStatus;

typedef struct {
    uint64_t expected_epoch;
    BrookFeatureEdit edit;
} BrookFeatureHighresRequest;

typedef struct {
    uint64_t epoch;
} BrookFeatureHighresAdmission;

typedef struct {
    uint64_t index, count;
    char text[4096];
} BrookFeatureHistory;
