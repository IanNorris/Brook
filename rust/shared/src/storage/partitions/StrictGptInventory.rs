//! Read-only GPT validation for installation inventory: the Rust twin of
//! `src/kernel/src/strict_gpt_inventory.h` (twin rule, docs/brook/rust-port.md: the loader also
//! includes the C++ header, so it stays until the atomic cutover in M3; a permanent parity test
//! compares the two). The caller supplies already-read sectors; nothing here does I/O.
//! Concept: docs/os-concepts/gpt-partition-tables.md.
//!
//! The functions take byte slices and read only inside them. The C++ took bare pointers whose
//! lengths were implied (a 512-byte sector, `entry_size * count`); the Rust callers lend exact
//! lengths, and a slice of any other length is refused with the same result as a missing buffer.
#![forbid(unsafe_code)]

use crate::units::LogicalBlockAddress::LogicalBlockAddress;
use crate::units::SectorCount::SectorCount;
use crate::utilities::checksums::Crc32::{self, Crc32Initial, crc32_update};

/// Logical sector size the validation supports (4 KiB sectors are refused).
pub const SupportedSectorBytes: u32 = 512;
/// Smallest disk the header checks accept (two headers and two minimum entry arrays plus one).
const MinimumSectorsForGeometry: u64 = 4;
/// Smallest disk that can hold a protective MBR and the GPT header.
const MinimumSectorsForMbr: u64 = 2;
/// GPT header fields at their on-disk byte offsets.
const SignatureOffset: usize = 0;
const RevisionOffset: usize = 8;
const HeaderSizeOffset: usize = 12;
const HeaderCrcOffset: usize = 16;
const HeaderReservedOffset: usize = 20;
const CurrentLbaOffset: usize = 24;
const AlternateLbaOffset: usize = 32;
const FirstUsableOffset: usize = 40;
const LastUsableOffset: usize = 48;
const DiskGuidOffset: usize = 56;
const EntriesLbaOffset: usize = 72;
const EntryCountOffset: usize = 80;
const EntrySizeOffset: usize = 84;
const EntriesCrcOffset: usize = 88;
/// Bytes of the CRC field, which the header checksum treats as zero.
const CrcFieldBytes: usize = 4;
/// The remainder of the sector after the 92-byte header must be zero.
const HeaderFixedBytes: usize = 92;
const HeaderSectorBytes: usize = 512;
const Signature: [u8; 8] = *b"EFI PART";
/// GPT revision 1.0.
const SupportedRevision: u32 = 0x0001_0000;
const MaximumHeaderSize: u32 = 512;
/// Bytes of a GUID (disk and partition identifiers).
const GuidBytes: usize = 16;
/// Layout limits (intentional, see the C++ header comment): up to 128 entries of 128 to 8192
/// bytes (a power of two), at most 1 MiB in total.
const MaximumEntryCount: u32 = 128;
const MinimumEntrySize: u32 = 128;
const MaximumEntrySize: u32 = 8192;
const MaximumEntryArrayBytes: u64 = 1024 * 1024;
const SectorBytes: u64 = 512;
/// The primary header's entry array starts at LBA 2 or later; usable space starts at LBA 34.
const MinimumPrimaryEntriesLba: u64 = 2;
const MinimumFirstUsable: u64 = 34;
/// Disk must hold the backup header (1 sector) and the 32-sector backup entry array after the
/// last usable sector, plus the usable area itself.
const MinimumSectorsForLayout: u64 = 68;
const BackupTailSectors: u64 = 33;
/// An entry's fields at their on-disk offsets (128-byte entry minimum).
const PartitionTypeOffset: usize = 0;
const PartitionUniqueOffset: usize = 16;
const PartitionFirstOffset: usize = 32;
const PartitionLastOffset: usize = 40;
const PartitionReservedOffset: usize = 128;
/// Protective MBR layout.
const MbrSignatureOffsets: [(usize, u8); 2] = [(510, 0x55), (511, 0xaa)];
const MbrEntriesOffset: usize = 446;
const MbrEntryBytes: usize = 16;
const MbrEntryCount: usize = 4;
const MbrTypeOffset: usize = 4;
const MbrFirstSectorOffset: usize = 8;
const MbrSectorCountOffset: usize = 12;
const MbrProtectiveType: u8 = 0xee;
/// A protective entry covers LBA 1 through the end of the disk, saturating at 32 bits.
const MbrProtectiveFirstSector: u32 = 1;
const MbrLengthSaturation: u64 = 0xffff_ffff;
const BitsPerByte: u32 = 8;
const Le32Bytes: usize = 4;
const Le64Bytes: usize = 8;

