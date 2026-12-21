//! ACPI table reader value exports; each physical read happens between Rust calls.
#![deny(unsafe_code)]
use crate::firmware::acpi_tables::{AcpiBytes, AcpiFadt, AcpiTableReader};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use AcpiFadt::{AcpiFadtCursor, AcpiFadtOperation, AcpiFadtStep};
use AcpiTableReader::{AcpiReaderCursor, AcpiReaderOperation, AcpiReaderState, AcpiReaderStep};

// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_copy_allowed(address: u64, bytes: u32) -> bool {
    AcpiBytes::copy_allowed(address, bytes)
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_header_valid(length: u32) -> bool {
    AcpiBytes::header_length_valid(length)
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_copy_address(
    address: u64,
    length: u32,
    offset: u32,
    bytes: u32,
) -> u64 {
    AcpiBytes::table_copy_address(address, length, offset, bytes).unwrap_or(0)
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_available(pm1a: u16) -> bool {
    AcpiBytes::s5_available(pm1a)
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_initialized(state: AcpiReaderState) -> bool {
    state.initialized()
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_root_count(state: AcpiReaderState) -> u32 {
    state.root_entry_count()
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_begin_initialize(address: u64) -> AcpiReaderStep {
    AcpiTableReader::begin_initialize(address)
}
// SAFETY: unique brook_rust_ export name; integers are decoded before use.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_begin_lookup(
    state: AcpiReaderState,
    operation: u32,
    index: u32,
    signature: u32,
) -> AcpiReaderStep {
    let Ok(operation) = AcpiReaderOperation::try_from(operation) else {
        return AcpiTableReader::invalid();
    };
    AcpiTableReader::begin_lookup(state, operation, index, signature.to_le_bytes())
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_begin_dsdt(address: u64) -> AcpiReaderStep {
    AcpiTableReader::begin_dsdt(address)
}
// SAFETY: unique brook_rust_ export name; only plain values cross this ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_begin_checksum(
    address: u64,
    length: u32,
) -> AcpiReaderStep {
    AcpiTableReader::begin_checksum(address, length)
}
/// # Safety
/// The caller owns the initialized scratch bytes and lends exactly the
/// successful read's bytes for this call (empty on failure). No mutation or
/// access by another thread occurs until this function returns. The cursor is
/// the value returned by the previous step; no reference survives the call.
// SAFETY: unique brook_rust_ name; DriveReader lends its bounded local scratch.
// FACADE: src/kernel/src/rust_facade/AcpiTables.h#DriveReader
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_acpi_tables_advance(
    cursor: AcpiReaderCursor,
    succeeded: u8,
    bytes: ForeignBytes,
) -> AcpiReaderStep {
    if succeeded > 1 || bytes.length() > AcpiBytes::AcpiChecksumChunkBytes as usize {
        return AcpiTableReader::invalid();
    }
    // SAFETY: the facade owns a local initialized buffer of the stated length.
    // ForeignBoundary checks null and range arithmetic; no borrow escapes.
    // FACADE: src/kernel/src/rust_facade/AcpiTables.h#DriveReader
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return AcpiTableReader::invalid();
    };
    AcpiTableReader::advance(cursor, succeeded != 0, bytes)
}
// SAFETY: unique brook_rust_ export name; operation is decoded before use.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_firmware_acpi_tables_begin_fadt(
    operation: u32,
    address: u64,
    length: u32,
    revision: u8,
) -> AcpiFadtStep {
    let Ok(operation) = AcpiFadtOperation::try_from(operation) else {
        return AcpiFadt::invalid();
    };
    AcpiFadt::begin(operation, address, length, revision)
}
/// # Safety
/// The caller owns initialized scratch bytes of the stated length for the
/// call, with no concurrent writes. On failure it lends an empty range.
// SAFETY: unique brook_rust_ name; DriveFadt lends its initialized local scratch.
// FACADE: src/kernel/src/rust_facade/AcpiTables.h#DriveFadt
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_acpi_tables_advance_fadt(
    cursor: AcpiFadtCursor,
    succeeded: u8,
    bytes: ForeignBytes,
) -> AcpiFadtStep {
    if succeeded > 1 || bytes.length() > AcpiBytes::AcpiChecksumChunkBytes as usize {
        return AcpiFadt::invalid();
    }
    // SAFETY: initialized local buffer, exclusively owned by the facade for this
    // call. ForeignBoundary checks null and range arithmetic.
    // FACADE: src/kernel/src/rust_facade/AcpiTables.h#DriveFadt
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return AcpiFadt::invalid();
    };
    AcpiFadt::advance(cursor, succeeded != 0, bytes)
}
/// # Safety
/// The caller owns initialized, writable MADT bytes for the duration of this call.
/// No other access occurs during normalization.
// SAFETY: unique brook_rust_ name; caller lends precisely the initialized table.
// FACADE: src/kernel/src/rust_facade/AcpiTables.h#AcpiDellNormalizeMadt
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_acpi_tables_normalize_madt(
    mut bytes: ForeignBytesMut,
) -> bool {
    if bytes.length() > u32::MAX as usize {
        return false;
    }
    // SAFETY: the caller owns the initialized table, and the boundary checks
    // null and range arithmetic. The writable borrow ends before return.
    // FACADE: src/kernel/src/rust_facade/AcpiTables.h#AcpiDellNormalizeMadt
    let Ok(table) = (unsafe { ForeignBoundary::writable_bytes(&mut bytes) }) else {
        return false;
    };
    AcpiBytes::normalize_madt(table)
}
