#pragma once
// XOR mixing of independent entropy sources for the loader (T2g, 12 Dec).
// Each chunk (at most 32 bytes, the TPM2_GetRandom limit used here) is the XOR
// of every source that delivered it; a request fails, wiped, when a chunk had
// fewer than `minimum` sources. Pure: host-tested in test_boot_volume_diagnostic.
#include <stdint.h>

namespace brook::bootloader {

struct EntropySourceFn {
    uint8_t bit;                                           // EntropyEfi/RdRand/Tpm
    bool (*read)(void* context, uint8_t* out, uint16_t bytes);
    void* context;
};

constexpr uint16_t EntropyChunkBytes = 32;

// mixed: sources present in every chunk (0 on failure).
inline bool MixEntropySources(const EntropySourceFn* sources, unsigned count, uint8_t* out, uint32_t bytes,
                              unsigned minimum, uint8_t& mixed)
{
    mixed = 0;
    if (!out || (!sources && count)) return false;
    for (uint32_t i = 0; i < bytes; ++i) out[i] = 0;
    uint8_t every = 0xff;
    uint8_t chunk[EntropyChunkBytes];
    for (uint32_t at = 0; at < bytes;) {
        const uint16_t n = uint16_t(bytes - at < EntropyChunkBytes ? bytes - at : EntropyChunkBytes);
        uint8_t got = 0;
        unsigned present = 0;
        for (unsigned s = 0; s < count; ++s) {
            if (!sources[s].read || !sources[s].read(sources[s].context, chunk, n)) continue;
            for (uint16_t i = 0; i < n; ++i) out[at + i] ^= chunk[i];
            got |= sources[s].bit;
            ++present;
        }
        for (auto& b : chunk) *static_cast<volatile uint8_t*>(&b) = 0;
        if (present < minimum) {
            for (uint32_t i = 0; i < bytes; ++i) static_cast<volatile uint8_t*>(out)[i] = 0;
            return false;
        }
        every &= got;
        at += n;
    }
    mixed = bytes ? every : 0;
    return true;
}

} // namespace brook::bootloader
