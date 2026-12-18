//! Code shared by the kernel and the loader. Must stay free of `unsafe`.
#![no_std]
#![forbid(unsafe_code)]

pub mod file_systems;
pub mod storage;
pub mod units;
pub mod utilities;
