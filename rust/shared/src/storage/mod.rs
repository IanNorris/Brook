//! Storage code shared by the kernel and the loader: block devices, partitions, AHCI and TRIM
//! (docs/brook/categories.md).
#![forbid(unsafe_code)]

pub mod partitions;
