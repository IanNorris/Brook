//! The kernel's central runtime: C++ imports, kernel log, panic handler,
//! global allocator, the foreign-buffer conversions and the ABI proof types.
//! Unsafe code is permitted here only, and every site is registered
//! (docs/brook/unsafe-policy.md sections 1 and 3).

#[allow(non_snake_case)]
pub mod AbiProof;
#[allow(non_snake_case)]
pub mod Allocator;
#[allow(non_snake_case)]
pub mod BoundedText;
#[allow(non_snake_case)]
pub mod ForeignBoundary;
#[allow(non_snake_case)]
pub mod ForeignStates;
#[cfg(target_os = "none")]
#[allow(non_snake_case)]
pub mod KernelImports;
#[allow(non_snake_case)]
pub mod KernelLog;
#[cfg(target_os = "none")]
#[allow(non_snake_case)]
mod Panic;
#[allow(non_snake_case)]
pub mod Selftest;
