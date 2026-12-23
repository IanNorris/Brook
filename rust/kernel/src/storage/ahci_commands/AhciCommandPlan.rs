//! A pure description of a single-slot, non-NCQ AHCI command: the register FIS, the command header
//! flags and one PRDT entry. Building a plan submits nothing; the driver does that after its own
//! admission checks. No flush or write is built by `plan_read`.
//! Concept: docs/os-concepts/ahci-command-lists.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::{ByteCount, SectorSize};
use brook_shared::units::LogicalBlockAddress::LogicalBlockAddress;
use brook_shared::units::PhysicalAddress::PhysicalAddress;
use brook_shared::units::SectorCount::SectorCount;

/// Bytes of a register host-to-device FIS.
pub const FisBytes: usize = 20;
/// FIS byte 0: register FIS, host to device.
const RegisterHostToDeviceFis: u8 = 0x27;
/// FIS byte 1: the "command, not control" bit.
const CommandBit: u8 = 0x80;
/// ATA command bytes.
const IdentifyDeviceCommand: u8 = 0xec;
const ReadDmaExtCommand: u8 = 0x25;
pub(super) const WriteDmaExtCommand: u8 = 0x35;
const FlushCacheExtCommand: u8 = 0xea;
/// FIS byte 7: the device register selects LBA addressing.
const LbaDeviceRegister: u8 = 0x40;
/// Command header flags: length of the command FIS in 32-bit words.
const CommandFisWords: u16 = 5;
/// Command header flag: the data moves from host to device.
const WriteFlag: u16 = 1 << 6;
/// Largest transfer one PRDT entry describes.
pub(super) const MaximumPrdtBytes: u64 = 65536;
/// DMA addresses and lengths are 16-bit aligned.
const DmaWordBytes: u64 = 2;
/// The 32-bit DMA window: addresses above it need 64-bit DMA.
const DmaWindow32Last: u64 = 0xffff_ffff;
/// READ and WRITE DMA EXT take at most this many sectors (one PRDT entry).
const MaximumTransferSectors: u64 = MaximumPrdtBytes / SectorSize.get();
/// LBA48 addresses are 48 bits wide.
const LbaLimit: u64 = 1 << 48;
pub(super) const BitsPerByte: u32 = 8;
/// The high half of a 64-bit DMA address starts at this bit.
const HighWordShift: u32 = 32;
/// FIS byte positions.
pub(super) const CommandByteIndex: usize = 2;
pub(super) const LbaByteIndexes: [usize; 6] = [4, 5, 6, 8, 9, 10];
const DeviceByteIndex: usize = 7;
pub(super) const SectorCountLowIndex: usize = 12;
pub(super) const SectorCountHighIndex: usize = 13;

/// The plan. Layout matches the C++ `AhciReadPlan` (36 bytes), so the facade can pass it by value.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciCommandPlan {
    pub fis: [u8; FisBytes],
    pub command_flags: u16,
    pub prdt_entries: u16,
    pub dma_low: u32,
    pub dma_high: u32,
    pub byte_count_minus_one: u32,
}

/// The README cap on a by-value value that crosses the FFI.
const MaximumPlanBytes: usize = 256;
const _: () = assert!(size_of::<AhciCommandPlan>() <= MaximumPlanBytes);

/// The all-zero plan the C++ planners start from.
pub const EmptyPlan: AhciCommandPlan = AhciCommandPlan {
    fis: [0; FisBytes],
    command_flags: 0,
    prdt_entries: 0,
    dma_low: 0,
    dma_high: 0,
    byte_count_minus_one: 0,
};

/// Sets the DMA, byte count and common FIS fields of `plan`, leaving its other bytes as they are
/// (as the C++ did), or returns None when the transfer cannot be described: zero, odd or over-long
/// length, odd address, a range wrapping the address space, or above 4 GiB without 64-bit DMA.
pub fn plan_dma(
    plan: AhciCommandPlan,
    dma: PhysicalAddress,
    bytes: ByteCount,
    dma64: bool,
) -> Option<AhciCommandPlan> {
    let length = bytes.get();
    if length == 0 || !length.is_multiple_of(DmaWordBytes) || length > MaximumPrdtBytes {
        return None;
    }
    if !dma.get().is_multiple_of(DmaWordBytes) {
        return None;
    }
    // length >= 1, so the subtraction cannot underflow; a None sum is a wrapping range.
    let last_address = dma.get().checked_add(length - 1)?;
    if !dma64 && last_address > DmaWindow32Last {
        return None;
    }
    let mut described = plan;
    described.command_flags = CommandFisWords;
    described.prdt_entries = 1;
    described.dma_low = dma.get() as u32;
    described.dma_high = (dma.get() >> HighWordShift) as u32;
    described.byte_count_minus_one = (length - 1) as u32;
    described.fis[0] = RegisterHostToDeviceFis;
    described.fis[1] = CommandBit;
    Some(described)
}

