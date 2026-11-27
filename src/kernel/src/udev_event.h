#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook {

constexpr uint32_t UdevProtocol = 15;
constexpr uint32_t UdevGroup = 2;
constexpr uint32_t UdevMagic = 0xfeedcafe;

struct UdevEventHeader {
    char prefix[8] = {'l','i','b','u','d','e','v',0};
    uint32_t magic = __builtin_bswap32(UdevMagic);
    uint32_t headerSize = sizeof(UdevEventHeader);
    uint32_t propertiesOffset = sizeof(UdevEventHeader);
    uint32_t propertiesLength{};
    uint32_t subsystemHash{};
    uint32_t deviceTypeHash{};
    uint32_t tagBloomHi{}, tagBloomLo{};
};
static_assert(sizeof(UdevEventHeader) == 40);

// MurmurHash2 with seed 0, as used in the libudev wire header.
inline uint32_t UdevStringHash(const char* text)
{
    unsigned length = 0;
    while (text[length]) ++length;
    auto* data = reinterpret_cast<const uint8_t*>(text);
    constexpr uint32_t Mix = 0x5bd1e995;
    uint32_t hash = length;
    while (length >= 4) {
        uint32_t word = uint32_t(data[0]) | (uint32_t(data[1]) << 8) |
                        (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
        word *= Mix;
        word ^= word >> 24;
        hash = hash * Mix ^ word * Mix;
        data += 4;
        length -= 4;
    }
    if (length) {
        for (unsigned i = 0; i < length; ++i) hash ^= uint32_t(data[i]) << (8 * i);
        hash *= Mix;
    }
    hash ^= hash >> 13;
    hash *= Mix;
    return hash ^ (hash >> 15);
}

struct UdevFilterInsn {
    uint16_t opcode;
    uint8_t yes, no;
    uint32_t value;
};
static_assert(sizeof(UdevFilterInsn) == 8);

// The bounded, forward-only classic BPF operations emitted by libudev.
// Data is immutable kernel data and loads are checked against its length.
inline bool UdevValidateFilter(const UdevFilterInsn* code, unsigned count)
{
    if (!count || count > 512 || code[count - 1].opcode != 0x06) return false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& ins = code[i];
        switch (ins.opcode) {
        case 0x20: // ld [k] (word)
        case 0x54: // and #k
        case 0x06: // ret #k
            break;
        case 0x15: // jeq #k
            if (ins.yes >= count - i - 1 || ins.no >= count - i - 1) return false;
            break;
        default: return false;
        }
    }
    return true;
}

inline bool UdevFilterAccepts(const UdevFilterInsn* code, unsigned count,
                              const uint8_t* packet, unsigned length)
{
    if (!count) return true;
    uint32_t accumulator = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto ins = code[i];
        switch (ins.opcode) {
        case 0x20:
            if (ins.value > length || length - ins.value < 4) return false;
            accumulator = (uint32_t(packet[ins.value]) << 24) |
                          (uint32_t(packet[ins.value + 1]) << 16) |
                          (uint32_t(packet[ins.value + 2]) << 8) | packet[ins.value + 3];
            break;
        case 0x54: accumulator &= ins.value; break;
        case 0x15: i += accumulator == ins.value ? ins.yes : ins.no; break;
        case 0x06: return ins.value >= length;
        default: return false;
        }
    }
    return false;
}

} // namespace brook
