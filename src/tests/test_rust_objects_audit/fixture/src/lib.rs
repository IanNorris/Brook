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

// A private function ThinLTO promotes to a global `<mangled>.llvm.<n>` symbol: `outer` is inlined
// into two exports in other codegen units, and the `inner` it calls stays behind in its own unit
// (#116; built at opt-level 1 with 16 units, like kernel-dev). Clean: the audit must accept it.
#[cfg(feature = "promoted_local")]
mod promoted {
    use core::hint::black_box;

    #[inline(never)]
    fn inner(value: u32) -> u32 {
        black_box(value).rotate_left(5) ^ 0x5a5a
    }

    pub(crate) fn outer(value: u32) -> u32 {
        inner(value).wrapping_add(1)
    }
}

#[cfg(feature = "promoted_local")]
mod first_caller {
    #[unsafe(no_mangle)]
    pub extern "C" fn brook_rust_fixture_first(seed: u32) -> u32 {
        super::promoted::outer(seed)
    }
}

#[cfg(feature = "promoted_local")]
mod second_caller {
    #[unsafe(no_mangle)]
    pub extern "C" fn brook_rust_fixture_second(seed: u32) -> u32 {
        super::promoted::outer(seed ^ 7)
    }
}
