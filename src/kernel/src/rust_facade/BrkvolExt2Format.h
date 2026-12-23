#pragma once
// C++ facade for brkvol_ext2_format.h, implemented in Rust (rust/kernel/src/file_systems/ext2/
// BrkvolExt2Plan.rs and BrkvolExt2Format.rs, exports in rust/kernel/src/exports/BrkvolExt2Exports.rs;
// task #45, cut over in #60). The facade lives in brook::rust_facade with the original signatures; the
// names are exported to brook at the end of this file, so cryptvol.cpp is unchanged.
//
// Sans-IO: Rust decides each write and fills the scratch with its bytes; this facade performs the write
// the caller's `write` asks for and reports its result back. No Rust frame is live during the write.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "brook_rust.h"
#include "brkvol_ext2_format.h"

namespace brook::rust_facade {

// The C++ block size is the Rust block size; the generated header names the Rust constants, so a
// drift in either fails here, not at a write.
static_assert(BrkvolExt2Block == BrookRustBlockBytes, "BRKVOL block size must match the Rust format");
// The cursor and the step cross by value on every call, so both stay under the 256-byte cap.
static_assert(sizeof(BrookRustBrkvolExt2FormatCursor) <= 256, "cursor exceeds the FFI value cap");
static_assert(sizeof(BrookRustBrkvolExt2FormatStep) <= 256, "step exceeds the FFI value cap");

// Rust's count newtypes cross the boundary as their plain integers.
inline BrkvolExt2Layout FromRustLayout(const BrookRustBrkvolExt2Layout& layout) {
    BrkvolExt2Layout out{};
    out.blocks = layout.blocks;
    out.groups = layout.groups;
    out.inodesPerGroup = layout.inodes_per_group;
    out.inodeTableBlocks = layout.inode_table_blocks;
    out.descriptorBlocks = layout.descriptor_blocks;
    return out;
}

inline BrookRustBrkvolExt2Layout ToRustLayout(const BrkvolExt2Layout& layout) {
    BrookRustBrkvolExt2Layout out{};
    out.blocks = layout.blocks;
    out.groups = layout.groups;
    out.inodes_per_group = layout.inodesPerGroup;
    out.inode_table_blocks = layout.inodeTableBlocks;
    out.descriptor_blocks = layout.descriptorBlocks;
    return out;
}

// The geometry of a data area of `bytes` bytes, as the original plans it. `out` is always written: a
// refused plan may still carry the fields it had reached, exactly as the original leaves them.
inline bool BrkvolExt2Plan(uint64_t bytes, uint32_t inodesPerGroup, BrkvolExt2Layout& out) {
    const BrookRustBrkvolExt2PlanOutcome outcome =
        brook_rust_file_systems_brkvol_ext2_plan(bytes, inodesPerGroup);
    out = FromRustLayout(outcome.layout);
    return outcome.succeeded;
}

// Formats `l` over the caller's `scratch` (scratchBlocks blocks), calling `write(block, count, data)` for
// each block write, in the original's order, until the format finishes or a write fails. The scratch is
// zero-filled on entry, so every byte Rust reads is initialised memory. A failed write returns -EIO
// (WriteFailed in Rust) at once; the caller must not retry it.
template<class Write>
int BrkvolExt2Format(const BrkvolExt2Layout& l, const uint8_t (&uuid)[16], uint32_t now, uint8_t* scratch,
                     uint32_t scratchBlocks, Write write) {
    // Bound every possible write: one superblock plus descriptor blocks, two bitmaps and
    // the inode-table chunks per group, then two directory writes and the terminal step.
    // These bound the C++ template's own writes per group and at the end, so the loop below cannot
    // run unbounded; the Rust stage walk writes the same sequence.
    constexpr uint64_t FixedGroupWrites = 3;
    constexpr uint64_t FinalSteps = 3;
    const uint64_t inodeChunks = (uint64_t(l.inodeTableBlocks) + BrookRustScratchWorkingBlocks - 1)
        / BrookRustScratchWorkingBlocks;
    const uint64_t groupWrites = uint64_t(l.descriptorBlocks) + FixedGroupWrites + inodeChunks;
    if (uint64_t(l.groups) > (~uint64_t{0} - FinalSteps) / groupWrites) return BrookRustInvalidLayout;
    const uint64_t maximumSteps = uint64_t(l.groups) * groupWrites + FinalSteps;
    // The zero-fill is for Rust's reads, which may touch any scratch byte before its first write, so
    // those bytes must be initialised. The C++ original leaves the scratch untouched, but its only
    // caller, cryptvol.cpp, reads nothing from the scratch after the format: it frees the scratch
    // once the format returns, and reads only what each write passes to `write`.
    if (scratch) memset(scratch, 0, size_t(scratchBlocks) * BrkvolExt2Block);
    BrookRustBrkvolExt2FormatCursor cursor{};
    for (uint64_t steps = 0; steps < maximumSteps; ++steps) {
        const BrookRustForeignBytes identity{uuid, sizeof uuid};
        BrookRustForeignBytesMut working{scratch, size_t(scratchBlocks) * BrkvolExt2Block};
        const BrookRustBrkvolExt2FormatStep step = brook_rust_file_systems_brkvol_ext2_format_advance(
            ToRustLayout(l), identity, now, scratchBlocks, cursor, working);
        cursor = step.cursor;
        if (step.action == BrookRustBrkvolExt2FormatAction_Write) {
            if (!write(step.block, step.count, scratch + step.data_offset_bytes)) return BrookRustWriteFailed;
            continue;
        }
        return step.result;
    }
    return BrookRustInvalidLayout;
}

}  // namespace brook::rust_facade

namespace brook {
using rust_facade::BrkvolExt2Plan;
using rust_facade::BrkvolExt2Format;
}  // namespace brook
