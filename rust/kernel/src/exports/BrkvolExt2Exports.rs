//! Exports of the BRKVOL ext2 format (task #45), for the C++ facade src/kernel/src/rust_facade/
//! BrkvolExt2Format.h. The plan is a value export. The format is sans-IO: the facade performs each
//! write Rust asks for, and lends the scratch and the identity Rust reads and fills.
#![deny(unsafe_code)]

use brook_shared::file_systems::ext2::Ext2OnDiskLayout::IdentifierBytes;
use brook_shared::units::ByteCount::ByteCount;

use crate::file_systems::ext2::BrkvolExt2Format::{
    BrkvolExt2FormatCursor, BrkvolExt2FormatStep, advance, refused,
};
use crate::file_systems::ext2::BrkvolExt2Plan::{BrkvolExt2Layout, BrkvolExt2PlanOutcome, plan};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

/// The README cap on a by-value value that crosses the FFI.
const MaximumStepBytes: usize = 256;
// The cursor and the step cross by value on every call; both must stay under the cap.
const _: () = assert!(size_of::<BrkvolExt2FormatCursor>() <= MaximumStepBytes);
const _: () = assert!(size_of::<BrkvolExt2FormatStep>() <= MaximumStepBytes);

/// The geometry of a BRKVOL data area of `bytes` bytes, with `inodes_per_group` inodes per group.
// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes plain values and returns a value, so no caller contract needs
// upholding; the name is unique among the brook_rust_ exports.
// FACADE: src/kernel/src/rust_facade/BrkvolExt2Format.h#BrkvolExt2Plan
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_brkvol_ext2_plan(
    bytes: ByteCount,
    inodes_per_group: u32,
) -> BrkvolExt2PlanOutcome {
    plan(bytes, inodes_per_group)
}

/// The next step of the format: the write to perform, or the result. `uuid` is the 16-byte identity
/// and `scratch` the caller's `scratch_blocks` blocks, which Rust fills for each write.
///
/// # Safety
/// `uuid` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it points
/// into one live allocation readable for its length of initialized bytes, and nothing writes those
/// bytes until this function returns. `scratch` satisfies the `ForeignBytesMut` contract for this
/// call: if its pointer is non-null, it points into one live allocation of `scratch_blocks * 4096`
/// initialized bytes, which nothing else reads or writes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade named
// below, upholds: it lends the identity and scratch buffers its caller owns, with their exact
// lengths, and is blocked on them for the call.
// FACADE: src/kernel/src/rust_facade/BrkvolExt2Format.h#BrkvolExt2Format
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_brkvol_ext2_format_advance(
    layout: BrkvolExt2Layout,
    uuid: ForeignBytes,
    now: u32,
    scratch_blocks: u32,
    cursor: BrkvolExt2FormatCursor,
    mut scratch: ForeignBytesMut,
) -> BrkvolExt2FormatStep {
    // The identity and the scratch are separate buffers; overlapping lent memory would alias a
    // shared borrow with a mutable one, so the call is refused before either is read.
    if ForeignBoundary::disjoint(&uuid, &scratch).is_err() {
        return refused(cursor);
    }
    // SAFETY: readable_bytes and writable_bytes are sound here because:
    // - validity for each buffer's length of initialized bytes in one allocation, and no other access
    //   during the call: this function's # Safety contract, upheld by the facade, which lends buffers
    //   its own caller owns and is blocked on. The facade zero-fills the scratch before its first call;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by the
    //   conversions; a refused buffer is refused, never read;
    // - the slices borrow `uuid` and `scratch`, by-value parameters, so they cannot outlive this call,
    //   and the two were checked disjoint just above.
    // FACADE: src/kernel/src/rust_facade/BrkvolExt2Format.h#BrkvolExt2Format
    let (uuid_bytes, scratch_bytes) = unsafe {
        (
            ForeignBoundary::readable_bytes(&uuid),
            ForeignBoundary::writable_bytes(&mut scratch),
        )
    };
    let (Ok(uuid_bytes), Ok(scratch_bytes)) = (uuid_bytes, scratch_bytes) else {
        return refused(cursor);
    };
    let Ok(identity) = <&[u8; IdentifierBytes]>::try_from(uuid_bytes) else {
        return refused(cursor);
    };
    advance(
        &layout,
        identity,
        now,
        scratch_blocks,
        cursor,
        scratch_bytes,
    )
}