/// IDENTIFY DEVICE into one sector at `dma`.
pub fn plan_identify(dma: PhysicalAddress, dma64: bool) -> Option<AhciCommandPlan> {
    let mut plan = plan_dma(EmptyPlan, dma, SectorSize, dma64)?;
    plan.fis[CommandByteIndex] = IdentifyDeviceCommand;
    Some(plan)
}

/// READ DMA EXT of `sectors` from `lba` on a disk of `disk_sectors`: one to 128 sectors, entirely
/// inside both the LBA48 space and the disk.
pub fn plan_read(
    lba: LogicalBlockAddress,
    sectors: SectorCount,
    disk_sectors: SectorCount,
    dma: PhysicalAddress,
    dma64: bool,
) -> Option<AhciCommandPlan> {
    let count = sectors.get();
    let start = lba.get();
    if count == 0 || count > MaximumTransferSectors || start >= LbaLimit || count > LbaLimit - start
    {
        return None;
    }
    // start < LbaLimit, so these cannot underflow once start is below the disk size.
    if start >= disk_sectors.get() || count > disk_sectors.get() - start {
        return None;
    }
    let mut plan = plan_dma(EmptyPlan, dma, sectors.to_byte_count()?, dma64)?;
    plan.fis[CommandByteIndex] = ReadDmaExtCommand;
    for (position, index) in LbaByteIndexes.iter().enumerate() {
        plan.fis[*index] = (start >> (BitsPerByte * position as u32)) as u8;
    }
    plan.fis[DeviceByteIndex] = LbaDeviceRegister;
    plan.fis[SectorCountLowIndex] = count as u8;
    plan.fis[SectorCountHighIndex] = (count >> BitsPerByte) as u8;
    Some(plan)
}

/// WRITE DMA EXT: the same extent checks as a read, with the write command and flag.
pub fn plan_write(
    lba: LogicalBlockAddress,
    sectors: SectorCount,
    disk_sectors: SectorCount,
    dma: PhysicalAddress,
    dma64: bool,
) -> Option<AhciCommandPlan> {
    let mut plan = plan_read(lba, sectors, disk_sectors, dma, dma64)?;
    plan.fis[CommandByteIndex] = WriteDmaExtCommand;
    plan.command_flags |= WriteFlag;
    Some(plan)
}

/// FLUSH CACHE EXT: no data, no PRDT. Only when the disk advertises the command.
pub fn plan_flush(flush_ext_supported: bool) -> Option<AhciCommandPlan> {
    if !flush_ext_supported {
        return None;
    }
    let mut plan = EmptyPlan;
    plan.command_flags = CommandFisWords;
    plan.fis[0] = RegisterHostToDeviceFis;
    plan.fis[1] = CommandBit;
    plan.fis[CommandByteIndex] = FlushCacheExtCommand;
    Some(plan)
}

#[cfg(test)]
mod tests {
    use super::*;

    const Dma: u64 = 0x20_0000;
    const OneSector: SectorCount = SectorCount::new(1);
    const LargeDisk: SectorCount = SectorCount::new(1000);

    fn address(value: u64) -> PhysicalAddress {
        PhysicalAddress::new(value)
    }

    #[test]
    fn plan_dma_fills_fields_and_keeps_other_bytes() {
        let mut start = EmptyPlan;
        start.fis[CommandByteIndex] = 0xa5;
        let plan =
            plan_dma(start, address(0x1_0000_1000), ByteCount::new(4), true).unwrap_or(EmptyPlan);
        assert_eq!((plan.dma_low, plan.dma_high), (0x1000, 1));
        assert_eq!(plan.byte_count_minus_one, 3);
        assert_eq!((plan.command_flags, plan.prdt_entries), (5, 1));
        assert_eq!(plan.fis[0..3], [0x27, 0x80, 0xa5]);
    }

