//! Pure decoding of SMBIOS entry points and bounded DMI structure tables.
#![forbid(unsafe_code)]

use brook_shared::units::{ByteCount::ByteCount, PhysicalAddress::PhysicalAddress};
use brook_shared::utilities::byte_order::ByteOrder::{read_u16_le, read_u32_le, read_u64_le};

pub const SmbiosTableMaxBytes: ByteCount = ByteCount::new(64 * 1024);
pub const DmiFieldBytes: usize = 64;
const Smbios2EntryBytes: usize = 0x1f;
const Smbios3EntryBytes: usize = 0x18;
const Smbios2LegacyEntryBytes: usize = 0x1e;
const Smbios2LengthOffset: usize = 5;
const Smbios2MajorOffset: usize = 6;
const Smbios2MinorOffset: usize = 7;
const Smbios2TableLengthOffset: usize = 0x16;
const Smbios2TableAddressOffset: usize = 0x18;
const Smbios2StructureCountOffset: usize = 0x1c;
const Smbios3LengthOffset: usize = 6;
const Smbios3MajorOffset: usize = 7;
const Smbios3MinorOffset: usize = 8;
const Smbios3TableLengthOffset: usize = 0x0c;
const Smbios3TableAddressOffset: usize = 0x10;
const IntermediateOffset: usize = 0x10;
const StructureHeaderBytes: usize = 4;
const BiosType: u8 = 0;
const SystemType: u8 = 1;
const BoardType: u8 = 2;
const EndType: u8 = 127;
const BiosFormattedMinimum: usize = 9;
const SystemFormattedMinimum: usize = 8;
const BoardFormattedMinimum: usize = 6;
const VendorIndexOffset: usize = 4;
const BiosVersionIndexOffset: usize = 5;
const BiosDateIndexOffset: usize = 8;
const ProductNameIndexOffset: usize = 5;
const ProductVersionIndexOffset: usize = 6;
const BoardNameIndexOffset: usize = 5;
const FirstPrintableAscii: u8 = 0x20;
const DeleteAscii: u8 = 0x7f;
const MaximumPriorRevision: u32 = 9999;
const DecimalRadix: u32 = 10;

type DmiField = [u8; DmiFieldBytes];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SmbiosEntry {
    pub table_address: PhysicalAddress,
    pub table_bytes: ByteCount,
    pub structure_count: u16,
    pub major: u8,
    pub minor: u8,
    pub is64: bool,
}

