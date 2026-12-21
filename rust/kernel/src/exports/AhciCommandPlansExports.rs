//! Exports of Storage/AhciCommands, for the C++ facade src/kernel/src/rust_facade/AhciCommandPlans.h.
//! Value exports: scalars and by-value `repr(C)` structs in, a `repr(C)` result out.
//!
//! The C++ planners differ in what they leave in the caller's plan after a failure, so each result
//! says what the facade must do:
//! * `plan_dma` writes the caller's plan only on success (the other fields keep their values);
//! * `plan_identify`, `plan_read`, `plan_write` and `plan_flush` always overwrite it, and on failure
//!   the result's plan is all zero, as the C++ started from `out = {}`;
//! * `msi_registers` writes its layout only on success.
#![deny(unsafe_code)]

use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::LogicalBlockAddress::LogicalBlockAddress;
use brook_shared::units::PhysicalAddress::PhysicalAddress;
use brook_shared::units::SectorCount::SectorCount;

use crate::storage::ahci_commands::AhciCommandPlan::{
    AhciCommandPlan, EmptyPlan, plan_dma, plan_flush, plan_identify, plan_read, plan_write,
};
use crate::storage::ahci_commands::AhciInterruptHealth::{AhciInterruptHealth, record};
use crate::storage::ahci_commands::AhciWriteAdmission::{
    checked_data_contains, checked_data_write_plan,
};
use crate::storage::ahci_commands::PciMessageSignalledInterrupts::{MsiLayout, msi_registers};

/// A plan and whether it was built. Zero plan when `succeeded` is false (see the module comment
/// for `plan_dma`, whose caller keeps its own plan instead).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciPlanOutcome {
    pub plan: AhciCommandPlan,
    pub succeeded: bool,
}

const MaximumPlanBytes: usize = 256;
const _: () = assert!(size_of::<AhciPlanOutcome>() <= MaximumPlanBytes);

/// The MSI register layout, valid only when `succeeded`.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MsiLayoutOutcome {
    pub layout: MsiLayout,
    pub succeeded: bool,
}

/// The interrupt health after one wait, and whether interrupt mode remains usable.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciHealthOutcome {
    pub health: AhciInterruptHealth,
    pub interrupts_usable: bool,
}

const MsiRefused: MsiLayoutOutcome = MsiLayoutOutcome {
    layout: MsiLayout {
        upper: 0,
        data: 0,
        mask: 0,
        enabled: 0,
    },
    succeeded: false,
};

