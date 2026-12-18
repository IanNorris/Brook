#pragma once
// C++ facade for the large ext2 geometry helpers, implemented in Rust
// (rust/shared/src/file_systems/ext2/Ext2Geometry.rs, exports in exports/Ext2GeometryExports.rs).
// Until the cutover (task #44's cut) the C++ original in large_ext2_geometry.h stays, so the facade
// lives in brook::rust_facade with the original signatures.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "large_ext2_geometry.h"

namespace brook::rust_facade {

// The identity buffer's length: the classic superblock's UUID is always 16 bytes.
constexpr size_t LargeExt2UuidBytes = 16;

// Contract (the exports' # Safety): every lent pointer is readable for its length and nobody writes
// it during the call. Null with a non-zero length is passed through for Rust to refuse; the callers
// lend their own buffers and are blocked here.
inline LargeExt2Geometry LargeExt2GeometryFromResult(const BrookRustExt2GeometryMakeResult& result) {
    return {result.blocks, result.groups, static_cast<uint32_t>(result.descriptor_bytes),
            result.descriptor_blocks};
}

inline bool LargeExt2GeometryMake(uint32_t blocks, LargeExt2Geometry& out) {
    const BrookRustExt2GeometryMakeResult result = brook_rust_file_systems_ext2_geometry_make(blocks);
    out = result.succeeded ? LargeExt2GeometryFromResult(result) : LargeExt2Geometry{};
    return result.succeeded;
}

inline bool LargeExt2HasBackup(uint32_t group) {
    return brook_rust_file_systems_ext2_geometry_has_backup(group);
}

// The out-parameters are written only when the call succeeds.
inline bool LargeExt2GroupBounds(const LargeExt2Geometry& geometry, uint32_t group, uint64_t& first,
                                 uint64_t& end) {
    const BrookRustExt2GroupBoundsResult result = brook_rust_file_systems_ext2_geometry_group_bounds(
        geometry.blocks, geometry.groups, geometry.descriptorBytes, geometry.descriptorBlocks, group);
    if (!result.succeeded) return false;
    first = result.first;
    end = result.end;
    return true;
}

inline LargeExt2HeaderState LargeExt2ClassifyHeader(const uint8_t* sb, uint32_t size,
                                                    uint64_t expectedBytes,
                                                    const uint8_t* expectedUuid,
                                                    LargeExt2Geometry& out) {
    const BrookRustForeignBytes superblock{sb, size_t{size}};
    const BrookRustForeignBytes uuid{expectedUuid, LargeExt2UuidBytes};
    const BrookRustExt2ClassifyHeaderResult result =
        brook_rust_file_systems_ext2_geometry_classify_header(superblock, expectedBytes, uuid);
    out = result.outcome == BrookRustExt2HeaderState_Invalid
              ? LargeExt2Geometry{}
              : LargeExt2Geometry{result.blocks, result.groups, static_cast<uint32_t>(result.descriptor_bytes),
                                  result.descriptor_blocks};
    return static_cast<LargeExt2HeaderState>(result.outcome);
}

inline bool LargeExt2GroupDescriptorValid(const LargeExt2Geometry& geometry, uint32_t group,
                                          uint32_t inodesPerGroup, const uint8_t* descriptor,
                                          uint32_t size) {
    const BrookRustForeignBytes bytes{descriptor, size_t{size}};
    return brook_rust_file_systems_ext2_geometry_group_descriptor_valid(
        geometry.blocks, geometry.groups, geometry.descriptorBytes, geometry.descriptorBlocks, group,
        inodesPerGroup, bytes);
}

}  // namespace brook::rust_facade
