//! Exports of FileSystems/Ext2 TRIM planning, for the C++ facade src/kernel/src/rust_facade/Ext2TrimPlan.h
//! (task #48). The scan is sans-IO: the facade reads the disk and emits the runs, and asks this module
//! what to do next. Buffers the facade lends are read-only; C++ zero-fills its scan scratch first.
#![deny(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2Geometry::Ext2Geometry;
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::Ext2BlockCount::Ext2BlockCount;
use brook_shared::units::Ext2GroupCount::Ext2GroupCount;
use brook_shared::units::Ext2GroupNumber::Ext2GroupNumber;

use crate::file_systems::ext2::Ext2TrimGroup::{Ext2TrimGroup, validate_group};
use crate::file_systems::ext2::Ext2TrimScan::{
    Ext2TrimAdvance, Ext2TrimScanCursor, advance, begin,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};
use crate::storage::trim::TrimRange::TrimRange;

// Fixed facade dimensions checked against the single admitted profile. Literal ABI values keep
// the generated C macros self-contained rather than referring to unexported associated constants.
pub const Ext2TrimBitmapBytes: usize = 4096;
pub const Ext2TrimDescriptorBytes: usize = 32;
pub const Ext2TrimUuidBytes: usize = 16;
const _: () = assert!(
    Ext2TrimBitmapBytes
        == brook_shared::file_systems::ext2::Ext2OnDiskLayout::ClassicProfile::BlockBytes
);
const _: () = assert!(
    Ext2TrimDescriptorBytes
        == brook_shared::file_systems::ext2::Ext2OnDiskLayout::ClassicProfile::DescriptorBytes
);
const _: () = assert!(
    Ext2TrimUuidBytes == brook_shared::file_systems::ext2::Ext2OnDiskLayout::IdentifierBytes
);

/// One group's check. When `succeeded` is false the plan is the empty plan.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2TrimValidateResult {
    pub plan: Ext2TrimGroup,
    pub succeeded: bool,
}

const MaximumStepBytes: usize = 256;
const _: () = assert!(size_of::<Ext2TrimValidateResult>() <= MaximumStepBytes);

const ValidateRefused: Ext2TrimValidateResult = Ext2TrimValidateResult {
    plan: Ext2TrimGroup::empty(),
    succeeded: false,
};

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes plain values and returns a cursor by value, so there is no
// caller contract to uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_trim_scan_begin(
    partition: TrimRange,
    minimum_blocks: u32,
) -> Ext2TrimScanCursor {
    begin(partition, minimum_blocks)
}

/// Checks one group of a classic ext2 partition, with the descriptor and both bitmaps lent by C++.
///
/// # Safety
/// `descriptor`, `disk` and `cached` each satisfy the `ForeignBytes` contract for this call: if its
/// pointer is non-null, it points into one live allocation readable for its length of initialized
/// bytes, and nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the descriptor and the two bitmap buffers its caller owns, with
// their exact lengths.
// FACADE: src/kernel/src/rust_facade/Ext2TrimPlan.h#Ext2TrimValidateGroup
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_ext2_trim_validate_group(
    blocks: Ext2BlockCount,
    groups: Ext2GroupCount,
    descriptor_bytes: ByteCount,
    descriptor_blocks: Ext2BlockCount,
    partition: TrimRange,
    group: Ext2GroupNumber,
    inodes_per_group: u32,
    descriptor: ForeignBytes,
    disk: ForeignBytes,
    cached: ForeignBytes,
) -> Ext2TrimValidateResult {
    // SAFETY: readable_bytes is sound here because:
    // - validity for each buffer's length of initialized bytes in one allocation, and no writes
    //   during the call: this function's # Safety contract, upheld by the facade, which lends
    //   buffers its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slices borrow by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/Ext2TrimPlan.h#Ext2TrimValidateGroup
    let (descriptor_slice, disk_slice, cached_slice) = unsafe {
        (
            ForeignBoundary::readable_bytes(&descriptor),
            ForeignBoundary::readable_bytes(&disk),
            ForeignBoundary::readable_bytes(&cached),
        )
    };
    let (Ok(descriptor_slice), Ok(disk_slice), Ok(cached_slice)) =
        (descriptor_slice, disk_slice, cached_slice)
    else {
        return ValidateRefused;
    };
    let geometry = Ext2Geometry {
        blocks,
        groups,
        descriptor_bytes,
        descriptor_blocks,
    };
    match validate_group(
        geometry,
        partition,
        group,
        inodes_per_group,
        descriptor_slice,
        disk_slice,
        cached_slice,
    ) {
        Some(plan) => Ext2TrimValidateResult {
            plan,
            succeeded: true,
        },
        None => ValidateRefused,
    }
}

/// The next step of a scan, given the caller's buffers: the superblock (1024 bytes), the descriptor
/// (32 bytes), the block bitmap (4096 bytes) and the 16-byte identity, each lent at its full size.
///
/// # Safety
/// Each of the four buffers satisfies the `ForeignBytes` contract for this call: if its pointer is
/// non-null, it points into one live allocation readable for its length of initialized bytes, and
/// nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the four scan buffers its caller owns, with their exact lengths,
// and only reads the disk between two calls.
// FACADE: src/kernel/src/rust_facade/Ext2TrimPlan.h#Ext2TrimScanClean
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_ext2_trim_scan_advance(
    cursor: Ext2TrimScanCursor,
    superblock: ForeignBytes,
    descriptor: ForeignBytes,
    bitmap: ForeignBytes,
    uuid: ForeignBytes,
) -> Ext2TrimAdvance {
    // SAFETY: readable_bytes is sound here because:
    // - validity for each buffer's length of initialized bytes in one allocation, and no writes
    //   during the call: this function's # Safety contract, upheld by the facade, which lends its
    //   scan scratch and identity buffers and is blocked on them;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes; a refused buffer reads as empty, which every step refuses;
    // - the slices borrow by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/Ext2TrimPlan.h#Ext2TrimScanClean
    let (superblock_bytes, descriptor_bytes, bitmap_bytes, uuid_bytes) = unsafe {
        (
            ForeignBoundary::readable_bytes(&superblock),
            ForeignBoundary::readable_bytes(&descriptor),
            ForeignBoundary::readable_bytes(&bitmap),
            ForeignBoundary::readable_bytes(&uuid),
        )
    };
    advance(
        cursor,
        superblock_bytes.unwrap_or(&[]),
        descriptor_bytes.unwrap_or(&[]),
        bitmap_bytes.unwrap_or(&[]),
        uuid_bytes.unwrap_or(&[]),
    )
}
