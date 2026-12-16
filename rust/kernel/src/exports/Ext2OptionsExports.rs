//! Exports of FileSystems/Ext2 option parsing, for the C++ facade
//! src/kernel/src/rust_facade/Ext2Options.h. The reference pointer-bearing export (#102): bytes
//! lent by C++ as `ForeignBytes`, converted once through `ForeignBoundary`.
#![deny(unsafe_code)]

use crate::file_systems::ext2::Ext2Options::{OptionBounds, parse_bounded_option_or};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// Parses the option text in `value` as a decimal in `low..=high`; returns `fallback` for anything
/// else, including a buffer the boundary refuses (null with a non-zero length).
///
/// # Safety
/// `value` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `value.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's option buffer with the caller's exact length.
// FACADE: src/kernel/src/rust_facade/Ext2Options.h#Ext2ParseBounded
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_file_systems_ext2_options_parse_bounded(
    value: ForeignBytes,
    low: u32,
    high: u32,
    fallback: u32,
) -> u32 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for value.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   option buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `value`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/Ext2Options.h#Ext2ParseBounded
    let Ok(text) = (unsafe { ForeignBoundary::readable_bytes(&value) }) else {
        return fallback;
    };
    parse_bounded_option_or(text, OptionBounds { low, high }, fallback)
}
