#pragma once
/* Growable boot catalog. All integers are little-endian. Sorted row IDs
 * make lookup logarithmic and reject duplicate references to one directory.
 * The SHA-256 trailer covers both the active pointer and every full row.
 * Payload admission retains the platform's authenticated update protocol.
 */
#include "stick_set.h"

#define BROOK_BOOT_CATALOG_RTX 1u
#define BROOK_BOOT_CATALOG_DELL 2u
#define BROOK_BOOT_CATALOG_HEADER_BYTES 64u
#define BROOK_BOOT_CATALOG_ENTRY_BYTES 256u
#define BROOK_BOOT_CATALOG_DIGEST_BYTES 32u
#define BROOK_BOOT_CATALOG_PATH_BYTES 80u
#define BROOK_BOOT_CATALOG_PINNED 1u
#define BROOK_BOOT_CATALOG_TICKET_BYTES 16u
#define BROOK_BOOT_CATALOG_FIRST_FILE "BOOT0.TBL"
#define BROOK_BOOT_CATALOG_SECOND_FILE "BOOT1.TBL"
#define BROOK_BOOT_CATALOG_ENABLED_FILE "BOOTCAT.OK"
#define BROOK_BOOT_CATALOG_KEEP_FILE "BOOTKEEP.BIN"

typedef struct {
    const uint8_t* bytes;
    BrookUpdateSize size;
    uint64_t generation, count, active, trial;
    uint32_t platform;
} BrookBootCatalogView;

typedef struct {
    uint64_t id, verifiedDate, verifiedOrder, buildTime;
    uint64_t kernelBytes, initrdBytes, flags;
    uint8_t kernelSha[32], initrdSha[32];
    char name[48], tag[32], commit[48];
} BrookBootCatalogEntry;

static inline void BrookBootCatalogCopy(uint8_t* to, const uint8_t* from, BrookUpdateSize size) {
    for (BrookUpdateSize i = 0; i < size; ++i) to[i] = from[i];
}
static inline void BrookBootCatalogZero(uint8_t* out, BrookUpdateSize size) {
    for (BrookUpdateSize i = 0; i < size; ++i) out[i] = 0;
}
static inline int BrookBootCatalogIsZero(const uint8_t* data, BrookUpdateSize size) {
    uint8_t any = 0;
    for (BrookUpdateSize i = 0; i < size; ++i) any |= data[i];
    return !any;
}

static inline BrookUpdateSize BrookBootCatalogByteSize(uint64_t count) {
    const BrookUpdateSize overhead = BROOK_BOOT_CATALOG_HEADER_BYTES + BROOK_BOOT_CATALOG_DIGEST_BYTES;
    const BrookUpdateSize whole = ~(BrookUpdateSize)0;
    if (count > (whole - overhead) / BROOK_BOOT_CATALOG_ENTRY_BYTES) return 0;
    return overhead + (BrookUpdateSize)count * BROOK_BOOT_CATALOG_ENTRY_BYTES;
}

/* Restrict metadata to printable single-line ASCII safe in JSON strings.
 * Names are display data and are never used for on-disk path construction.
 */
static inline int BrookBootCatalogText(const uint8_t* text, unsigned bytes, int allowEmpty) {
    unsigned i = 0;
    for (; i < bytes && text[i]; ++i)
        if (text[i] < 0x20 || text[i] > 0x7e || text[i] == '"' || text[i] == '\\') return 0;
    return i < bytes && (i || allowEmpty) && BrookBootCatalogIsZero(text + i, bytes - i);
}