/// Outcome of the GPT checks; the numbers match the C++ `StrictGptResult` enumerators.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StrictGptResult {
    Ok = 0,
    UnsupportedGeometry = 1,
    InvalidHeader = 2,
    HeaderChecksum = 3,
    InvalidLayout = 4,
    EntryChecksum = 5,
    CopiesDiffer = 6,
    InvalidPartition = 7,
    OverlappingPartitions = 8,
}

/// Classification of the protective MBR; the numbers match the C++ `StrictMbrResult`.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StrictMbrResult {
    Protective = 0,
    Hybrid = 1,
    Missing = 2,
    Invalid = 3,
}

/// A validated GPT header (the fields later checks need). Layout matches the C++ struct.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StrictGptHeader {
    pub current: LogicalBlockAddress,
    pub alternate: LogicalBlockAddress,
    pub first_usable: LogicalBlockAddress,
    pub last_usable: LogicalBlockAddress,
    pub entries_lba: LogicalBlockAddress,
    pub count: u32,
    pub entry_size: u32,
    pub entries_crc: u32,
    // literal: a GUID is 16 bytes (GuidBytes); the array length stays a literal so the generated C header has a size
    pub disk_guid: [u8; 16],
}

/// The all-zero header the outcome carries when nothing was decoded.
pub const EmptyHeader: StrictGptHeader = StrictGptHeader {
    current: LogicalBlockAddress::new(0),
    alternate: LogicalBlockAddress::new(0),
    first_usable: LogicalBlockAddress::new(0),
    last_usable: LogicalBlockAddress::new(0),
    entries_lba: LogicalBlockAddress::new(0),
    count: 0,
    entry_size: 0,
    entries_crc: 0,
    disk_guid: [0; 16], // literal: GuidBytes, as in the struct
};

/// What `check_header` found. `header` is Some when the fields were decoded, which the C++ did as
/// soon as the checksum passed (so also when the layout was then refused).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HeaderCheck {
    pub result: StrictGptResult,
    pub header: Option<StrictGptHeader>,
}

/// One byte, or zero past the end. Callers validate lengths first, so the zero is never used;
/// it keeps every read panic-free without an index.
fn byte_at(bytes: &[u8], index: usize) -> u8 {
    bytes.get(index).copied().unwrap_or(0)
}

fn little_endian_32(bytes: &[u8], at: usize) -> u32 {
    (0..Le32Bytes).fold(0u32, |value, position| {
        value | u32::from(byte_at(bytes, at + position)) << (BitsPerByte * position as u32)
    })
}

fn little_endian_64(bytes: &[u8], at: usize) -> u64 {
    (0..Le64Bytes).fold(0u64, |value, position| {
        value | u64::from(byte_at(bytes, at + position)) << (BitsPerByte * position as u32)
    })
}

fn all_zero(bytes: &[u8], from: usize, to: usize) -> bool {
    (from..to).all(|index| byte_at(bytes, index) == 0)
}

/// CRC-32 (IEEE, reflected) of `bytes`. With `header_mode` the four checksum bytes of a GPT header
/// (offsets 16 to 19) count as zero, so a header can be checked against its own stored value.
/// The CRC itself is the shared one in `utilities::checksums::Crc32`; this only feeds it the header
/// in three pieces, with zeros in place of the stored field.
pub fn crc32(bytes: &[u8], header_mode: bool) -> u32 {
    if !header_mode {
        return Crc32::crc32(bytes);
    }
    // Clamp both field ends to the input, as the C++ did by testing each byte's index: a shorter
    // input simply ends inside, or before, the field.
    let field_start = HeaderCrcOffset.min(bytes.len());
    let field_end = (HeaderCrcOffset + CrcFieldBytes).min(bytes.len());
    let zeroed_field = [0_u8; CrcFieldBytes];
    let before = bytes.get(..field_start).unwrap_or_default();
    let field = zeroed_field
        .get(..field_end - field_start)
        .unwrap_or_default();
    let after = bytes.get(field_end..).unwrap_or_default();
    let crc = [before, field, after]
        .iter()
        .fold(Crc32Initial, |crc, piece| crc32_update(crc, piece));
    !crc
}

