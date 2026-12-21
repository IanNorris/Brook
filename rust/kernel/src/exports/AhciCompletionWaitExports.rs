//! Value-only AHCI wait protocol. The facade performs each requested I/O call after Rust returns.
#![deny(unsafe_code)]

use crate::storage::ahci_commands::AhciCompletionWait::{
    AhciWaitCursor, AhciWaitStep, advance, begin,
};
use brook_shared::units::Nanoseconds::Nanoseconds;

// SAFETY: unique exported symbol; all arguments and the result are plain values with no loans.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_wait_begin(
    timeout_ticks: u64,
    spin_nanoseconds: u64,
    maximum_polls: u64,
) -> AhciWaitStep {
    begin(
        timeout_ticks,
        Nanoseconds::new(spin_nanoseconds),
        maximum_polls,
    )
}

// SAFETY: unique exported symbol; the cursor contains only integer values and invalid inputs fail closed.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_wait_advance(
    cursor: AhciWaitCursor,
    answer: u64,
) -> AhciWaitStep {
    advance(cursor, answer)
}
