#pragma once
/* Mirrored local slot preference for authenticated stick updates.
 * The update bundle signature and per-set SHA-256 verification are unchanged.
 * Each preference entry binds the exact SET.BIN bytes, not just a filename.
 * Header: magic[8], sequence[8], newest-first slots[3], pinned slot[1],
 * reserved[4], confirmed SET digests[3][32], pending root digest[32], CRC[4].
 */
#include "stick_set.h"

#define BROOK_STICK_SLOTS_BYTES 156u
#define BROOK_STICK_SLOTS_COUNT 3u
#define BROOK_STICK_SLOTS_CAPABILITY "BROOK-STICK-SLOTS-1"
/* Set in the loader handoff for journal-managed boots. Legacy kernels can
 * still mount the system volume by GPT identity, but their two-slot update
 * gate refuses the unfamiliar set value and cannot overwrite a pin. */
#define BROOK_STICK_MANAGED (1u << 8)

static inline int BrookStickSlotValid(unsigned slot) {
    return slot >= BROOK_STICK_ROOT && slot <= BROOK_STICK_PREV2;
}
static inline uint8_t* BrookStickSlotDigest(uint8_t* record, unsigned slot) {
    return record + 24 + 32 * (slot - 1);
}
static inline const uint8_t* BrookStickSlotExpected(const uint8_t* record, unsigned slot) {
    return record + 24 + 32 * (slot - 1);
}
static inline int BrookStickDigestPresent(const uint8_t* digest) {
    uint8_t any = 0;
    for (unsigned i = 0; i < 32; ++i) any |= digest[i];
    return any != 0;
}
static inline unsigned BrookStickSlotRank(const uint8_t* record, unsigned slot) {
    for (unsigned i = 0; i < BROOK_STICK_SLOTS_COUNT; ++i)
        if (record[16 + i] == slot) return slot ? i + 1 : 0;
    return 0;
}
static inline int BrookStickSlotsValid(const uint8_t* record) {
    const uint8_t magic[] = {'B','R','K','S','L','T','0','1'};
    if (!BrookUpdateEqual(record, magic, sizeof(magic)) || !BrookUpdateGet64(record + 8) ||
        BrookUpdateGet32(record + 20) || !BrookStickSlotValid(record[16]) ||
        BrookUpdateGet32(record + 152) != BrookUpdateCrc(record, 152)) return 0;
    unsigned seen = 0;
    for (unsigned i = 0; i < BROOK_STICK_SLOTS_COUNT; ++i) {
        const unsigned slot = record[16 + i];
        if (!slot) continue;
        if (!BrookStickSlotValid(slot) || (i && !record[15 + i]) || (seen & (1u << slot))) return 0;
        seen |= 1u << slot;
    }
    if (record[19] && (!BrookStickSlotValid(record[19]) || !(seen & (1u << record[19])))) return 0;
    if ((seen & (1u << BROOK_STICK_ROOT)) && BrookStickDigestPresent(record + 120)) return 0;
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot) {
        const int listed = (seen & (1u << slot)) != 0;
        if (BrookStickDigestPresent(BrookStickSlotExpected(record, slot)) != listed) return 0;
    }
    return 1;
}
/* Caller distinguishes absent files from unreadable or malformed records. */
static inline int BrookStickSlotsNewest(const uint8_t* a, const uint8_t* b) {
    const int av = BrookStickSlotsValid(a), bv = BrookStickSlotsValid(b);
    if (!av || !bv) return av ? 0 : bv ? 1 : -1;
    const uint64_t x = BrookUpdateGet64(a + 8), y = BrookUpdateGet64(b + 8);
    if (x == y) return BrookUpdateEqual(a, b, BROOK_STICK_SLOTS_BYTES) ? 0 : -1;
    return x > y ? 0 : 1;
}
static inline int BrookStickSlotBound(const uint8_t* expected, const uint8_t* set) {
    if (!BrookStickDigestPresent(expected) || !BrookStickSetValid(set)) return 0;
    uint8_t digest[32];
    BrookUpdateHash(set, BROOK_STICK_SET_BYTES, digest);
    return BrookUpdateEqual(expected, digest, sizeof(digest));
}
