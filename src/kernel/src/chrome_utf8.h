#pragma once
#include <stdint.h>

namespace brook {
// Accept complete scalar values, without C0/C1 controls, surrogates or
// overlong encodings. The caller bounds the available bytes.
inline unsigned ChromeTextScalar(const char* text, unsigned remaining, uint32_t& scalar)
{
    if (!remaining) return 0;
    const auto first = static_cast<unsigned char>(text[0]);
    if (first >= 32 && first < 127) { scalar = first; return 1; }
    const unsigned count = first >= 0xc2 && first <= 0xdf ? 2 :
                           first >= 0xe0 && first <= 0xef ? 3 :
                           first >= 0xf0 && first <= 0xf4 ? 4 : 0;
    if (!count || count > remaining) return 0;
    scalar = first & (0x7fu >> count);
    for (unsigned i = 1; i < count; ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if ((byte & 0xc0) != 0x80) return 0;
        scalar = (scalar << 6) | (byte & 0x3f);
    }
    if (scalar < (count == 2 ? 0xa0u : count == 3 ? 0x800u : 0x10000u) ||
        scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    return count;
}
} // namespace brook
