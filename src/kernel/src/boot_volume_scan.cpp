#include "boot_volume_scan.h"

#include "memory/heap.h"
#include "serial.h"
#include "strict_gpt_inventory.h"

namespace brook {
namespace {

constexpr uint32_t kSectorBytes = 512;
constexpr uint32_t kChunkBytes = 16384;          // the standard 128 x 128-byte entry array
constexpr uint32_t kMaximumArrayBytes = 1 << 20; // StrictGptCheckHeader's own limit
constexpr uint32_t kGuidBytes = 16;
constexpr uint32_t kEntryBytes = 128;
constexpr uint32_t kHeaderBytes = 92;            // the smallest valid GPT header
constexpr uint32_t kDiskGuidOffset = 56;
constexpr uint64_t kPrimaryHeaderLba = 1;
constexpr uint64_t kPrimaryEntriesLba = 2;
constexpr uint64_t kBackupEntriesFromEnd = 33;   // 32 sectors of entries, then the header
constexpr uint64_t kMinimumSectors = 68;         // two headers and two standard arrays

bool SameGuid(const uint8_t* a, const uint8_t* b) {
    for (uint32_t i = 0; i < kGuidBytes; ++i) if (a[i] != b[i]) return false;
    return true;
}

// Reads one disk within its time budget. Callers give up on the disk after the
// first failure: the driver may need seconds to notice each one, and refuses
// every later read of a disk that failed once.
struct DiskReader {
    Device* disk;
    uint64_t sectors;
    uint64_t (*nowMs)();
    uint64_t startedMs;
    bool outOfTime = false; // the last failure was the budget's, not the disk's

