#pragma once
#include "boot_catalog.h"

#define BROOK_BOOT_APPROVAL_FILE "BOOTAPRV.BIN"
#define BROOK_BOOT_APPROVAL_BYTES 128u
#define BROOK_BOOT_APPROVAL_LIMIT (16u * 1024u * 1024u)

static inline void BrookBootApprovalEncode(uint8_t* record, const BrookBootCatalogEntry* entry,
                                           uint64_t date, uint32_t platform) {
    const uint8_t magic[8] = {'B','R','K','A','P','R','0','1'};
    BrookBootCatalogCopy(record, magic, sizeof(magic));
    BrookUpdatePut64(record + 8, entry->id);
    BrookUpdatePut64(record + 16, date);
    BrookUpdatePut64(record + 24, platform);
    BrookBootCatalogCopy(record + 32, entry->kernelSha, 32);
    BrookBootCatalogCopy(record + 64, entry->initrdSha, 32);
    BrookUpdateHash(record, 96, record + 96);
}

static inline uint64_t BrookBootApprovalDate(const uint8_t* record, const BrookBootCatalogEntry* entry,
                                             uint32_t platform) {
    const uint8_t magic[8] = {'B','R','K','A','P','R','0','1'};
    if (!entry->verifiedOrder || BrookUpdateGet64(record + 8) != entry->id ||
        BrookUpdateGet64(record + 24) != platform || !BrookUpdateEqual(record, magic, sizeof(magic)) ||
        !BrookUpdateEqual(record + 32, entry->kernelSha, 32) ||
        !BrookUpdateEqual(record + 64, entry->initrdSha, 32)) return 0;
    uint8_t hash[32];
    BrookUpdateHash(record, 96, hash);
    return BrookUpdateEqual(record + 96, hash, sizeof(hash)) ? BrookUpdateGet64(record + 16) : 0;
}

static inline uint64_t BrookBootApprovedDate(const uint8_t* log, BrookUpdateSize bytes,
                                             const BrookBootCatalogEntry* entry, uint32_t platform) {
    for (BrookUpdateSize i = log ? bytes / BROOK_BOOT_APPROVAL_BYTES : 0; i; --i) {
        const uint64_t date = BrookBootApprovalDate(log + (i - 1) * BROOK_BOOT_APPROVAL_BYTES, entry, platform);
        if (date) return date;
    }
    return 0;
}

// The journal append order defines "newest" even if the wall clock moved.
static inline int BrookBootApprovedFallback(const BrookBootCatalogView* view, const uint8_t* log,
                                            BrookUpdateSize* remaining, BrookBootCatalogEntry* entry) {
    if (!log) return 0;
    while (*remaining) {
        const uint8_t* record = log + --*remaining * BROOK_BOOT_APPROVAL_BYTES;
        if (BrookBootCatalogFind(view, BrookUpdateGet64(record + 8), entry) &&
            BrookBootApprovalDate(record, entry, view->platform)) return 1;
    }
    return 0;
}
