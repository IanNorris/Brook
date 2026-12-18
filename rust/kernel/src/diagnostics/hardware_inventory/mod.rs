//! Diagnostics/HardwareInventory: the read-only hardware inventory text (hw_inventory_format.h).
//! The PCI function formatter reads configuration registers through a replayed transcript
//! (HwPciTranscript, task #121, design notes/rust-port/design/123-io-template.md).
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod HwAcpiTables;
#[allow(non_snake_case)]
pub mod HwInventoryNames;
#[allow(non_snake_case)]
pub mod HwPciFunction;
#[allow(non_snake_case)]
pub mod HwPciRegisters;
#[allow(non_snake_case)]
pub mod HwPciTranscript;
#[allow(non_snake_case)]
pub mod HwText;
