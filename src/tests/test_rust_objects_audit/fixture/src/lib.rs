//! Audit fixture: clean by default; each feature adds exactly one violation.
#![no_std]

use core::hint::black_box;

#[cfg(not(feature = "big_panic"))]
#[panic_handler]
fn panic(_information: &core::panic::PanicInfo) -> ! {
    loop {}
}

/// A panic handler whose frame is over the 1 KiB panic budget but under the
/// general budget, so only the panic-handler rule can catch it.
#[cfg(feature = "big_panic")]
#[panic_handler]
fn panic(_information: &core::panic::PanicInfo) -> ! {
    let mut message = [0u8; 2048];
    black_box(&mut message);
    loop {}
}

/// Clean export: what a kernel Rust function looks like to the audit.
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_fixture_probe(seed: u32) -> u32 {
    black_box(seed).wrapping_mul(3)
}

/// An f64 computation: on x86_64-unknown-none it becomes soft-float calls.
#[cfg(feature = "float")]
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_fixture_float(seed: u32) -> u32 {
    let scaled = f64::from(black_box(seed)) * black_box(1.5);
    scaled as u32
}

// An x87 instruction in a function (Rust itself cannot emit one on this target).
#[cfg(feature = "x87")]
core::arch::global_asm!(
    ".section .text.brook_rust_fixture_x87,\"ax\",@progbits",
    ".globl brook_rust_fixture_x87",
    ".type brook_rust_fixture_x87,@function",
    "brook_rust_fixture_x87:",
    "fldpi",
    "fstp st(0)",
    "ret",
    ".size brook_rust_fixture_x87, .-brook_rust_fixture_x87",
);

// A thread-local section, as #[thread_local] produces (that attribute is
// nightly-only, so the section is written directly).
#[cfg(feature = "tls")]
core::arch::global_asm!(
    ".section .tbss.brook_fixture_counter,\"awT\",@nobits",
    ".p2align 3",
    "brook_fixture_counter:",
    ".zero 8",
);

/// A C-visible export outside the brook_rust_* namespace.
#[cfg(feature = "foreign_export")]
#[unsafe(no_mangle)]
pub extern "C" fn fixture_unprefixed_export() -> u32 {
    black_box(7)
}

/// A test-only export, allowed only with --test-hooks.
#[cfg(feature = "test_export")]
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_test_fixture_hook() -> u32 {
    black_box(11)
}

/// A frame far beyond the audit's budget.
#[cfg(feature = "big_frame")]
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_fixture_big_frame(seed: u8) -> u8 {
    let mut buffer = [seed; 16384];
    black_box(&mut buffer);
    buffer[100]
}

// A 32-bit absolute relocation, which cannot reach -2 GiB kernel addresses.
#[cfg(feature = "absolute32")]
core::arch::global_asm!(
    ".section .data.brook_fixture_absolute,\"aw\",@progbits",
    ".long brook_rust_fixture_probe",
);

/// A #[global_allocator], so rustc emits its allocator-shim object (which
/// carries .eh_frame the audit must accept) next to clean crate code.
#[cfg(feature = "global_allocator")]
mod allocator {
    extern crate alloc;

    use core::alloc::{GlobalAlloc, Layout};
    use core::hint::black_box;

    struct NoHeap;

    // SAFETY: never hands out memory (alloc always returns null), so no
    // allocation contract can be broken. Fixture only.
    unsafe impl GlobalAlloc for NoHeap {
        unsafe fn alloc(&self, _layout: Layout) -> *mut u8 {
            core::ptr::null_mut()
        }

        unsafe fn dealloc(&self, _block: *mut u8, _layout: Layout) {}
    }

    #[global_allocator]
    static Heap: NoHeap = NoHeap;

    /// Uses the allocator so the shim is linked into the archive's users.
    #[unsafe(no_mangle)]
    pub extern "C" fn brook_rust_fixture_allocates(count: u32) -> u32 {
        let mut values: alloc::vec::Vec<u32> = alloc::vec::Vec::new();
        if values.try_reserve_exact(black_box(count) as usize).is_err() {
            return 0;
        }
        values.extend(0..count);
        values.iter().copied().fold(0, u32::wrapping_add)
    }
}
