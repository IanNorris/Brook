//! Sans-IO RSDP initialization, root enumeration and streamed table checksums.
#![forbid(unsafe_code)]

use super::AcpiBytes::*;
use brook_shared::utilities::byte_order::ByteOrder::{read_u32_le, read_u64_le};

const RsdpPrefixBytes: u32 = 20;
const RsdpExtendedBytes: u32 = 36;
const RsdpMaximumBytes: u32 = 4096;
const RsdtWidth: u32 = 4;
const XsdtWidth: u32 = 8;
const RsdpRevisionOffset: usize = 15;
const RsdpRsdtOffset: usize = 16;
const RsdpLengthOffset: usize = 20;
const RsdpXsdtOffset: usize = 24;
const ExtendedRsdpRevision: u8 = 2;
const CursorStampSeed: u64 = 0x00ac_917a_61c0_0501;

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct AcpiReaderState {
    pub root: u64,
    pub count: u32,
    pub entry_bytes: u32,
}
impl AcpiReaderState {
    pub fn initialized(self) -> bool {
        self.root != 0
            && (self.entry_bytes == RsdtWidth || self.entry_bytes == XsdtWidth)
            && self.count <= (AcpiMaximumRootBytes - AcpiHeaderBytes) / self.entry_bytes
            && copy_allowed(self.root, AcpiHeaderBytes + self.count * self.entry_bytes)
    }
    pub fn root_entry_count(self) -> u32 {
        if self.initialized() { self.count } else { 0 }
    }
    fn entry_at(self, index: u32) -> Option<u64> {
        if !self.initialized() || index >= self.count {
            return None;
        }
        checked_address(
            self.root,
            u64::from(AcpiHeaderBytes) + u64::from(index) * u64::from(self.entry_bytes),
        )
    }
}

#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum AcpiReaderOperation {
    Initialize,
    RootEntry,
    Find,
    Checksum,
    ValidateDsdt,
}
use AcpiReaderOperation::*;
impl TryFrom<u32> for AcpiReaderOperation {
    type Error = ();
    fn try_from(value: u32) -> Result<Self, ()> {
        [Initialize, RootEntry, Find, Checksum, ValidateDsdt]
            .get(value as usize)
            .copied()
            .ok_or(())
    }
}

#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
enum Phase {
    RsdpPrefix,
    RsdpChecksum,
    RsdpExtended,
    ExtendedChecksum,
    RootHeader,
    RootChecksum,
    EntryAddress,
    TableHeader,
    TableChecksum,
    OnlyChecksum,
}
use Phase::*;
impl TryFrom<u32> for Phase {
    type Error = ();
    fn try_from(value: u32) -> Result<Self, ()> {
        [
            RsdpPrefix,
            RsdpChecksum,
            RsdpExtended,
            ExtendedChecksum,
            RootHeader,
            RootChecksum,
            EntryAddress,
            TableHeader,
            TableChecksum,
            OnlyChecksum,
        ]
        .get(value as usize)
        .copied()
        .ok_or(())
    }
}