static inline int BrookBootCatalogEntryValid(const uint8_t* row, uint64_t generation,
                                              uint32_t platform) {
    const uint64_t verified = BrookUpdateGet64(row + 16);
    const uint64_t kb = BrookUpdateGet64(row + 32), ib = BrookUpdateGet64(row + 40);
    const int rtx = platform == BROOK_BOOT_CATALOG_RTX;
    return BrookUpdateGet64(row) && verified <= generation &&
           (verified || !BrookUpdateGet64(row + 8)) &&
           kb >= 64 && kb <= (rtx ? BROOK_STICK_SET_KERNEL_MAX : BROOK_UPDATE_KERNEL_MAX) &&
           ib >= 512 && ib <= (rtx ? BROOK_STICK_SET_INITRD_MAX : BROOK_UPDATE_INITRD_MAX) &&
           (BrookUpdateGet64(row + 48) & ~(uint64_t)BROOK_BOOT_CATALOG_PINNED) == 0 &&
           !BrookBootCatalogIsZero(row + 56, 32) && !BrookBootCatalogIsZero(row + 88, 32) &&
           BrookBootCatalogText(row + 120, 48, 0) && BrookBootCatalogText(row + 168, 32, 1) &&
           BrookBootCatalogText(row + 200, 48, 1) && !BrookUpdateGet64(row + 248);
}

static inline const uint8_t* BrookBootCatalogRow(const BrookBootCatalogView* view, uint64_t index) {
    if (!view->bytes || index >= view->count) return 0;
    return view->bytes + BROOK_BOOT_CATALOG_HEADER_BYTES +
           (BrookUpdateSize)index * BROOK_BOOT_CATALOG_ENTRY_BYTES;
}

static inline void BrookBootCatalogDecodeEntry(const uint8_t* row, BrookBootCatalogEntry* entry) {
    entry->id = BrookUpdateGet64(row);
    entry->verifiedDate = BrookUpdateGet64(row + 8);
    entry->verifiedOrder = BrookUpdateGet64(row + 16);
    entry->buildTime = BrookUpdateGet64(row + 24);
    entry->kernelBytes = BrookUpdateGet64(row + 32);
    entry->initrdBytes = BrookUpdateGet64(row + 40);
    entry->flags = BrookUpdateGet64(row + 48);
    BrookBootCatalogCopy(entry->kernelSha, row + 56, sizeof(entry->kernelSha));
    BrookBootCatalogCopy(entry->initrdSha, row + 88, sizeof(entry->initrdSha));
    BrookBootCatalogCopy((uint8_t*)entry->name, row + 120, sizeof(entry->name));
    BrookBootCatalogCopy((uint8_t*)entry->tag, row + 168, sizeof(entry->tag));
    BrookBootCatalogCopy((uint8_t*)entry->commit, row + 200, sizeof(entry->commit));
}
static inline void BrookBootCatalogEncodeEntry(uint8_t* row, const BrookBootCatalogEntry* entry) {
    BrookUpdatePut64(row, entry->id);
    BrookUpdatePut64(row + 8, entry->verifiedDate);
    BrookUpdatePut64(row + 16, entry->verifiedOrder);
    BrookUpdatePut64(row + 24, entry->buildTime);
    BrookUpdatePut64(row + 32, entry->kernelBytes);
    BrookUpdatePut64(row + 40, entry->initrdBytes);
    BrookUpdatePut64(row + 48, entry->flags);
    BrookBootCatalogCopy(row + 56, entry->kernelSha, sizeof(entry->kernelSha));
    BrookBootCatalogCopy(row + 88, entry->initrdSha, sizeof(entry->initrdSha));
    BrookBootCatalogCopy(row + 120, (const uint8_t*)entry->name, sizeof(entry->name));
    BrookBootCatalogCopy(row + 168, (const uint8_t*)entry->tag, sizeof(entry->tag));
    BrookBootCatalogCopy(row + 200, (const uint8_t*)entry->commit, sizeof(entry->commit));
    BrookUpdatePut64(row + 248, 0);
}

static inline int BrookBootCatalogAt(const BrookBootCatalogView* view, uint64_t index,
                                     BrookBootCatalogEntry* entry) {
    const uint8_t* row = BrookBootCatalogRow(view, index);
    if (!row) return 0;
    BrookBootCatalogDecodeEntry(row, entry);
    return 1;
}
/* The desktop exposes a bounded list ordered by most recent install.
 * Multiple records of the same pair appear once, under their newest ID. */