/// Classifies a protective MBR (one sector) for a disk of `sectors`. Hybrid MBRs are reported, not
/// treated as ordinary GPT: they need a separate installation decision.
pub fn protective_mbr(mbr: Option<&[u8]>, sectors: SectorCount) -> StrictMbrResult {
    let Some(mbr) = mbr else {
        return StrictMbrResult::Invalid;
    };
    let sectors = sectors.get();
    if mbr.len() != HeaderSectorBytes
        || sectors < MinimumSectorsForMbr
        || MbrSignatureOffsets
            .iter()
            .any(|&(offset, expected)| byte_at(mbr, offset) != expected)
    {
        return StrictMbrResult::Invalid;
    }
    let mut protective = 0u32;
    let mut other = 0u32;
    // sectors >= 2 here, so the subtraction cannot underflow.
    let maximum_length = (sectors - 1).min(MbrLengthSaturation);
    for slot in 0..MbrEntryCount {
        let start = MbrEntriesOffset + slot * MbrEntryBytes;
        let kind = byte_at(mbr, start + MbrTypeOffset);
        if kind == 0 {
            if !all_zero(mbr, start, start + MbrEntryBytes) {
                return StrictMbrResult::Invalid;
            }
            continue;
        }
        if kind != MbrProtectiveType {
            other += 1;
            continue;
        }
        protective += 1;
        let boot_flag = byte_at(mbr, start);
        if boot_flag != 0
            || little_endian_32(mbr, start + MbrFirstSectorOffset) != MbrProtectiveFirstSector
            || u64::from(little_endian_32(mbr, start + MbrSectorCountOffset)) != maximum_length
        {
            return StrictMbrResult::Invalid;
        }
    }
    if protective == 0 {
        StrictMbrResult::Missing
    } else if protective != 1 {
        StrictMbrResult::Invalid
    } else if other != 0 {
        StrictMbrResult::Hybrid
    } else {
        StrictMbrResult::Protective
    }
}

/// Decodes the header fields from a header sector whose size and checksum were already checked.
fn decode_header(header: &[u8]) -> StrictGptHeader {
    let mut disk_guid = [0u8; 16]; // literal: GuidBytes
    for (position, slot) in disk_guid.iter_mut().enumerate() {
        *slot = byte_at(header, DiskGuidOffset + position);
    }
    StrictGptHeader {
        current: LogicalBlockAddress::new(little_endian_64(header, CurrentLbaOffset)),
        alternate: LogicalBlockAddress::new(little_endian_64(header, AlternateLbaOffset)),
        first_usable: LogicalBlockAddress::new(little_endian_64(header, FirstUsableOffset)),
        last_usable: LogicalBlockAddress::new(little_endian_64(header, LastUsableOffset)),
        entries_lba: LogicalBlockAddress::new(little_endian_64(header, EntriesLbaOffset)),
        count: little_endian_32(header, EntryCountOffset),
        entry_size: little_endian_32(header, EntrySizeOffset),
        entries_crc: little_endian_32(header, EntriesCrcOffset),
        disk_guid,
    }
}

/// Whether a decoded header describes a legal layout on a disk of `sectors` (the primary header at
/// LBA 1 with its entry array before the usable area, or the backup in the last sector with its
/// array after it).
fn layout_is_legal(header: &StrictGptHeader, sectors: u64, backup: bool) -> bool {
    // sectors >= 4 here (geometry check), so `sectors - 1` cannot underflow.
    let expected_current = if backup { sectors - 1 } else { 1 };
    let expected_alternate = if backup { 1 } else { sectors - 1 };
    if header.current.get() != expected_current
        || header.alternate.get() != expected_alternate
        || header.disk_guid.iter().all(|&byte| byte == 0)
        || sectors < MinimumSectorsForLayout
    {
        return false;
    }
    // sectors >= 68: `sectors - BackupTailSectors` cannot underflow.
    let first = header.first_usable.get();
    let last = header.last_usable.get();
    let array_bytes = u64::from(header.count) * u64::from(header.entry_size);
    if first < MinimumFirstUsable
        || first > last
        || last >= sectors - BackupTailSectors
        || header.count == 0
        || header.count > MaximumEntryCount
        || header.entry_size < MinimumEntrySize
        || !header.entry_size.is_power_of_two()
        || header.entry_size > MaximumEntrySize
        || array_bytes > MaximumEntryArrayBytes
    {
        return false;
    }
    let blocks = array_bytes.div_ceil(SectorBytes);
    let start = header.entries_lba.get();
    if start >= sectors || blocks > sectors - start {
        return false;
    }
    // start < sectors and blocks <= sectors - start: the sum cannot overflow.
    let end = start + blocks;
    if backup {
        start > last && end < sectors
    } else {
        start >= MinimumPrimaryEntriesLba && end <= first
    }
}

