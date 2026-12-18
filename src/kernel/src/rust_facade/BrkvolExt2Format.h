#pragma once
// C++ facade for brkvol_ext2_format.h, implemented in Rust (rust/kernel/src/file_systems/ext2/
// BrkvolExt2Plan.rs and BrkvolExt2Format.rs, exports in rust/kernel/src/exports/BrkvolExt2Exports.rs;
// task #45). The C++ original stays until the cutover, so the facade lives in brook::rust_facade with
// the original signatures, and cryptvol.cpp is unchanged.
//
// Sans-IO: Rust decides each write and fills the scratch with its bytes; this facade performs the write
// the caller's `write` asks for and reports its result back. No Rust frame is live during the write.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "brook_rust.h"
#include "brkvol_ext2_format.h"

namespace brook::rust_facade {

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

// Matches BrkvolExt2FormatAction in Rust: the step's action field is 0 for a write, 1 when finished.
constexpr uint32_t BrkvolExt2ActionWrite = 0;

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
    constexpr int WriteFailedResult = -5;  // -EIO, as Rust's WriteFailed
    if (scratch) memset(scratch, 0, size_t(scratchBlocks) * BrkvolExt2Block);
    BrookRustBrkvolExt2FormatCursor cursor{};
    for (;;) {
        const BrookRustForeignBytes identity{uuid, sizeof uuid};
        BrookRustForeignBytesMut working{scratch, size_t(scratchBlocks) * BrkvolExt2Block};
        const BrookRustBrkvolExt2FormatStep step = brook_rust_file_systems_brkvol_ext2_format_advance(
            ToRustLayout(l), identity, now, scratchBlocks, cursor, working);
        cursor = step.cursor;
        if (step.action == BrkvolExt2ActionWrite) {
            if (!write(step.block, step.count, scratch + step.data_offset_bytes)) return WriteFailedResult;
            continue;
        }
        return step.result;
    }
}

}  // namespace brook::rust_facade
