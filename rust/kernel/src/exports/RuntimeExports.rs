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

/// Test kernels only: panics through a real bounds check, so the boot proves
/// that a Rust panic reaches the panic handler, brook_runtime_panic and
/// KernelPanic with its message and location (scenario rust-panic).
#[cfg(feature = "test-panic-hook")]
// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes no arguments and never returns, so there is no caller
// contract; the brook_rust_test_ prefix keeps it out of kernels without a test hook (objects
// audit), and the crate feature keeps it out of the archive entirely.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_test_runtime_panic() -> ! {
    crate::runtime::Selftest::panic_through_bounds_check()
}
