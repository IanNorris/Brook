#pragma once

#include "large_ext2_geometry.h"
#include "ssd_trim_plan.h"

namespace brook::cpp_reference {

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
// Structural precondition of a group validation, independent of the bitmaps'
// contents. Part of Ext2TrimValidateGroup.
inline bool Ext2TrimGroupInputsValid(const LargeExt2Geometry& geometry,
                                     TrimRange partition, uint32_t group,
                                     uint32_t inodesPerGroup,
                                     const uint8_t* descriptor,
                                     const uint8_t* disk, const uint8_t* cached,
                                     uint32_t bitmapBytes)
{
    return disk && cached && bitmapBytes == Ext2TrimBitmapBytes &&
           partition.sectors == uint64_t(geometry.blocks) * Ext2TrimSectorsPerBlock &&
           TrimRangeInside(partition, {0, TrimLbaLimit}) &&
           LargeExt2GroupDescriptorValid(geometry, group, inodesPerGroup, descriptor,
                                         Ext2TrimDescriptorBytes);
}

// True when every block in [firstIndex, firstIndex + count) of the group's
// bitmaps is allocated on disk and in the cached copy.
inline bool Ext2TrimBlocksAllocatedInBoth(const uint8_t* disk, const uint8_t* cached,
                                          uint64_t firstIndex, uint64_t count)
{
    for (uint64_t i = firstIndex; i < firstIndex + count; ++i) {
        const uint8_t mask = uint8_t(1u << (i % Ext2TrimBitsPerByte));
        if (!(disk[i / Ext2TrimBitsPerByte] & cached[i / Ext2TrimBitsPerByte] & mask))
            return false;
    }
    return true;
}

// Excludes one structural extent from trimming, refusing it unless both
// bitmaps already mark it allocated.
inline bool Ext2TrimReserveExtent(Ext2TrimGroup& result, TrimRange partition,
                                  uint64_t groupFirstBlock, uint64_t block, uint64_t count,
                                  const uint8_t* disk, const uint8_t* cached)
{
    if (!Ext2TrimBlocksAllocatedInBoth(disk, cached, block - groupFirstBlock, count))
        return false;
    result.reserved[result.reservedCount++] = {
        partition.lba + block * Ext2TrimSectorsPerBlock,
        count * Ext2TrimSectorsPerBlock
    };
    return true;
}

// Reserves the group's leading backup copies (when present), both bitmaps and
// the inode table, in that order.
inline bool Ext2TrimReserveGroupMetadata(Ext2TrimGroup& result, TrimRange partition,
                                         uint64_t groupFirstBlock, uint64_t firstDataBlock,
                                         uint32_t inodesPerGroup, const uint8_t* descriptor,
                                         const uint8_t* disk, const uint8_t* cached)
{
    return !(firstDataBlock > groupFirstBlock &&
             !Ext2TrimReserveExtent(result, partition, groupFirstBlock, groupFirstBlock,
                                    firstDataBlock - groupFirstBlock, disk, cached)) &&
           Ext2TrimReserveExtent(result, partition, groupFirstBlock,
                                 LargeExt2Read32(descriptor + Ext2TrimDescriptorBlockBitmapOffset),
                                 1, disk, cached) &&
           Ext2TrimReserveExtent(result, partition, groupFirstBlock,
                                 LargeExt2Read32(descriptor + Ext2TrimDescriptorInodeBitmapOffset),
                                 1, disk, cached) &&
           Ext2TrimReserveExtent(result, partition, groupFirstBlock,
                                 LargeExt2Read32(descriptor + Ext2TrimDescriptorInodeTableOffset),
                                 inodesPerGroup / Ext2TrimInodesPerTableBlock, disk, cached);
}

// Both bitmaps must show exactly the descriptor's free count over the group's
// real length (the bitmap's padding is ignored).
inline bool Ext2TrimFreeCountsAgree(const uint8_t* descriptor, const uint8_t* disk,
                                    const uint8_t* cached, uint32_t blocksInGroup,
                                    uint32_t& freeBlocks)
{
    freeBlocks = LargeExt2Read16(descriptor + Ext2TrimDescriptorFreeBlocksOffset);
    return TrimCountFree(disk, blocksInGroup) == freeBlocks &&
           TrimCountFree(cached, blocksInGroup) == freeBlocks;
}

// Only for the admitted classic ext2 profile from LargeExt2ClassifyHeader.
// Validate structural allocations independently of the free block counters.
inline bool Ext2TrimValidateGroup(const LargeExt2Geometry& geometry,
                                  TrimRange partition, uint32_t group,
                                  uint32_t inodesPerGroup,
                                  const uint8_t* descriptor,
                                  const uint8_t* disk, const uint8_t* cached,
                                  uint32_t bitmapBytes, Ext2TrimGroup& out)
{
    out = {};
    if (!Ext2TrimGroupInputsValid(geometry, partition, group, inodesPerGroup, descriptor,
                                  disk, cached, bitmapBytes))
        return false;

    const uint64_t begin = uint64_t(group) * Ext2TrimBlocksPerGroup;
    uint64_t first = 0, end = 0;
    if (!LargeExt2GroupBounds(geometry, group, first, end))
        return false;
    Ext2TrimGroup result{};
    if (!Ext2TrimReserveGroupMetadata(result, partition, begin, first, inodesPerGroup,
                                      descriptor, disk, cached))
        return false;

    if (!Ext2TrimFreeCountsAgree(descriptor, disk, cached, uint32_t(end - begin),
                                 result.freeBlocks))
        return false;
    out = result;
    return true;
}

struct Ext2TrimScan {
    uint8_t superblock[1024];
    uint8_t descriptor[Ext2TrimDescriptorBytes];
    uint8_t bitmap[Ext2TrimBitmapBytes];
};

enum class Ext2TrimScanResult { Ok, IoError, Invalid, Dirty, Cancelled };

// What the superblock says about the filesystem, once it classifies Clean.
struct Ext2TrimHeader {
    LargeExt2Geometry geometry{};
    uint32_t inodesPerGroup = 0;
    uint32_t expectedFreeBlocks = 0;
};

// Reads and classifies the superblock. Only a Clean, admitted classic ext2
// filesystem proceeds; a filesystem that needs a check is Dirty.
template<class Read>
Ext2TrimScanResult Ext2TrimReadHeader(TrimRange partition, const uint8_t* uuid,
                                      Ext2TrimScan& scratch, Read read, Ext2TrimHeader& out)
{
    if (!read(Ext2TrimSuperblockOffset, scratch.superblock, sizeof(scratch.superblock)))
        return Ext2TrimScanResult::IoError;

    LargeExt2Geometry geometry{};
    switch (LargeExt2ClassifyHeader(scratch.superblock, sizeof(scratch.superblock),
                                    partition.sectors * Ext2TrimSectorBytes, uuid, geometry)) {
    case LargeExt2HeaderState::Invalid:
        return Ext2TrimScanResult::Invalid;
    case LargeExt2HeaderState::NeedsCheck:
        return Ext2TrimScanResult::Dirty;
    case LargeExt2HeaderState::Clean:
        break;
    }
    out.geometry = geometry;
    out.inodesPerGroup = LargeExt2Read32(scratch.superblock + Ext2TrimSuperblockInodesPerGroupOffset);
    out.expectedFreeBlocks = LargeExt2Read32(scratch.superblock + Ext2TrimSuperblockFreeBlocksOffset);
    return Ext2TrimScanResult::Ok;
}

// Loads one group's descriptor and block bitmap into the scratch space and
// validates the descriptor. The bitmap block comes from the descriptor.
template<class Read>
Ext2TrimScanResult Ext2TrimLoadGroup(const Ext2TrimHeader& header, uint32_t group,
                                     Ext2TrimScan& scratch, Read read)
{
    if (!read(Ext2TrimBlockBytes + uint64_t(group) * sizeof(scratch.descriptor),
              scratch.descriptor, sizeof(scratch.descriptor)))
        return Ext2TrimScanResult::IoError;
    if (!LargeExt2GroupDescriptorValid(header.geometry, group, header.inodesPerGroup,
                                       scratch.descriptor, sizeof(scratch.descriptor)))
        return Ext2TrimScanResult::Invalid;
    const uint64_t bitmapBlock = LargeExt2Read32(scratch.descriptor + Ext2TrimDescriptorBlockBitmapOffset);
    if (!read(bitmapBlock * Ext2TrimBlockBytes, scratch.bitmap, sizeof(scratch.bitmap)))
        return Ext2TrimScanResult::IoError;
    return Ext2TrimScanResult::Ok;
}

// Blocks actually present in a group; the last group may be short.
inline uint32_t Ext2TrimBlocksInGroup(const LargeExt2Geometry& geometry, uint32_t group)
{
    const uint64_t groupStart = uint64_t(group) * Ext2TrimBlocksPerGroup;
    const uint64_t remaining = geometry.blocks - groupStart;
    return remaining < Ext2TrimBlocksPerGroup ? uint32_t(remaining) : Ext2TrimBlocksPerGroup;
}

// Turns a run of free blocks inside a group into an absolute sector range.
inline TrimRange Ext2TrimRunToRange(TrimRange partition, uint32_t group,
                                    uint32_t startBlock, uint32_t blockCount)
{
    const uint64_t groupStart = uint64_t(group) * Ext2TrimBlocksPerGroup;
    return {partition.lba + (groupStart + startBlock) * Ext2TrimSectorsPerBlock,
            uint64_t(blockCount) * Ext2TrimSectorsPerBlock};
}

// Emits the group's free runs of at least minBlocks, each re-checked against
// the partition and the group's reserved extents before the emitter sees it.
// A run that fails the check is Invalid; an emitter that refuses is Cancelled.
template<class Emit>
Ext2TrimScanResult Ext2TrimEmitGroupRuns(TrimRange partition, const Ext2TrimGroup& plan,
                                         uint32_t group, uint32_t blocksInGroup,
                                         uint32_t minBlocks, const uint8_t* bitmap, Emit emit)
{
    bool valid = true;
    const bool visited = TrimVisitCommonFreeRuns(bitmap, bitmap, blocksInGroup,
            minBlocks, [&](uint32_t start, uint32_t count) {
        const TrimRange range = Ext2TrimRunToRange(partition, group, start, count);
        valid = TrimRangeAllowed(range, partition, plan.reserved, plan.reservedCount);
        return valid && emit(range);
    });
    if (!visited)
        return valid ? Ext2TrimScanResult::Cancelled : Ext2TrimScanResult::Invalid;
    return Ext2TrimScanResult::Ok;
}

// Reads partition-relative bytes. The caller must pin the clean filesystem
// and its write lease across both passes. With no mounted allocator, the disk
// bitmap is authoritative. An emitter failure stops before the next group.
// Pass 0 only validates and counts free blocks; pass 1 repeats that and emits.
template<class Read, class Emit>
Ext2TrimScanResult Ext2TrimScanClean(TrimRange partition, const uint8_t* uuid,
                                   uint32_t minBlocks, Ext2TrimScan& scratch,
                                   Read read, Emit emit)
{
    if (!minBlocks || !TrimRangeInside(partition, {0, TrimLbaLimit}))
        return Ext2TrimScanResult::Invalid;

    Ext2TrimHeader header;
    const auto headerResult = Ext2TrimReadHeader(partition, uuid, scratch, read, header);
    if (headerResult != Ext2TrimScanResult::Ok)
        return headerResult;

    for (unsigned pass = 0; pass < 2; ++pass) {
        uint64_t freeBlocks = 0;
        for (uint32_t group = 0; group < header.geometry.groups; ++group) {
            const auto loaded = Ext2TrimLoadGroup(header, group, scratch, read);
            if (loaded != Ext2TrimScanResult::Ok)
                return loaded;
            Ext2TrimGroup plan{};
            if (!Ext2TrimValidateGroup(header.geometry, partition, group, header.inodesPerGroup,
                                       scratch.descriptor, scratch.bitmap, scratch.bitmap,
                                       sizeof(scratch.bitmap), plan))
                return Ext2TrimScanResult::Invalid;
            freeBlocks += plan.freeBlocks;
            if (pass == 0)
                continue;
            const auto emitted = Ext2TrimEmitGroupRuns(
                partition, plan, group, Ext2TrimBlocksInGroup(header.geometry, group),
                minBlocks, scratch.bitmap, emit);
            if (emitted != Ext2TrimScanResult::Ok)
                return emitted;
        }
        if (freeBlocks != header.expectedFreeBlocks)
            return Ext2TrimScanResult::Invalid;
    }
    return Ext2TrimScanResult::Ok;
}

} // namespace brook::cpp_reference
