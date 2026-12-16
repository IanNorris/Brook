//! Export of the FLUSH CACHE EXT capability check, for the C++ facade
//! src/kernel/src/rust_facade/AtaFlushCapability.h. The identify buffer is lent by C++ as
//! `ForeignBytes`, read only, with the byte count the C++ was given; the answer is a plain bool.
//!
//! A buffer the boundary refuses (null with a length, an impossible length) is answered like a
//! missing one: not capable, which is also what the original answered for a null pointer.
#![deny(unsafe_code)]

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};
use crate::storage::ahci_commands::AtaFlushCapability::supports_flush_ext;

/// Whether the identify answer `identify` advertises a valid FLUSH CACHE EXT.
///
/// # Safety
/// `identify` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `identify.length` initialized bytes, and nothing
/// writes those bytes until this function returns. A null pointer is a missing buffer.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the identify buffer its caller owns, with the caller's size.
// FACADE: src/kernel/src/rust_facade/AtaFlushCapability.h#AtaSupportsFlushExt
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_ata_flush_capability_supports_flush_ext(
    identify: ForeignBytes,
) -> bool {
    let absent = identify.is_absent();
    // SAFETY: readable_bytes is sound here because:
    // - validity for identify.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `identify`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/AtaFlushCapability.h#AtaSupportsFlushExt
    let Ok(buffer) = (unsafe { ForeignBoundary::readable_bytes(&identify) }) else {
        return supports_flush_ext(None);
    };
    supports_flush_ext((!absent).then_some(buffer))
}
