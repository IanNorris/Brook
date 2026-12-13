#pragma once
/*
 * BRKVOL recovery key, v2 presentation (Ian's design, 12 Dec). Freestanding,
 * header-only, C and C++; shared by brkvol.c, the loader's key entry and the
 * host tools.
 *
 * The key MATERIAL is unchanged from v1: 56 Crockford base32 characters
 * (version byte 1, 32-byte secret, 2-byte whole-key check). v2 is only a way of
 * writing it, so every existing v1 key has exactly one v2 form and the header
 * needs no change:
 *
 *   v1:  DDDD-DDDD-...-DDDD                 14 groups of 4 (56 chars)
 *   v2:  CDDDD-CDDDD-...-CDDDD-T            14 groups of lead check + 4 data,
 *                                           then one trailing check (71 chars)
 *
 * Check characters. Position 5g (g = 0..14) holds the check of group g: the
 * lead of data group g, or for g = 14 the trailing check. It covers the symbol
 * g (the group's position) followed by the 4 data symbols of the PREVIOUS group
 * (group 0: the format tag BRKVOL_RV2_TAG instead). So a typo in group N is
 * caught when the first character of group N+1 is typed, and the trailing
 * check covers the last group.
 *
 * The check is Damm's algorithm over GF(32) (x^5 + x^2 + 1): interim
 * i <- a*(i XOR d) with a = x. Because a is neither 0 nor 1 this operation is
 * a totally anti-symmetric quasigroup with a zero diagonal, so a check detects
 * EVERY single substitution and EVERY adjacent transposition in its sequence,
 * including a transposition with the check character itself (the last data
 * character of group N swapped with the lead of group N+1). The position
 * symbol makes a dropped or repeated group fail: a check computed for
 * position g+1 differs from one for position g over the same data (single
 * substitution of the position symbol). Swapped groups fail each lead with
 * probability 31/32; the v1 whole-key check backs that up.
 *
 * Format identification: v1 material always starts with '0' (the version
 * byte is 0x01, whose top five bits are zero); the v2 group-0 lead is the
 * constant BRKVOL_RV2_LEAD0 ('4'). The first character therefore identifies
 * the format, and the length confirms it (56 or 71 characters).
 *
 * Display: groups are shown on three lines of about equal group counts
 * (14 groups: 5 + 5 + 4; v2's trailing check sits at the end of line 3).
 */
#include <stddef.h>
#include <stdint.h>

#define BRKVOL_RV1_CHARS 56u
#define BRKVOL_RV1_GROUP 4u
#define BRKVOL_RV2_CHARS 71u
#define BRKVOL_RV2_GROUP 5u
#define BRKVOL_RV_GROUPS 14u          /* data groups in both formats */
#define BRKVOL_RV2_TAG 2u
#define BRKVOL_RV2_LEAD0 '4'
#define BRKVOL_RV_LINES 3u

static const char brkvol_rv_alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

/* Crockford symbol value of an already normalised character, or -1. */
static inline int brkvol_rv_value(char c)
{
    for (int j = 0; j < 32; ++j)
        if (brkvol_rv_alphabet[j] == c) return j;
    return -1;
}

/* Typed character -> alphabet character: case-insensitive, O->0, I/L->1;
 * 0 for layout (space, hyphen, tab, CR, LF); -1 for anything else. */
static inline int brkvol_rv_normalize(unsigned ch)
{
    if (ch == ' ' || ch == '-' || ch == '\t' || ch == '\r' || ch == '\n') return 0;
    if (ch >= 'a' && ch <= 'z') ch = ch - 'a' + 'A';
    if (ch == 'O') return '0';
    if (ch == 'I' || ch == 'L') return '1';
    if (ch > 0x7f) return -1;
    return brkvol_rv_value((char)ch) >= 0 ? (int)ch : -1;
}

static inline unsigned brkvol_rv2_step(unsigned interim, unsigned symbol)
{
    unsigned x = ((interim ^ symbol) & 31u) << 1;   /* a * (i XOR d), a = x */
    if (x & 32u) x ^= 0x25u;
    return x & 31u;
}

/* Check symbol for position 5g: over g and the 4 characters `prev` (data of
 * group g-1); group 0 uses the tag and ignores prev. 32 when prev holds a
 * character outside the alphabet. */
static inline unsigned brkvol_rv2_check(unsigned g, const char *prev)
{
    unsigned i = brkvol_rv2_step(0, g);
    if (g == 0) return brkvol_rv2_step(i, BRKVOL_RV2_TAG);
    for (unsigned k = 0; k < 4; ++k) {
        const int v = brkvol_rv_value(prev[k]);
        if (v < 0) return 32u;
        i = brkvol_rv2_step(i, (unsigned)v);
    }
    return i;
}

static inline int brkvol_rv2_is_check(unsigned position) { return position % BRKVOL_RV2_GROUP == 0; }

/* Display group of character index i: v1 groups of 4; v2 groups of 5 with the
 * trailing check as group 14. */
static inline unsigned brkvol_rv_group(int v2, unsigned i)
{
    return v2 ? i / BRKVOL_RV2_GROUP : i / BRKVOL_RV1_GROUP;
}

/* Line (0..2) of display group g out of `groups` data groups: g*3/groups,
 * so line sizes differ by at most one and earlier lines take the extra group
 * (14 groups: 5 + 5 + 4). Groups past the last data group (v2's trailing
 * check) stay on the last line. */
static inline unsigned brkvol_rv_line(unsigned g, unsigned groups)
{
    if (!groups || g >= groups) return BRKVOL_RV_LINES - 1;
    return g * BRKVOL_RV_LINES / groups;
}