/// Only integer values cross the boundary. The header is the exact bytes the
/// firmware supplied and is returned unchanged on a successful lookup.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct AcpiReaderCursor {
    pub state: AcpiReaderState,
    pub address: u64,
    pub selected: u64,
    pub checksum_at: u64,
    pub seal: u64,
    pub operation: u32,
    pub phase: u32,
    pub remaining: u32,
    pub checksum_total: u32,
    pub index: u32,
    pub width: u32,
    pub signature: [u8; AcpiSignatureBytes],
    pub header: [u8; AcpiHeaderArrayBytes],
    pub revision: u8,
    pub sum: u8,
}
impl Default for AcpiReaderCursor {
    fn default() -> Self {
        Self {
            state: AcpiReaderState::default(),
            address: 0,
            selected: 0,
            checksum_at: 0,
            seal: 0,
            operation: 0,
            phase: 0,
            remaining: 0,
            checksum_total: 0,
            index: 0,
            width: 0,
            signature: [0; AcpiSignatureBytes],
            header: [0; AcpiHeaderArrayBytes],
            revision: 0,
            sum: 0,
        }
    }
}
const _: () = assert!(core::mem::size_of::<AcpiReaderCursor>() <= MaximumCursorBytes);
impl AcpiReaderCursor {
    fn stamp(self) -> u64 {
        let mut value = CursorStampSeed;
        for field in [
            self.state.root,
            u64::from(self.state.count),
            u64::from(self.state.entry_bytes),
            self.address,
            self.selected,
            self.checksum_at,
            u64::from(self.operation),
            u64::from(self.phase),
            u64::from(self.remaining),
            u64::from(self.checksum_total),
            u64::from(self.index),
            u64::from(self.width),
            u64::from(self.revision),
            u64::from(self.sum),
        ] {
            value = stamp(value, field);
        }
        for byte in self.header.into_iter().chain(self.signature) {
            value = stamp(value, u64::from(byte));
        }
        value
    }
    fn checksum_progress_valid(self, base: u64, total: u32) -> bool {
        if base == 0
            || self.checksum_total != total
            || self.remaining == 0
            || self.remaining > total
        {
            return false;
        }
        let consumed = total - self.remaining;
        consumed.is_multiple_of(AcpiChecksumChunkBytes)
            && checked_address(base, u64::from(consumed)) == Some(self.checksum_at)
            && copy_allowed(self.checksum_at, self.remaining.min(AcpiChecksumChunkBytes))
    }
    fn root_progress_valid(self) -> bool {
        let Some(length) = read_u32_le(&self.header, AcpiHeaderLengthOffset) else {
            return false;
        };
        let signature = if self.width == XsdtWidth {
            b"XSDT"
        } else {
            b"RSDT"
        };
        root_count(length, self.width).is_some()
            && equal(&self.header, signature)
            && self.checksum_progress_valid(self.selected, length)
    }
    fn table_progress_valid(self, operation: AcpiReaderOperation) -> bool {
        let Some(length) = read_u32_le(&self.header, AcpiHeaderLengthOffset) else {
            return false;
        };
        header_length_valid(length)
            && (operation != Find || equal(&self.header, &self.signature))
            && self.checksum_progress_valid(self.address, length)
    }
    fn valid(self) -> bool {
        if self.seal != self.stamp() {
            return false;
        }
        let (Ok(operation), Ok(phase)) = (
            AcpiReaderOperation::try_from(self.operation),
            Phase::try_from(self.phase),
        ) else {
            return false;
        };
        match operation {
            Initialize if self.state == AcpiReaderState::default() => match phase {
                RsdpPrefix => copy_allowed(self.address, RsdpPrefixBytes),
                RsdpExtended => {
                    self.revision >= ExtendedRsdpRevision
                        && self.width == RsdtWidth
                        && copy_allowed(self.address, RsdpExtendedBytes)
                }
                RsdpChecksum => {
                    self.width == RsdtWidth
                        && self.checksum_progress_valid(self.address, RsdpPrefixBytes)
                }
                ExtendedChecksum => {
                    self.revision >= ExtendedRsdpRevision
                        && matches!(self.width, RsdtWidth | XsdtWidth)
                        && (RsdpExtendedBytes..=RsdpMaximumBytes).contains(&self.checksum_total)
                        && self.checksum_progress_valid(self.address, self.checksum_total)
                }
                RootHeader => {
                    matches!(self.width, RsdtWidth | XsdtWidth)
                        && copy_allowed(self.selected, AcpiHeaderBytes)
                }
                RootChecksum => self.root_progress_valid(),
                _ => false,
            },
            RootEntry | Find => {
                self.state.entry_at(self.index).is_some()
                    && match phase {
                        EntryAddress => true,
                        TableHeader => copy_allowed(self.address, AcpiHeaderBytes),
                        TableChecksum => self.table_progress_valid(operation),
                        _ => false,
                    }
            }
            Checksum => {
                phase == OnlyChecksum
                    && self.checksum_total <= AcpiMaximumTableBytes
                    && self.checksum_progress_valid(self.address, self.checksum_total)
            }
            ValidateDsdt => match phase {
                TableHeader => copy_allowed(self.address, AcpiHeaderBytes),
                TableChecksum => self.table_progress_valid(operation),
                _ => false,
            },
            _ => false,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct AcpiReaderStep {
    pub cursor: AcpiReaderCursor,
    pub physical: u64,
    pub length: u32,
    pub read: u8,
    pub succeeded: u8,
}

fn done(cursor: AcpiReaderCursor, success: bool) -> AcpiReaderStep {
    AcpiReaderStep {
        cursor,
        physical: 0,
        length: 0,
        read: 0,
        succeeded: u8::from(success),
    }
}
pub fn invalid() -> AcpiReaderStep {
    done(AcpiReaderCursor::default(), false)
}

fn request(
    mut cursor: AcpiReaderCursor,
    phase: Phase,
    physical: u64,
    length: u32,
) -> AcpiReaderStep {
    if length > AcpiChecksumChunkBytes || !copy_allowed(physical, length) {
        return invalid();
    }
    cursor.phase = phase as u32;
    cursor.seal = cursor.stamp();
    AcpiReaderStep {
        cursor,
        physical,
        length,
        read: 1,
        succeeded: 0,
    }
}

pub fn begin_initialize(rsdp: u64) -> AcpiReaderStep {
    let cursor = AcpiReaderCursor {
        address: rsdp,
        operation: Initialize as u32,
        ..Default::default()
    };
    request(cursor, RsdpPrefix, rsdp, RsdpPrefixBytes)
}
pub fn begin_lookup(
    state: AcpiReaderState,
    operation: AcpiReaderOperation,
    index: u32,
    signature: [u8; AcpiSignatureBytes],
) -> AcpiReaderStep {
    if operation != RootEntry && operation != Find {
        return invalid();
    }
    let cursor = AcpiReaderCursor {
        state,
        operation: operation as u32,
        index,
        signature,
        ..Default::default()
    };
    entry_request(cursor)
}
pub fn begin_dsdt(address: u64) -> AcpiReaderStep {
    let cursor = AcpiReaderCursor {
        address,
        operation: ValidateDsdt as u32,
        ..Default::default()
    };
    request(cursor, TableHeader, address, AcpiHeaderBytes)
}
pub fn begin_checksum(address: u64, length: u32) -> AcpiReaderStep {
    if length > AcpiMaximumTableBytes {
        return invalid();
    }
    let cursor = AcpiReaderCursor {
        address,
        operation: Checksum as u32,
        ..Default::default()
    };
    if length == 0 {
        return done(cursor, true);
    }
    start_checksum(cursor, OnlyChecksum, address, length)
}

fn entry_request(cursor: AcpiReaderCursor) -> AcpiReaderStep {
    let Some(physical) = cursor.state.entry_at(cursor.index) else {
        return invalid();
    };
    request(cursor, EntryAddress, physical, cursor.state.entry_bytes)
}
fn missing_table(mut cursor: AcpiReaderCursor) -> AcpiReaderStep {
    if cursor.operation != Find as u32 {
        return invalid();
    }
    cursor.index = cursor.index.saturating_add(1);
    entry_request(cursor)
}
fn root_count(length: u32, width: u32) -> Option<u32> {
    if !(AcpiHeaderBytes..=AcpiMaximumRootBytes).contains(&length)
        || !matches!(width, RsdtWidth | XsdtWidth)
    {
        return None;
    }
    let payload = length - AcpiHeaderBytes;
    if !payload.is_multiple_of(width) {
        return None;
    }
    payload.checked_div(width)
}
fn root_request(cursor: AcpiReaderCursor) -> AcpiReaderStep {
    request(cursor, RootHeader, cursor.selected, AcpiHeaderBytes)
}
fn start_checksum(
    mut cursor: AcpiReaderCursor,
    phase: Phase,
    address: u64,
    length: u32,
) -> AcpiReaderStep {
    cursor.checksum_at = address;
    cursor.remaining = length;
    cursor.checksum_total = length;
    cursor.sum = 0;
    checksum_request(cursor, phase)
}
fn checksum_request(cursor: AcpiReaderCursor, phase: Phase) -> AcpiReaderStep {
    let length = cursor.remaining.min(AcpiChecksumChunkBytes);
    if !copy_allowed(cursor.checksum_at, length) && phase == TableChecksum {
        return missing_table(cursor);
    }
    request(cursor, phase, cursor.checksum_at, length)
}
fn checksum_answer(
    mut cursor: AcpiReaderCursor,
    phase: Phase,
    succeeded: bool,
    bytes: &[u8],
) -> AcpiReaderStep {
    if !succeeded {
        return if phase == TableChecksum {
            missing_table(cursor)
        } else {
            invalid()
        };
    }
    for byte in bytes {
        cursor.sum = cursor.sum.wrapping_add(*byte);
    }
    let length = cursor.remaining.min(AcpiChecksumChunkBytes);
    cursor.remaining -= length;
    if cursor.remaining != 0 {
        let Some(next) = checked_address(cursor.checksum_at, u64::from(length)) else {
            return invalid();
        };
        cursor.checksum_at = next;
        return checksum_request(cursor, phase);
    }
    if cursor.sum != 0 {
        return if phase == TableChecksum {
            missing_table(cursor)
        } else {
            invalid()
        };
    }
    match phase {
        RsdpChecksum if cursor.revision >= ExtendedRsdpRevision => {
            request(cursor, RsdpExtended, cursor.address, RsdpExtendedBytes)
        }
        RsdpChecksum | ExtendedChecksum => root_request(cursor),
        RootChecksum => {
            let Some(length) = read_u32_le(&cursor.header, AcpiHeaderLengthOffset) else {
                return invalid();
            };
            let Some(count) = root_count(length, cursor.width) else {
                return invalid();
            };
            cursor.state = AcpiReaderState {
                root: cursor.selected,
                entry_bytes: cursor.width,
                count,
            };
            if !cursor.state.initialized() {
                return invalid();
            }
            done(cursor, true)
        }
        TableChecksum
            if cursor.operation == ValidateDsdt as u32 && !equal(&cursor.header, b"DSDT") =>
        {
            invalid()
        }
        TableChecksum | OnlyChecksum => done(cursor, true),
        _ => invalid(),
    }
}

pub fn advance(mut cursor: AcpiReaderCursor, succeeded: bool, bytes: &[u8]) -> AcpiReaderStep {
    if !cursor.valid() {
        return invalid();
    }
    let Ok(phase) = Phase::try_from(cursor.phase) else {
        return invalid();
    };
    let expected = match phase {
        RsdpPrefix => RsdpPrefixBytes,
        RsdpExtended => RsdpExtendedBytes,
        RootHeader | TableHeader => AcpiHeaderBytes,
        EntryAddress => cursor.state.entry_bytes,
        _ => cursor.remaining.min(AcpiChecksumChunkBytes),
    };
    if expected == 0
        || (succeeded && bytes.len() != expected as usize)
        || (!succeeded && !bytes.is_empty())
    {
        return invalid();
    }
    match phase {
        RsdpPrefix => {
            if !succeeded || !equal(bytes, b"RSD PTR ") {
                return invalid();
            }
            let (Some(revision), Some(rsdt)) = (
                read_u8(bytes, RsdpRevisionOffset),
                read_u32_le(bytes, RsdpRsdtOffset),
            ) else {
                return invalid();
            };
            cursor.revision = revision;
            cursor.selected = u64::from(rsdt);
            cursor.width = RsdtWidth;
            start_checksum(cursor, RsdpChecksum, cursor.address, RsdpPrefixBytes)
        }
        RsdpExtended => {
            let (Some(length), Some(xsdt)) = (
                read_u32_le(bytes, RsdpLengthOffset),
                read_u64_le(bytes, RsdpXsdtOffset),
            ) else {
                return invalid();
            };
            if !succeeded || !(RsdpExtendedBytes..=RsdpMaximumBytes).contains(&length) {
                return invalid();
            }
            if xsdt != 0 {
                cursor.selected = xsdt;
                cursor.width = XsdtWidth;
            }
            start_checksum(cursor, ExtendedChecksum, cursor.address, length)
        }
        RootHeader => {
            let Some(length) = read_u32_le(bytes, AcpiHeaderLengthOffset) else {
                return invalid();
            };
            let signature = if cursor.width == XsdtWidth {
                b"XSDT"
            } else {
                b"RSDT"
            };
            if !succeeded
                || !header_length_valid(length)
                || !equal(bytes, signature)
                || root_count(length, cursor.width).is_none()
            {
                return invalid();
            }
            let Ok(header) = bytes.try_into() else {
                return invalid();
            };
            cursor.header = header;
            start_checksum(cursor, RootChecksum, cursor.selected, length)
        }
        EntryAddress => {
            if !succeeded {
                return invalid();
            }
            let address = if cursor.state.entry_bytes == RsdtWidth {
                read_u32_le(bytes, 0).map(u64::from)
            } else {
                read_u64_le(bytes, 0)
            };
            let Some(address) = address else {
                return invalid();
            };
            cursor.address = address;
            if !copy_allowed(address, AcpiHeaderBytes) {
                return missing_table(cursor);
            }
            request(cursor, TableHeader, address, AcpiHeaderBytes)
        }
        TableHeader => {
            if !succeeded {
                return missing_table(cursor);
            }
            let Some(length) = read_u32_le(bytes, AcpiHeaderLengthOffset) else {
                return missing_table(cursor);
            };
            if !header_length_valid(length)
                || (cursor.operation == Find as u32 && !equal(bytes, &cursor.signature))
            {
                return missing_table(cursor);
            }
            let Ok(header) = bytes.try_into() else {
                return invalid();
            };
            cursor.header = header;
            start_checksum(cursor, TableChecksum, cursor.address, length)
        }
        _ => checksum_answer(cursor, phase, succeeded, bytes),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn assert_refused(mut cursor: AcpiReaderCursor, bytes: &[u8]) {
        cursor.seal = cursor.stamp();
        let step = advance(cursor, true, bytes);
        assert_eq!((step.read, step.succeeded), (0, 0));
    }
    #[test]
    fn structurally_inconsistent_reader_cursor_is_refused_even_when_resealed() {
        let start = begin_initialize(256).cursor;
        let mut cursor = start;
        cursor.phase = RootHeader as u32;
        cursor.width = 0;
        assert_refused(cursor, &[0; 36]);
        cursor = start;
        cursor.state = AcpiReaderState {
            root: 128,
            count: 1,
            entry_bytes: 8,
        };
        assert_refused(cursor, &[0; 20]);
        let start = begin_checksum(1024, 276).cursor;
        cursor = start;
        cursor.remaining = 277;
        assert_refused(cursor, &[0; 256]);
        cursor = start;
        cursor.checksum_at = 1025;
        assert_refused(cursor, &[0; 256]);
        cursor = start;
        cursor.operation = Find as u32;
        assert_refused(cursor, &[0; 256]);
        cursor = start;
        cursor.checksum_total = AcpiMaximumTableBytes + 1;
        assert_refused(cursor, &[0; 256]);
    }
}
