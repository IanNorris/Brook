//! Only the non-shipping boot-variable inventory diagnostic links this crate.
//! Its single call runs between ConsoleInit and ExitBootServices.
#![cfg_attr(target_os = "uefi", no_std)]

#[cfg(target_os = "uefi")]
mod exports;
#[cfg(target_os = "uefi")]
mod runtime;
