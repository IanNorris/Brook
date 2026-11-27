#pragma once
#include <stdint.h>

namespace brook::nvbar1 {
constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kApertureBytes = 256 * kMiB;
// Six 34 MiB scanout slots for two 4K heads. The final MiB is display instmem.
constexpr uint64_t kPoolBegin = 206 * kMiB;
constexpr uint64_t kPoolEnd = 254 * kMiB;
constexpr uint64_t kWcEnd = 255 * kMiB;
constexpr uint64_t kBytes = kPoolEnd - kPoolBegin;

constexpr bool Contains(uint64_t offset) {
    return offset >= kPoolBegin && offset < kPoolEnd;
}

constexpr bool DisplayFits(uint32_t pitch, uint32_t height, uint64_t surface,
                           uint64_t instmem, uint64_t aperture) {
    if (!pitch || !height || aperture != kApertureBytes ||
        surface >= kPoolBegin || instmem < kWcEnd || instmem >= aperture) return false;
    // Bound before rounding, then reserve three slots for each head.
    const uint64_t bytes = uint64_t(pitch) * height;
    const uint64_t slot = 2 * kMiB;
    return bytes <= (kPoolBegin - surface) / 6 &&
           ((bytes + slot - 1) & ~(slot - 1)) <= (kPoolBegin - surface) / 6;
}

constexpr bool OverlapsWc(uint64_t offset, uint64_t size) {
    return size && offset < kWcEnd && (offset >= kPoolBegin || size > kPoolBegin - offset);
}
}
