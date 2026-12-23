#pragma once
#include "brook_rust.h"
#include "partition_bounds.h"

namespace brook::rust_facade {

// The caller owns one initialized sector and four output records. Records are written only
// for entries admitted before a refusal. The original C++ callers remain unchanged.
namespace mbr_detail {
constexpr size_t SectorBytes = 512;  // the only sector size Brook parses
constexpr size_t PrimaryEntries = 4;
}
static_assert(sizeof(MbrPartition)*mbr_detail::PrimaryEntries == BrookRustMbrPrimaryOutputBytes);
static_assert(offsetof(MbrPartition,first) == 0);
static_assert(offsetof(MbrPartition,count) == sizeof(uint64_t));

inline int MbrPartitions(const uint8_t* sector,uint64_t diskSectors,MbrPartition* out) {
    if (!sector || !out) return 0;
    return brook_rust_storage_mbr_partitions(
        {sector,mbr_detail::SectorBytes},diskSectors,{reinterpret_cast<uint8_t*>(out),sizeof(MbrPartition)*mbr_detail::PrimaryEntries});
}

inline bool PartitionIoSpan(uint64_t start,uint64_t size,uint64_t offset,uint64_t requested,
                            uint64_t& physical,uint64_t& amount) {
    const auto result=brook_rust_storage_partition_io_span(
        start,size,offset,requested,uint8_t(&physical==&amount));
    if (result.computed) {
        physical=result.physical;
        amount=result.amount;
    }
    return result.succeeded;
}

} // namespace brook::rust_facade
