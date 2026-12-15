//! The kernel's Rust panic handler: formats the message on the stack and stops
//! the kernel through KernelPanic. Target builds only; host tests use std's.

use core::fmt::Write;
use core::panic::PanicInfo;

use super::BoundedText::BoundedText;
use super::KernelImports::panic_with;

/// Bytes of panic message kept (docs/brook/unsafe-policy.md section 11: at
/// most 1 KiB, so the handler's frame stays small on a 32 KiB kernel stack).
pub const PanicMessageBytes: usize = 512;

/// File name reported when a panic carries no location.
const UnknownPanicFile: &str = "<unknown>";

#[panic_handler]
fn handle_panic(information: &PanicInfo<'_>) -> ! {
    let mut message = BoundedText::<PanicMessageBytes>::new();
    // Formatting into BoundedText cannot fail; a Display impl that fails still
    // leaves the text written so far.
    let _ = write!(message, "{}", information.message());
    match information.location() {
        Some(location) => panic_with(message.as_bytes(), location.file(), location.line()),
        None => panic_with(message.as_bytes(), UnknownPanicFile, 0),
    }
}
