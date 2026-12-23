//! ATA side of TRIM: the payload limit an IDENTIFY DEVICE response allows, the single AHCI command
//! that carries one payload, and the 8-byte entry that names one range. Rust twin of
//! AtaTrimPayloadLimit, AhciPlanTrim and AtaEncodeTrimEntry in src/kernel/src/ssd_trim_plan.h
//! (task #48). Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::ByteCount;
use brook_shared::units::PhysicalAddress::PhysicalAddress;

use crate::storage::ahci_commands::AhciCommandPlan::{AhciCommandPlan, EmptyPlan, plan_dma};

use super::TrimRange::{TrimRange, WholeDevice};

/// An IDENTIFY DEVICE response is one 512-byte sector of 16-bit words.
pub const TrimIdentifyBytes: usize = 512;
/// Bytes in one identify word; word n is the little-endian pair at bytes 2n and 2n+1.
const IdentifyWordBytes: usize = 2;
const IdentifyHighByteShift: u32 = 8;
/// Word 169: TRIM support, bit 0 set when DATA SET MANAGEMENT is supported.
const TrimSupportWord: usize = 169;
/// Word 105: the maximum number of 512-byte blocks in one DATA SET MANAGEMENT payload.
const TrimPayloadLimitWord: usize = 105;
const TrimSupportedBit: u16 = 1;
/// A word that reads as all ones is not a valid identify answer (the bus returned nothing).
const UnreadableWord: u16 = 0xffff;
/// A limit of zero means the device names none: one block is the safe default.
const UnspecifiedPayloadBlocks: u16 = 1;

/// A TRIM payload is a run of 512-byte blocks, one 8-byte entry per range.
pub const TrimPayloadBlockBytes: usize = 512;
pub const TrimEntryBytes: usize = 8;
/// One entry describes at most this many sectors (a 16-bit count).
pub const TrimEntryMaxSectors: u64 = 65_535;
/// The first six bytes of an entry hold the 48-bit LBA, little-endian.
const TrimEntryLbaBytes: usize = 6;
/// Command header bit 6: the data moves from host to device.
const HostToDeviceDataFlag: u16 = 1 << 6;
/// FIS positions and values for DATA SET MANAGEMENT (non-queued).
const CommandByteIndex: usize = 2;
const DataSetManagementCommand: u8 = 0x06;
const FeatureByteIndex: usize = 3;
const TrimFeature: u8 = 0x01;
const CountLowByteIndex: usize = 12;
const CountHighByteIndex: usize = 13;

/// Reads identify word `word`, or None when the buffer is too short for it.
fn identify_word(identify: &[u8], word: usize) -> Option<u16> {
    let at = word.checked_mul(IdentifyWordBytes)?;
    let low = *identify.get(at)?;
    let high = *identify.get(at.checked_add(1)?)?;
    Some(u16::from(low) | (u16::from(high) << IdentifyHighByteShift))
}

/// The number of 512-byte blocks one payload may carry, from IDENTIFY DEVICE. Zero means TRIM is
/// unusable: the response is short, TRIM is unsupported, or the words are unreadable.
pub fn payload_limit(identify: &[u8]) -> u16 {
    if identify.len() < TrimIdentifyBytes {
        return 0;
    }
    let (Some(support), Some(limit)) = (
        identify_word(identify, TrimSupportWord),
        identify_word(identify, TrimPayloadLimitWord),
    ) else {
        return 0;
    };
    if support == UnreadableWord || support & TrimSupportedBit == 0 || limit == UnreadableWord {
        return 0;
    }
    if limit == 0 {
        UnspecifiedPayloadBlocks
    } else {
        limit
    }
}

/// The AHCI command for one payload of `payload_blocks` blocks at `dma`. None when the count is
/// zero or above the identify limit, or the buffer cannot be described.
pub fn plan_trim(
    payload_blocks: u16,
    identify_limit: u16,
    dma: PhysicalAddress,
    dma64: bool,
) -> Option<AhciCommandPlan> {
    if payload_blocks == 0 || payload_blocks > identify_limit {
        return None;
    }
    let bytes = ByteCount::new(u64::from(payload_blocks) * TrimPayloadBlockBytes as u64);
    let mut plan = plan_dma(EmptyPlan, dma, bytes, dma64)?;
    plan.command_flags |= HostToDeviceDataFlag;
    plan.fis[CommandByteIndex] = DataSetManagementCommand;
    plan.fis[FeatureByteIndex] = TrimFeature;
    let count = payload_blocks.to_le_bytes();
    plan.fis[CountLowByteIndex] = count[0];
    plan.fis[CountHighByteIndex] = count[1];
    Some(plan)
}

