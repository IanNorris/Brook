#![deny(unsafe_code)]

// SAFETY: the inventory diagnostic is the sole user of this unique C symbol.
// The entry point takes no arguments and returns no borrowed state.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_loader_inventory_announce() {
    crate::runtime::announce_inventory();
}
