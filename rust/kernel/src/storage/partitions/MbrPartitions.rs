//! Ordinary MBR primary data partitions and partition-relative byte spans. Sector contents
//! are supplied by the caller; this module performs no I/O. Concept: docs/os-concepts/mbr-partitions.md.
#![forbid(unsafe_code)]

use brook_shared::storage::partitions::MbrLayout::{
    MbrBootFlagOffset, MbrEntriesOffset, MbrEntryBytes, MbrEntryCount, MbrFirstSectorOffset,
    MbrProtectiveType, MbrSectorBytes, MbrSectorCountOffset, MbrTypeOffset, MbrUnusedType,
    has_signature,
};
use brook_shared::units::{
    ByteCount::ByteCount, LogicalBlockAddress::LogicalBlockAddress, SectorCount::SectorCount,
};
use brook_shared::utilities::byte_order::ByteOrder::read_u32_le;

const ExtendedDosType: u8 = 0x05;
const ExtendedLbaType: u8 = 0x0f;
const ExtendedLinuxType: u8 = 0x85;
const InactiveBootFlag: u8 = 0;
const ActiveBootFlag: u8 = 0x80;
const Malformed: i32 = -1;
const NotPrimary: i32 = 0;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MbrPartition {
    pub first: LogicalBlockAddress,
    pub count: SectorCount,
}
const EmptyPartition: MbrPartition = MbrPartition {
    first: LogicalBlockAddress::new(0),
    count: SectorCount::new(0),
};

/// The output prefix is observable even if a later slot produces zero or -1. Keep the count of
/// completed entries independently of the returned result, and never modify an untouched suffix.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MbrParseOutcome {
    partitions: [MbrPartition; MbrEntryCount],
    written: usize,
    pub result: i32,
}

impl MbrParseOutcome {
    pub fn written(&self) -> &[MbrPartition] {
        &self.partitions[..self.written]
    }
}

pub fn primary_partitions(sector: &[u8], disk: SectorCount) -> MbrParseOutcome {
    let mut outcome = MbrParseOutcome {
        partitions: [EmptyPartition; MbrEntryCount],
        written: 0,
        result: NotPrimary,
    };
    if sector.len() != MbrSectorBytes || !has_signature(sector) {
        return outcome;
    }
    for index in 0..MbrEntryCount {
        let start = MbrEntriesOffset + index * MbrEntryBytes;
        let entry = &sector[start..start + MbrEntryBytes];
        let kind = entry[MbrTypeOffset];
        if kind == MbrUnusedType {
            continue;
        }
        if matches!(
            kind,
            MbrProtectiveType | ExtendedDosType | ExtendedLbaType | ExtendedLinuxType
        ) {
            return outcome;
        }
        if !matches!(entry[MbrBootFlagOffset], InactiveBootFlag | ActiveBootFlag) {
            outcome.result = Malformed;
            return outcome;
        }
        let (Some(first), Some(count)) = (
            read_u32_le(entry, MbrFirstSectorOffset),
            read_u32_le(entry, MbrSectorCountOffset),
        ) else {
            outcome.result = Malformed;
            return outcome;
        };
        let first = LogicalBlockAddress::new(u64::from(first));
        let count = SectorCount::new(u64::from(count));
        if first.get() == 0
            || count.get() == 0
            || first.get() >= disk.get()
            || count.get() > disk.get() - first.get()
        {
            outcome.result = Malformed;
            return outcome;
        }
        let Some(end) = first.checked_add(count) else {
            outcome.result = Malformed;
            return outcome;
        };
        for previous in outcome.written() {
            let Some(previous_end) = previous.first.checked_add(previous.count) else {
                outcome.result = Malformed;
                return outcome;
            };
            if first < previous_end && previous.first < end {
                outcome.result = Malformed;
                return outcome;
            }
        }
        outcome.partitions[outcome.written] = MbrPartition { first, count };
        outcome.written += 1;
    }
    outcome.result = outcome.written as i32;
    outcome
}

/// The early failures preserve both caller outputs. A late end-overflow preserves the
/// computed physical offset and amount, as in the original C++ reference.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PartitionIoOutcome {
    pub physical: ByteCount,
    pub amount: ByteCount,
    pub computed: bool,
    pub succeeded: bool,
}
const Uncomputed: PartitionIoOutcome = PartitionIoOutcome {
    physical: ByteCount::new(0),
    amount: ByteCount::new(0),
    computed: false,
    succeeded: false,
};

