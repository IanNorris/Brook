/* Included by rtx_stick_update.h after the file helpers. */
#pragma once
#include <sys/statvfs.h>

static const char* const RTX_JOURNAL_NAMES[] = {"SLOT0.BIN", "SLOT1.BIN"};
static const char* const RTX_PREV2_NAMES[RTX_FILE_COUNT] = {
    "PREV2/BOOTX64.EFI", "PREV2/BROOK.ELF", "PREV2/INITRD.IMG", "PREV2/BROOK.CFG", "PREV2/README.TXT",
    "PREV2/manifest.json", "PREV2/SET.BIN"};

typedef struct {
    uint8_t journal[BROOK_STICK_SLOTS_BYTES];
    uint8_t sets[BROOK_STICK_SLOTS_COUNT][BROOK_STICK_SET_BYTES];
    int active; /* -1 legacy, 0 or 1 active journal copy */
} RtxSlots;

static inline const char* RtxSlotName(unsigned slot) {
    return slot == BROOK_STICK_ROOT ? "root" : slot == BROOK_STICK_PREV ? "PREV" :
        slot == BROOK_STICK_PREV2 ? "PREV2" : "legacy";
}
static inline const char* const* RtxSlotFiles(unsigned slot) {
    return slot == BROOK_STICK_ROOT ? RTX_NAMES : slot == BROOK_STICK_PREV ? RTX_PREV_NAMES : RTX_PREV2_NAMES;
}
static inline void RtxRemember(uint8_t* journal, unsigned slot, const uint8_t* set) {
    const unsigned rank = BrookStickSlotRank(journal, slot);
    for (unsigned i = rank ? rank - 1 : BROOK_STICK_SLOTS_COUNT - 1; i; --i)
        journal[16 + i] = journal[15 + i];
    journal[16] = (uint8_t)slot;
    BrookUpdateHash(set, BROOK_STICK_SET_BYTES, BrookStickSlotDigest(journal, slot));
}
static inline void RtxMoveSlot(uint8_t* journal, unsigned from, unsigned to) {
    const unsigned rank = BrookStickSlotRank(journal, from);
    journal[15 + rank] = (uint8_t)to;
    memcpy(BrookStickSlotDigest(journal, to), BrookStickSlotExpected(journal, from), 32);
    memset(BrookStickSlotDigest(journal, from), 0, 32);
    if (journal[19] == from) journal[19] = (uint8_t)to;
}
static inline void RtxForget(uint8_t* journal, unsigned slot) {
    const unsigned rank = BrookStickSlotRank(journal, slot);
    if (!rank) return;
    for (unsigned i = rank - 1; i < BROOK_STICK_SLOTS_COUNT - 1; ++i)
        journal[16 + i] = journal[17 + i];
    journal[18] = 0;
    memset(BrookStickSlotDigest(journal, slot), 0, 32);
}
static inline int RtxExists(const char* root, const char* name) {
    char path[256]; struct stat st;
    RtxPath(path, sizeof(path), root, name, NULL);
    if (!lstat(path, &st)) return 1;
    return errno == ENOENT ? 0 : -1;
}
static inline int RtxReadSlots(const char* root, RtxSlots* slots) {
    char path[256];
    memset(slots, 0, sizeof(*slots));
    uint8_t records[2][BROOK_STICK_SLOTS_BYTES] = {{0}};
    int present = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const int exists = RtxExists(root, RTX_JOURNAL_NAMES[i]);
        if (exists < 0) return -1;
        present |= exists;
        if (!exists) continue;
        uint64_t bytes = 0;
        RtxPath(path, sizeof(path), root, RTX_JOURNAL_NAMES[i], NULL);
        uint8_t* data = RtxReadFile(path, BROOK_STICK_SLOTS_BYTES, &bytes);
        if (data && bytes == sizeof(records[i])) memcpy(records[i], data, sizeof(records[i]));
        free(data);
    }
    slots->active = BrookStickSlotsNewest(records[0], records[1]);
    if (present && slots->active < 0) return -1;
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot) {
        uint64_t bytes = 0;
        RtxPath(path, sizeof(path), root, RtxSlotFiles(slot)[RTX_SET], NULL);
        uint8_t* data = RtxReadFile(path, BROOK_STICK_SET_BYTES, &bytes);
        if (data && bytes == BROOK_STICK_SET_BYTES && BrookStickSetValid(data))
            memcpy(slots->sets[slot - 1], data, BROOK_STICK_SET_BYTES);
        free(data);
    }
    if (slots->active >= 0) {
        memcpy(slots->journal, records[slots->active], sizeof(slots->journal));
        return 0;
    }
    const int pending = RtxExists(root, "TRIAL.BIN"), run = RtxExists(root, "TRIAL.RUN");
    if (pending < 0 || run < 0) return -1;
    // Legacy media had only PREV. A stray PREV2 has no confirmation record.
    if (BrookStickSetValid(slots->sets[1])) RtxRemember(slots->journal, BROOK_STICK_PREV, slots->sets[1]);
    if (BrookStickSetValid(slots->sets[0])) {
        if (!pending && !run) RtxRemember(slots->journal, BROOK_STICK_ROOT, slots->sets[0]);
        else {
            // Pinning an old fallback may be the first BF operation, while
            // the root installed by the old updater is still on trial.
            uint64_t bytes = 0;
            RtxPath(path, sizeof(path), root, run ? "TRIAL.RUN" : "TRIAL.BIN", NULL);
            uint8_t* marker = RtxReadFile(path, BROOK_STICK_PAYLOAD_ID_BYTES, &bytes);
            if (BrookStickTrialMatches(marker, bytes, slots->sets[0]))
                BrookUpdateHash(slots->sets[0], BROOK_STICK_SET_BYTES, slots->journal + 120);
            free(marker);
        }
    }
    return 0;
}
static inline int RtxConfirmed(const RtxSlots* slots, unsigned slot) {
    return BrookStickSlotBound(BrookStickSlotExpected(slots->journal, slot), slots->sets[slot - 1]);
}
static inline int RtxCommitSlots(const char* root, RtxSlots* slots) {
    char temp[256], path[256];
    const uint64_t seq = BrookUpdateGet64(slots->journal + 8);
    if (seq == UINT64_MAX) return -1;
    memcpy(slots->journal, "BRKSLT01", 8);
    BrookUpdatePut64(slots->journal + 8, seq + 1);
    BrookUpdatePut32(slots->journal + 152, BrookUpdateCrc(slots->journal, 152));
    if (!BrookStickSlotsValid(slots->journal)) return -1;
    const int index = slots->active == 0 ? 1 : 0;
    RtxPath(temp, sizeof(temp), root, RTX_JOURNAL_NAMES[index], ".new");
    RtxPath(path, sizeof(path), root, RTX_JOURNAL_NAMES[index], NULL);
    if (RtxWriteFile(temp, slots->journal, sizeof(slots->journal)) || RtxFailAt("journal") ||
        RtxReplace(temp, path)) {
        unlink(temp);
        return -1;
    }
    // Open the new record independently. The previous committed copy was
    // untouched, so an interruption can only expose an older decision.
    sync();
    uint8_t digest[32];
    BrookUpdateHash(slots->journal, sizeof(slots->journal), digest);
    if (RtxFileMatches(path, sizeof(slots->journal), digest) != 1) return -1;
    slots->active = index;
    return 0;
}
static inline int RtxSupportsSlots(const uint8_t* efi, uint64_t length) {
    const char capability[] = BROOK_STICK_SLOTS_CAPABILITY;
    for (uint64_t i = 0; i + 2 * sizeof(capability) <= length; i += 2) {
        if (efi[i] != (uint8_t)capability[0]) continue;
        unsigned j = 0;
        for (; j < sizeof(capability); ++j)
            if (efi[i + 2 * j] != (uint8_t)capability[j] || efi[i + 2 * j + 1]) break;
        if (j == sizeof(capability)) return 1;
    }
    return 0;
}
static inline int RtxVerifySlot(const char* root, unsigned slot, const uint8_t* record) {
    const char* const* files = RtxSlotFiles(slot);
    char path[256];
    if (!BrookStickSetValid(record)) return 0;
    RtxPath(path, sizeof(path), root, files[RTX_KERNEL], NULL);
    if (RtxRawPayload(path) != 1 ||
        RtxFileMatches(path, BrookStickSetKernelBytes(record), BrookStickSetKernelSha(record)) != 1) return 0;
    RtxPath(path, sizeof(path), root, files[RTX_INITRD], NULL);
    return RtxRawPayload(path) == 1 &&
        RtxFileMatches(path, BrookStickSetInitrdBytes(record), BrookStickSetInitrdSha(record)) == 1;
}
static inline int RtxSlotFree(const char* root, uint64_t* bytes, uint64_t* cluster) {
    struct statvfs space;
    if (statvfs(root, &space) || !space.f_frsize || space.f_bavail > UINT64_MAX / space.f_frsize)
        return -1;
    *cluster = space.f_frsize;
    *bytes = space.f_bavail * *cluster;
    return 0;
}
static inline int RtxRoomForTrial(const char* root, const RtxManifest* m, unsigned archive) {
    uint64_t freeBytes = 0, cluster = 0;
    if (RtxSlotFree(root, &freeBytes, &cluster) || cluster > (1u << 20)) return 0;
    uint64_t required = 8 * cluster; /* records, markers and directory growth */
    char path[256];
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        required += ((m->bytes[i] + cluster - 1) / cluster) * cluster;
        if (archive) {
            struct stat st;
            RtxPath(path, sizeof(path), root, RTX_NAMES[i], NULL);
            if (lstat(path, &st)) {
                if (errno == ENOENT && (i == RTX_README || i == RTX_MANIFEST_JSON)) continue;
                return 0;
            }
            if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > RTX_TOTAL_MAX) return 0;
            required += (((uint64_t)st.st_size + cluster - 1) / cluster) * cluster;
        }
    }
    return freeBytes >= required && !RtxFailAt("space");
}
static inline int RtxArchiveRoot(const char* root, unsigned archive) {
    char path[256], temp[256], original[256];
    RtxPath(path, sizeof(path), root, RtxSlotName(archive), NULL);
    if (mkdir(path, 0755) && errno != EEXIST) return -1;
    const char* const* files = RtxSlotFiles(archive);
    RtxPath(path, sizeof(path), root, files[RTX_SET], NULL);
    if (unlink(path) && errno != ENOENT) return -1;
    // RTX_SET is last. A torn archive cannot pass verification, and the
    // older journal will reject an overwritten slot with a different digest.
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        uint64_t length = 0;
        RtxPath(original, sizeof(original), root, RTX_NAMES[i], NULL);
        uint8_t* data = RtxReadFile(original, RTX_TOTAL_MAX, &length);
        if (!data) {
            if (errno == ENOENT && (i == RTX_README || i == RTX_MANIFEST_JSON)) {
                RtxPath(path, sizeof(path), root, files[i], NULL);
                if (!unlink(path) || errno == ENOENT) continue;
            }
            return -1;
        }
        uint8_t digest[32];
        BrookUpdateHash(data, (BrookUpdateSize)length, digest);
        RtxPath(temp, sizeof(temp), root, files[i], ".new");
        RtxPath(path, sizeof(path), root, files[i], NULL);
        const int written = RtxWriteFile(temp, data, length);
        free(data);
        if (written || RtxFileMatches(temp, length, digest) != 1 || RtxFailAt("prev") ||
            RtxReplace(temp, path)) {
            unlink(temp);
            return -1;
        }
    }
    return 0;
}

