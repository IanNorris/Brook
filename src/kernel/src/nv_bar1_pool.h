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
// Fixed 4K ring: A/B on head 0, C/D on head 1, then the two third slots.
constexpr uint64_t kScanoutSlot = 34 * kMiB;
// The trial's extra slots have no CPU alias. Keep them above BAR1 and
// below this display-only ISO DMA limit, in RM-admitted ordinary VRAM.
constexpr uint64_t kGlassExtraLimit = 512 * kMiB;
constexpr uint64_t kGlassExtraBytes = 2 * kScanoutSlot;
constexpr bool GlassExtraFits(uint64_t base, uint64_t bytes) {
    return bytes == kGlassExtraBytes && base >= kApertureBytes &&
        base <= kGlassExtraLimit - bytes && !(base & (2 * kMiB - 1));
}

struct Window {
    uint64_t begin, end;
    constexpr uint64_t Size() const { return end - begin; }
    constexpr bool Overlaps(uint64_t start, uint64_t bytes) const {
        return bytes && start < end && (start >= begin || bytes > begin - start);
    }
};
constexpr Window kStaticWindows[] = {
    {kScanoutSlot, 2 * kScanoutSlot},
    {3 * kScanoutSlot, kPoolEnd},
};
constexpr uint64_t kStaticBytes = kStaticWindows[0].Size() + kStaticWindows[1].Size();

constexpr bool StaticDisplayFits(uint32_t pitch, uint32_t height, uint64_t surface,
                                 uint64_t instmem, uint64_t aperture) {
    return surface == 0 && DisplayFits(pitch, height, surface, instmem, aperture) &&
           ((uint64_t(pitch) * height + 2 * kMiB - 1) & ~(2 * kMiB - 1)) == kScanoutSlot;
}

constexpr bool StaticDisplayAlias(uint64_t start, uint64_t bytes) {
    return bytes && start < kApertureBytes && bytes <= kApertureBytes - start &&
           !kStaticWindows[0].Overlaps(start, bytes) && !kStaticWindows[1].Overlaps(start, bytes);
}

// One linear CPU mapping per BO. The allocator admits each window separately
// even though their VRAM ranges are consecutive.
constexpr uint64_t StaticBarOffset(uint64_t offset) {
    const auto first = kStaticWindows[0];
    return offset < first.Size() ? first.begin + offset :
                                   kStaticWindows[1].begin + offset - first.Size();
}
}
