#pragma once

#include "boot_protocol/boot_protocol.h"

namespace brook::bootloader {

inline bool ValidVolumeKeyPage(uint64_t page) {
    return page >= BootVolumeKeyMinimum && page <= BootVolumeKeyLimit - BootVolumeKeyPageBytes &&
           page % BootVolumeKeyPageBytes == 0;
}

inline void WipeVolumeKeyPage(uint64_t page) {
    if (!ValidVolumeKeyPage(page)) return;
    auto* p = reinterpret_cast<volatile uint8_t*>(page);
    for (unsigned i = 0; i < BootVolumeKeyPageBytes; ++i) p[i] = 0;
}

// Split a coalesced non-runtime loader-data descriptor into up to three
// descriptors. No map edits take effect until ownership and capacity are known.
inline bool MarkVolumeKeyDescriptor(MemoryDescriptor* map, uint32_t& count,
                                    uint32_t capacity, uint64_t page) {
    if (!map || !ValidVolumeKeyPage(page) || count > capacity || count > 4096) return false;
    const uint64_t limit = page + BootVolumeKeyPageBytes;
    uint32_t owner = count;
    uint64_t before = 0, after = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& d = map[i];
        const uint64_t start = d.physicalStart;
        if ((d._reserved & BootMemoryVolumeKey) ||
            d.pageCount > (~uint64_t{0} - start) / BootVolumeKeyPageBytes) return false;
        const uint64_t end = start + d.pageCount * BootVolumeKeyPageBytes;
        if (!d.pageCount || start >= limit || end <= page) continue;
        if (owner != count || start > page || end < limit || start % BootVolumeKeyPageBytes ||
            d.type != MemoryType::BootData || d._reserved) return false;
        owner = i;
        before = (page - start) / BootVolumeKeyPageBytes;
        after = (end - limit) / BootVolumeKeyPageBytes;
    }
    if (owner == count) return false;
    const uint32_t extra = uint32_t(before != 0) + uint32_t(after != 0);
    if (extra > capacity - count || extra > 4096 - count) return false;
    for (uint32_t i = count; i > owner + 1; --i) map[i + extra - 1] = map[i - 1];
    uint32_t at = owner;
    if (before) map[at++].pageCount = before;
    map[at++] = {page, 1, MemoryType::Reserved, BootMemoryVolumeKey};
    if (after) map[at] = {limit, after, MemoryType::BootData, 0};
    count += extra;
    return true;
}

} // namespace brook::bootloader
