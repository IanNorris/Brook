//! Identify initialized volume head snapshots. Concepts: docs/os-concepts/volume-identification.md.
#![forbid(unsafe_code)]

use super::VolumeNames::copy_label;
use brook_shared::utilities::byte_order::ByteOrder::{read_u16_le, read_u32_le};

pub const VolumeLabelBytes: usize = 48;
pub const VolumeUuidBytes: usize = 40;
const ProbeMinimumBytes: usize = 2048;
const ProbePageBytes: usize = 4096;
const BootOemOffset: usize = 3;
const NibbleMask: u8 = 15;
const NibbleBits: u32 = 4;
const NtfsSerialDigits: usize = 16;
const FatSerialHalfDigits: usize = 4;
const FatSerialDigits: usize = 8;
const FatSerialTextBytes: usize = 9;
const ExtUuidHyphenBefore: [usize; 4] = [4, 6, 8, 10];
const BootSignatureOffset: usize = 510;
const BootSignature: u16 = 0xaa55;
const NtfsSerialLowOffset: usize = 0x48;
const NtfsSerialHighOffset: usize = 0x4c;
const ExFatSerialOffset: usize = 100;
const SwapSignatureBytes: usize = 10;
const SwapSignatureOffset: usize = ProbePageBytes - SwapSignatureBytes;

const ExtSuperblockOffset: usize = 1024;
const ExtMagicOffset: usize = 56;
const ExtMagic: u16 = 0xef53;
const ExtStateOffset: usize = 58;
const ExtRevisionOffset: usize = 76;
const ExtCompatOffset: usize = 92;
const ExtIncompatOffset: usize = 96;
const ExtRoCompatOffset: usize = 100;
const ExtUuidOffset: usize = 104;
const ExtLabelOffset: usize = 120;
const ExtUuidBytes: usize = 16;
const ExtLabelBytes: usize = 16;
const ExtClean: u16 = 1;
const ExtErrors: u16 = 2;
const ExtDynamicRevision: u32 = 1;
const IncompatFiletype: u32 = 0x2;
const IncompatRecover: u32 = 0x4;
const IncompatJournalDevice: u32 = 0x8;
const CompatJournal: u32 = 0x4;
const RoCompatKnown: u32 = 0x1 | 0x2;

const FatSectorSizeOffset: usize = 11;
const FatSectorsPerClusterOffset: usize = 13;
const FatReservedSectorsOffset: usize = 14;
const FatCountOffset: usize = 16;
const FatRootEntriesOffset: usize = 17;
const FatTotalSectors16Offset: usize = 19;
const FatMediaOffset: usize = 21;
const FatSectors16Offset: usize = 22;
const FatTotalSectors32Offset: usize = 32;
const FatSectors32Offset: usize = 36;
const FatRootClusterOffset: usize = 44;
const FatExtendedBpbOffset: usize = 36;
const Fat32ExtendedBpbOffset: usize = 64;
const FatSerialSignatureOffset: usize = 2;
const FatSerialOffset: usize = 3;
const FatLabelOffset: usize = 7;
const FatLabelBytes: usize = 11;
pub const FatDirectoryEntryBytes: usize = 32;
const Fat12ClusterThreshold: u64 = 4085;
const FatSectorMinimum: u16 = 512;
const FatSectorMaximum: u16 = 4096;
const FatRootReadMaximum: u32 = 4096;
const FatRootSectorUnitBytes: u16 = 512;
const FatJumpOffset: usize = 0;
const FatShortJump: u8 = 0xeb;
const FatNearJump: u8 = 0xe9;
const FatMaximumCopies: u8 = 2;
const FatRemovableMedia: u8 = 0xf0;
const FatFixedMediaMinimum: u8 = 0xf8;
const FatSerialOnlySignature: u8 = 0x28;
const FatSerialAndLabelSignature: u8 = 0x29;
const FatFirstDataCluster: u32 = 2;
const FatNoName: &[u8] = b"NO NAME\0";