    #[test]
    fn plan_dma_rejects_bad_lengths_and_addresses() {
        for bytes in [0, 1, 511, 65537] {
            assert_eq!(
                plan_dma(EmptyPlan, address(Dma), ByteCount::new(bytes), true),
                None
            );
        }
        assert_eq!(
            plan_dma(EmptyPlan, address(Dma + 1), ByteCount::new(512), true),
            None
        );
        let wraps = address(u64::MAX - 1);
        assert_eq!(plan_dma(EmptyPlan, wraps, ByteCount::new(4), true), None);
        assert!(plan_dma(EmptyPlan, wraps, ByteCount::new(2), true).is_some());
    }

    #[test]
    fn plan_dma_needs_64_bit_dma_above_4_gib() {
        let last_fit = address(0xffff_fe00);
        assert!(plan_dma(EmptyPlan, last_fit, ByteCount::new(512), false).is_some());
        assert_eq!(
            plan_dma(EmptyPlan, address(0xffff_fffe), ByteCount::new(4), false),
            None
        );
        assert!(plan_dma(EmptyPlan, address(0x1_0000_0000), ByteCount::new(2), true).is_some());
    }

    #[test]
    fn identify_asks_for_one_sector() {
        let plan = plan_identify(address(Dma), false).unwrap_or(EmptyPlan);
        assert_eq!(plan.fis[0..3], [0x27, 0x80, 0xec]);
        assert_eq!(plan.byte_count_minus_one, 511);
        assert_eq!(plan.fis[4..20], [0; 16]);
        assert_eq!(plan_identify(address(Dma + 1), true), None);
    }

    #[test]
    fn read_encodes_the_lba_and_count() {
        let plan = plan_read(
            LogicalBlockAddress::new(0x1234_5678_9abc),
            SectorCount::new(128),
            SectorCount::new(0x1234_5679_0000),
            address(Dma),
            true,
        )
        .unwrap_or(EmptyPlan);
        assert_eq!(plan.fis[2], 0x25);
        assert_eq!(plan.fis[4..7], [0xbc, 0x9a, 0x78]);
        assert_eq!(plan.fis[7], 0x40);
        assert_eq!(plan.fis[8..11], [0x56, 0x34, 0x12]);
        assert_eq!(plan.fis[12..14], [128, 0]);
        assert_eq!(plan.byte_count_minus_one, 65535);
        assert_eq!(plan.command_flags & WriteFlag, 0);
    }

    #[test]
    fn read_rejects_extents_outside_the_disk_or_lba_space() {
        let lba = |value| LogicalBlockAddress::new(value);
        let read = |start, count, disk| {
            plan_read(
                lba(start),
                SectorCount::new(count),
                SectorCount::new(disk),
                address(0x1000),
                true,
            )
        };
        assert_eq!(read(0, 0, 1000), None);
        assert_eq!(read(0, 129, 1000), None);
        assert_eq!(read(999, 2, 1000), None);
        assert_eq!(read(1000, 1, 1000), None);
        assert_eq!(read(LbaLimit - 1, 2, u64::MAX), None);
        assert_eq!(read(LbaLimit, 1, u64::MAX), None);
        assert!(read(LbaLimit - 1, 1, LbaLimit).is_some());
        assert_eq!(
            plan_read(lba(0), OneSector, LargeDisk, address(0xffff_fffe), false),
            None
        );
    }

    #[test]
    fn write_is_a_read_with_the_write_command_and_flag() {
        let read = plan_read(
            LogicalBlockAddress::new(8),
            OneSector,
            LargeDisk,
            address(Dma),
            false,
        )
        .unwrap_or(EmptyPlan);
        let write = plan_write(
            LogicalBlockAddress::new(8),
            OneSector,
            LargeDisk,
            address(Dma),
            false,
        )
        .unwrap_or(EmptyPlan);
        assert_eq!(write.fis[2], 0x35);
        assert_eq!(write.command_flags, read.command_flags | WriteFlag);
        assert_eq!(write.fis[4..20], read.fis[4..20]);
        assert_eq!(
            plan_write(
                LogicalBlockAddress::new(1000),
                OneSector,
                LargeDisk,
                address(Dma),
                false
            ),
            None
        );
    }

    #[test]
    fn flush_needs_support_and_has_no_data() {
        assert_eq!(plan_flush(false), None);
        let plan = plan_flush(true).unwrap_or(EmptyPlan);
        assert_eq!(plan.fis[0..3], [0x27, 0x80, 0xea]);
        assert_eq!(
            (
                plan.command_flags,
                plan.prdt_entries,
                plan.byte_count_minus_one
            ),
            (5, 0, 0)
        );
    }
}