/// The 8-byte entry for one range: 48-bit LBA then a 16-bit sector count, little-endian. None for
/// a range the device cannot be asked to discard.
pub fn encode_entry(range: TrimRange) -> Option<[u8; TrimEntryBytes]> {
    if range.sectors.get() > TrimEntryMaxSectors || !range.inside(WholeDevice) {
        return None;
    }
    let mut entry = [0u8; TrimEntryBytes];
    let lba = range.lba.get().to_le_bytes();
    entry[..TrimEntryLbaBytes].copy_from_slice(&lba[..TrimEntryLbaBytes]);
    let sectors = u16::try_from(range.sectors.get()).ok()?.to_le_bytes();
    entry[TrimEntryLbaBytes..].copy_from_slice(&sectors);
    Some(entry)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn identify_with(support: u16, limit: u16) -> [u8; TrimIdentifyBytes] {
        let mut identify = [0u8; TrimIdentifyBytes];
        identify[TrimSupportWord * 2..TrimSupportWord * 2 + 2]
            .copy_from_slice(&support.to_le_bytes());
        identify[TrimPayloadLimitWord * 2..TrimPayloadLimitWord * 2 + 2]
            .copy_from_slice(&limit.to_le_bytes());
        identify
    }

    #[test]
    fn payload_limit_follows_support_and_limit_words() {
        assert_eq!(payload_limit(&identify_with(1, 8)), 8);
        assert_eq!(
            payload_limit(&identify_with(1, 0)),
            UnspecifiedPayloadBlocks
        );
        assert_eq!(payload_limit(&identify_with(0, 8)), 0);
        assert_eq!(payload_limit(&identify_with(UnreadableWord, 8)), 0);
        assert_eq!(payload_limit(&identify_with(1, UnreadableWord)), 0);
        assert_eq!(payload_limit(&identify_with(1, 8)[..511]), 0);
        assert_eq!(payload_limit(&[]), 0);
    }

    #[test]
    fn plan_trim_sets_the_data_set_management_fis() {
        let plan = plan_trim(2, 2, PhysicalAddress::new(0x1000), false);
        assert_eq!(
            plan.map(|p| p.command_flags),
            Some(5 | HostToDeviceDataFlag)
        );
        assert_eq!(
            plan.map(|p| p.fis[CommandByteIndex]),
            Some(DataSetManagementCommand)
        );
        assert_eq!(plan.map(|p| p.fis[FeatureByteIndex]), Some(TrimFeature));
        assert_eq!(
            plan.map(|p| (p.fis[CountLowByteIndex], p.fis[CountHighByteIndex])),
            Some((2, 0))
        );
        assert!(plan_trim(3, 2, PhysicalAddress::new(0x1000), false).is_none());
        assert!(plan_trim(0, 2, PhysicalAddress::new(0x1000), false).is_none());
        assert!(plan_trim(2, 2, PhysicalAddress::new(0xffff_fe00), false).is_none());
        assert!(plan_trim(2, 2, PhysicalAddress::new(0xffff_fe00), true).is_some());
    }

    #[test]
    fn entry_packs_lba_then_count() {
        let entry = encode_entry(TrimRange::new(0x0012_3456_789a, 0xcdef));
        assert_eq!(
            entry,
            Some([0x9a, 0x78, 0x56, 0x34, 0x12, 0x00, 0xef, 0xcd])
        );
        assert!(encode_entry(TrimRange::new(0, 65_536)).is_none());
    }

    #[test]
    fn entry_refuses_a_range_past_the_device_limit() {
        let last_sector = WholeDevice.sectors.get() - 1;
        assert!(encode_entry(TrimRange::new(last_sector, 1)).is_some());
        assert!(encode_entry(TrimRange::new(last_sector, 2)).is_none());
        assert!(encode_entry(TrimRange::new(0, 0)).is_none());
    }
}