fn plan_outcome(plan: Option<AhciCommandPlan>) -> AhciPlanOutcome {
    match plan {
        Some(plan) => AhciPlanOutcome {
            plan,
            succeeded: true,
        },
        None => AhciPlanOutcome {
            plan: EmptyPlan,
            succeeded: false,
        },
    }
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_plan_dma(
    plan: AhciCommandPlan,
    dma: PhysicalAddress,
    bytes: ByteCount,
    dma64: u8,
) -> AhciPlanOutcome {
    plan_outcome(plan_dma(plan, dma, bytes, dma64 != 0))
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_plan_identify(
    dma: PhysicalAddress,
    dma64: u8,
) -> AhciPlanOutcome {
    plan_outcome(plan_identify(dma, dma64 != 0))
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_plan_read(
    lba: LogicalBlockAddress,
    sectors: SectorCount,
    disk_sectors: SectorCount,
    dma: PhysicalAddress,
    dma64: u8,
) -> AhciPlanOutcome {
    plan_outcome(plan_read(lba, sectors, disk_sectors, dma, dma64 != 0))
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_plan_write(
    lba: LogicalBlockAddress,
    sectors: SectorCount,
    disk_sectors: SectorCount,
    dma: PhysicalAddress,
    dma64: u8,
) -> AhciPlanOutcome {
    plan_outcome(plan_write(lba, sectors, disk_sectors, dma, dma64 != 0))
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_plan_flush(
    flush_ext_supported: u8,
) -> AhciPlanOutcome {
    plan_outcome(plan_flush(flush_ext_supported != 0))
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_data_contains(
    start: ByteCount,
    extent: ByteCount,
    offset: ByteCount,
    bytes: ByteCount,
) -> bool {
    checked_data_contains(start, extent, offset, bytes)
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_data_write_plan(
    plan: AhciCommandPlan,
    bytes: ByteCount,
    start: ByteCount,
    extent: ByteCount,
) -> bool {
    checked_data_write_plan(&plan, bytes, start, extent)
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_msi_registers(
    offset: u32,
    control: u16,
) -> MsiLayoutOutcome {
    match msi_registers(offset, control) {
        Some(layout) => MsiLayoutOutcome {
            layout,
            succeeded: true,
        },
        None => MsiRefused,
    }
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_ahci_commands_irq_health_record(
    consecutive_misses: u32,
    disabled: u8,
    interrupted: u8,
    timed_out: u8,
    completed: u8,
) -> AhciHealthOutcome {
    // Inbound flags are bytes: any byte other than 0 or 1 in a Rust `bool` would be undefined
    // behaviour, so every non-zero byte means true (the same as C++ converting to bool).
    let health = AhciInterruptHealth {
        consecutive_misses,
        disabled: disabled != 0,
    };
    let (health, interrupts_usable) =
        record(health, interrupted != 0, timed_out != 0, completed != 0);
    AhciHealthOutcome {
        health,
        interrupts_usable,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const Dma: PhysicalAddress = PhysicalAddress::new(0x1000);

    #[test]
    fn plan_exports_report_success_and_a_zero_plan_on_failure() {
        let read = brook_rust_storage_ahci_commands_plan_read(
            LogicalBlockAddress::new(1),
            SectorCount::new(1),
            SectorCount::new(2),
            Dma,
            0,
        );
        assert!(read.succeeded);
        assert_eq!(read.plan.fis[2], 0x25);
        let refused = brook_rust_storage_ahci_commands_plan_read(
            LogicalBlockAddress::new(2),
            SectorCount::new(1),
            SectorCount::new(2),
            Dma,
            0,
        );
        assert_eq!(
            refused,
            AhciPlanOutcome {
                plan: EmptyPlan,
                succeeded: false
            }
        );
        assert!(brook_rust_storage_ahci_commands_plan_identify(Dma, 0).succeeded);
        assert!(
            !brook_rust_storage_ahci_commands_plan_identify(PhysicalAddress::new(0x1001), 0)
                .succeeded
        );
    }

    #[test]
    fn write_and_flush_exports_set_their_commands() {
        let write = brook_rust_storage_ahci_commands_plan_write(
            LogicalBlockAddress::new(0),
            SectorCount::new(1),
            SectorCount::new(2),
            Dma,
            1,
        );
        assert_eq!((write.succeeded, write.plan.fis[2]), (true, 0x35));
        assert!(!brook_rust_storage_ahci_commands_plan_flush(0).succeeded);
        assert_eq!(
            brook_rust_storage_ahci_commands_plan_flush(1).plan.fis[2],
            0xea
        );
    }

    #[test]
    fn dma_export_keeps_untouched_bytes_of_the_given_plan() {
        let mut given = EmptyPlan;
        given.fis[2] = 0x99;
        let outcome = brook_rust_storage_ahci_commands_plan_dma(given, Dma, ByteCount::new(512), 0);
        assert!(outcome.succeeded);
        assert_eq!(outcome.plan.fis[2], 0x99);
        assert!(
            !brook_rust_storage_ahci_commands_plan_dma(given, Dma, ByteCount::new(511), 0)
                .succeeded
        );
    }

    #[test]
    fn admission_exports_decide_booleans() {
        let bytes = ByteCount::new;
        assert!(brook_rust_storage_ahci_commands_data_contains(
            bytes(0),
            bytes(512),
            bytes(0),
            bytes(512)
        ));
        assert!(!brook_rust_storage_ahci_commands_data_contains(
            bytes(0),
            bytes(512),
            bytes(0),
            bytes(513)
        ));
        assert!(!brook_rust_storage_ahci_commands_data_write_plan(
            EmptyPlan,
            bytes(512),
            bytes(0),
            bytes(512)
        ));
    }

    #[test]
    fn msi_and_health_exports_round_trip() {
        let msi = brook_rust_storage_ahci_commands_msi_registers(0x50, 0);
        assert_eq!(
            (msi.succeeded, msi.layout.data, msi.layout.enabled),
            (true, 0x58, 1)
        );
        assert_eq!(
            brook_rust_storage_ahci_commands_msi_registers(0x41, 0),
            MsiRefused
        );
        let missed = brook_rust_storage_ahci_commands_irq_health_record(7, 0, 0, 1, 1);
        assert!(missed.health.disabled && !missed.interrupts_usable);
        // Any non-zero byte means "already disabled", not just 1.
        for disabled in [1, 2, 0xff] {
            let off = brook_rust_storage_ahci_commands_irq_health_record(3, disabled, 1, 0, 0);
            assert_eq!(
                off,
                AhciHealthOutcome {
                    health: AhciInterruptHealth {
                        consecutive_misses: 3,
                        disabled: true
                    },
                    interrupts_usable: false,
                }
            );
        }
    }
}
