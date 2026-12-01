#pragma once
#include <stdint.h>

namespace brook {
// Physical span tracked by the PMM and covered by the loader's identity
// mapping. This is a physical-address ceiling, including holes.
constexpr uint64_t kPhysicalSpan = 128ull << 30;
constexpr uint64_t kBootIdentityBytes = 4ull << 30;
constexpr uint64_t kDirectMapPageBytes = 4096;
constexpr uint64_t kDirectMapLargeBytes = 2ull << 20;
constexpr uint64_t kDirectMapHugeBytes = 1ull << 30;

constexpr uint64_t PagesBelowLimit(uint64_t start, uint64_t pages, uint64_t limit) {
    if (start >= limit) return 0;
    const uint64_t capacity = (limit - start) / kDirectMapPageBytes;
    return capacity < pages ? capacity : pages;
}

constexpr uint64_t DirectMapEnd(uint64_t top) {
    if (top < kBootIdentityBytes) return kBootIdentityBytes;
    if (top >= kPhysicalSpan) return kPhysicalSpan;
    return (top + kDirectMapLargeBytes - 1) & ~(kDirectMapLargeBytes - 1);
}

constexpr bool DirectMapHugePage(uint64_t start, uint64_t end, bool supported,
                                 uint64_t fbBegin, uint64_t fbEnd) {
    // Keep low MMIO and the early framebuffer's cache-type transition
    // at 2 MiB granularity.
    return supported && start >= kBootIdentityBytes && start < end &&
        end - start >= kDirectMapHugeBytes &&
        !(fbBegin < fbEnd && start < fbEnd && fbBegin < start + kDirectMapHugeBytes);
}
} // namespace brook
