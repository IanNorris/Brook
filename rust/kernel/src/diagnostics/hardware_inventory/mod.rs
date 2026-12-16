//! Diagnostics/HardwareInventory: the read-only hardware inventory text (hw_inventory_format.h).
//! The PCI function formatter, which reads configuration registers through a callback, follows in
//! task #121 once the callback ABI exists.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod HwAcpiTables;
#[allow(non_snake_case)]
pub mod HwInventoryNames;
#[allow(non_snake_case)]
pub mod HwText;