/// Checks one GPT header sector of a disk of `sectors` and decodes it. `sector_size` is the size
/// the caller read the sector at; only 512 is supported. The decoded fields are returned for every
/// result after the checksum passed, as the C++ filled its output at that point.
pub fn check_header(
    header: Option<&[u8]>,
    sector_size: u32,
    sectors: SectorCount,
    backup: bool,
) -> HeaderCheck {
    let refused = |result| HeaderCheck {
        result,
        header: None,
    };
    let sectors = sectors.get();
    let Some(header) = header else {
        return refused(StrictGptResult::UnsupportedGeometry);
    };
    if sector_size != SupportedSectorBytes
        || sectors < MinimumSectorsForGeometry
        || header.len() != HeaderSectorBytes
    {
        return refused(StrictGptResult::UnsupportedGeometry);
    }
    if !Signature
        .iter()
        .enumerate()
        .all(|(position, &expected)| byte_at(header, SignatureOffset + position) == expected)
    {
        return refused(StrictGptResult::InvalidHeader);
    }
    let size = little_endian_32(header, HeaderSizeOffset);
    if little_endian_32(header, RevisionOffset) != SupportedRevision
        || size < HeaderFixedBytes as u32
        || size > MaximumHeaderSize
        || little_endian_32(header, HeaderReservedOffset) != 0
        || !all_zero(header, HeaderFixedBytes, HeaderSectorBytes)
    {
        return refused(StrictGptResult::InvalidHeader);
    }
    // size <= 512 here, so the cut stays inside the sector.
    let covered = header.get(..size as usize).unwrap_or(header);
    if crc32(covered, true) != little_endian_32(header, HeaderCrcOffset) {
        return refused(StrictGptResult::HeaderChecksum);
    }
    let decoded = decode_header(header);
    let result = if layout_is_legal(&decoded, sectors, backup) {
        StrictGptResult::Ok
    } else {
        StrictGptResult::InvalidLayout
    };
    HeaderCheck {
        result,
        header: Some(decoded),
    }
}

/// One entry of the array, or None when the array is too short for it.
fn entry_of<'a>(entries: &'a [u8], header: &StrictGptHeader, index: u32) -> Option<&'a [u8]> {
    let size = header.entry_size as usize;
    let start = (index as usize).checked_mul(size)?;
    entries.get(start..start.checked_add(size)?)
}

/// Whether the (non-empty) entry is a legal partition inside the usable area.
fn partition_is_legal(entry: &[u8], header: &StrictGptHeader) -> bool {
    if !all_zero(entry, PartitionReservedOffset, entry.len()) {
        return false;
    }
    let first = little_endian_64(entry, PartitionFirstOffset);
    let last = little_endian_64(entry, PartitionLastOffset);
    !(all_zero(
        entry,
        PartitionUniqueOffset,
        PartitionUniqueOffset + GuidBytes,
    ) || first < header.first_usable.get()
        || first > last
        || last > header.last_usable.get())
}

/// Compares the primary and backup copies and validates the partitions. Both headers must already
/// have passed `check_header` and each array must be the complete declared array (`entries` is
/// exactly `count * entry_size` bytes). A header that could not have passed (an entry size under
/// 128 with entries) is refused as `CopiesDiffer`. That is a deliberate deviation in two cases:
/// the C++ read out of bounds when such an entry is non-empty, and it returned `Ok` when every
/// entry is empty (all zero), where Rust still returns `CopiesDiffer`. Both are unreachable after
/// `check_header`, which refuses an entry size under 128.
pub fn check_copies(
    first: &StrictGptHeader,
    first_entries: Option<&[u8]>,
    second: &StrictGptHeader,
    second_entries: Option<&[u8]>,
) -> StrictGptResult {
    let (Some(first_entries), Some(second_entries)) = (first_entries, second_entries) else {
        return StrictGptResult::CopiesDiffer;
    };
    let bytes = first_entries.len();
    if second_entries.len() != bytes
        || u64::from(first.count) * u64::from(first.entry_size) != bytes as u64
        || first.count != second.count
        || first.entry_size != second.entry_size
        || first.entries_crc != second.entries_crc
        || first.first_usable != second.first_usable
        || first.last_usable != second.last_usable
        || first.disk_guid != second.disk_guid
        || (first.count > 0 && first.entry_size < MinimumEntrySize)
    {
        return StrictGptResult::CopiesDiffer;
    }
    if crc32(first_entries, false) != first.entries_crc
        || crc32(second_entries, false) != second.entries_crc
    {
        return StrictGptResult::EntryChecksum;
    }
    if first_entries != second_entries {
        return StrictGptResult::CopiesDiffer;
    }
    for index in 0..first.count {
        let Some(entry) = entry_of(first_entries, first, index) else {
            return StrictGptResult::CopiesDiffer;
        };
        if all_zero(entry, PartitionTypeOffset, PartitionTypeOffset + GuidBytes) {
            continue;
        }
        if !partition_is_legal(entry, first) {
            return StrictGptResult::InvalidPartition;
        }
        let this_first = little_endian_64(entry, PartitionFirstOffset);
        let this_last = little_endian_64(entry, PartitionLastOffset);
        for prior_index in 0..index {
            let Some(prior) = entry_of(first_entries, first, prior_index) else {
                return StrictGptResult::CopiesDiffer;
            };
            if all_zero(prior, PartitionTypeOffset, PartitionTypeOffset + GuidBytes) {
                continue;
            }
            let disjoint = this_last < little_endian_64(prior, PartitionFirstOffset)
                || this_first > little_endian_64(prior, PartitionLastOffset);
            if !disjoint {
                return StrictGptResult::OverlappingPartitions;
            }
            let unique_range = PartitionUniqueOffset..PartitionUniqueOffset + GuidBytes;
            if entry.get(unique_range.clone()) == prior.get(unique_range) {
                return StrictGptResult::InvalidPartition;
            }
        }
    }
    StrictGptResult::Ok
}

