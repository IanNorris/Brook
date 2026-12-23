#pragma once
// C++ facade for ext2_trim_plan.h, implemented in Rust (rust/kernel/src/file_systems/ext2/
// Ext2TrimGroup.rs and Ext2TrimScan.rs, exports in rust/kernel/src/exports/Ext2TrimExports.rs; task
// #48, cut over in #60). The facade lives in brook::rust_facade with the original signatures; the scan
// is exported to brook at the end of this file. Ext2TrimValidateGroup stays in the facade for the parity
// tests only: no kernel caller uses it.
//
// Sans-IO: Rust decides each step and never reads or emits. Ext2TrimScanClean is the loop: it reads
// the disk where Rust asks, emits each run Rust names, and returns Rust's verdict.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "ext2_trim_plan.h"
#include "rust_facade/SsdTrimPlan.h"

namespace brook::rust_facade {

// The lent buffers are C++ arrays of exactly these sizes; they are the admitted classic profile
// (Ext2OnDiskLayout::ClassicProfile: a 4096-byte block, a 32-byte descriptor, a 16-byte identity).
constexpr uint32_t Ext2TrimBitmapBytes = BrookRustExt2TrimBitmapBytes;
constexpr uint32_t Ext2TrimDescriptorBytes = BrookRustExt2TrimDescriptorBytes;
constexpr size_t Ext2TrimUuidBytes = BrookRustExt2TrimUuidBytes;

static_assert(Ext2TrimMaximumReservedRanges == BrookRustMaximumReservedRanges,
              "ext2 TRIM reserved range capacity must match across the facade");

inline Ext2TrimGroup FromRustGroup(const BrookRustExt2TrimGroup& group) {
    Ext2TrimGroup out{};
    for (uint32_t i = 0; i < Ext2TrimMaximumReservedRanges; ++i) out.reserved[i] = FromRustRange(group.reserved[i]);
    out.reservedCount = group.reserved_count;
    out.freeBlocks = group.free_blocks;
    return out;
}

// The bitmaps are lent at one block: any other size is refused before a byte is read, as the
// original refuses it (no read of a buffer that is not the admitted size).
inline bool Ext2TrimValidateGroup(const LargeExt2Geometry& geometry, TrimRange partition,
                                  uint32_t group, uint32_t inodesPerGroup, const uint8_t* descriptor,
                                  const uint8_t* disk, const uint8_t* cached, uint32_t bitmapBytes,
                                  Ext2TrimGroup& out) {
    out = Ext2TrimGroup{};
    if (bitmapBytes != Ext2TrimBitmapBytes) return false;
    const BrookRustForeignBytes descriptorBytes{descriptor, size_t{Ext2TrimDescriptorBytes}};
    const BrookRustForeignBytes diskBytes{disk, size_t{bitmapBytes}};
    const BrookRustForeignBytes cachedBytes{cached, size_t{bitmapBytes}};
    const BrookRustExt2TrimValidateResult result = brook_rust_file_systems_ext2_trim_validate_group(
        geometry.blocks, geometry.groups, geometry.descriptorBytes, geometry.descriptorBlocks,
        ToRustRange(partition), group, inodesPerGroup, descriptorBytes, diskBytes, cachedBytes);
    if (!result.succeeded) return false;
    out = FromRustGroup(result.plan);
    return true;
}

// The scan reads the superblock (1024 bytes at byte 1024), then each group's descriptor and bitmap,
// twice; the read trace is the original's. Zero-filling on entry also prepares the initially
// unused buffers for the Rust loans. All three callers (cryptvol.cpp, ahci_system_volume.cpp and
// usb_system.cpp) consume only the read/emit callbacks and the result, then free the scratch
// without reading it.
template<class Read, class Emit>
Ext2TrimScanResult Ext2TrimScanClean(TrimRange partition, const uint8_t* uuid, uint32_t minBlocks,
                                     Ext2TrimScan& scratch, Read read, Emit emit) {
    scratch = Ext2TrimScan{};
    const BrookRustForeignBytes uuidBytes{uuid, Ext2TrimUuidBytes};
    BrookRustExt2TrimScanCursor cursor =
        brook_rust_file_systems_ext2_trim_scan_begin(ToRustRange(partition), minBlocks);
    for (;;) {
        const BrookRustForeignBytes superblockBytes{scratch.superblock, sizeof(scratch.superblock)};
        const BrookRustForeignBytes descriptorBytes{scratch.descriptor, sizeof(scratch.descriptor)};
        const BrookRustForeignBytes bitmapBytes{scratch.bitmap, sizeof(scratch.bitmap)};
        const BrookRustExt2TrimAdvance step = brook_rust_file_systems_ext2_trim_scan_advance(
            cursor, superblockBytes, descriptorBytes, bitmapBytes, uuidBytes);
        cursor = step.cursor;
        switch (step.action) {
        case BrookRustExt2TrimAction_Read: {
            uint8_t* out = step.target == BrookRustExt2TrimTarget_Superblock ? scratch.superblock
                         : step.target == BrookRustExt2TrimTarget_Descriptor ? scratch.descriptor
                                                                             : scratch.bitmap;
            if (!read(step.offset, out, uint32_t(step.length))) return Ext2TrimScanResult::IoError;
            break;
        }
        case BrookRustExt2TrimAction_Emit:
            if (!emit(FromRustRange(step.emit))) return Ext2TrimScanResult::Cancelled;
            break;
        default:
            return static_cast<Ext2TrimScanResult>(step.result);
        }
    }
}

}  // namespace brook::rust_facade

namespace brook {
using rust_facade::Ext2TrimScanClean;
}  // namespace brook
