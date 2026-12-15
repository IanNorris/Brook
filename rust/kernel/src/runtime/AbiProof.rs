//! Types that exist so the generated C header demonstrably carries every shape the port relies on:
//! a prefixed struct, a callback typedef, and explicit size and alignment constants.
//! Concepts: docs/brook/unsafe-policy.md section 2 (naming) and section 7 (size and alignment).
#![forbid(unsafe_code)]

use core::ffi::c_void;
use core::mem::{align_of, size_of};

/// Version of the generated interface header; returned by `brook_rust_runtime_abi_version`.
pub const AbiVersion: u32 = 1;

/// What a callback tells the Rust side to do next (policy section 6). Any other value stops.
pub const CallbackContinue: i32 = 0;
pub const CallbackStop: i32 = 1;

/// A by-value struct crossing the boundary, with every field spelled out so C++ can mirror it.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AbiProofRecord {
    pub identifier: u64,
    pub length_bytes: u32,
    pub flags: u32,
}

/// Callback shape used by every callback-bearing export: opaque context plus a named status.
pub type AbiProofCallback = Option<unsafe extern "C" fn(context: *mut c_void, value: u32) -> i32>;

/// Size and alignment as literals because cbindgen cannot evaluate `size_of`; the assertions below
/// make a layout change that forgets these constants a compile error.
pub const AbiProofRecordBytes: usize = 16;
pub const AbiProofRecordAlignment: usize = 8;

const _: () = assert!(size_of::<AbiProofRecord>() == AbiProofRecordBytes);
const _: () = assert!(align_of::<AbiProofRecord>() == AbiProofRecordAlignment);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn layout_constants_match_the_type() {
        assert_eq!(size_of::<AbiProofRecord>(), AbiProofRecordBytes);
        assert_eq!(align_of::<AbiProofRecord>(), AbiProofRecordAlignment);
    }

    #[test]
    fn callback_statuses_are_distinct() {
        assert_ne!(CallbackContinue, CallbackStop);
    }
}
