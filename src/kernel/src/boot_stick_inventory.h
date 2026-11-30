#pragma once
#include "boot_stick.h"
#include "strict_gpt_inventory.h"

namespace brook {

inline bool BootStickDecodeGptEntry(const StrictGptHeader& table, const uint8_t* bytes,
                                    uint32_t number, bool loaderVolume, BootStickGptEntry& row)
{
    if (StrictAllZero(bytes, 16)) return false;
    const uint64_t first = StrictLe64(bytes + 32), last = StrictLe64(bytes + 40);
    if (first < table.firstUsable || first > last || last > table.lastUsable) return false;
    row = {};
    row.number = number;
    row.first = first;
    row.last = last;
    row.loaderVolume = loaderVolume;
    // The first three GPT GUID fields are little-endian on disk.
    constexpr uint8_t order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    constexpr char hex[] = "0123456789abcdef";
    unsigned pos = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) row.type[pos++] = '-';
        const uint8_t byte = bytes[order[i]];
        row.type[pos++] = hex[byte >> 4];
        row.type[pos++] = hex[byte & 15];
    }
    for (unsigned i = 0; i < 36; ++i) {
        const uint16_t code = bytes[56 + 2 * i] | (uint16_t(bytes[57 + 2 * i]) << 8);
        if (!code) break;
        row.name[i] = code >= 0x20 && code <= 0x7e ? char(code) : '?';
    }
    return true;
}

} // namespace brook