    bool Read(uint64_t lba, void* data, uint32_t bytes) {
        const uint64_t count = (uint64_t(bytes) + kSectorBytes - 1) / kSectorBytes;
        if (lba >= sectors || count > sectors - lba) return false;
        outOfTime = nowMs() - startedMs > kBootDiskScanBudgetMs;
        return !outOfTime && disk->ops->read(disk, lba * kSectorBytes, data, bytes) == int(bytes);
    }
};

enum class Search : uint8_t { Absent, Found, Unread };

// Looks for the GUID in the entry array starting at lba. Entries are at least
// 16-byte aligned whatever size a damaged header claims. After Absent, crc
// covers the first checkedBytes of the array.
Search SearchArray(DiskReader& reader, uint64_t lba, uint32_t bytes, const uint8_t* guid, uint8_t* chunk,
                   uint32_t checkedBytes, uint32_t& crc) {
    crc = kStrictCrc32Seed;
    if (lba >= reader.sectors) return Search::Absent;
    const uint64_t available = (reader.sectors - lba) * kSectorBytes;
    if (bytes > available) bytes = uint32_t(available);
    for (uint32_t done = 0; done < bytes;) {
        const uint32_t part = bytes - done < kChunkBytes ? bytes - done : kChunkBytes;
        if (!reader.Read(lba + done / kSectorBytes, chunk, part)) return Search::Unread;
        for (uint32_t at = 0; at + kGuidBytes <= part; at += kGuidBytes)
            if (SameGuid(chunk + at, guid)) return Search::Found;
        for (uint32_t at = 0; at < part && done + at < checkedBytes; ++at) crc = StrictCrc32AddByte(crc, chunk[at]);
        done += part;
    }
    crc = ~crc;
    return Search::Absent;
}

struct TableSearch {
    Search guid;
    bool intact; // header and entry array match their checksums; known only if the GUID is absent
};

// One GPT header and the entry array it leads to. A damaged header may point
// nowhere, so the standard place is searched as well. A table too damaged to
// use can still show whose copy it is. "Intact" is looser than Brook's own
// validation because installer images use layouts Brook would not accept as a
// boot disk (more than 128 entries, a backup that is not at the disk's end).
TableSearch SearchTable(DiskReader& reader, const uint8_t* header, uint64_t headerLba, uint64_t standardLba,
                        const uint8_t* guid, uint8_t* chunk) {
    static constexpr uint8_t signature[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    // Firmware ignores a header without the signature, and so do we.
    for (uint32_t i = 0; i < sizeof(signature); ++i)
        if (header[i] != signature[i]) return {Search::Absent, false};
    const uint32_t headerBytes = StrictLe32(header + 12), entryBytes = StrictLe32(header + 84);
    const uint64_t declaredLba = StrictLe64(header + 72);
    const uint64_t declaredBytes = uint64_t(StrictLe32(header + 80)) * entryBytes;
    const bool plausible = declaredBytes && declaredBytes <= kMaximumArrayBytes;
    uint32_t bytes = kChunkBytes;
    if (plausible && declaredBytes > bytes)
        bytes = uint32_t((declaredBytes + kSectorBytes - 1) / kSectorBytes * kSectorBytes);
    uint32_t crc = 0;
    const Search declared = SearchArray(reader, declaredLba, bytes, guid, chunk,
                                        plausible ? uint32_t(declaredBytes) : 0, crc);
    if (declared != Search::Absent) return {declared, false};
    const bool intact = plausible && entryBytes >= kEntryBytes &&
        headerBytes >= kHeaderBytes && headerBytes <= kSectorBytes &&
        StrictCrc32(header, headerBytes, true) == StrictLe32(header + 16) &&
        StrictLe64(header + 24) == headerLba && declaredLba < reader.sectors &&
        declaredBytes <= (reader.sectors - declaredLba) * kSectorBytes && crc == StrictLe32(header + 88);
    if (intact || declaredLba == standardLba) return {Search::Absent, intact};
    return {SearchArray(reader, standardLba, kChunkBytes, guid, chunk, 0, crc), false};
}

// Does the start of the disk still announce a GPT? Only the type is looked at:
// hybrid images add entries of their own and sizes are often wrong.
bool AnnouncesGpt(const uint8_t* mbr) {
    constexpr uint32_t firstEntry = 446, entryBytes = 16, entries = 4, typeOffset = 4;
    constexpr uint8_t protectiveType = 0xee;
    for (uint32_t i = 0; i < entries; ++i)
        if (mbr[firstEntry + i * entryBytes + typeOffset] == protectiveType) return true;
    return false;
}

// The start of the disk does not hold the GUID. Does the backup table at its
// end? Reformatting a disk or writing an image over its start often leaves an
// old backup behind, so it counts only where firmware could have turned to it:
//  - the start still announces a GPT (a plain MBR or FAT start does not), and
//  - the primary table is not intact. If it is, the disk is what that table
//    says, for example an installer stick. One exception: the backup belongs
//    to the same disk GUID. Then it is no leftover but this disk's own table,
//    caught halfway through a change, and stays suspicious.
// Decided from the start before touching the end: sticks with a false capacity
// fail there, and the driver answers nothing after that.
Search SearchBackup(DiskReader& reader, const uint8_t* start, bool primaryIntact,
                    const uint8_t* guid, uint8_t* chunk) {
    if (!AnnouncesGpt(start)) return Search::Absent;
    uint8_t header[kSectorBytes];
    if (!reader.Read(reader.sectors - 1, header, sizeof(header)))
        return primaryIntact ? Search::Absent : Search::Unread;
    if (primaryIntact && !SameGuid(start + kSectorBytes + kDiskGuidOffset, header + kDiskGuidOffset))
        return Search::Absent;
    return SearchTable(reader, header, reader.sectors - 1, reader.sectors - kBackupEntriesFromEnd, guid, chunk).guid;
}

// The disk carries the GUID. Only a fully valid GPT may say where.
BootDiskVerdict ValidateCarrier(DiskReader& reader, const BootVolumeIdentity& identity, uint8_t* entryOut) {
    alignas(16) uint8_t sector[kSectorBytes];
    StrictGptHeader primary{}, backup{};
    if (!reader.Read(0, sector, sizeof(sector)) ||
        StrictGptProtectiveMbr(sector, reader.sectors) != StrictMbrResult::Protective ||
        !reader.Read(kPrimaryHeaderLba, sector, sizeof(sector)) ||
        StrictGptCheckHeader(sector, kSectorBytes, reader.sectors, false, primary) != StrictGptResult::Ok ||
        !reader.Read(reader.sectors - 1, sector, sizeof(sector)) ||
        StrictGptCheckHeader(sector, kSectorBytes, reader.sectors, true, backup) != StrictGptResult::Ok ||
        primary.count != backup.count || primary.entrySize != backup.entrySize)
        return BootDiskVerdict::Damaged;
    const uint32_t bytes = primary.count * primary.entrySize;
    auto* entries = static_cast<uint8_t*>(kmalloc(2 * uint64_t(bytes)));
    if (!entries) return BootDiskVerdict::Damaged; // still a carrier: never skipped, never selected
    auto verdict = BootDiskVerdict::Damaged;
    if (reader.Read(primary.entriesLba, entries, bytes) && reader.Read(backup.entriesLba, entries + bytes, bytes) &&
        StrictGptCheckCopies(primary, entries, backup, entries + bytes, bytes) == StrictGptResult::Ok) {
        // In a valid table a GUID left behind in an unused slot means nothing.
        verdict = BootDiskVerdict::Unrelated;
        for (uint32_t i = 0; i < primary.count; ++i) {
            const uint8_t* entry = entries + uint64_t(i) * primary.entrySize;
            if (StrictAllZero(entry, kGuidBytes) || !SameGuid(entry + kGuidBytes, identity.guid)) continue;
            const bool exact = i + 1 == identity.entry && StrictLe64(entry + 32) == identity.firstLba &&
                               StrictLe64(entry + 40) - identity.firstLba + 1 == identity.sectors;
            verdict = exact ? BootDiskVerdict::Match : BootDiskVerdict::Moved;
            if (exact) __builtin_memcpy(entryOut, entry, kEntryBytes);
        }
    }
    kfree(entries);
    return verdict;
}

BootDiskVerdict InspectDisk(Device* disk, const BootVolumeIdentity& identity, uint64_t (*nowMs)(),
                            uint8_t* chunk, uint8_t* entryOut) {
    // The loader counts in 512-byte sectors and a managed boot disk has them.
    const uint64_t sectors = DeviceBlockCount(disk);
    if (DeviceBlockSize(disk) != kSectorBytes || sectors < kMinimumSectors ||
        sectors > ~uint64_t{0} / kSectorBytes) return BootDiskVerdict::Unrelated;
    DiskReader reader{disk, sectors, nowMs, nowMs()};
    const auto unanswered = [&] { return reader.outOfTime ? BootDiskVerdict::TooSlow : BootDiskVerdict::Unanswered; };
    uint8_t start[2 * kSectorBytes]; // the MBR and the primary header, in one request
    if (!reader.Read(0, start, sizeof(start))) return unanswered();
    const TableSearch primary = SearchTable(reader, start + kSectorBytes, kPrimaryHeaderLba, kPrimaryEntriesLba,
                                            identity.guid, chunk);
    Search found = primary.guid;
    if (found == Search::Absent) found = SearchBackup(reader, start, primary.intact, identity.guid, chunk);
    if (found == Search::Unread) return unanswered();
    if (found == Search::Absent) return BootDiskVerdict::Unrelated;
    const auto verdict = ValidateCarrier(reader, identity, entryOut);
    return verdict == BootDiskVerdict::Damaged && reader.outOfTime ? BootDiskVerdict::CarrierTooSlow : verdict;
}

bool IdentityUsable(const BootVolumeIdentity& identity) {
    // UsbSystemEntriesMatch admits the boot partition as entry 1 only.
    constexpr uint64_t limit = ~uint64_t{0} / kSectorBytes;
    return identity.entry == 1 && !StrictAllZero(identity.guid, kGuidBytes) && identity.firstLba && identity.sectors &&
           identity.firstLba <= limit && identity.sectors <= limit - identity.firstLba;
}

} // namespace

const char* BootDiskVerdictName(BootDiskVerdict verdict) {
    switch (verdict) {
    case BootDiskVerdict::Unrelated: return "unrelated";
    case BootDiskVerdict::Match: return "match";
    case BootDiskVerdict::Moved: return "moved";
    case BootDiskVerdict::Damaged: return "damaged";
    case BootDiskVerdict::CarrierTooSlow: return "carrier-too-slow";
    case BootDiskVerdict::Unanswered: return "unanswered";
    case BootDiskVerdict::TooSlow: return "too-slow";
    }
    return "?";
}

BootVolumeResult BootVolumeScan(const BootVolumeIdentity& identity, Device* const* disks,
                                uint32_t count, uint64_t (*nowMs)(),
                                BootDiskVerdict* verdicts, BootVolumeMatch& match) {
    match = {};
    for (uint32_t i = 0; i < count; ++i) verdicts[i] = BootDiskVerdict::Unanswered;
    if (!IdentityUsable(identity)) return BootVolumeResult::Unavailable;
    auto* chunk = static_cast<uint8_t*>(kmalloc(kChunkBytes));
    if (!chunk) return BootVolumeResult::Unavailable;

    BootVolumeMatch exact{};
    uint32_t carriers = 0, damaged = 0, slowCarriers = 0;
    bool possibleBootDiskSilent = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t startedMs = nowMs();
        BootVolumeMatch candidate{disks[i], {}};
        verdicts[i] = InspectDisk(disks[i], identity, nowMs, chunk, candidate.entry);
        SerialPrintf("USB_SYSTEM_BOOT_SCAN disk=%s verdict=%s sectors=%lu ms=%lu\n", disks[i]->name,
                     BootDiskVerdictName(verdicts[i]), static_cast<unsigned long>(DeviceBlockCount(disks[i])),
                     static_cast<unsigned long>(nowMs() - startedMs));
        switch (verdicts[i]) {
        case BootDiskVerdict::Unrelated: break;
        case BootDiskVerdict::Match: ++carriers; exact = candidate; break;
        case BootDiskVerdict::Moved: ++carriers; break;
        case BootDiskVerdict::Damaged: ++carriers; ++damaged; break;
        case BootDiskVerdict::CarrierTooSlow: ++carriers; ++slowCarriers; break;
        case BootDiskVerdict::Unanswered:
        case BootDiskVerdict::TooSlow:
            if (DeviceBlockCount(disks[i]) >= identity.requiredSectors) possibleBootDiskSilent = true;
            break;
        }
    }
    kfree(chunk);
    if (carriers > 1) return BootVolumeResult::Ambiguous;
    // The silent disk may be the original and the match its clone.
    if (possibleBootDiskSilent) return BootVolumeResult::Unanswered;
    if (slowCarriers) return BootVolumeResult::TooSlow;
    if (damaged) return BootVolumeResult::Damaged;
    if (!exact.disk) return BootVolumeResult::Missing;
    match = exact;
    return BootVolumeResult::Match;
}

} // namespace brook