impl Default for SmbiosEntry {
    fn default() -> Self {
        Self {
            table_address: PhysicalAddress::new(0),
            table_bytes: ByteCount::new(0),
            structure_count: 0,
            major: 0,
            minor: 0,
            is64: false,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DmiInfo {
    pub valid: bool,
    pub smbios_major: u8,
    pub smbios_minor: u8,
    pub bios_vendor: DmiField,
    pub bios_version: DmiField,
    pub bios_date: DmiField,
    pub system_vendor: DmiField,
    pub product_name: DmiField,
    pub product_version: DmiField,
    pub board_vendor: DmiField,
    pub board_name: DmiField,
}

impl Default for DmiInfo {
    fn default() -> Self {
        Self {
            valid: false,
            smbios_major: 0,
            smbios_minor: 0,
            bios_vendor: [0; DmiFieldBytes],
            bios_version: [0; DmiFieldBytes],
            bios_date: [0; DmiFieldBytes],
            system_vendor: [0; DmiFieldBytes],
            product_name: [0; DmiFieldBytes],
            product_version: [0; DmiFieldBytes],
            board_vendor: [0; DmiFieldBytes],
            board_name: [0; DmiFieldBytes],
        }
    }
}

fn sum_zero(bytes: &[u8]) -> bool {
    bytes.iter().copied().fold(0u8, u8::wrapping_add) == 0
}

/// Reset the output on every call, retaining decoded fields when only the
/// final address/size validity predicate fails, as the original did.
pub fn parse_entry(ep: &[u8]) -> (bool, SmbiosEntry) {
    let mut out = SmbiosEntry::default();
    if ep.len() >= Smbios3EntryBytes && ep.starts_with(b"_SM3_") {
        let length = usize::from(ep[Smbios3LengthOffset]);
        if length < Smbios3EntryBytes || length > ep.len() || !sum_zero(&ep[..length]) {
            return (false, out);
        }
        let (Some(size), Some(address)) = (
            read_u32_le(ep, Smbios3TableLengthOffset),
            read_u64_le(ep, Smbios3TableAddressOffset),
        ) else {
            return (false, out);
        };
        out.major = ep[Smbios3MajorOffset];
        out.minor = ep[Smbios3MinorOffset];
        out.table_bytes = ByteCount::new(u64::from(size));
        out.table_address = PhysicalAddress::new(address);
        out.is64 = true;
    } else if ep.len() >= Smbios2EntryBytes && ep.starts_with(b"_SM_") {
        let length = usize::from(ep[Smbios2LengthOffset]);
        if !matches!(length, Smbios2LegacyEntryBytes | Smbios2EntryBytes)
            || length > ep.len()
            || !sum_zero(&ep[..length])
        {
            return (false, out);
        }
        let intermediate = &ep[IntermediateOffset..Smbios2EntryBytes];
        if !intermediate.starts_with(b"_DMI_") || !sum_zero(intermediate) {
            return (false, out);
        }
        let (Some(size), Some(address), Some(count)) = (
            read_u16_le(ep, Smbios2TableLengthOffset),
            read_u32_le(ep, Smbios2TableAddressOffset),
            read_u16_le(ep, Smbios2StructureCountOffset),
        ) else {
            return (false, out);
        };
        out.major = ep[Smbios2MajorOffset];
        out.minor = ep[Smbios2MinorOffset];
        out.table_bytes = ByteCount::new(u64::from(size));
        out.table_address = PhysicalAddress::new(u64::from(address));
        out.structure_count = count;
    } else {
        return (false, out);
    }
    (
        out.table_address.get() != 0 && out.table_bytes.get() >= StructureHeaderBytes as u64,
        out,
    )
}

// The bounded string set includes the terminating double NUL. Preserve the
// original field's trailing storage on repeated structures and only trim spaces.
fn copy_string(mut strings: &[u8], index: u8, out: &mut DmiField) {
    out[0] = 0;
    if index == 0 {
        return;
    }
    for _ in 1..index {
        let Some(end) = strings.iter().position(|&byte| byte == 0) else {
            return;
        };
        strings = &strings[end + 1..];
        if strings.first().is_none_or(|&byte| byte == 0) {
            return;
        }
    }
    let mut length = 0;
    for &byte in strings.iter().take(DmiFieldBytes - 1) {
        if byte == 0 {
            break;
        }
        out[length] = if (FirstPrintableAscii..DeleteAscii).contains(&byte) {
            byte
        } else {
            b'?'
        };
        length += 1;
    }
    while length > 0 && out[length - 1] == b' ' {
        length -= 1;
    }
    out[length] = 0;
}

/// Walk only complete formatted structures and their bounded string sets.
/// A table may have already produced useful fields before a later incomplete
/// structure. A system structure, rather than the overall walk, determines valid.
pub fn parse_table(mut table: &[u8], structure_count: u16) -> DmiInfo {
    let mut out = DmiInfo::default();
    if table.len() < StructureHeaderBytes || table.len() as u64 > SmbiosTableMaxBytes.get() {
        return out;
    }
    let mut seen = 0u32;
    while table.len() >= StructureHeaderBytes
        && (structure_count == 0 || seen < u32::from(structure_count))
    {
        let length = usize::from(table[1]);
        if length < StructureHeaderBytes || length > table.len() {
            break;
        }
        let (formatted, rest) = table.split_at(length);
        let Some(end) = rest.windows(2).position(|pair| pair == [0, 0]) else {
            break;
        };
        let (strings, next) = rest.split_at(end + 2);
        match formatted[0] {
            BiosType if length >= BiosFormattedMinimum => {
                copy_string(strings, formatted[VendorIndexOffset], &mut out.bios_vendor);
                copy_string(
                    strings,
                    formatted[BiosVersionIndexOffset],
                    &mut out.bios_version,
                );
                copy_string(strings, formatted[BiosDateIndexOffset], &mut out.bios_date);
            }
            SystemType if length >= SystemFormattedMinimum && !out.valid => {
                copy_string(
                    strings,
                    formatted[VendorIndexOffset],
                    &mut out.system_vendor,
                );
                copy_string(
                    strings,
                    formatted[ProductNameIndexOffset],
                    &mut out.product_name,
                );
                copy_string(
                    strings,
                    formatted[ProductVersionIndexOffset],
                    &mut out.product_version,
                );
                out.valid = true;
            }
            BoardType if length >= BoardFormattedMinimum && out.board_vendor[0] == 0 => {
                copy_string(strings, formatted[VendorIndexOffset], &mut out.board_vendor);
                copy_string(
                    strings,
                    formatted[BoardNameIndexOffset],
                    &mut out.board_name,
                );
            }
            EndType => break,
            _ => {}
        }
        table = next;
        seen += 1;
    }
    out
}

/// The facade lends the bytes preceding the C string terminator. An absent
/// pattern matches any value, including an absent value.
pub fn field_is(value: Option<&[u8]>, expected: Option<&[u8]>) -> bool {
    expected.is_none_or(|pattern| value == Some(pattern))
}

/// Retain the accumulated revision even when a subsequent character refuses
/// the version, matching the original output-reference behavior.
pub fn dell_bios_revision(version: &[u8]) -> (bool, u32) {
    let mut revision = 0;
    let Some(digits) = version.strip_prefix(b"A") else {
        return (false, revision);
    };
    if digits.is_empty() {
        return (false, revision);
    }
    for &digit in digits {
        if !digit.is_ascii_digit() || revision > MaximumPriorRevision {
            return (false, revision);
        }
        revision = revision * DecimalRadix + u32::from(digit - b'0');
    }
    (true, revision)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn checksum_to_zero(bytes: &mut [u8], start: usize, length: usize, field: usize) {
        bytes[field] = 0;
        let sum = bytes[start..start + length]
            .iter()
            .fold(0u8, |sum, &byte| sum.wrapping_add(byte));
        bytes[field] = 0u8.wrapping_sub(sum);
    }

    fn entry3(address: u64, table_bytes: u32) -> [u8; Smbios3EntryBytes] {
        let mut bytes = [0; Smbios3EntryBytes];
        bytes[..5].copy_from_slice(b"_SM3_");
        bytes[Smbios3LengthOffset] = Smbios3EntryBytes as u8;
        bytes[Smbios3MajorOffset] = 3;
        bytes[Smbios3MinorOffset] = 0;
        bytes[Smbios3TableLengthOffset..Smbios3TableLengthOffset + size_of::<u32>()]
            .copy_from_slice(&table_bytes.to_le_bytes());
        bytes[Smbios3TableAddressOffset..Smbios3TableAddressOffset + size_of::<u64>()]
            .copy_from_slice(&address.to_le_bytes());
        checksum_to_zero(&mut bytes, 0, Smbios3EntryBytes, 5);
        bytes
    }

    fn entry2(address: u32, table_bytes: u16, count: u16) -> [u8; Smbios2EntryBytes] {
        let mut bytes = [0; Smbios2EntryBytes];
        bytes[..4].copy_from_slice(b"_SM_");
        bytes[Smbios2LengthOffset] = Smbios2EntryBytes as u8;
        bytes[Smbios2MajorOffset] = 2;
        bytes[Smbios2MinorOffset] = 4;
        bytes[IntermediateOffset..IntermediateOffset + 5].copy_from_slice(b"_DMI_");
        bytes[Smbios2TableLengthOffset..Smbios2TableLengthOffset + size_of::<u16>()]
            .copy_from_slice(&table_bytes.to_le_bytes());
        bytes[Smbios2TableAddressOffset..Smbios2TableAddressOffset + size_of::<u32>()]
            .copy_from_slice(&address.to_le_bytes());
        bytes[Smbios2StructureCountOffset..Smbios2StructureCountOffset + size_of::<u16>()]
            .copy_from_slice(&count.to_le_bytes());
        checksum_to_zero(&mut bytes, IntermediateOffset, 0x0f, 0x15);
        checksum_to_zero(&mut bytes, 0, Smbios2EntryBytes, 4);
        bytes
    }

    fn text(field: &DmiField) -> &[u8] {
        let end = field
            .iter()
            .position(|&byte| byte == 0)
            .unwrap_or(field.len());
        &field[..end]
    }

    #[test]
    fn default_values_are_all_absent() {
        let entry = SmbiosEntry::default();
        assert_eq!(entry.table_address.get(), 0);
        assert_eq!(entry.table_bytes.get(), 0);
        assert!(!entry.is64);
        let info = DmiInfo::default();
        assert!(!info.valid);
        assert_eq!(text(&info.bios_vendor), b"");
        assert_eq!(text(&info.board_name), b"");
    }

    #[test]
    fn sum_zero_accepts_only_wrapping_zero_totals() {
        assert!(sum_zero(&[1, 255]));
        assert!(sum_zero(&[]));
        assert!(!sum_zero(&[1]));
    }

    #[test]
    fn valid_2x_and_3x_entries_decode_with_checksums() {
        let (valid, entry) = parse_entry(&entry3(0x1234_5000, 0x40));
        assert!(valid);
        assert_eq!(entry.table_address.get(), 0x1234_5000);
        assert_eq!(entry.table_bytes.get(), 0x40);
        assert_eq!((entry.major, entry.minor, entry.is64), (3, 0, true));

        let (valid, entry) = parse_entry(&entry2(0x000f_0000, 0x30, 5));
        assert!(valid);
        assert_eq!(entry.table_address.get(), 0x000f_0000);
        assert_eq!(entry.table_bytes.get(), 0x30);
        assert_eq!(entry.structure_count, 5);
        assert_eq!((entry.major, entry.minor, entry.is64), (2, 4, false));
    }

    #[test]
    fn bad_checksums_refuse_both_entry_forms_without_decoding() {
        let mut newer = entry3(0x1234_5000, 0x40);
        newer[0x10] ^= 1;
        assert_eq!(parse_entry(&newer), (false, SmbiosEntry::default()));

        let mut older = entry2(0x000f_0000, 0x30, 5);
        older[0x18] ^= 1;
        assert_eq!(parse_entry(&older), (false, SmbiosEntry::default()));
    }

    #[test]
    fn zero_table_address_refuses_but_keeps_the_decoded_version() {
        let (valid, entry) = parse_entry(&entry3(0, 0x40));
        assert!(!valid);
        assert_eq!((entry.major, entry.minor), (3, 0));
        assert_eq!(entry.table_address.get(), 0);
    }

    // Structure bodies: formatted bytes, then strings with a double NUL terminator.
    fn sample_table() -> ([u8; 32], [u8; 25], [u8; 18]) {
        let bios = [
            0, 9, 0, 0, 1, 2, 0, 0, 3, //
            b'V', b'e', b'n', b'd', b'o', b'r', 0, //
            b'1', b'.', b'0', 0, //
            b'0', b'1', b'/', b'0', b'2', b'/', b'2', b'0', b'0', b'0', 0, //
            0,
        ];
        let system = [
            1, 8, 0, 0, 1, 2, 3, 0, //
            b'A', b'c', b'm', b'e', 0, //
            b'W', b'i', b'd', b'g', b'e', b't', 0, //
            b'2', b'.', b'0', 0, //
            0,
        ];
        let board = [
            2, 6, 0, 0, 1, 2, //
            b'A', b'c', b'm', b'e', 0, //
            b'B', b'o', b'a', b'r', b'd', 0, //
            0,
        ];
        (bios, system, board)
    }

    #[test]
    fn full_table_decodes_bios_system_and_board_and_truncation_keeps_earlier_fields() {
        let (bios, system, board) = sample_table();
        let mut table = [0u8; 32 + 25 + 18];
        table[..32].copy_from_slice(&bios);
        table[32..57].copy_from_slice(&system);
        table[57..75].copy_from_slice(&board);
        let info = parse_table(&table, 0);
        assert!(info.valid);
        assert_eq!(text(&info.bios_vendor), b"Vendor");
        assert_eq!(text(&info.bios_version), b"1.0");
        assert_eq!(text(&info.bios_date), b"01/02/2000");
        assert_eq!(text(&info.system_vendor), b"Acme");
        assert_eq!(text(&info.product_name), b"Widget");
        assert_eq!(text(&info.product_version), b"2.0");
        assert_eq!(text(&info.board_vendor), b"Acme");
        assert_eq!(text(&info.board_name), b"Board");

        // A second structure that claims more bytes than remain ends the walk early.
        let mut cut = [0u8; 32 + 6];
        cut[..32].copy_from_slice(&bios);
        cut[32..].copy_from_slice(&system[..6]);
        let info = parse_table(&cut, 0);
        assert!(!info.valid);
        assert_eq!(text(&info.bios_vendor), b"Vendor");
        assert_eq!(text(&info.system_vendor), b"");
    }

    #[test]
    fn string_index_zero_and_one_past_the_last_string_are_absent() {
        let mut field = [0x5a; DmiFieldBytes];
        copy_string(b"Vendor\0\0", 0, &mut field);
        assert_eq!(text(&field), b"");
        copy_string(b"Vendor\0\0", 2, &mut field);
        assert_eq!(text(&field), b"");
        copy_string(b"Vendor\0\0", 1, &mut field);
        assert_eq!(text(&field), b"Vendor");
    }

    #[test]
    fn copied_strings_trim_trailing_spaces_and_cut_at_the_field_limit() {
        let mut field = [0; DmiFieldBytes];
        copy_string(b"Dell Inc.   \0\0", 1, &mut field);
        assert_eq!(text(&field), b"Dell Inc.");

        let mut bytes = [0u8; 92];
        bytes[..90].fill(b'P');
        copy_string(&bytes, 1, &mut field);
        assert_eq!(text(&field).len(), DmiFieldBytes - 1);
        assert!(text(&field).iter().all(|&byte| byte == b'P'));
    }

    #[test]
    fn field_match_treats_an_absent_pattern_as_a_match() {
        assert!(field_is(None, None));
        assert!(!field_is(None, Some(b"x")));
        assert!(field_is(Some(b"x"), Some(b"x")));
        assert!(!field_is(Some(b"xy"), Some(b"x")));
    }

    #[test]
    fn dell_revisions_keep_the_accumulated_value_on_refusal() {
        assert_eq!(dell_bios_revision(b"A15"), (true, 15));
        assert_eq!(dell_bios_revision(b"A"), (false, 0));
        assert_eq!(dell_bios_revision(b"B15"), (false, 0));
        assert_eq!(dell_bios_revision(b"A1x"), (false, 1));
        assert_eq!(dell_bios_revision(b"A99999"), (true, 99999));
        assert_eq!(dell_bios_revision(b"A100000"), (false, 10000));
    }
}
