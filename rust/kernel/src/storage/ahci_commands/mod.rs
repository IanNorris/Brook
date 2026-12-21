//! Storage/AhciCommands: pure descriptions of AHCI commands and the checks around them.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod AhciCommandPlan;
#[allow(non_snake_case)]
pub mod AhciCompletionWait;
#[allow(non_snake_case)]
pub mod AhciInterruptHealth;
#[allow(non_snake_case)]
pub mod AhciWriteAdmission;
#[allow(non_snake_case)]
pub mod AtaFlushCapability;
#[allow(non_snake_case)]
pub mod PciMessageSignalledInterrupts;
