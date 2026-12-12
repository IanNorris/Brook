#pragma once
#include <stdint.h>
#include "strict_gpt_inventory.h"

// Seal map for the USB system disk (the RTX Lexar): which byte ranges of the
// whole disk stay outside the permanent read-only seals once its data
// partitions are exposed as devices. Pure; host-tested by test_usb_disk_seal_map.
//
// Only three ranges are left unsealed:
//   * entry 1, the boot partition (writes still need the boot-update window),
//   * entry 2, BROOK_SYSTEM (writes still need the private system window),
//   * the encryption target P4, only when exactly one entry is a basic-data
//     partition starting at the agreed byte offset.
// Everything else (protective MBR, both GPT headers and entry arrays, gaps,
// P3 and any other partition) is sealed. If P4 cannot be identified exactly,
// it is sealed too. The USB driver's write windows still gate every write
// outside the seals: unsealed does not mean writable.
namespace brook {

// On-disk (mixed-endian) bytes of EBD0A0A2-B9E5-4433-87C0-68B6B72699C7.
inline constexpr uint8_t kGptBasicDataType[16] = {0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,
                                                 0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
// P4 on the RTX's Lexar (12 Dec 2026 split): 511 GB RAW, basic data.
inline constexpr uint64_t kRtxEncryptionTargetStartByte = 1498652082176ull;

struct UsbDiskRange { uint64_t start = 0, length = 0; };

struct UsbDiskSealMap {
    static constexpr uint32_t MaxSealed = 8;
    UsbDiskRange sealed[MaxSealed]{};
    uint32_t sealedCount = 0;
    UsbDiskRange boot{}, system{}, target{};
    uint32_t targetEntry = 0;   // 1-based GPT entry of P4, 0 when not identified
    bool valid = false;
};

inline bool UsbDiskSealSame(const uint8_t* a, const uint8_t* b, unsigned n) {
    for (unsigned i = 0; i < n; ++i) if (a[i] != b[i]) return false;
    return true;
}

// header/entries must already have passed StrictGptCheckHeader and
// StrictGptCheckCopies (entries in range, non-overlapping). diskSectors is the
// 512-byte sector count of the whole disk.
inline UsbDiskSealMap UsbDiskPlanSeals(const StrictGptHeader& header, const uint8_t* entries,
                                       uint64_t diskSectors, uint64_t targetStartByte) {
    UsbDiskSealMap map{};
    if (!entries || header.count < 2 || diskSectors > ~uint64_t{0} / 512) return map;
    const auto extent = [&](uint32_t index) {
        const uint8_t* e = entries + uint64_t(index) * header.entrySize;
        const uint64_t first = StrictLe64(e + 32), last = StrictLe64(e + 40);
        return UsbDiskRange{first * 512, (last - first + 1) * 512};
    };
    if (StrictAllZero(entries, 16) || StrictAllZero(entries + header.entrySize, 16)) return map;
    map.boot = extent(0);
    map.system = extent(1);
    uint32_t candidates = 0, candidate = 0;
    for (uint32_t i = 2; i < header.count; ++i) {
        const uint8_t* e = entries + uint64_t(i) * header.entrySize;
        if (StrictAllZero(e, 16)) continue;
        if (StrictLe64(e + 32) * 512 != targetStartByte) continue;
        if (UsbDiskSealSame(e, kGptBasicDataType, 16)) { ++candidates; candidate = i; }
    }
    if (candidates == 1) { map.target = extent(candidate); map.targetEntry = candidate + 1; }

    // Complement of the (non-overlapping, already validated) open ranges.
    UsbDiskRange open[3] = {map.boot, map.system, map.target};
    const uint32_t openCount = map.targetEntry ? 3 : 2;
    for (uint32_t i = 0; i < openCount; ++i)
        for (uint32_t j = i + 1; j < openCount; ++j)
            if (open[j].start < open[i].start) { const auto t = open[i]; open[i] = open[j]; open[j] = t; }
    const uint64_t diskBytes = diskSectors * 512;
    uint64_t cursor = 0;
    for (uint32_t i = 0; i <= openCount; ++i) {
        const uint64_t end = i < openCount ? open[i].start : diskBytes;
        if (end < cursor) return UsbDiskSealMap{};
        if (end > cursor) map.sealed[map.sealedCount++] = {cursor, end - cursor};
        if (i < openCount) cursor = open[i].start + open[i].length;
    }
    map.valid = true;
    return map;
}

inline bool UsbDiskRangeSealed(const UsbDiskSealMap& map, uint64_t start, uint64_t length) {
    for (uint32_t i = 0; i < map.sealedCount; ++i)
        if (start < map.sealed[i].start + map.sealed[i].length && map.sealed[i].start < start + length) return true;
    return false;
}
} // namespace brook
