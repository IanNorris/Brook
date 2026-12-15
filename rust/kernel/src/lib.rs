//! Brook kernel Rust code. Category directories are added by the tasks that first use them.
// Host builds keep std so tests get its panic handler and allocator.
#![cfg_attr(target_os = "none", no_std)]

#[allow(non_snake_case)]
pub mod exports;
#[allow(non_snake_case)]
pub mod memory;
#[allow(non_snake_case)]
pub mod runtime;

// Placeholder so the staticlib links; the runtime task replaces it.
#[cfg(target_os = "none")]
#[panic_handler]
fn panic(_info: &core::panic::PanicInfo) -> ! {
    loop {}
}
