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

namespace brook {

struct BrkvolExt2Layout {
    uint32_t blocks = 0, groups = 0, inodesPerGroup = 0, inodeTableBlocks = 0, descriptorBlocks = 0;
};

constexpr uint32_t BrkvolExt2Block = 4096;
constexpr uint32_t BrkvolExt2MinLastGroup = 256; // blocks; smaller tails are dropped

// Choose the largest admissible geometry not exceeding `bytes`. The caller
// stores layout.blocks * 4096 as the BRKVOL data size so the ext2 size and the
// volume size agree exactly (LargeExt2ClassifyHeader requires it).
inline bool BrkvolExt2Plan(uint64_t bytes, uint32_t inodesPerGroup, BrkvolExt2Layout& out)
{
    out = {};
    if (!inodesPerGroup || inodesPerGroup % 32 || inodesPerGroup > 8192) return false;
    uint64_t blocks = bytes / BrkvolExt2Block;
    if (blocks > uint64_t(4096) * 32768) blocks = uint64_t(4096) * 32768;
    if (blocks % 32768 && blocks % 32768 < BrkvolExt2MinLastGroup && blocks > 32768) blocks -= blocks % 32768;
    if (blocks < 64) return false;
    LargeExt2Geometry g{};
    if (!LargeExt2GeometryMake(uint32_t(blocks), g)) return false;
    out.blocks = uint32_t(blocks);
    out.groups = g.groups;
    out.descriptorBlocks = g.descriptorBlocks;
    out.inodesPerGroup = inodesPerGroup;
    out.inodeTableBlocks = inodesPerGroup * 128 / BrkvolExt2Block;
    if (!out.inodeTableBlocks) out.inodeTableBlocks = 1;
    // Group 0 must hold its metadata plus the two directory blocks.
    const uint64_t group0 = blocks < 32768 ? blocks : 32768;
    if (1 + uint64_t(out.descriptorBlocks) + 2 + out.inodeTableBlocks + 2 > group0) return false;
    // The last group must hold at least its bitmaps and inode table.
    const uint32_t last = out.groups - 1;
    const uint64_t lastBlocks = blocks - uint64_t(last) * 32768;
    const uint64_t lastMeta = (LargeExt2HasBackup(last) ? 1 + out.descriptorBlocks : 0) + 2 + out.inodeTableBlocks;
    if (lastMeta >= lastBlocks) return false;
    return true;
}

namespace brkvol_ext2_detail {
inline void Put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void Put32(uint8_t* p, uint32_t v) { Put16(p, v); Put16(p + 2, v >> 16); }
inline void Zero(uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; ++i) p[i] = 0; }
inline void SetBit(uint8_t* map, uint32_t bit) { map[bit / 8] |= uint8_t(1u << (bit % 8)); }

struct GroupPlan {
    uint64_t first, end, blockBitmap, inodeBitmap, inodeTable, used;
};
inline GroupPlan Group(const BrkvolExt2Layout& l, uint32_t g)
{
    GroupPlan p{};
    p.first = uint64_t(g) * 32768;
    p.end = p.first + 32768 < l.blocks ? p.first + 32768 : l.blocks;
    uint64_t at = p.first + (LargeExt2HasBackup(g) ? 1 + l.descriptorBlocks : 0);
    p.blockBitmap = at++;
    p.inodeBitmap = at++;
    p.inodeTable = at;
    at += l.inodeTableBlocks;
    if (g == 0) at += 2; // root and lost+found directory blocks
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
} // namespace brkvol_ext2_detail

// write(block, count, data) writes `count` consecutive 4 KiB blocks from data
// (count * 4096 bytes) and returns true on success. scratch must hold at least
// 16 + descriptorBlocks blocks (at most 48 blocks, 192 KiB). Returns 0 or a
// negative errno.
template<class Write>
int BrkvolExt2Format(const BrkvolExt2Layout& l, const uint8_t (&uuid)[16], uint32_t now, uint8_t* scratch,
                     uint32_t scratchBlocks, Write write)
{
    using namespace brkvol_ext2_detail;
    if (!scratch || scratchBlocks < 16 + l.descriptorBlocks || !l.blocks || !l.groups || !l.inodesPerGroup) return -22;
    const uint32_t B = BrkvolExt2Block;
    const uint64_t inodes = uint64_t(l.inodesPerGroup) * l.groups;
    if (inodes > 0xffffffffu || inodes < 11) return -22;

    // ---- descriptor table and totals ----
    const uint32_t gdtBytes = l.descriptorBlocks * B;
    // At most 4096 groups * 32 bytes = 32 blocks, kept after the 16-block
    // working area so inode-table zeroing never overwrites it.
    uint8_t* gdt = scratch + 16 * B;
    Zero(gdt, gdtBytes);
    uint64_t freeBlocks = 0;
    const GroupPlan g0 = Group(l, 0);
    const uint32_t rootBlock = uint32_t(g0.inodeTable + l.inodeTableBlocks);
    const uint32_t lostBlock = rootBlock + 1;
    for (uint32_t g = 0; g < l.groups; ++g) {
        const GroupPlan p = Group(l, g);
        uint8_t* d = gdt + uint64_t(g) * 32;
        const uint64_t groupFree = (p.end - p.first) - p.used;
        const uint32_t groupFreeInodes = g == 0 ? l.inodesPerGroup - 11 : l.inodesPerGroup;
        Put32(d, uint32_t(p.blockBitmap));
        Put32(d + 4, uint32_t(p.inodeBitmap));
        Put32(d + 8, uint32_t(p.inodeTable));
        Put16(d + 12, uint32_t(groupFree));
        Put16(d + 14, groupFreeInodes);
        Put16(d + 16, g == 0 ? 2 : 0);
        freeBlocks += groupFree;
    }

    // ---- superblock template (1024 bytes) ----
    uint8_t sb[1024];
    Zero(sb, sizeof sb);
    Put32(sb + 0, uint32_t(inodes));
    Put32(sb + 4, l.blocks);
    Put32(sb + 8, 0);
    Put32(sb + 12, uint32_t(freeBlocks));
    Put32(sb + 16, uint32_t(inodes - 11));
    Put32(sb + 20, 0);
    Put32(sb + 24, 2);
    Put32(sb + 28, 2);
    Put32(sb + 32, 32768);
    Put32(sb + 36, 32768);
    Put32(sb + 40, l.inodesPerGroup);
    Put32(sb + 48, now);
    Put16(sb + 54, 0xffff);
    Put16(sb + 56, 0xef53);
    Put16(sb + 58, 1);   // clean
    Put16(sb + 60, 1);   // errors: continue
    Put32(sb + 64, now);
    Put32(sb + 76, 1);   // dynamic revision
    Put32(sb + 84, 11);
    Put16(sb + 88, 128);
    Put32(sb + 96, 2);   // filetype
    Put32(sb + 100, 3);  // sparse_super, large_file
    for (unsigned i = 0; i < 16; ++i) sb[104 + i] = uuid[i];
    const char label[] = "brkvol";
    for (unsigned i = 0; label[i]; ++i) sb[120 + i] = uint8_t(label[i]);

    for (uint32_t g = 0; g < l.groups; ++g) {
        const GroupPlan p = Group(l, g);
        // Superblock + descriptor copies.
        if (LargeExt2HasBackup(g)) {
            uint8_t* block = scratch;
            Zero(block, B);
            const uint32_t at = g == 0 ? 1024 : 0;
            for (unsigned i = 0; i < 1024; ++i) block[at + i] = sb[i];
            Put16(block + at + 90, g); // s_block_group_nr
            if (!write(p.first, 1, block)) return -5;
            for (uint32_t i = 0; i < l.descriptorBlocks; ++i)
                if (!write(p.first + 1 + i, 1, gdt + uint64_t(i) * B)) return -5;
        }
        // Block bitmap: metadata used, padding past the group end set.
        uint8_t* map = scratch;
        Zero(map, B);
        for (uint64_t b = 0; b < p.used; ++b) SetBit(map, uint32_t(b));
        for (uint64_t b = p.end - p.first; b < 32768; ++b) SetBit(map, uint32_t(b));
        if (!write(p.blockBitmap, 1, map)) return -5;
        // Inode bitmap: reserved inodes 1..11 in group 0; padding set.
        Zero(map, B);
        if (g == 0) for (uint32_t i = 0; i < 11; ++i) SetBit(map, i);
        for (uint32_t i = l.inodesPerGroup; i < B * 8; ++i) SetBit(map, i);
        if (!write(p.inodeBitmap, 1, map)) return -5;
        // Inode table: zero, except root (2) and lost+found (11) in group 0.
        const uint32_t chunk = 16;
        for (uint32_t done = 0; done < l.inodeTableBlocks;) {
            const uint32_t n = l.inodeTableBlocks - done < chunk ? l.inodeTableBlocks - done : chunk;
            Zero(scratch, n * B);
            if (g == 0 && done == 0) {
                auto dir = [&](uint32_t ino, uint32_t mode, uint32_t links, uint32_t block) {
                    uint8_t* in = scratch + (ino - 1) * 128;
                    Put16(in + 0, mode);
                    Put32(in + 4, B);
                    Put32(in + 8, now);
                    Put32(in + 12, now);
                    Put32(in + 16, now);
                    Put16(in + 26, links);
                    Put32(in + 28, B / 512);
                    Put32(in + 40, block);
                };
                dir(2, 040755, 3, rootBlock);
                dir(11, 040700, 2, lostBlock);
            }
            if (!write(p.inodeTable + done, n, scratch)) return -5;
            done += n;
        }
    }

    // Root directory: ".", "..", "lost+found".
    uint8_t* block = scratch;
    Zero(block, B);
    Dirent(block, 2, 12, ".", 2);
    Dirent(block + 12, 2, 12, "..", 2);
    Dirent(block + 24, 11, B - 24, "lost+found", 2);
    if (!write(rootBlock, 1, block)) return -5;
    Zero(block, B);
    Dirent(block, 11, 12, ".", 2);
    Dirent(block + 12, 2, B - 12, "..", 2);
    if (!write(lostBlock, 1, block)) return -5;
    return 0;
}

} // namespace brook