static inline unsigned BrookBootCatalogRecentUnique(const BrookBootCatalogView* view,
                                                     BrookBootCatalogEntry* entries,
                                                     unsigned capacity) {
    unsigned count = 0;
    for (uint64_t at = view->count; at && count < capacity; --at) {
        BrookBootCatalogEntry candidate;
        if (!BrookBootCatalogAt(view, at - 1, &candidate)) break;
        int duplicate = 0;
        for (unsigned i = 0; i < count && !duplicate; ++i) {
            duplicate = entries[i].kernelBytes == candidate.kernelBytes &&
                entries[i].initrdBytes == candidate.initrdBytes &&
                BrookUpdateEqual(entries[i].kernelSha, candidate.kernelSha, sizeof(candidate.kernelSha)) &&
                BrookUpdateEqual(entries[i].initrdSha, candidate.initrdSha, sizeof(candidate.initrdSha));
        }
        if (!duplicate) entries[count++] = candidate;
    }
    return count;
}

static inline int BrookBootCatalogFind(const BrookBootCatalogView* view, uint64_t id,
                                       BrookBootCatalogEntry* entry) {
    if (!view->bytes || !id) return 0;
    uint64_t lo = 0, hi = view->count;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        const uint8_t* row = BrookBootCatalogRow(view, mid);
        const uint64_t rowId = BrookUpdateGet64(row);
        if (rowId == id) {
            if (entry) BrookBootCatalogDecodeEntry(row, entry);
            return 1;
        }
        if (rowId < id) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static inline void BrookBootCatalogEncodeHeader(uint8_t* bytes, uint64_t generation, uint64_t count,
                                                uint64_t active, uint64_t trial, uint32_t platform) {
    const uint8_t magic[] = {'B','R','K','C','A','T','0','1'};
    BrookBootCatalogZero(bytes, BROOK_BOOT_CATALOG_HEADER_BYTES);
    BrookBootCatalogCopy(bytes, magic, sizeof(magic));
    BrookUpdatePut64(bytes + 8, generation);
    BrookUpdatePut64(bytes + 16, count);
    BrookUpdatePut64(bytes + 24, active);
    BrookUpdatePut64(bytes + 32, trial);
    BrookUpdatePut32(bytes + 40, platform);
}
static inline void BrookBootCatalogSeal(uint8_t* bytes, BrookUpdateSize size) {
    const BrookUpdateSize body = size - BROOK_BOOT_CATALOG_DIGEST_BYTES;
    BrookUpdateHash(bytes, body, bytes + body);
}

static inline int BrookBootCatalogParse(const uint8_t* bytes, BrookUpdateSize size, uint32_t platform,
                                         BrookBootCatalogView* view) {
    const uint8_t magic[] = {'B','R','K','C','A','T','0','1'};
    view->bytes = 0;
    view->size = 0;
    view->generation = view->count = view->active = view->trial = 0;
    view->platform = 0;
    if (!bytes || size < BrookBootCatalogByteSize(1) ||
        (platform != BROOK_BOOT_CATALOG_RTX && platform != BROOK_BOOT_CATALOG_DELL) ||
        !BrookUpdateEqual(bytes, magic, sizeof(magic)) || BrookUpdateGet32(bytes + 40) != platform ||
        !BrookBootCatalogIsZero(bytes + 44, 20)) return 0;
    const uint64_t generation = BrookUpdateGet64(bytes + 8), count = BrookUpdateGet64(bytes + 16);
    const uint64_t active = BrookUpdateGet64(bytes + 24), trial = BrookUpdateGet64(bytes + 32);
    if (!generation || !count || !active || trial > generation || BrookBootCatalogByteSize(count) != size)
        return 0;
    const BrookUpdateSize body = size - BROOK_BOOT_CATALOG_DIGEST_BYTES;
    uint8_t digest[BROOK_BOOT_CATALOG_DIGEST_BYTES];
    BrookUpdateHash(bytes, body, digest);
    if (!BrookUpdateEqual(digest, bytes + body, sizeof(digest))) return 0;

    uint64_t previous = 0;
    int foundActive = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t* row = bytes + BROOK_BOOT_CATALOG_HEADER_BYTES +
                             (BrookUpdateSize)i * BROOK_BOOT_CATALOG_ENTRY_BYTES;
        const uint64_t id = BrookUpdateGet64(row);
        if (id <= previous || !BrookBootCatalogEntryValid(row, generation, platform)) return 0;
        if (id == active) {
            if ((trial != 0) == (BrookUpdateGet64(row + 16) != 0)) return 0;
            foundActive = 1;
        }
        previous = id;
    }
    if (!foundActive) return 0;
    view->bytes = bytes;
    view->size = size;
    view->generation = generation;
    view->count = count;
    view->active = active;
    view->trial = trial;
    view->platform = platform;
    return 1;
}

