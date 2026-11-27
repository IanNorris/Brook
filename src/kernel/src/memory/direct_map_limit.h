#pragma once
// The kernel direct map (VmmInit) covers physical [0, kDirectMapBytes) with 2 MiB pages; the
// PMM must only hand out frames inside it, since every allocator user (page tables, zeroing,
// heap growth) touches frames through PhysToVirt. 27 Nov: on the 64 GB RTX desktop the PMM
// freed all RAM, a BG3 run pushed use past 16 GiB and MappingTransaction::PrepareZeroed
// faulted writing DIRECT_MAP_BASE + 16 GiB. Widening the map needs an audit of the other
// 16 GiB assumptions (kernel alias probe, AHCI DMA, CE glass PA limit, framebuffer alias).
#include <stdint.h>

namespace brook {
constexpr uint64_t kDirectMapBytes = 16ull << 30;
constexpr uint64_t kDirectMapPageBytes = 4096;

// Pages of [start, start + pages * 4 KiB) that lie below `limit`.
constexpr uint64_t PagesBelowLimit(uint64_t start, uint64_t pages, uint64_t limit) {
    return start >= limit ? 0 : ((limit - start) / kDirectMapPageBytes < pages ? (limit - start) / kDirectMapPageBytes : pages);
}
}  // namespace brook
