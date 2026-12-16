//! Admission checks for private generic writes: the extent they may touch is whole sectors, and
//! every DMA command a write produces (including a partial-sector read-modify-write) must stay
//! inside it. Concept: docs/os-concepts/ahci-command-lists.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::{ByteCount, SectorSize};

use super::AhciCommandPlan::AhciCommandPlan;

/// The WRITE DMA EXT command byte a write plan must carry (FIS byte 2).
const WriteDmaExtCommand: u8 = 0x35;
/// Largest transfer one PRDT entry describes.
const MaximumPrdtBytes: u64 = 65536;
const CommandByteIndex: usize = 2;
const LbaByteIndexes: [usize; 6] = [4, 5, 6, 8, 9, 10];
const SectorCountLowIndex: usize = 12;
const SectorCountHighIndex: usize = 13;
const BitsPerByte: u32 = 8;

/// Whether `[offset, offset + bytes)` lies inside the extent `[start, start + extent)`, where the
/// extent is non-empty, sector aligned and does not wrap the address space, and `bytes` is not zero.
pub fn checked_data_contains(
    start: ByteCount,
    extent: ByteCount,
    offset: ByteCount,
    bytes: ByteCount,
) -> bool {
    let sector = SectorSize.get();
    if extent.get() == 0
        || !start.get().is_multiple_of(sector)
        || !extent.get().is_multiple_of(sector)
    {
        return false;
    }
    if start.get() > u64::MAX - extent.get() || bytes.get() == 0 || offset.get() < start.get() {
        return false;
    }
    // offset >= start here, so the distance cannot underflow; it must be inside the extent.
    let into_extent = offset.get() - start.get();
    into_extent < extent.get() && bytes.get() <= extent.get() - into_extent
}

/// Whether `plan` is a WRITE DMA EXT of exactly `bytes` (one to 64 KiB) whose first byte and whole
/// length fall inside the extent.
pub fn checked_data_write_plan(
    plan: &AhciCommandPlan,
    bytes: ByteCount,
    start: ByteCount,
    extent: ByteCount,
) -> bool {
    if plan.fis[CommandByteIndex] != WriteDmaExtCommand
        || bytes.get() == 0
        || bytes.get() > MaximumPrdtBytes
    {
        return false;
    }
    let mut lba: u64 = 0;
    for (position, index) in LbaByteIndexes.iter().enumerate() {
        lba |= u64::from(plan.fis[*index]) << (BitsPerByte * position as u32);
    }
    let sectors = u64::from(plan.fis[SectorCountLowIndex])
        | (u64::from(plan.fis[SectorCountHighIndex]) << BitsPerByte);
    // lba < 2^48 and sectors < 2^16, so neither product can overflow 64 bits.
    sectors * SectorSize.get() == bytes.get()
        && checked_data_contains(start, extent, ByteCount::new(lba * SectorSize.get()), bytes)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::storage::ahci_commands::AhciCommandPlan::{EmptyPlan, plan_write};
    use brook_shared::units::LogicalBlockAddress::LogicalBlockAddress;
    use brook_shared::units::PhysicalAddress::PhysicalAddress;
    use brook_shared::units::SectorCount::SectorCount;

    fn bytes(value: u64) -> ByteCount {
        ByteCount::new(value)
    }

    #[test]
    fn contains_accepts_ranges_inside_an_aligned_extent() {
        assert!(checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(512),
            bytes(1024)
        ));
        assert!(checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(1535),
            bytes(1)
        ));
        assert!(!checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(1535),
            bytes(2)
        ));
    }

    #[test]
    fn contains_rejects_unaligned_empty_and_wrapping_extents() {
        assert!(!checked_data_contains(
            bytes(513),
            bytes(1024),
            bytes(513),
            bytes(1)
        ));
        assert!(!checked_data_contains(
            bytes(512),
            bytes(1000),
            bytes(512),
            bytes(1)
        ));
        assert!(!checked_data_contains(
            bytes(512),
            bytes(0),
            bytes(512),
            bytes(1)
        ));
        assert!(!checked_data_contains(
            bytes(u64::MAX - 511),
            bytes(1024),
            bytes(0),
            bytes(1)
        ));
    }

    #[test]
    fn contains_rejects_empty_and_misplaced_writes() {
        assert!(!checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(512),
            bytes(0)
        ));
        assert!(!checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(511),
            bytes(1)
        ));
        assert!(!checked_data_contains(
            bytes(512),
            bytes(1024),
            bytes(1536),
            bytes(1)
        ));
    }

    #[test]
    fn write_plan_must_match_its_own_length_and_the_extent() {
        let plan = plan_write(
            LogicalBlockAddress::new(8),
            SectorCount::new(2),
            SectorCount::new(1000),
            PhysicalAddress::new(0x1000),
            false,
        )
        .unwrap_or(EmptyPlan);
        let in_extent = (bytes(4096), bytes(4096));
        assert!(checked_data_write_plan(
            &plan,
            bytes(1024),
            in_extent.0,
            in_extent.1
        ));
        assert!(!checked_data_write_plan(
            &plan,
            bytes(512),
            in_extent.0,
            in_extent.1
        ));
        assert!(!checked_data_write_plan(
            &plan,
            bytes(1024),
            bytes(8192),
            bytes(4096)
        ));
        let mut not_a_write = plan;
        not_a_write.fis[CommandByteIndex] = 0x25;
        assert!(!checked_data_write_plan(
            &not_a_write,
            bytes(1024),
            in_extent.0,
            in_extent.1
        ));
        assert!(!checked_data_write_plan(
            &EmptyPlan,
            bytes(0),
            in_extent.0,
            in_extent.1
        ));
        assert!(!checked_data_write_plan(
            &plan,
            bytes(MaximumPrdtBytes + 1),
            in_extent.0,
            in_extent.1
        ));
    }
}
