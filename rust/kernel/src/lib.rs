//! Brook kernel Rust code. Category directories are added by the tasks that first use them.
// Host builds keep std so tests get its panic handler and allocator.
#![cfg_attr(target_os = "none", no_std)]

extern crate alloc;

pub mod diagnostics;
#[allow(non_snake_case)]
pub mod exports;
pub mod file_systems;
pub mod firmware;
pub mod input;
#[allow(non_snake_case)]
pub mod memory;
pub mod networking;
pub mod processes;
#[allow(non_snake_case)]
pub mod runtime;
pub mod security;
pub mod storage;
