#pragma once

#include "large_ext2_geometry.h"
#include "ssd_trim_plan.h"

namespace brook {

// A group keeps at most four reserved extents: its leading copies, the two
// bitmaps, and the inode table.
constexpr uint32_t Ext2TrimMaximumReservedRanges = 4;

struct Ext2TrimGroup {
    TrimRange reserved[Ext2TrimMaximumReservedRanges]{};
    uint32_t reservedCount = 0;
    uint32_t freeBlocks = 0;
};

constexpr uint32_t Ext2TrimSectorsPerBlock = 8;
constexpr uint32_t Ext2TrimBlocksPerGroup = 32768;
constexpr uint32_t Ext2TrimBlockBytes = 4096;
constexpr uint32_t Ext2TrimBitmapBytes = Ext2TrimBlockBytes;
constexpr uint32_t Ext2TrimDescriptorBytes = 32;
constexpr uint32_t Ext2TrimSectorBytes = 512;
constexpr uint32_t Ext2TrimBitsPerByte = 8;
// The classic profile uses 128-byte inodes, so one table block holds 32 of them.
constexpr uint32_t Ext2TrimInodesPerTableBlock = 32;
constexpr uint64_t Ext2TrimSuperblockOffset = 1024;
// Field offsets inside the superblock and a group descriptor.
constexpr uint32_t Ext2TrimSuperblockFreeBlocksOffset = 12;
constexpr uint32_t Ext2TrimSuperblockInodesPerGroupOffset = 40;
constexpr uint32_t Ext2TrimDescriptorBlockBitmapOffset = 0;
constexpr uint32_t Ext2TrimDescriptorInodeBitmapOffset = 4;
constexpr uint32_t Ext2TrimDescriptorInodeTableOffset = 8;
constexpr uint32_t Ext2TrimDescriptorFreeBlocksOffset = 12;

struct Ext2TrimScan {
    uint8_t superblock[1024];
    uint8_t descriptor[Ext2TrimDescriptorBytes];
    uint8_t bitmap[Ext2TrimBitmapBytes];
};

enum class Ext2TrimScanResult { Ok, IoError, Invalid, Dirty, Cancelled };

} // namespace brook

// The scan is implemented in Rust (task #48, cut over in #60) and reached through the facade. The C++
// original is kept as a test-only reference in src/tests/rust_parity/reference/ext2_trim_plan.h.
#include "rust_facade/Ext2TrimPlan.h"
