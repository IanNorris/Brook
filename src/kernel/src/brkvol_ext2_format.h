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

} // namespace brook

// The planner and the formatter are implemented in Rust (task #45, cut over in #60) and reached through
// the facade, which needs the layout type and the block size above. The C++ original is kept as a
// test-only reference in src/tests/rust_parity/reference/brkvol_ext2_format.h.
#include "rust_facade/BrkvolExt2Format.h"
