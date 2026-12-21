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
