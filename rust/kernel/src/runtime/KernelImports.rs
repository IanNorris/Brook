//! The kernel's C++ functions that Rust calls, each wrapped by a safe function.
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

// SAFETY: this declaration matches heap.h: `extern "C" void* kmalloc(uint64_t
// size)`; usize is 64 bits on x86_64. It returns null or a 64-byte-aligned
// block of at least `size` bytes that the caller owns.
// FACADE: src/kernel/src/memory/heap.h#kmalloc
unsafe extern "C" {
    fn kmalloc(size: u64) -> *mut u8;
}

// SAFETY: this declaration matches heap.h: `extern "C" void kfree(void* ptr)`.
// It accepts null or a pointer returned by kmalloc or krealloc and not yet
// freed.
// FACADE: src/kernel/src/memory/heap.h#kfree
unsafe extern "C" {
    fn kfree(block: *mut u8);
}

// SAFETY: this declaration matches heap.h: `extern "C" void* krealloc(void*
// ptr, uint64_t newSize)`. On success the old block is freed (or reused) and
// the first min(old, new) bytes are kept; on failure it returns null and the
// old block is untouched.
// FACADE: src/kernel/src/memory/heap.h#krealloc
unsafe extern "C" {
    fn krealloc(block: *mut u8, new_size: u64) -> *mut u8;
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

/// Allocates `size` bytes, 64-byte aligned, from the kernel heap. Returns null
/// on failure or for size 0. Never call in an ISR, NMI or #DF context.
pub fn heap_allocate(size: usize) -> *mut u8 {
    // SAFETY: kmalloc accepts any size (0 and oversized requests return null)
    // and dereferences no argument, so every call is sound.
    unsafe { kmalloc(size as u64) }
}

/// Returns a block to the kernel heap.
///
/// # Safety
/// `block` is null or was returned by `heap_allocate`/`heap_reallocate` and
/// not freed since, and nothing uses it after this call.
// SAFETY: unsafe because kfree needs a live block the caller owns, which only
// the caller can vouch for (# Safety above).
pub unsafe fn heap_free(block: *mut u8) {
    // SAFETY: the caller guarantees `block` is null or a live heap block it
    // owns (see # Safety), which is exactly what kfree accepts.
    unsafe { kfree(block) }
}

/// Resizes a heap block to `new_size` bytes (64-byte aligned), keeping its
/// leading bytes. Returns null on failure, leaving `block` valid and unchanged.
///
/// # Safety
/// `block` is null or a live block from `heap_allocate`/`heap_reallocate`
/// that the caller owns; on success it must not be used again. `new_size` is
/// not 0 (krealloc would free the block and return null, which looks like a
/// failure that kept it).
// SAFETY: unsafe because krealloc needs a live block the caller owns and a
// non-zero size, which only the caller can vouch for (# Safety above).
pub unsafe fn heap_reallocate(block: *mut u8, new_size: usize) -> *mut u8 {
    // SAFETY: the caller guarantees `block` is null or a live heap block it
    // owns and that `new_size` is not 0 (see # Safety); krealloc then either
    // returns a new block or null with `block` untouched.
    unsafe { krealloc(block, new_size as u64) }
}
