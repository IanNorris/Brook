//! Firmware owns the console. Keep all firmware pointers on the C++ side.
//! These two imports are available only during the inventory call, while
//! Boot Services and the initialized console are still live.

use core::panic::PanicInfo;

// SAFETY: matches the C++ shim's UINT8 and void return. Every input is
// valid. The shim uses a local, terminated buffer and tolerates absent ConOut.
// FACADE: src/bootloader/src/boot_variable_inventory.cpp#brook_runtime_loader_character
unsafe extern "C" {
    safe fn brook_runtime_loader_character(character: u8);
}

// SAFETY: the C++ shim takes no arguments and calls the loader's noreturn
// Halt, which prints even in quiet mode and never unwinds across this ABI.
// FACADE: src/bootloader/src/boot_variable_inventory.cpp#brook_runtime_loader_panic
unsafe extern "C" {
    safe fn brook_runtime_loader_panic() -> !;
}

pub(super) fn announce_inventory() {
    for &character in b"Brook Rust inventory loader ready\r\n" {
        brook_runtime_loader_character(character);
    }

    // A failed assertion exercises the actual handler on the OVMF test image.
    #[cfg(feature = "test-panic-hook")]
    assert!(!core::hint::black_box(true), "inventory panic test");
}

#[panic_handler]
fn handle_panic(_: &PanicInfo<'_>) -> ! {
    // No allocation, formatting, or second attempt at the failing operation.
    brook_runtime_loader_panic()
}
