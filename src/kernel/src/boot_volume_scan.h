#pragma once

#include <stdint.h>
#include "device.h"

// Which of the attached USB disks is the one the firmware loaded this boot
// from? Read-only: nothing here registers an alias or opens a write window.
//
// The loader hands over the boot partition's GPT identity. The firmware read
// it from the boot disk's own table moments ago, so the boot disk carries the
// partition GUID in a table that one of its two GPT headers points to. That
// gives a safe rule for a disk with a damaged or unusual table: if neither
// header leads to the GUID, the disk is not the boot disk and must not stop
// the boot. The backup header counts only where firmware could have turned to
// it, because reformatted disks often keep an old one. Any second disk that
// does carry the GUID, damaged or not, makes the choice a guess, and Brook
// refuses to guess.
namespace brook {

// 512-byte LBAs; the GUID is in on-disk byte order.
struct BootVolumeIdentity {
    uint8_t guid[16];
    uint32_t entry;                 // 1-based GPT entry number
    uint64_t firstLba, sectors;
    // End of the furthest partition this boot needs (boot or BROOK_SYSTEM).
    // Both are on the boot disk, so a smaller disk cannot be it.
    uint64_t requiredSectors;
};

enum class BootDiskVerdict : uint8_t {
    Unrelated,   // readable, and no GPT header on it leads to the boot GUID
    Match,       // valid GPT whose entry is exactly the loader's partition
    Moved,       // valid GPT with the boot GUID at another entry or extent
    Damaged,     // carries the boot GUID, but its GPT does not validate
    CarrierTooSlow, // carries the boot GUID, but the time ran out before it was validated
    Unanswered,  // a table that could hold the boot GUID could not be read
    TooSlow,     // the same, because the time limit ran out
};

enum class BootVolumeResult : uint8_t {
    Match,       // exactly one disk carries the identity, and it validates
    Missing,     // no disk carries it at the expected entry and extent
    Damaged,     // only one disk carries it, but that disk's GPT is damaged
    Ambiguous,   // two or more disks carry it: a clone of the boot disk
    TooSlow,     // only one disk carries it, but it answers too slowly to validate
    Unanswered,  // a disk large enough to be the boot disk did not answer (in time)
    Unavailable, // unusable loader identity or no memory; nothing was decided
};

struct BootVolumeMatch {
    Device* disk;
    uint8_t entry[128]; // the validated GPT entry, for GptRegisterEntry
};

// A disk that keeps answering slowly is given up after this long. One read in
// flight can overrun it by the driver's own command timeout.
static constexpr uint64_t kBootDiskScanBudgetMs = 6000;

// Inspects every disk (also after a match: a clone may come later) and stores
// one verdict per disk. match is filled only for BootVolumeResult::Match.
BootVolumeResult BootVolumeScan(const BootVolumeIdentity& identity, Device* const* disks,
                                uint32_t count, uint64_t (*nowMs)(),
                                BootDiskVerdict* verdicts, BootVolumeMatch& match);

const char* BootDiskVerdictName(BootDiskVerdict verdict);

} // namespace brook
