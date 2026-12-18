//! Storage/Trim: planning of ATA TRIM (DATA SET MANAGEMENT) ranges, the Rust twin of
//! src/kernel/src/ssd_trim_plan.h (task #48). Pure planning: the caller does the I/O.
//! Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod TrimAtaPlan;
#[allow(non_snake_case)]
pub mod TrimFreeRuns;
#[allow(non_snake_case)]
pub mod TrimPayloadPlan;
#[allow(non_snake_case)]
pub mod TrimRange;
#[allow(non_snake_case)]
pub mod TrimRequest;
