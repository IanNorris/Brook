#pragma once

#include <stdint.h>

namespace brook::bootloader {

struct BootPublicKey {
    uint8_t bytes[32];

    // Build configuration validates the length and lowercase hex alphabet.
    constexpr explicit BootPublicKey(const char (&hex)[65]) : bytes{}
    {
        for (unsigned i = 0; i < sizeof(bytes); ++i)
            bytes[i] = uint8_t(Nibble(hex[i * 2]) * 16 + Nibble(hex[i * 2 + 1]));
    }

private:
    static constexpr uint8_t Nibble(char ch)
    {
        return ch <= '9' ? uint8_t(ch - '0') : uint8_t(ch - 'a' + 10);
    }
};

} // namespace brook::bootloader
