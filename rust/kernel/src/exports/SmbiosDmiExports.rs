//! SMBIOS/DMI facade results by value. Only caller-owned bytes are borrowed.
#![deny(unsafe_code)]

use crate::firmware::system_management_bios::SmbiosDmi::{
    DmiFieldBytes, DmiInfo, SmbiosTableMaxBytes, dell_bios_revision, field_is, parse_entry,
    parse_table,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

#[repr(C)]
#[derive(Clone, Copy)]
pub struct SmbiosEntryOutcome {
    pub table_address: u64,
    pub table_bytes: u32,
    pub structure_count: u16,
    pub major: u8,
    pub minor: u8,
    pub is64: bool,
    pub valid: bool,
}

/// 515 bytes by value: a stated exception to the 256-byte guidance; the facade copies it once.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct DmiInfoOutcome {
    pub smbios_major: u8,
    pub smbios_minor: u8,
    pub bios_vendor: [u8; DmiFieldBytes],
    pub bios_version: [u8; DmiFieldBytes],
    pub bios_date: [u8; DmiFieldBytes],
    pub system_vendor: [u8; DmiFieldBytes],
    pub product_name: [u8; DmiFieldBytes],
    pub product_version: [u8; DmiFieldBytes],
    pub board_vendor: [u8; DmiFieldBytes],
    pub board_name: [u8; DmiFieldBytes],
    pub valid: bool,
}
const DmiTextFieldCount: usize = 8;
const DmiScalarFieldBytes: usize = 3;
const _: () =
    assert!(size_of::<DmiInfoOutcome>() == DmiTextFieldCount * DmiFieldBytes + DmiScalarFieldBytes);

impl From<DmiInfo> for DmiInfoOutcome {
    fn from(info: DmiInfo) -> Self {
        Self {
            valid: info.valid,
            smbios_major: info.smbios_major,
            smbios_minor: info.smbios_minor,
            bios_vendor: info.bios_vendor,
            bios_version: info.bios_version,
            bios_date: info.bios_date,
            system_vendor: info.system_vendor,
            product_name: info.product_name,
            product_version: info.product_version,
            board_vendor: info.board_vendor,
            board_name: info.board_name,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DmiRevisionOutcome {
    pub revision: u32,
    pub valid: bool,
}

/// # Safety
/// Non-null entry bytes are initialized and readable in one live allocation
/// for the lent length, with no writes until return.
// SAFETY: publishes the unique brook_rust_-prefixed symbol. The unsafe caller
// contract is upheld by the facade lending the caller's initialized entry copy.
// FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#SmbiosParseEntry
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_system_management_bios_parse_entry(
    entry: ForeignBytes,
) -> SmbiosEntryOutcome {
    // SAFETY: the facade lends one live initialized entry allocation without
    // writes until return. readable_bytes checks null/length/address wrap and
    // borrows the by-value entry parameter for the call only.
    // FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#SmbiosParseEntry
    let bytes = unsafe { ForeignBoundary::readable_bytes(&entry) }.unwrap_or_default();
    let (valid, out) = parse_entry(bytes);
    SmbiosEntryOutcome {
        table_address: out.table_address.get(),
        table_bytes: out.table_bytes.get() as u32,
        structure_count: out.structure_count,
        major: out.major,
        minor: out.minor,
        is64: out.is64,
        valid,
    }
}

/// # Safety
/// Non-null table bytes are initialized and readable in one live allocation
/// for the lent length, with no writes until return.
// SAFETY: publishes the unique brook_rust_-prefixed symbol. The unsafe caller
// contract is upheld by the facade lending the caller's initialized table copy.
// FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#SmbiosParseTable
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_system_management_bios_parse_table(
    table: ForeignBytes,
    structure_count: u16,
) -> DmiInfoOutcome {
    if table.length() as u64 > SmbiosTableMaxBytes.get() {
        return DmiInfo::default().into();
    }
    // SAFETY: the facade lends one live initialized table allocation without
    // writes until return. readable_bytes checks null/length/address wrap and
    // borrows the by-value table parameter for the call only.
    // FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#SmbiosParseTable
    let bytes = unsafe { ForeignBoundary::readable_bytes(&table) }.unwrap_or_default();
    parse_table(bytes, structure_count).into()
}

/// # Safety
/// Each non-null slice is initialized, readable in one live allocation for its
/// length, and unchanged until return. Both borrows are shared.
// SAFETY: publishes the unique brook_rust_-prefixed symbol. The unsafe caller
// contracts are upheld by the facade lending the two C strings' byte ranges.
// FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#DmiFieldIs
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_system_management_bios_field_is(
    value: ForeignBytes,
    expected: ForeignBytes,
) -> bool {
    if expected.is_absent() {
        return expected.length() == 0;
    }
    // SAFETY: both strings are live initialized bytes, immutable for this
    // call; shared slices may overlap. readable_bytes checks null/length/wrap,
    // and each by-value parameter bounds its respective borrow.
    // FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#DmiFieldIs
    let (Ok(value_bytes), Ok(expected_bytes)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&value),
            ForeignBoundary::readable_bytes(&expected),
        )
    }) else {
        return false;
    };
    field_is(
        (!value.is_absent()).then_some(value_bytes),
        Some(expected_bytes),
    )
}

/// # Safety
/// Non-null version bytes are initialized and readable in one live allocation
/// for the lent length, without writes until return.
// SAFETY: publishes the unique brook_rust_-prefixed symbol. The unsafe caller
// contract is upheld by the facade lending the C string's initialized bytes.
// FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#DmiDellBiosRevision
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_system_management_bios_dell_bios_revision(
    version: ForeignBytes,
) -> DmiRevisionOutcome {
    // SAFETY: the facade lends live initialized string bytes, with no writes
    // until return. readable_bytes checks null/length/address wrap and the
    // version parameter bounds the borrow's lifetime.
    // FACADE: src/kernel/src/rust_facade/SmbiosDmi.h#DmiDellBiosRevision
    let bytes = unsafe { ForeignBoundary::readable_bytes(&version) }.unwrap_or_default();
    let (valid, revision) = dell_bios_revision(bytes);
    DmiRevisionOutcome { revision, valid }
}
