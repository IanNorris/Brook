//! Exports of the runtime category. This one proves the Rust to C++ round trip end to end.
#![deny(unsafe_code)]

use crate::runtime::AbiProof::AbiVersion;
use crate::runtime::Selftest::run_selftest;

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain integers, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_runtime_abi_version() -> u32 {
    AbiVersion
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes no arguments and returns a plain integer, so there is no
// caller contract to uphold; the name is unique among the brook_rust_ exports. It allocates, so
// C++ calls it only from thread context (KernelMain), never from an ISR.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_runtime_selftest() -> i32 {
    run_selftest() as i32
}
