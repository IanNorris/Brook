#pragma once
// Minimal ext2 formatter for a fresh BRKVOL1 data area (12 Dec).
//
// An encrypted volume cannot rely on zeroed media: a sector that was never
// written through the cipher decrypts to noise. So every metadata block the
// filesystem will read (superblocks, descriptor tables, bitmaps, whole inode
// tables, the root and lost+found directories) is written here, through the
// caller's plaintext writer. Data blocks are left untouched.
//
// The layout is exactly what LargeExt2ClassifyHeader admits and what
// `mke2fs -t ext2 -b 4096 -I 128 -O none,filetype,sparse_super,large_file`
// produces: 4 KiB blocks, 32768 blocks per group, 128-byte inodes, classic
// sparse_super backups, no resize inode, no dir_index. Host-tested with
// e2fsck -fn (test_brkvol_ext2_format).
#include <stdint.h>
#include "large_ext2_geometry.h"

namespace brook::cpp_reference {

struct BrkvolExt2Layout {
    uint32_t blocks = 0, groups = 0, inodesPerGroup = 0, inodeTableBlocks = 0, descriptorBlocks = 0;
};

constexpr uint32_t BrkvolExt2Block = 4096;
constexpr uint32_t BrkvolExt2MinLastGroup = 256; // blocks; smaller tails are dropped

namespace brkvol_ext2_detail {
constexpr uint32_t BlocksPerGroup = 32768;
constexpr uint64_t MaxVolumeBlocks = uint64_t(LargeExt2MaxGroups) * BlocksPerGroup;
constexpr uint32_t GroupBitmapBlocks = 2;
constexpr uint32_t InodesPerBlock = 32;
constexpr uint32_t MaxInodesPerGroup = 8192;
constexpr uint32_t MaxTotalInodes = 0xffffffffu;
constexpr uint32_t MinVolumeBlocks = 64;
constexpr uint32_t InodeBytes = 128;
constexpr uint32_t DescriptorBytes = 32;
constexpr uint32_t ScratchWorkingBlocks = 16;
constexpr uint32_t SuperblockBytes = 1024;
constexpr uint32_t RootInode = 2;
constexpr uint32_t LostFoundInode = 11;
constexpr uint32_t ReservedInodes = LostFoundInode;
constexpr uint32_t DirectoryCount = 2;
constexpr uint32_t DirectoryType = 2;
constexpr uint32_t ShortDirentBytes = 12;
constexpr uint32_t SectorBytes = 512;
constexpr uint32_t BitsPerByte = 8;
constexpr int InvalidLayout = -22;
constexpr int WriteFailed = -5;
}

// Choose the largest admissible geometry not exceeding `bytes`. The caller
// stores layout.blocks * 4096 as the BRKVOL data size so the ext2 size and the
// volume size agree exactly (LargeExt2ClassifyHeader requires it).
inline bool BrkvolExt2Plan(uint64_t bytes, uint32_t inodesPerGroup, BrkvolExt2Layout& out)
{
    using namespace brkvol_ext2_detail;
    out = {};
    if (!inodesPerGroup || inodesPerGroup % InodesPerBlock || inodesPerGroup > MaxInodesPerGroup) return false;
    uint64_t blocks = bytes / BrkvolExt2Block;
    if (blocks > MaxVolumeBlocks) blocks = MaxVolumeBlocks;
    const uint64_t tail = blocks % BlocksPerGroup;
    if (tail && tail < BrkvolExt2MinLastGroup && blocks > BlocksPerGroup) blocks -= tail;
    if (blocks < MinVolumeBlocks) return false;
    LargeExt2Geometry g{};
    if (!LargeExt2GeometryMake(uint32_t(blocks), g)) return false;
    out.blocks = uint32_t(blocks);
    out.groups = g.groups;
    out.descriptorBlocks = g.descriptorBlocks;
    out.inodesPerGroup = inodesPerGroup;
    out.inodeTableBlocks = inodesPerGroup * InodeBytes / BrkvolExt2Block;
    if (!out.inodeTableBlocks) out.inodeTableBlocks = 1;
    // Group 0 must hold its metadata plus the two directory blocks.
    const uint64_t group0 = blocks < BlocksPerGroup ? blocks : BlocksPerGroup;
    if (1 + uint64_t(out.descriptorBlocks) + GroupBitmapBlocks + out.inodeTableBlocks + DirectoryCount > group0) return false;
    // The last group must hold at least its bitmaps and inode table.
    const uint32_t last = out.groups - 1;
    const uint64_t lastBlocks = blocks - uint64_t(last) * BlocksPerGroup;
    const uint64_t lastMeta = (LargeExt2HasBackup(last) ? 1 + out.descriptorBlocks : 0) +
                              GroupBitmapBlocks + out.inodeTableBlocks;
    if (lastMeta >= lastBlocks) return false;
    return true;
}

namespace brkvol_ext2_detail {
inline void Put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void Put32(uint8_t* p, uint32_t v) { Put16(p, v); Put16(p + 2, v >> 16); }
inline void Zero(uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; ++i) p[i] = 0; }
inline void SetBit(uint8_t* map, uint32_t bit) { map[bit / BitsPerByte] |= uint8_t(1u << (bit % BitsPerByte)); }

struct GroupPlan {
    uint64_t first, end, blockBitmap, inodeBitmap, inodeTable, used;
};
inline GroupPlan Group(const BrkvolExt2Layout& l, uint32_t g)
{
    GroupPlan p{};
    p.first = uint64_t(g) * BlocksPerGroup;
    p.end = p.first + BlocksPerGroup < l.blocks ? p.first + BlocksPerGroup : l.blocks;
    uint64_t at = p.first + (LargeExt2HasBackup(g) ? 1 + l.descriptorBlocks : 0);
    p.blockBitmap = at++;
    p.inodeBitmap = at++;
    p.inodeTable = at;
    at += l.inodeTableBlocks;
    if (g == 0) at += DirectoryCount;
    p.used = at - p.first;
    return p;
}

inline void Dirent(uint8_t* p, uint32_t inode, uint32_t recLen, const char* name, uint8_t type)
{
    uint32_t n = 0;
    while (name[n]) ++n;
    Put32(p, inode);
    Put16(p + 4, recLen);
    p[6] = uint8_t(n);
    p[7] = type;
    for (uint32_t i = 0; i < n; ++i) p[8 + i] = uint8_t(name[i]);
}

struct DirectoryBlocks {
    uint32_t root, lostFound;
};

inline bool ValidateBrkvolLayout(const BrkvolExt2Layout& l, const uint8_t* scratch, uint32_t scratchBlocks)
{
    if (!scratch || scratchBlocks < ScratchWorkingBlocks + l.descriptorBlocks ||
        !l.blocks || !l.groups || !l.inodesPerGroup) return false;
    const uint64_t inodes = uint64_t(l.inodesPerGroup) * l.groups;
    return inodes <= MaxTotalInodes && inodes >= ReservedInodes;
}

inline uint64_t BuildGroupDescriptorTable(const BrkvolExt2Layout& l, uint8_t* descriptors)
{
    Zero(descriptors, l.descriptorBlocks * BrkvolExt2Block);
    uint64_t freeBlocks = 0;
    for (uint32_t group = 0; group < l.groups; ++group) {
        const GroupPlan plan = Group(l, group);
        uint8_t* descriptor = descriptors + uint64_t(group) * DescriptorBytes;
        const uint64_t groupFree = plan.end - plan.first - plan.used;
        const uint32_t groupFreeInodes = group == 0 ? l.inodesPerGroup - ReservedInodes : l.inodesPerGroup;
        Put32(descriptor, uint32_t(plan.blockBitmap));
        Put32(descriptor + 4, uint32_t(plan.inodeBitmap));
        Put32(descriptor + 8, uint32_t(plan.inodeTable));
        Put16(descriptor + 12, uint32_t(groupFree));
        Put16(descriptor + 14, groupFreeInodes);
        Put16(descriptor + 16, group == 0 ? DirectoryCount : 0);
        freeBlocks += groupFree;
    }
    return freeBlocks;
}

inline void BuildSuperblock(const BrkvolExt2Layout& l, const uint8_t (&uuid)[16],
                            uint32_t now, uint64_t freeBlocks, uint8_t (&sb)[SuperblockBytes])
{
    const uint64_t inodes = uint64_t(l.inodesPerGroup) * l.groups;
    Zero(sb, sizeof sb);
    Put32(sb + 0, uint32_t(inodes));
    Put32(sb + 4, l.blocks);
    Put32(sb + 8, 0);
    Put32(sb + 12, uint32_t(freeBlocks));
    Put32(sb + 16, uint32_t(inodes - ReservedInodes));
    Put32(sb + 20, 0);
    Put32(sb + 24, 2);
    Put32(sb + 28, 2);
    Put32(sb + 32, BlocksPerGroup);
    Put32(sb + 36, BlocksPerGroup);
    Put32(sb + 40, l.inodesPerGroup);
    Put32(sb + 48, now);
    Put16(sb + 54, 0xffff);
    Put16(sb + 56, 0xef53);
    Put16(sb + 58, 1);   // clean
    Put16(sb + 60, 1);   // errors: continue
    Put32(sb + 64, now);
    Put32(sb + 76, 1);   // dynamic revision
    Put32(sb + 84, ReservedInodes);
    Put16(sb + 88, InodeBytes);
    Put32(sb + 96, 2);   // filetype
    Put32(sb + 100, 3);  // sparse_super, large_file
    for (unsigned i = 0; i < 16; ++i) sb[104 + i] = uuid[i];
    const char label[] = "brkvol";
    for (unsigned i = 0; label[i]; ++i) sb[120 + i] = uint8_t(label[i]);
}

template<class Write>
bool WriteGroupSuperblock(const BrkvolExt2Layout& l, uint32_t group, const GroupPlan& plan,
                         const uint8_t (&sb)[SuperblockBytes], uint8_t* descriptors,
                         uint8_t* scratch, Write& write)
{
    if (!LargeExt2HasBackup(group)) return true;
    Zero(scratch, BrkvolExt2Block);
    const uint32_t offset = group == 0 ? SuperblockBytes : 0;
    for (uint32_t i = 0; i < SuperblockBytes; ++i) scratch[offset + i] = sb[i];
    Put16(scratch + offset + 90, group); // s_block_group_nr
    if (!write(plan.first, 1, scratch)) return false;
    for (uint32_t i = 0; i < l.descriptorBlocks; ++i)
        if (!write(plan.first + 1 + i, 1, descriptors + uint64_t(i) * BrkvolExt2Block)) return false;
    return true;
}

template<class Write>
bool WriteGroupBitmaps(const BrkvolExt2Layout& l, uint32_t group,
                      const GroupPlan& plan, uint8_t* scratch, Write& write)
{
    // Mark past-end blocks and inodes allocated so partial groups stay bounded.
    Zero(scratch, BrkvolExt2Block);
    for (uint64_t bit = 0; bit < plan.used; ++bit) SetBit(scratch, uint32_t(bit));
    for (uint64_t bit = plan.end - plan.first; bit < BlocksPerGroup; ++bit) SetBit(scratch, uint32_t(bit));
    if (!write(plan.blockBitmap, 1, scratch)) return false;
    Zero(scratch, BrkvolExt2Block);
    if (group == 0)
        for (uint32_t bit = 0; bit < ReservedInodes; ++bit) SetBit(scratch, bit);
    for (uint32_t bit = l.inodesPerGroup; bit < BrkvolExt2Block * BitsPerByte; ++bit) SetBit(scratch, bit);
    if (!write(plan.inodeBitmap, 1, scratch)) return false;
    return true;
}

inline void InitializeDirectoryInode(uint8_t* inode, uint32_t mode, uint32_t links,
                                     uint32_t now, uint32_t block)
{
    Put16(inode, mode);
    Put32(inode + 4, BrkvolExt2Block);
    Put32(inode + 8, now);
    Put32(inode + 12, now);
    Put32(inode + 16, now);
    Put16(inode + 26, links);
    Put32(inode + 28, BrkvolExt2Block / SectorBytes);
    Put32(inode + 40, block);
}

template<class Write>
bool WriteGroupInodeTable(const BrkvolExt2Layout& l, uint32_t group, const GroupPlan& plan,
                         const DirectoryBlocks& directories, uint32_t now, uint8_t* scratch,
                         Write& write)
{
    constexpr uint32_t RootMode = 040755, LostFoundMode = 040700;
    constexpr uint32_t RootLinks = 3, LostFoundLinks = 2;
    for (uint32_t done = 0; done < l.inodeTableBlocks;) {
        const uint32_t remaining = l.inodeTableBlocks - done;
        const uint32_t count = remaining < ScratchWorkingBlocks ? remaining : ScratchWorkingBlocks;
        Zero(scratch, count * BrkvolExt2Block);
        if (group == 0 && done == 0) {
            InitializeDirectoryInode(scratch + (RootInode - 1) * InodeBytes,
                                     RootMode, RootLinks, now, directories.root);
            InitializeDirectoryInode(scratch + (LostFoundInode - 1) * InodeBytes,
                                     LostFoundMode, LostFoundLinks, now, directories.lostFound);
        }
        if (!write(plan.inodeTable + done, count, scratch)) return false;
        done += count;
    }
    return true;
}

template<class Write>
bool WriteRootDirectories(const DirectoryBlocks& directories, uint8_t* scratch, Write& write)
{
    constexpr uint32_t LostFoundEntryOffset = 2 * ShortDirentBytes;
    Zero(scratch, BrkvolExt2Block);
    Dirent(scratch, RootInode, ShortDirentBytes, ".", DirectoryType);
    Dirent(scratch + ShortDirentBytes, RootInode, ShortDirentBytes, "..", DirectoryType);
    Dirent(scratch + LostFoundEntryOffset, LostFoundInode, BrkvolExt2Block - LostFoundEntryOffset,
           "lost+found", DirectoryType);
    if (!write(directories.root, 1, scratch)) return false;
    Zero(scratch, BrkvolExt2Block);
    Dirent(scratch, LostFoundInode, ShortDirentBytes, ".", DirectoryType);
    Dirent(scratch + ShortDirentBytes, RootInode, BrkvolExt2Block - ShortDirentBytes, "..", DirectoryType);
    if (!write(directories.lostFound, 1, scratch)) return false;
    return true;
}
} // namespace brkvol_ext2_detail

