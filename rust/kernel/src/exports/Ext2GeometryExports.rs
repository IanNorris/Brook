//! Exports of FileSystems/Ext2 geometry, for the C++ facade src/kernel/src/rust_facade/Ext2Geometry.h
//! (task #44). Value exports take scalars and return a repr(C) result with the status field last.
//! The two exports that read C++ bytes take them as `ForeignBytes`, converted once through
//! `ForeignBoundary`; a buffer the boundary refuses is answered like a missing one.
#![deny(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::{
    Ext2Geometry, Ext2HeaderState, classify_header, geometry_make, group_bounds,
    group_descriptor_valid, has_backup,
};
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2BlockNumber::Ext2BlockNumber;
use brook_shared::units::Ext2GroupCount::Ext2GroupCount;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// The geometry of a store, or the refusal. When `succeeded` is false the fields are zero.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2GeometryMakeResult {
    pub blocks: Ext2BlockCount,
    pub groups: Ext2GroupCount,
    pub descriptor_bytes: ByteCount,
    pub descriptor_blocks: Ext2BlockCount,
    pub succeeded: bool,
}

/// The free blocks of a group. When `succeeded` is false the fields are zero.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2GroupBoundsResult {
    pub first: Ext2BlockNumber,
    pub end: Ext2BlockNumber,
    pub succeeded: bool,
}

/// A classified superblock: the geometry it describes and the state it is in. An `Invalid`
/// outcome carries zero geometry.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2ClassifyHeaderResult {
    pub blocks: Ext2BlockCount,
    pub groups: Ext2GroupCount,
    pub descriptor_bytes: ByteCount,
    pub descriptor_blocks: Ext2BlockCount,
    pub outcome: Ext2HeaderState,
}

const MakeRefused: Ext2GeometryMakeResult = Ext2GeometryMakeResult {
    blocks: Ext2BlockCount::new(0),
    groups: Ext2GroupCount::new(0),
    descriptor_bytes: ByteCount::new(0),
    descriptor_blocks: Ext2BlockCount::new(0),
    succeeded: false,
};

const GroupBoundsRefused: Ext2GroupBoundsResult = Ext2GroupBoundsResult {
    first: Ext2BlockNumber::new(0),
    end: Ext2BlockNumber::new(0),
    succeeded: false,
};

const ClassifyRefused: Ext2ClassifyHeaderResult = Ext2ClassifyHeaderResult {
    blocks: Ext2BlockCount::new(0),
    groups: Ext2GroupCount::new(0),
    descriptor_bytes: ByteCount::new(0),
    descriptor_blocks: Ext2BlockCount::new(0),
    outcome: Ext2HeaderState::Invalid,
};

/// Splits a geometry into the fields a result carries.
fn fields_of(
    geometry: Ext2Geometry,
) -> (Ext2BlockCount, Ext2GroupCount, ByteCount, Ext2BlockCount) {
    (
        geometry.blocks,
        geometry.groups,
        geometry.descriptor_bytes,
        geometry.descriptor_blocks,
    )
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_geometry_make(
    blocks: Ext2BlockCount,
) -> Ext2GeometryMakeResult {
    match geometry_make(blocks) {
        Some(geometry) => {
            let (blocks, groups, descriptor_bytes, descriptor_blocks) = fields_of(geometry);
            Ext2GeometryMakeResult {
                blocks,
                groups,
                descriptor_bytes,
                descriptor_blocks,
                succeeded: true,
            }
        }
        None => MakeRefused,
    }
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes plain values and returns a bool, so there is no caller
// contract to uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_geometry_has_backup(group: Ext2GroupNumber) -> bool {
    has_backup(group)
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes plain values, so there is no caller contract to uphold; the
// name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_geometry_group_bounds(
    blocks: Ext2BlockCount,
    groups: Ext2GroupCount,
    descriptor_bytes: ByteCount,
    descriptor_blocks: Ext2BlockCount,
    group: Ext2GroupNumber,
) -> Ext2GroupBoundsResult {
    let geometry = Ext2Geometry {
        blocks,
        groups,
        descriptor_bytes,
        descriptor_blocks,
    };
    match group_bounds(geometry, group) {
        Some((first, end)) => Ext2GroupBoundsResult {
            first,
            end,
            succeeded: true,
        },
        None => GroupBoundsRefused,
    }
}

/// Classifies a superblock lent by C++. `superblock` must hold exactly one superblock, and
/// `expected_uuid` the 16 identity bytes; `expected_bytes` is the partition's byte size.
///
/// # Safety
/// `superblock` and `expected_uuid` each satisfy the `ForeignBytes` contract for this call: if
/// its pointer is non-null, it points into one live allocation readable for its length of
/// initialized bytes, and nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the superblock and the identity buffer its caller owns, with the
// caller's exact lengths.
// FACADE: src/kernel/src/rust_facade/Ext2Geometry.h#LargeExt2ClassifyHeader
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_ext2_geometry_classify_header(
    superblock: ForeignBytes,
    expected_bytes: ByteCount,
    expected_uuid: ForeignBytes,
) -> Ext2ClassifyHeaderResult {
    // SAFETY: readable_bytes is sound here because:
    // - validity for each buffer's length of initialized bytes in one allocation, and no writes
    //   during the call: this function's # Safety contract, upheld by the facade below, which
    //   lends buffers its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - both slices borrow by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/Ext2Geometry.h#LargeExt2ClassifyHeader
    let (superblock_bytes, uuid_bytes) = unsafe {
        (
            ForeignBoundary::readable_bytes(&superblock),
            ForeignBoundary::readable_bytes(&expected_uuid),
        )
    };
    let (Ok(superblock_bytes), Ok(uuid_bytes)) = (superblock_bytes, uuid_bytes) else {
        return ClassifyRefused;
    };
    let (state, geometry) = classify_header(superblock_bytes, expected_bytes, uuid_bytes);
    match geometry {
        Some(geometry) => {
            let (blocks, groups, descriptor_bytes, descriptor_blocks) = fields_of(geometry);
            Ext2ClassifyHeaderResult {
                blocks,
                groups,
                descriptor_bytes,
                descriptor_blocks,
                outcome: state,
            }
        }
        None => ClassifyRefused,
    }
}

/// Checks one group descriptor lent by C++ against the geometry and inode count.
///
/// # Safety
/// `descriptor` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null,
/// it points into one live allocation readable for its length of initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the descriptor buffer its caller owns, with the caller's length.
// FACADE: src/kernel/src/rust_facade/Ext2Geometry.h#LargeExt2GroupDescriptorValid
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_ext2_geometry_group_descriptor_valid(
    blocks: Ext2BlockCount,
    groups: Ext2GroupCount,
    descriptor_bytes: ByteCount,
    descriptor_blocks: Ext2BlockCount,
    group: Ext2GroupNumber,
    inodes_per_group: u32,
    descriptor: ForeignBytes,
) -> bool {
    // SAFETY: readable_bytes is sound here because:
    // - validity for descriptor.length initialized bytes in one allocation, and no writes during
    //   the call: this function's # Safety contract, upheld by the facade below, which lends the
    //   descriptor its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `descriptor`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/Ext2Geometry.h#LargeExt2GroupDescriptorValid
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&descriptor) }) else {
        return false;
    };
    let geometry = Ext2Geometry {
        blocks,
        groups,
        descriptor_bytes,
        descriptor_blocks,
    };
    group_descriptor_valid(geometry, group, inodes_per_group, bytes)
}