#[cfg(test)]
mod tests {
    extern crate alloc;
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    const DiskSectors: u64 = 100_000;
    const ArrayEntries: u32 = 4;
    const ArrayBytes: usize = (ArrayEntries * MinimumEntrySize) as usize;
    const FirstPartition: (u64, u64) = (2048, 4095);
    const SecondPartition: (u64, u64) = (4096, 8191);

    fn put32(bytes: &mut [u8], at: usize, value: u32) {
        bytes[at..at + 4].copy_from_slice(&value.to_le_bytes());
    }

    fn put64(bytes: &mut [u8], at: usize, value: u64) {
        bytes[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }

    fn sectors(value: u64) -> SectorCount {
        SectorCount::new(value)
    }

    /// Two partitions in an array of four 128-byte entries.
    fn entries() -> Vec<u8> {
        let mut array = vec![0u8; ArrayBytes];
        for (slot, (id, (first, last))) in [(1u8, FirstPartition), (2, SecondPartition)]
            .into_iter()
            .enumerate()
        {
            let at = slot * MinimumEntrySize as usize;
            array[at] = 0xaf;
            array[at + PartitionUniqueOffset] = id;
            put64(&mut array, at + PartitionFirstOffset, first);
            put64(&mut array, at + PartitionLastOffset, last);
        }
        array
    }

    fn header(backup: bool, crc: u32) -> Vec<u8> {
        let mut h = vec![0u8; HeaderSectorBytes];
        h[..8].copy_from_slice(&Signature);
        put32(&mut h, RevisionOffset, SupportedRevision);
        put32(&mut h, HeaderSizeOffset, HeaderFixedBytes as u32);
        put64(
            &mut h,
            CurrentLbaOffset,
            if backup { DiskSectors - 1 } else { 1 },
        );
        put64(
            &mut h,
            AlternateLbaOffset,
            if backup { 1 } else { DiskSectors - 1 },
        );
        put64(&mut h, FirstUsableOffset, MinimumFirstUsable);
        put64(&mut h, LastUsableOffset, DiskSectors - 34);
        h[DiskGuidOffset] = 1;
        put64(
            &mut h,
            EntriesLbaOffset,
            if backup { DiskSectors - 2 } else { 2 },
        );
        put32(&mut h, EntryCountOffset, ArrayEntries);
        put32(&mut h, EntrySizeOffset, MinimumEntrySize);
        put32(&mut h, EntriesCrcOffset, crc);
        seal(&mut h);
        h
    }

    /// Recomputes the header checksum after an edit.
    fn seal(h: &mut [u8]) {
        put32(h, HeaderCrcOffset, 0);
        let crc = crc32(&h[..HeaderFixedBytes], true);
        put32(h, HeaderCrcOffset, crc);
    }

    fn parsed(backup: bool, array: &[u8]) -> StrictGptHeader {
        let bytes = header(backup, crc32(array, false));
        check_header(Some(&bytes), 512, sectors(DiskSectors), backup)
            .header
            .unwrap_or(EmptyHeader)
    }

    fn protective_mbr_bytes() -> Vec<u8> {
        let mut mbr = vec![0u8; HeaderSectorBytes];
        mbr[510] = 0x55;
        mbr[511] = 0xaa;
        mbr[MbrEntriesOffset + MbrTypeOffset] = MbrProtectiveType;
        put32(&mut mbr, MbrEntriesOffset + MbrFirstSectorOffset, 1);
        put32(
            &mut mbr,
            MbrEntriesOffset + MbrSectorCountOffset,
            (DiskSectors - 1) as u32,
        );
        mbr
    }

    #[test]
    fn crc32_matches_the_standard_check_value() {
        assert_eq!(crc32(b"123456789", false), 0xcbf4_3926);
        assert_eq!(crc32(&[], false), 0);
    }

    #[test]
    fn header_mode_zeroes_the_field_at_every_input_length() {
        // The C++ zeroed bytes 16 to 19 by index, so an input that ends before or inside the field
        // must checksum like a copy with whatever part of the field it holds set to zero.
        let longest = HeaderCrcOffset + CrcFieldBytes + CrcFieldBytes;
        let filled: Vec<u8> = (1..=longest).map(|value| value as u8).collect();
        for length in 0..=longest {
            let mut zeroed = filled[..length].to_vec();
            for byte in zeroed.iter_mut().skip(HeaderCrcOffset).take(CrcFieldBytes) {
                *byte = 0;
            }
            assert_eq!(
                crc32(&filled[..length], true),
                crc32(&zeroed, false),
                "length {length}"
            );
        }
    }

    #[test]
    fn header_mode_treats_the_checksum_field_as_zero() {
        let mut data = vec![0xffu8; 24];
        let plain_zeroed = {
            let mut zeroed = data.clone();
            zeroed[16..20].fill(0);
            crc32(&zeroed, false)
        };
        assert_eq!(crc32(&data, true), plain_zeroed);
        data[17] = 0;
        assert_eq!(crc32(&data, true), plain_zeroed);
        // Shorter than the field: nothing to zero.
        assert_eq!(crc32(&data[..16], true), crc32(&data[..16], false));
    }

    #[test]
    fn little_endian_readers_and_all_zero() {
        let bytes = [1u8, 2, 3, 4, 5, 6, 7, 8];
        assert_eq!(little_endian_32(&bytes, 0), 0x0403_0201);
        assert_eq!(little_endian_64(&bytes, 0), 0x0807_0605_0403_0201);
        assert_eq!(little_endian_32(&bytes, 6), 0x0000_0807);
        assert!(all_zero(&[0, 0, 1], 0, 2));
        assert!(!all_zero(&[0, 0, 1], 0, 3));
        assert!(all_zero(&[], 0, 0));
        assert_eq!(byte_at(&bytes, 99), 0);
    }

    #[test]
    fn protective_mbr_classifies() {
        let mut mbr = protective_mbr_bytes();
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(DiskSectors)),
            StrictMbrResult::Protective
        );
        mbr[MbrEntriesOffset + MbrEntryBytes + MbrTypeOffset] = 0x83;
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(DiskSectors)),
            StrictMbrResult::Hybrid
        );
        mbr[MbrEntriesOffset + MbrEntryBytes + MbrTypeOffset] = 0;
        assert_eq!(
            protective_mbr(None, sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(1)),
            StrictMbrResult::Invalid
        );
        assert_eq!(
            protective_mbr(Some(&mbr[..511]), sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
        mbr[MbrEntriesOffset + MbrEntryBytes + 1] = 1;
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
        mbr[MbrEntriesOffset + MbrEntryBytes + 1] = 0;
        put32(&mut mbr, MbrEntriesOffset + MbrFirstSectorOffset, 2);
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
        let mut none = vec![0u8; HeaderSectorBytes];
        none[510] = 0x55;
        none[511] = 0xaa;
        assert_eq!(
            protective_mbr(Some(&none), sectors(DiskSectors)),
            StrictMbrResult::Missing
        );
        // Two protective entries are invalid.
        let mut twice = protective_mbr_bytes();
        let second = MbrEntriesOffset + MbrEntryBytes;
        let (first_entry, rest) = twice.split_at_mut(second);
        rest[..MbrEntryBytes].copy_from_slice(&first_entry[MbrEntriesOffset..]);
        assert_eq!(
            protective_mbr(Some(&twice), sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
    }

    #[test]
    fn protective_length_saturates_at_32_bits() {
        let mut mbr = protective_mbr_bytes();
        put32(&mut mbr, MbrEntriesOffset + MbrSectorCountOffset, u32::MAX);
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(1 << 40)),
            StrictMbrResult::Protective
        );
        assert_eq!(
            protective_mbr(Some(&mbr), sectors(DiskSectors)),
            StrictMbrResult::Invalid
        );
    }

    #[test]
    fn valid_headers_pass_and_decode() {
        let array = entries();
        let crc = crc32(&array, false);
        let primary = check_header(Some(&header(false, crc)), 512, sectors(DiskSectors), false);
        assert_eq!(primary.result, StrictGptResult::Ok);
        let decoded = primary.header.unwrap_or(EmptyHeader);
        assert_eq!(
            (decoded.count, decoded.entry_size, decoded.entries_crc),
            (4, 128, crc)
        );
        assert_eq!(decoded.first_usable.get(), 34);
        let backup = check_header(Some(&header(true, crc)), 512, sectors(DiskSectors), true);
        assert_eq!(backup.result, StrictGptResult::Ok);
    }

    #[test]
    fn header_refusals_follow_the_c_order() {
        let good = header(false, 0);
        let check = |h: Option<&[u8]>, size: u32, disk: u64| {
            check_header(h, size, sectors(disk), false).result
        };
        assert_eq!(
            check(None, 512, DiskSectors),
            StrictGptResult::UnsupportedGeometry
        );
        assert_eq!(
            check(Some(&good), 4096, DiskSectors),
            StrictGptResult::UnsupportedGeometry
        );
        assert_eq!(
            check(Some(&good), 512, 3),
            StrictGptResult::UnsupportedGeometry
        );
        assert_eq!(
            check(Some(&good[..511]), 512, DiskSectors),
            StrictGptResult::UnsupportedGeometry
        );
        let mut bad = good.clone();
        bad[0] = b'X';
        assert_eq!(
            check(Some(&bad), 512, DiskSectors),
            StrictGptResult::InvalidHeader
        );
        let mut bad = good.clone();
        bad[HeaderFixedBytes] = 1;
        seal(&mut bad);
        assert_eq!(
            check(Some(&bad), 512, DiskSectors),
            StrictGptResult::InvalidHeader
        );
        let mut bad = good.clone();
        bad[DiskGuidOffset] = 9;
        assert_eq!(
            check(Some(&bad), 512, DiskSectors),
            StrictGptResult::HeaderChecksum
        );
    }

    #[test]
    fn layout_failures_still_return_the_decoded_header() {
        let mut bad = header(false, 0);
        put64(&mut bad, LastUsableOffset, DiskSectors);
        seal(&mut bad);
        let outcome = check_header(Some(&bad), 512, sectors(DiskSectors), false);
        assert_eq!(outcome.result, StrictGptResult::InvalidLayout);
        assert_eq!(
            outcome.header.map(|h| h.last_usable.get()),
            Some(DiskSectors)
        );
    }

    #[test]
    fn layout_limits() {
        let tweak = |edit: &dyn Fn(&mut Vec<u8>), backup: bool| {
            let mut h = header(backup, 0);
            edit(&mut h);
            seal(&mut h);
            check_header(Some(&h), 512, sectors(DiskSectors), backup).result
        };
        assert_eq!(
            tweak(&|h| put32(h, EntryCountOffset, 129), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put32(h, EntryCountOffset, 0), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put32(h, EntrySizeOffset, 192), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put32(h, EntrySizeOffset, 64), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put64(h, EntriesLbaOffset, 1), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put64(h, EntriesLbaOffset, 34), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put64(h, EntriesLbaOffset, DiskSectors - 1), true),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put64(h, EntriesLbaOffset, DiskSectors), true),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| h[DiskGuidOffset] = 0, false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(
            tweak(&|h| put64(h, CurrentLbaOffset, 2), false),
            StrictGptResult::InvalidLayout
        );
        assert_eq!(tweak(&|_| {}, false), StrictGptResult::Ok);
    }

    #[test]
    fn copies_pass_and_fail() {
        let array = entries();
        let first = parsed(false, &array);
        let second = parsed(true, &array);
        let check = |a: &StrictGptHeader,
                     ae: Option<&[u8]>,
                     b: &StrictGptHeader,
                     be: Option<&[u8]>| check_copies(a, ae, b, be);
        assert_eq!(
            check(&first, Some(&array), &second, Some(&array)),
            StrictGptResult::Ok
        );
        assert_eq!(
            check(&first, None, &second, Some(&array)),
            StrictGptResult::CopiesDiffer
        );
        assert_eq!(
            check(&first, Some(&array), &second, Some(&array[1..])),
            StrictGptResult::CopiesDiffer
        );
        let mut other = second;
        other.entries_crc ^= 1;
        assert_eq!(
            check(&first, Some(&array), &other, Some(&array)),
            StrictGptResult::CopiesDiffer
        );
        let mut short_entries = first;
        short_entries.entry_size = 64;
        short_entries.count = 8;
        let mut short_second = second;
        short_second.entry_size = 64;
        short_second.count = 8;
        assert_eq!(
            check(&short_entries, Some(&array), &short_second, Some(&array)),
            StrictGptResult::CopiesDiffer
        );
    }

    #[test]
    fn copies_check_the_array_checksum_and_equality() {
        let array = entries();
        let first = parsed(false, &array);
        let second = parsed(true, &array);
        let mut damaged = array.clone();
        damaged[40] ^= 1;
        assert_eq!(
            check_copies(&first, Some(&damaged), &second, Some(&array)),
            StrictGptResult::EntryChecksum
        );
        // Equal checksums but different arrays: only possible with a crafted second header.
        let mut swapped = array.clone();
        swapped.swap(0, 1);
        let mut third = first;
        third.entries_crc = crc32(&swapped, false);
        let mut fourth = second;
        fourth.entries_crc = third.entries_crc;
        assert_eq!(
            check_copies(&third, Some(&swapped), &fourth, Some(&swapped)),
            StrictGptResult::Ok
        );
        let mut one_each = fourth;
        one_each.entries_crc = third.entries_crc;
        assert_eq!(
            check_copies(&third, Some(&swapped), &one_each, Some(&array)),
            StrictGptResult::EntryChecksum
        );
    }

    fn fixed_array_with(edit: &dyn Fn(&mut Vec<u8>)) -> StrictGptResult {
        let mut array = entries();
        edit(&mut array);
        let first = parsed(false, &array);
        let second = parsed(true, &array);
        let mut sealed_first = first;
        sealed_first.entries_crc = crc32(&array, false);
        let mut sealed_second = second;
        sealed_second.entries_crc = sealed_first.entries_crc;
        check_copies(&sealed_first, Some(&array), &sealed_second, Some(&array))
    }

    #[test]
    fn partition_rules() {
        let entry = MinimumEntrySize as usize;
        assert_eq!(fixed_array_with(&|_| {}), StrictGptResult::Ok);
        assert_eq!(
            fixed_array_with(&|a| a[PartitionUniqueOffset] = 0),
            StrictGptResult::InvalidPartition
        );
        assert_eq!(
            fixed_array_with(&|a| put64(a, PartitionFirstOffset, 33)),
            StrictGptResult::InvalidPartition
        );
        assert_eq!(
            fixed_array_with(&|a| put64(a, PartitionLastOffset, 100)),
            StrictGptResult::InvalidPartition
        );
        assert_eq!(
            fixed_array_with(&|a| put64(a, PartitionLastOffset, DiskSectors)),
            StrictGptResult::InvalidPartition
        );
        assert_eq!(
            fixed_array_with(&|a| put64(a, entry + PartitionFirstOffset, 4095)),
            StrictGptResult::OverlappingPartitions
        );
        assert_eq!(
            fixed_array_with(&|a| a[entry + PartitionUniqueOffset] = 1),
            StrictGptResult::InvalidPartition
        );
        // An unused slot (all-zero type) is skipped whatever else it holds.
        assert_eq!(
            fixed_array_with(&|a| a[2 * entry + PartitionUniqueOffset] = 7),
            StrictGptResult::Ok
        );
    }

    #[test]
    fn long_entries_must_keep_their_tail_zero() {
        let long = 256usize;
        let mut array = vec![0u8; long * 2];
        array[0] = 0xaf;
        array[PartitionUniqueOffset] = 1;
        put64(&mut array, PartitionFirstOffset, FirstPartition.0);
        put64(&mut array, PartitionLastOffset, FirstPartition.1);
        let make = |array: &[u8]| {
            let mut header = parsed(false, &entries());
            header.entry_size = long as u32;
            header.count = 2;
            header.entries_crc = crc32(array, false);
            header
        };
        let mut second = make(&array);
        second.entries_crc = make(&array).entries_crc;
        assert_eq!(
            check_copies(&make(&array), Some(&array), &second, Some(&array)),
            StrictGptResult::Ok
        );
        array[PartitionReservedOffset + 3] = 1;
        let first = make(&array);
        assert_eq!(
            check_copies(&first, Some(&array), &first, Some(&array)),
            StrictGptResult::InvalidPartition
        );
    }

    #[test]
    fn entry_of_refuses_a_short_array() {
        let array = entries();
        let header = parsed(false, &array);
        assert!(entry_of(&array, &header, 3).is_some());
        assert!(entry_of(&array, &header, 4).is_none());
        assert!(entry_of(&array[..ArrayBytes - 1], &header, 3).is_none());
    }
}