#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum VolumeFs {
    #[default]
    Unknown,
    Fat12,
    Fat16,
    Fat32,
    ExFat,
    Ntfs,
    BitLocker,
    Ext2,
    Ext3,
    Ext4,
    Luks,
    Brkvol,
    Swap,
}
impl VolumeFs {
    /// Raw integer at the ABI becomes a recognized filesystem or Unknown.
    pub fn from_code(code: u8) -> Self {
        const ByCode: [VolumeFs; 13] = [
            VolumeFs::Unknown,
            VolumeFs::Fat12,
            VolumeFs::Fat16,
            VolumeFs::Fat32,
            VolumeFs::ExFat,
            VolumeFs::Ntfs,
            VolumeFs::BitLocker,
            VolumeFs::Ext2,
            VolumeFs::Ext3,
            VolumeFs::Ext4,
            VolumeFs::Luks,
            VolumeFs::Brkvol,
            VolumeFs::Swap,
        ];
        ByCode
            .get(usize::from(code))
            .copied()
            .unwrap_or(Self::Unknown)
    }

    pub fn is_fat(self) -> bool {
        matches!(self, Self::Fat12 | Self::Fat16 | Self::Fat32)
    }
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum VolumeUnsupported {
    #[default]
    None,
    Brkvol,
    Luks,
    BitLocker,
    ExFat,
    Swap,
    ExternalJournal,
    NeedsRecovery,
    Ext4,
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum VolumeWriteBlocked {
    #[default]
    None,
    Unclean,
    ExtRoCompat,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VolumeIdentity {
    pub fs: VolumeFs,
    pub label: [u8; VolumeLabelBytes],
    pub uuid: [u8; VolumeUuidBytes],
    pub unsupported: VolumeUnsupported,
    pub fat_root_sector: u64,
    pub fat_root_bytes: u32,
    pub brook_boot: bool,
    pub multiboot: bool,
    pub write_blocked: VolumeWriteBlocked,
}
impl Default for VolumeIdentity {
    fn default() -> Self {
        Self {
            fs: VolumeFs::Unknown,
            label: [0; VolumeLabelBytes],
            uuid: [0; VolumeUuidBytes],
            unsupported: VolumeUnsupported::None,
            fat_root_sector: 0,
            fat_root_bytes: 0,
            brook_boot: false,
            multiboot: false,
            write_blocked: VolumeWriteBlocked::None,
        }
    }
}
/// README cap for by-value FFI state.
const ByValueMaximumBytes: usize = 256;
const _: () = assert!(size_of::<VolumeIdentity>() <= ByValueMaximumBytes);

pub fn same(bytes: &[u8], offset: usize, text: &[u8]) -> bool {
    bytes
        .get(offset..)
        .is_some_and(|bytes| bytes.starts_with(text))
}
fn hex(value: u8) -> u8 {
    b"0123456789abcdef"[usize::from(value & NibbleMask)]
}
fn hex_upper(value: u8) -> u8 {
    b"0123456789ABCDEF"[usize::from(value & NibbleMask)]
}

fn probe_encrypted(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    if same(head, 0, b"BRKVOL1\0") {
        id.fs = VolumeFs::Brkvol;
        id.unsupported = VolumeUnsupported::Brkvol;
    } else if same(head, 0, b"LUKS\xba\xbe") {
        id.fs = VolumeFs::Luks;
        id.unsupported = VolumeUnsupported::Luks;
    } else if same(head, BootOemOffset, b"-FVE-FS-") {
        id.fs = VolumeFs::BitLocker;
        id.unsupported = VolumeUnsupported::BitLocker;
    }
    id
}
fn probe_ntfs(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    if !same(head, BootOemOffset, b"NTFS    ")
        || read_u16_le(head, BootSignatureOffset) != Some(BootSignature)
    {
        return id;
    }
    let serial = u64::from(read_u32_le(head, NtfsSerialLowOffset).unwrap_or(0))
        | (u64::from(read_u32_le(head, NtfsSerialHighOffset).unwrap_or(0)) << u32::BITS);
    id.fs = VolumeFs::Ntfs;
    for i in 0..NtfsSerialDigits {
        id.uuid[i] = hex_upper((serial >> (u64::BITS - NibbleBits * (i as u32 + 1))) as u8);
    }
    id
}
fn format_fat_serial(uuid: &mut [u8; VolumeUuidBytes], serial: u32) {
    for i in 0..FatSerialDigits {
        let at = if i < FatSerialHalfDigits { i } else { i + 1 };
        uuid[at] = hex_upper((serial >> (u32::BITS - NibbleBits * (i as u32 + 1))) as u8);
    }
    uuid[FatSerialHalfDigits] = b'-';
    uuid[FatSerialTextBytes] = 0;
}

fn probe_exfat(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    if same(head, BootOemOffset, b"EXFAT   ") {
        id.fs = VolumeFs::ExFat;
        id.unsupported = VolumeUnsupported::ExFat;
        format_fat_serial(
            &mut id.uuid,
            read_u32_le(head, ExFatSerialOffset).unwrap_or(0),
        );
    }
    id
}
fn probe_swap(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    if head.len() >= ProbePageBytes
        && (same(head, SwapSignatureOffset, b"SWAPSPACE2")
            || same(head, SwapSignatureOffset, b"SWAP-SPACE"))
    {
        id.fs = VolumeFs::Swap;
        id.unsupported = VolumeUnsupported::Swap;
    }
    id
}
fn probe_ext(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    let sb = &head[ExtSuperblockOffset..];
    if read_u16_le(sb, ExtMagicOffset) != Some(ExtMagic) {
        return id;
    }
    let compat = read_u32_le(sb, ExtCompatOffset).unwrap_or(0);
    let incompat = read_u32_le(sb, ExtIncompatOffset).unwrap_or(0);
    let revision = read_u32_le(sb, ExtRevisionOffset).unwrap_or(0);
    id.fs = if incompat & !(IncompatFiletype | IncompatRecover) != 0 {
        VolumeFs::Ext4
    } else if compat & CompatJournal != 0 {
        VolumeFs::Ext3
    } else {
        VolumeFs::Ext2
    };
    if revision >= ExtDynamicRevision {
        copy_label(
            &mut id.label,
            &sb[ExtLabelOffset..ExtLabelOffset + ExtLabelBytes],
        );
        let uuid = &sb[ExtUuidOffset..ExtUuidOffset + ExtUuidBytes];
        let mut at = 0;
        for (i, &byte) in uuid.iter().enumerate() {
            if ExtUuidHyphenBefore.contains(&i) {
                id.uuid[at] = b'-';
                at += 1;
            }
            id.uuid[at] = hex(byte >> NibbleBits);
            id.uuid[at + 1] = hex(byte);
            at += 2;
        }
        id.uuid[at] = 0;
    }
    let ro_compat = read_u32_le(sb, ExtRoCompatOffset).unwrap_or(0);
    let state = read_u16_le(sb, ExtStateOffset).unwrap_or(0);
    if state & ExtClean == 0 || state & ExtErrors != 0 {
        id.write_blocked = VolumeWriteBlocked::Unclean;
    } else if revision >= ExtDynamicRevision && ro_compat & !RoCompatKnown != 0 {
        id.write_blocked = VolumeWriteBlocked::ExtRoCompat;
    }
    if incompat & IncompatJournalDevice != 0 {
        id.unsupported = VolumeUnsupported::ExternalJournal;
    } else if incompat & IncompatRecover != 0 {
        id.unsupported = VolumeUnsupported::NeedsRecovery;
    } else if id.fs == VolumeFs::Ext4 {
        id.unsupported = VolumeUnsupported::Ext4;
    }
    id
}

fn probe_fat(head: &[u8]) -> VolumeIdentity {
    let mut id = VolumeIdentity::default();
    let sector = read_u16_le(head, FatSectorSizeOffset).unwrap_or(0);
    let per_cluster = head[FatSectorsPerClusterOffset];
    let reserved = read_u16_le(head, FatReservedSectorsOffset).unwrap_or(0);
    let fats = head[FatCountOffset];
    let root_entries = read_u16_le(head, FatRootEntriesOffset).unwrap_or(0);
    let total16 = read_u16_le(head, FatTotalSectors16Offset).unwrap_or(0);
    let total = if total16 != 0 {
        u32::from(total16)
    } else {
        read_u32_le(head, FatTotalSectors32Offset).unwrap_or(0)
    };
    let fat_sectors16 = read_u16_le(head, FatSectors16Offset).unwrap_or(0);
    let fat_sectors = if fat_sectors16 != 0 {
        u32::from(fat_sectors16)
    } else {
        read_u32_le(head, FatSectors32Offset).unwrap_or(0)
    };
    let jump = matches!(head[FatJumpOffset], FatShortJump | FatNearJump);
    let sector_ok =
        (FatSectorMinimum..=FatSectorMaximum).contains(&sector) && sector.is_power_of_two();
    let media = head[FatMediaOffset];
    if !jump
        || !sector_ok
        || !per_cluster.is_power_of_two()
        || reserved == 0
        || fats == 0
        || fats > FatMaximumCopies
        || total == 0
        || fat_sectors == 0
        || (media != FatRemovableMedia && media < FatFixedMediaMinimum)
        || read_u16_le(head, BootSignatureOffset) != Some(BootSignature)
    {
        return id;
    }
    let root_sectors =
        (u32::from(root_entries) * FatDirectoryEntryBytes as u32).div_ceil(u32::from(sector));
    let meta =
        u64::from(reserved) + u64::from(fats) * u64::from(fat_sectors) + u64::from(root_sectors);
    if meta >= u64::from(total) {
        return id;
    }
    let clusters = (u64::from(total) - meta) / u64::from(per_cluster);
    let fat32 = root_entries == 0 && fat_sectors16 == 0;
    id.fs = if fat32 {
        VolumeFs::Fat32
    } else if clusters < Fat12ClusterThreshold {
        VolumeFs::Fat12
    } else {
        VolumeFs::Fat16
    };
    let ext = &head[if fat32 {
        Fat32ExtendedBpbOffset
    } else {
        FatExtendedBpbOffset
    }..];
    let signature = ext[FatSerialSignatureOffset];
    if matches!(
        signature,
        FatSerialAndLabelSignature | FatSerialOnlySignature
    ) {
        format_fat_serial(&mut id.uuid, read_u32_le(ext, FatSerialOffset).unwrap_or(0));
        if signature == FatSerialAndLabelSignature {
            copy_label(
                &mut id.label,
                &ext[FatLabelOffset..FatLabelOffset + FatLabelBytes],
            );
            if same(&id.label, 0, FatNoName) {
                id.label[0] = 0;
            }
        }
    }
    let units = u64::from(sector / FatRootSectorUnitBytes);
    if fat32 {
        let root_cluster = read_u32_le(head, FatRootClusterOffset).unwrap_or(0);
        if root_cluster >= FatFirstDataCluster
            && u64::from(root_cluster - FatFirstDataCluster) < clusters
        {
            id.fat_root_sector = (meta
                + u64::from(root_cluster - FatFirstDataCluster) * u64::from(per_cluster))
                * units;
            id.fat_root_bytes = u32::from(per_cluster) * u32::from(sector);
        }
    } else if root_sectors != 0 {
        id.fat_root_sector =
            (u64::from(reserved) + u64::from(fats) * u64::from(fat_sectors)) * units;
        id.fat_root_bytes = root_sectors * u32::from(sector);
    }
    id.fat_root_bytes = id.fat_root_bytes.min(FatRootReadMaximum);
    id
}

pub fn probe(head: &[u8]) -> VolumeIdentity {
    if head.len() < ProbeMinimumBytes {
        return VolumeIdentity::default();
    }
    // The original family order is significant when a snapshot has more than one signature.
    for family in [
        probe_encrypted,
        probe_ntfs,
        probe_exfat,
        probe_swap,
        probe_ext,
        probe_fat,
    ] {
        let id = family(head);
        if id.fs != VolumeFs::Unknown {
            return id;
        }
    }
    VolumeIdentity::default()
}

#[cfg(test)]
mod tests {
    use super::*;
    use brook_shared::utilities::byte_order::ByteOrder::{write_u16_le, write_u32_le};

    #[test]
    fn snapshot_families_and_text_fields() {
        let mut head = [0; ProbePageBytes];
        assert_eq!(probe(&head[..ProbeMinimumBytes - 1]).fs, VolumeFs::Unknown);
        assert_eq!(probe(&head).fs, VolumeFs::Unknown);
        head[..8].copy_from_slice(b"BRKVOL1\0");
        assert_eq!(probe(&head).fs, VolumeFs::Brkvol);
        head.fill(0);
        head[..6].copy_from_slice(b"LUKS\xba\xbe");
        assert_eq!(probe(&head).fs, VolumeFs::Luks);
        head.fill(0);
        head[BootOemOffset..BootOemOffset + 8].copy_from_slice(b"-FVE-FS-");
        assert_eq!(probe(&head).fs, VolumeFs::BitLocker);
        head[BootOemOffset..BootOemOffset + 8].copy_from_slice(b"NTFS    ");
        write_u16_le(&mut head, BootSignatureOffset, BootSignature);
        write_u32_le(&mut head, NtfsSerialLowOffset, 0x89abcdef);
        write_u32_le(&mut head, NtfsSerialHighOffset, 0x01234567);
        assert_eq!(&probe(&head).uuid[..17], b"0123456789ABCDEF\0");
        head[BootOemOffset..BootOemOffset + 8].copy_from_slice(b"EXFAT   ");
        write_u32_le(&mut head, ExFatSerialOffset, 0x0123abcd);
        assert_eq!(&probe(&head).uuid[..10], b"0123-ABCD\0");
        head.fill(0);
        head[SwapSignatureOffset..].copy_from_slice(b"SWAPSPACE2");
        assert_eq!(probe(&head).fs, VolumeFs::Swap);
        head.fill(0);
        let sb = &mut head[ExtSuperblockOffset..];
        write_u16_le(sb, ExtMagicOffset, ExtMagic);
        write_u16_le(sb, ExtStateOffset, ExtClean);
        write_u32_le(sb, ExtRevisionOffset, ExtDynamicRevision);
        sb[ExtLabelOffset..ExtLabelOffset + 4].copy_from_slice(b"ext ");
        let id = probe(&head);
        assert_eq!(id.fs, VolumeFs::Ext2);
        assert_eq!(&id.label[..4], b"ext\0");
        assert_eq!(&id.uuid[..37], b"00000000-0000-0000-0000-000000000000\0");
        head.fill(0);
        head[FatJumpOffset] = FatShortJump;
        write_u16_le(&mut head, BootSignatureOffset, BootSignature);
        write_u16_le(&mut head, FatSectorSizeOffset, FatSectorMinimum);
        head[FatSectorsPerClusterOffset] = 1;
        write_u16_le(&mut head, FatReservedSectorsOffset, 1);
        head[FatCountOffset] = 2;
        write_u16_le(&mut head, FatRootEntriesOffset, 224);
        write_u16_le(&mut head, FatTotalSectors16Offset, 4096);
        head[FatMediaOffset] = FatFixedMediaMinimum;
        write_u16_le(&mut head, FatSectors16Offset, 9);
        head[FatExtendedBpbOffset + FatSerialSignatureOffset] = FatSerialAndLabelSignature;
        write_u32_le(
            &mut head,
            FatExtendedBpbOffset + FatSerialOffset,
            0x89abcdef,
        );
        let id = probe(&head);
        assert_eq!(id.fs, VolumeFs::Fat12);
        assert_eq!(&id.uuid[..10], b"89AB-CDEF\0");
        assert_eq!(id.fat_root_sector, 19);
    }
}
