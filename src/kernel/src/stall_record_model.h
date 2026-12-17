#pragma once
// Stall record: pure layout and placement logic (host tested).
//
// Why: the RTX boots from a USB SSD, and the panic journal (panic_journal.h)
// only has an AHCI writer, so nothing written from NMI/timer context reaches a
// disk there. A hard lock that stops every thread also stops lastlog. The one
// store that interrupt context can write without a driver is RAM: a fixed
// physical range near the top of memory that the next boot reserves before the
// page allocator can hand it out. A warm reset (ACPI reset register / CF9)
// normally keeps DRAM contents, so the next boot can read what the stalled
// boot wrote. A cold power cycle loses it; a bad checksum just means "no record".
//
// Two slots alternate so a reset in the middle of a write keeps the older,
// complete copy. Each slot: a 64-byte header, then the payload.
#include <stdint.h>

namespace brook::stallrec {

inline constexpr uint64_t Page = 4096;
inline constexpr uint64_t SlotBytes = 128 * 1024;
inline constexpr uint32_t Slots = 2;
inline constexpr uint64_t RegionBytes = SlotBytes * Slots;
inline constexpr uint64_t RegionPages = RegionBytes / Page;
inline constexpr uint32_t HeaderBytes = 64;
inline constexpr uint64_t PayloadMax = SlotBytes - HeaderBytes;
// Keep the region this far below the top of RAM: some firmware parks small
// structures right at the top, and the region must not move between boots.
inline constexpr uint64_t TopGap = 4ull << 20;
inline constexpr uint64_t Magic = 0x3130524c4c415453ull;  // "STALLR01" little-endian
inline constexpr uint32_t Version = 1;
static_assert(SlotBytes % Page == 0 && PayloadMax % 8 == 0, "slots are page sized, payload word sized");

enum class Reason : uint32_t { Periodic = 1, Event = 2, HardStall = 3, Test = 4 };

struct Header {
    uint64_t magic;
    uint32_t version, reason;
    uint64_t sequence;        // write counter within one boot (newest slot wins)
    uint64_t physBase;        // region base this slot was written for
    uint64_t writtenNs;       // writer's clock
    uint32_t payloadBytes;    // multiple of 8
    uint32_t reserved;
    uint64_t bootTag;         // random per boot: separates this boot from the previous one
    uint64_t checksum;        // over the header (checksum field zero) and payload
};
static_assert(sizeof(Header) == HeaderBytes, "stall record header layout");

// Memory types, mirroring shared/boot_protocol MemoryType values, so the
// model needs no kernel headers.
inline constexpr uint32_t TypeFree = 0, TypeReserved = 1, TypeMmio = 4, TypeUnusable = 5, TypeFramebuffer = 9;

struct Range { uint64_t start, pages; uint32_t type; };

// The region ends TopGap below the highest RAM address under `limit`, and is
// usable only when it lies wholly inside one Free range in this boot's map.
// The anchor ignores Free/allocated distinctions so a loader allocation near
// the top makes the region unusable for this boot instead of moving it.
// Returns 0 when there is no usable region.
template<class Ranges>
inline uint64_t ChooseRegion(const Ranges& ranges, uint32_t count, uint64_t limit)
{
    uint64_t top = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const Range r = ranges[i];
        if (r.type == TypeReserved || r.type == TypeMmio || r.type == TypeUnusable || r.type == TypeFramebuffer)
            continue;
        if (r.start >= limit || !r.pages) continue;
        uint64_t end = r.start + r.pages * Page;
        if (end > limit || end < r.start) end = limit;
        if (end > top) top = end;
    }
    top &= ~(Page - 1);
    if (top < RegionBytes + TopGap + (1ull << 30)) return 0;  // never in the low 1 GiB
    const uint64_t base = top - TopGap - RegionBytes;
    for (uint32_t i = 0; i < count; ++i) {
        const Range r = ranges[i];
        if (r.type != TypeFree) continue;
        const uint64_t end = r.start + r.pages * Page;
        if (r.start <= base && base + RegionBytes <= end) return base;
    }
    return 0;
}

// 64-bit word checksum: fast enough to run in a timer interrupt over 128 KiB
// (a bitwise CRC32 would hold interrupts off for ~0.5 ms). Detects garbage and
// torn slots; it is not a security boundary.
inline uint64_t Checksum(const uint64_t* words, uint64_t count, uint64_t seed = 0x9e3779b97f4a7c15ull)
{
    uint64_t h = seed ^ count;
    for (uint64_t i = 0; i < count; ++i) {
        h ^= words[i] + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h *= 0xff51afd7ed558ccdull;
    }
    return h ^ (h >> 33);
}

inline uint64_t SlotChecksum(Header header, const uint64_t* payload)
{
    header.checksum = 0;
    const uint64_t h = Checksum(reinterpret_cast<const uint64_t*>(&header), HeaderBytes / 8);
    return Checksum(payload, header.payloadBytes / 8, h);
}

// A slot is valid when it was written for this region by this layout and its
// checksum matches.
inline bool SlotValid(const Header& h, const uint64_t* payload, uint64_t physBase)
{
    return h.magic == Magic && h.version == Version && h.physBase == physBase &&
        h.payloadBytes <= PayloadMax && (h.payloadBytes & 7) == 0 && h.sequence != 0 &&
        h.reason >= uint32_t(Reason::Periodic) && h.reason <= uint32_t(Reason::Test) &&
        SlotChecksum(h, payload) == h.checksum;
}

// Newest valid slot (-1: none). Equal sequences cannot come from one writer.
inline int NewestSlot(bool valid0, uint64_t seq0, bool valid1, uint64_t seq1)
{
    if (valid0 && valid1) return seq0 == seq1 ? -1 : (seq1 > seq0 ? 1 : 0);
    if (valid0) return 0;
    if (valid1) return 1;
    return -1;
}

// The writer alternates: sequence n goes to slot n & 1.
inline constexpr uint32_t SlotFor(uint64_t sequence) { return uint32_t(sequence & 1); }

// Hard-stall escalation: an open stall at least this long (0: disabled).
// 10 s, not 2 s: the escalation resets the machine, and a legitimate kernel
// path that runs a few seconds without switching (firmware calls, GPU reset
// waits) must not cost a reset. The 17 Dec hang lasted ~40 minutes.
inline constexpr uint32_t DefaultHardMs = 10000;
inline constexpr uint32_t MinHardMs = 500;
inline constexpr uint32_t MaxHardMs = 600000;
inline constexpr bool IsHardStall(uint64_t nowNs, uint64_t progressNs, bool open, uint32_t hardMs)
{
    return hardMs && open && progressNs && nowNs > progressNs &&
        nowNs - progressNs >= uint64_t(hardMs) * 1000000ull;
}

// The periodic refresh runs at most once per interval across all CPUs.
inline constexpr uint64_t RefreshIntervalNs = 1000ull * 1000000ull;
inline constexpr bool RefreshDue(uint64_t nowNs, uint64_t lastNs)
{
    return !lastNs || (nowNs > lastNs && nowNs - lastNs >= RefreshIntervalNs);
}

} // namespace brook::stallrec