pub fn partition_io_span(
    start: ByteCount,
    size: ByteCount,
    offset: ByteCount,
    requested: ByteCount,
    same_output: bool,
) -> PartitionIoOutcome {
    let Some(remaining) = size.checked_sub(offset) else {
        return Uncomputed;
    };
    let Some(physical) = start.checked_add(offset) else {
        return Uncomputed;
    };
    let amount = requested.min(remaining);
    // C++ permits the two references to alias. Its final check observes the last assigned
    // amount in both references in that case; ordinary distinct outputs use the physical offset.
    let final_physical = if same_output { amount } else { physical };
    PartitionIoOutcome {
        physical,
        amount,
        computed: true,
        succeeded: final_physical.checked_add(amount).is_some(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use brook_shared::utilities::byte_order::ByteOrder::write_u32_le;

    fn sector() -> [u8; MbrSectorBytes] {
        let mut sector = [0; MbrSectorBytes];
        sector[510] = 0x55;
        sector[511] = 0xaa;
        sector
    }
    fn entry(sector: &mut [u8], index: usize, kind: u8, boot: u8, first: u32, count: u32) {
        let offset = MbrEntriesOffset + index * MbrEntryBytes;
        sector[offset + MbrTypeOffset] = kind;
        sector[offset + MbrBootFlagOffset] = boot;
        write_u32_le(sector, offset + MbrFirstSectorOffset, first);
        write_u32_le(sector, offset + MbrSectorCountOffset, count);
    }

    #[test]
    fn primary_order_bounds_and_adjacent_ranges() {
        let mut sector = sector();
        entry(&mut sector, 0, 0x83, 0, 1, 10);
        entry(&mut sector, 3, 0x83, 0x80, 11, 10);
        let outcome = primary_partitions(&sector, SectorCount::new(21));
        assert_eq!(outcome.result, 2);
        assert_eq!(outcome.written()[1].first, LogicalBlockAddress::new(11));
        let outcome = primary_partitions(&sector, SectorCount::new(20));
        assert_eq!(outcome.result, Malformed);
        assert_eq!(outcome.written().len(), 1);
        entry(&mut sector, 3, 0x83, 0, 10, 10);
        assert_eq!(
            primary_partitions(&sector, SectorCount::new(21)).result,
            Malformed
        );
    }

    #[test]
    fn unsupported_type_and_boot_checks_keep_completed_prefix() {
        let mut sector = sector();
        entry(&mut sector, 0, 0x83, 0, 1, 10);
        entry(&mut sector, 1, MbrProtectiveType, 1, 20, 10);
        let outcome = primary_partitions(&sector, SectorCount::new(100));
        assert_eq!(outcome.result, NotPrimary);
        assert_eq!(outcome.written().len(), 1);
        entry(&mut sector, 1, 0x83, 1, 20, 10);
        let outcome = primary_partitions(&sector, SectorCount::new(100));
        assert_eq!(outcome.result, Malformed);
        assert_eq!(outcome.written().len(), 1);
        sector[510] = 0;
        assert!(
            primary_partitions(&sector, SectorCount::new(100))
                .written()
                .is_empty()
        );
        assert_eq!(
            primary_partitions(&sector[..511], SectorCount::new(100)).result,
            NotPrimary
        );
    }

    #[test]
    fn span_early_refusal_and_late_overflow_publish_exact_outcomes() {
        let b = ByteCount::new;
        assert_eq!(
            partition_io_span(b(4096), b(10000), b(9999), b(900), false),
            PartitionIoOutcome {
                physical: b(14095),
                amount: b(1),
                computed: true,
                succeeded: true
            }
        );
        assert_eq!(
            partition_io_span(b(1), b(10), b(11), b(0), false),
            Uncomputed
        );
        assert_eq!(
            partition_io_span(b(u64::MAX - 10), b(100), b(20), b(1), false),
            Uncomputed
        );
        let late = partition_io_span(b(u64::MAX - 10), b(100), b(0), b(11), false);
        assert_eq!(
            late,
            PartitionIoOutcome {
                physical: b(u64::MAX - 10),
                amount: b(11),
                computed: true,
                succeeded: false
            }
        );
        assert!(partition_io_span(b(u64::MAX - 10), b(100), b(0), b(11), true).succeeded);
    }
}
