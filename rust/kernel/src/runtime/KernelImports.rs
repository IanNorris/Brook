//! The kernel-log and panic shims Rust calls, each wrapped by a safe function.
//! (The heap imports live with their only user, runtime/Allocator.rs.)
//!
//! One `unsafe extern "C"` block per imported function, each naming its one
//! C++ definition on a FACADE line, so a changed C++ signature re-opens the
//! review of that import only (docs/brook/unsafe-policy.md section 3).

// SAFETY: this declaration matches the definition in rust_runtime.cpp: two
// arguments, a byte pointer and a byte count (`const uint8_t*`, `size_t`),
// returning nothing. The FACADE line hashes that definition, so a changed C++
// signature re-opens this entry. It reads `length` bytes at `text` during the
// call only and keeps no pointer.
// FACADE: src/kernel/src/rust_runtime.cpp#brook_runtime_log
unsafe extern "C" {
    fn brook_runtime_log(text: *const u8, length: usize);
}

// SAFETY: this declaration matches the definition in rust_runtime.cpp: byte
// pointer and count for the message, the same for the file name, and a
// `uint32_t` line; `[[noreturn]]` there and `-> !` here. The FACADE line
// hashes that definition. It reads both texts during the call only.
// FACADE: src/kernel/src/rust_runtime.cpp#brook_runtime_panic
unsafe extern "C" {
    fn brook_runtime_panic(
        message: *const u8,
        message_length: usize,
        file: *const u8,
        file_length: usize,
        line: u32,
    ) -> !;
}

/// Writes `text` to the kernel log (serial, and the TTY once it is ready).
/// Not for interrupt context: the C++ printer is not re-entrant.
pub fn log_bytes(text: &[u8]) {
    // SAFETY: the pointer and length come from one live slice, so they are
    // valid for reads of `text.len()` bytes for this call; the shim reads them
    // only during the call and keeps no pointer.
    unsafe { brook_runtime_log(text.as_ptr(), text.len()) }
}

/// Stops the kernel through KernelPanic with "rust panic: <message> at
/// <file>:<line>". Never returns.
pub fn panic_with(message: &[u8], file: &str, line: u32) -> ! {
    // SAFETY: both pointer and length pairs come from live slices, valid for
    // reads of their lengths for this call; the shim reads them only during the
    // call and never returns, so no borrow outlives it.
    unsafe {
        brook_runtime_panic(
            message.as_ptr(),
            message.len(),
            file.as_ptr(),
            file.len(),
            line,
        )
    }
}
