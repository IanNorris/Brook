// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

namespace brook {

// Native exec currently supports only little-endian ELF64. The kernel saves
// the original type/value words, including AT_NULL, in the address space.
inline bool ProcAuxvByteCount(const uint64_t* words, uint32_t count,
                              uint32_t capacity, uint32_t& bytes)
{
    bytes = 0;
    if (!count) return true;
    if (count > capacity || (count & 1)) return false;
    for (uint32_t i = 0; i < count; i += 2) {
        if (words[i]) continue;
        if (i != count - 2 || words[i + 1]) return false;
        bytes = count * sizeof(*words);
        return true;
    }
    return false;
}

inline uint32_t ProcAuxvReadLength(uint32_t size, uint64_t offset, uint64_t requested)
{
    if (offset >= size) return 0;
    const uint32_t available = size - static_cast<uint32_t>(offset);
    return requested < available ? static_cast<uint32_t>(requested) : available;
}

}
