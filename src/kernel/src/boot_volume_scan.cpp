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
constexpr uint64_t kPrimaryHeaderLba = 1;
constexpr uint64_t kPrimaryEntriesLba = 2;
constexpr uint64_t kBackupEntriesFromEnd = 33;   // 32 sectors of entries, then the header
constexpr uint64_t kMinimumSectors = 68;         // two headers and two standard arrays

bool SameGuid(const uint8_t* a, const uint8_t* b) {
    for (uint32_t i = 0; i < kGuidBytes; ++i) if (a[i] != b[i]) return false;
    return true;
}

// Reads one disk within its time budget. Callers give up on the disk after the
// first failure: the driver may need seconds to notice each one.
struct DiskReader {
    Device* disk;
    uint64_t sectors;
    uint64_t (*nowMs)();
    uint64_t startedMs;

    bool Read(uint64_t lba, void* data, uint32_t bytes) {
        const uint64_t count = (uint64_t(bytes) + kSectorBytes - 1) / kSectorBytes;
        if (lba >= sectors || count > sectors - lba) return false;
        return nowMs() - startedMs <= kBootDiskScanBudgetMs &&
               disk->ops->read(disk, lba * kSectorBytes, data, bytes) == int(bytes);
    }
};

enum class Search : uint8_t { Absent, Found, Unread };

// Looks for the GUID in the entry array starting at lba. Entries are at least
// 16-byte aligned whatever size a damaged header claims.
Search SearchArray(DiskReader& reader, uint64_t lba, uint32_t bytes, const uint8_t* guid, uint8_t* chunk) {
    if (lba >= reader.sectors) return Search::Absent;
    const uint64_t available = (reader.sectors - lba) * kSectorBytes;
    if (bytes > available) bytes = uint32_t(available);
    for (uint32_t done = 0; done < bytes;) {
        const uint32_t part = bytes - done < kChunkBytes ? bytes - done : kChunkBytes;
        if (!reader.Read(lba + done / kSectorBytes, chunk, part)) return Search::Unread;
        for (uint32_t at = 0; at + kGuidBytes <= part; at += kGuidBytes)
            if (SameGuid(chunk + at, guid)) return Search::Found;
        done += part;
    }
    return Search::Absent;
}

// One GPT header and the entry array it leads to. A damaged header may point
// nowhere, so the standard place is searched as well. Checksums are ignored on
// purpose: a table too damaged to use can still show whose copy it is.
Search SearchTable(DiskReader& reader, uint64_t headerLba, uint64_t standardLba,
                   const uint8_t* guid, uint8_t* chunk) {
    static constexpr uint8_t signature[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    if (!reader.Read(headerLba, chunk, kSectorBytes)) return Search::Unread;
    // Firmware ignores a header without the signature, and so do we.
    for (uint32_t i = 0; i < sizeof(signature); ++i) if (chunk[i] != signature[i]) return Search::Absent;
    const uint64_t declaredLba = StrictLe64(chunk + 72);
    const uint64_t declaredBytes = uint64_t(StrictLe32(chunk + 80)) * StrictLe32(chunk + 84);
    uint32_t bytes = kChunkBytes;
    if (declaredBytes > bytes && declaredBytes <= kMaximumArrayBytes)
        bytes = uint32_t((declaredBytes + kSectorBytes - 1) / kSectorBytes * kSectorBytes);
    const Search declared = SearchArray(reader, declaredLba, bytes, guid, chunk);
    if (declared != Search::Absent || declaredLba == standardLba) return declared;
    return SearchArray(reader, standardLba, kChunkBytes, guid, chunk);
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
    const Search primary = SearchTable(reader, kPrimaryHeaderLba, kPrimaryEntriesLba, identity.guid, chunk);
    if (primary == Search::Unread) return BootDiskVerdict::Unanswered;
    // The backup matters for a clone whose primary is damaged, because
    // firmware falls back to it. An unreadable end of the disk (common on
    // sticks with a false capacity) proves nothing: every managed boot has
    // validated the boot disk's primary, which was just read without the GUID.
    if (primary != Search::Found &&
        SearchTable(reader, sectors - 1, sectors - kBackupEntriesFromEnd, identity.guid, chunk) != Search::Found)
        return BootDiskVerdict::Unrelated;
    return ValidateCarrier(reader, identity, entryOut);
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
    case BootDiskVerdict::Unanswered: return "unanswered";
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
    uint32_t carriers = 0, damaged = 0;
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
        case BootDiskVerdict::Unanswered:
            if (DeviceBlockCount(disks[i]) >= identity.requiredSectors) possibleBootDiskSilent = true;
            break;
        }
    }
    kfree(chunk);
    if (carriers > 1) return BootVolumeResult::Ambiguous;
    // The silent disk may be the original and the match its clone.
    if (possibleBootDiskSilent) return BootVolumeResult::Unanswered;
    if (damaged) return BootVolumeResult::Damaged;
    if (!exact.disk) return BootVolumeResult::Missing;
    match = exact;
    return BootVolumeResult::Match;
}

} // namespace brook