/* Work out retention without touching disk. Preserve the booted pair if
 * confirmed, the newest confirmed set and the pin. Refuse if those are three
 * distinct sets. Prefer a second confirmed set when there is space. */
static inline int RtxPlanTrial(const char* root, RtxSlots* slots, unsigned running,
                              unsigned* archive, const uint8_t pending[32]) {
    uint8_t* j = slots->journal;
    const unsigned pin = j[19];
    if (!BrookStickSlotValid(running)) return -1;
    const int runningTrial = running == BROOK_STICK_ROOT &&
        BrookStickSlotBound(j + 120, slots->sets[0]);
    if (!runningTrial && !RtxConfirmed(slots, running)) return -1;
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot) {
        if (!BrookStickSlotRank(j, slot)) continue;
        if (RtxConfirmed(slots, slot) && RtxVerifySlot(root, slot, slots->sets[slot - 1])) continue;
        if (slot == running || slot == pin) return -1;
        RtxForget(j, slot);
    }
    if (!j[16]) return -1;
    unsigned keep = 1u << j[16];
    if (!runningTrial) keep |= 1u << running;
    if (pin) keep |= 1u << pin;
    const unsigned mandatory = keep & (keep - 1);
    if (mandatory & (mandatory - 1)) return -1;
    if (!mandatory && j[17]) keep |= 1u << j[17];
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot)
        if (!(keep & (1u << slot))) RtxForget(j, slot);
    *archive = 0;
    if (keep & (1u << BROOK_STICK_ROOT)) {
        *archive = keep & (1u << BROOK_STICK_PREV) ? BROOK_STICK_PREV2 : BROOK_STICK_PREV;
        RtxMoveSlot(j, BROOK_STICK_ROOT, *archive);
    }
    memcpy(j + 120, pending, 32);
    return 0;
}
