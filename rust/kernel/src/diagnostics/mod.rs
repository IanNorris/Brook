//! Diagnostics: logging, panic, hardware inventory, the debug bridge and the records that
//! survive a hang (docs/brook/categories.md).
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod Crc32;
pub mod hardware_inventory;
pub mod login_records;
