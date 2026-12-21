//! Storage: block devices, partitions, AHCI and TRIM (docs/brook/categories.md).
#![forbid(unsafe_code)]

pub mod ahci_commands;
pub mod partitions;
pub mod trim;
pub mod volume_identification;