/* -1 means neither copy is valid, -2 means conflicting equal generations. */
static inline int BrookBootCatalogChoose(const BrookBootCatalogView* a, const BrookBootCatalogView* b) {
    if (!a->bytes || !b->bytes) return a->bytes ? 0 : b->bytes ? 1 : -1;
    if (a->generation != b->generation) return a->generation > b->generation ? 0 : 1;
    return a->size == b->size && BrookUpdateEqual(a->bytes, b->bytes, a->size) ? 0 : -2;
}

/* Confirmations follow commit sequence even if the RTC was adjusted. The
 * zero boundary selects the newest; pass back the last pair to continue.
 */
static inline int BrookBootCatalogFallback(const BrookBootCatalogView* view, uint64_t beforeOrder,
                                            uint64_t beforeId, BrookBootCatalogEntry* entry) {
    uint64_t bestOrder = 0, bestId = 0;
    const uint8_t* best = 0;
    for (uint64_t i = 0; i < view->count; ++i) {
        const uint8_t* row = BrookBootCatalogRow(view, i);
        const uint64_t id = BrookUpdateGet64(row), order = BrookUpdateGet64(row + 16);
        if (!order || (beforeOrder && (order > beforeOrder || (order == beforeOrder && id >= beforeId))))
            continue;
        if (order > bestOrder || (order == bestOrder && id > bestId)) {
            best = row;
            bestOrder = order;
            bestId = id;
        }
    }
    if (!best) return 0;
    BrookBootCatalogDecodeEntry(best, entry);
    return 1;
}

static inline void BrookBootCatalogHex16(char* out, uint64_t id) {
    const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) out[i] = hex[(id >> ((15 - i) * 4)) & 15];
}
static inline int BrookBootCatalogPath(char path[BROOK_BOOT_CATALOG_PATH_BYTES], uint64_t id,
                                        const char* leaf) {
    path[0] = 0;
    if (!id || !leaf || !*leaf || *leaf == '.') return 0;
    unsigned len = 0;
    for (; leaf[len]; ++len) {
        const char c = leaf[len];
        if (len >= BROOK_BOOT_CATALOG_PATH_BYTES - 23 ||
            !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return 0;
    }
    const char prefix[] = "SETS/";
    BrookBootCatalogCopy((uint8_t*)path, (const uint8_t*)prefix, 5);
    BrookBootCatalogHex16(path + 5, id);
    path[21] = '/';
    BrookBootCatalogCopy((uint8_t*)path + 22, (const uint8_t*)leaf, len + 1);
    return 1;
}
static inline int BrookBootCatalogTicket(char path[BROOK_BOOT_CATALOG_PATH_BYTES], uint64_t id,
                                          uint64_t token, int consumed) {
    char leaf[] = "TRY0000000000000000.BIN";
    if (!token) return 0;
    BrookBootCatalogHex16(leaf + 3, token);
    if (consumed) { leaf[20] = 'R'; leaf[21] = 'U'; leaf[22] = 'N'; }
    return BrookBootCatalogPath(path, id, leaf);
}

static inline int BrookBootCatalogTicketMatches(const uint8_t* bytes, BrookUpdateSize size,
                                                uint64_t id, uint64_t token) {
    return id && token && size == BROOK_BOOT_CATALOG_TICKET_BYTES &&
        BrookUpdateGet64(bytes) == token && BrookUpdateGet64(bytes + 8) == id;
}
