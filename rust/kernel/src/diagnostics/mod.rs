//! Diagnostics: logging, panic, hardware inventory, the debug bridge and the records that
//! survive a hang (docs/brook/categories.md).
#![forbid(unsafe_code)]

pub mod debug_bridge;
pub mod hardware_inventory;
pub mod login_records;
pub mod panic_journal;