// write(block, count, data) writes `count` consecutive 4 KiB blocks from data
// and returns true on success. Scratch must hold ScratchWorkingBlocks plus
// descriptorBlocks. Returns 0 or a negative errno.
template<class Write>
int BrkvolExt2Format(const BrkvolExt2Layout& l, const uint8_t (&uuid)[16], uint32_t now, uint8_t* scratch,
                     uint32_t scratchBlocks, Write write)
{
    using namespace brkvol_ext2_detail;
    if (!ValidateBrkvolLayout(l, scratch, scratchBlocks)) return InvalidLayout;

    // Keep the descriptors beyond the working area used by writes and inode-table zeroing.
    uint8_t* descriptors = scratch + ScratchWorkingBlocks * BrkvolExt2Block;
    const uint64_t freeBlocks = BuildGroupDescriptorTable(l, descriptors);
    uint8_t sb[SuperblockBytes];
    BuildSuperblock(l, uuid, now, freeBlocks, sb);

    const uint32_t rootBlock = uint32_t(Group(l, 0).inodeTable + l.inodeTableBlocks);
    const DirectoryBlocks directories{rootBlock, rootBlock + 1};
    for (uint32_t group = 0; group < l.groups; ++group) {
        const GroupPlan plan = Group(l, group);
        if (!WriteGroupSuperblock(l, group, plan, sb, descriptors, scratch, write) ||
            !WriteGroupBitmaps(l, group, plan, scratch, write) ||
            !WriteGroupInodeTable(l, group, plan, directories, now, scratch, write))
            return WriteFailed;
    }
    return WriteRootDirectories(directories, scratch, write) ? 0 : WriteFailed;
}

} // namespace brook::cpp_reference
