//! Exports of the runtime category. This one proves the Rust to C++ round trip end to end.
#![deny(unsafe_code)]

use crate::runtime::AbiProof::AbiVersion;

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain integers, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_runtime_abi_version() -> u32 {
    AbiVersion
}
