//! Checked byte and address operations shared by the pure ACPI table readers.
#![forbid(unsafe_code)]

use brook_shared::units::{ByteCount::ByteCount, PhysicalAddress::PhysicalAddress};

pub const AcpiHeaderBytes: u32 = 36;
pub const AcpiHeaderArrayBytes: usize = 36;
pub const AcpiSignatureBytes: usize = 4;
pub const AcpiHeaderLengthOffset: usize = 4;
pub const AcpiMaximumTableBytes: u32 = 1024 * 1024;
pub const AcpiMaximumRootBytes: u32 = 64 * 1024;
pub const AcpiChecksumChunkBytes: u32 = 256;

pub fn bytes_at<const N: usize>(bytes: &[u8], offset: usize) -> Option<[u8; N]> {
    bytes.get(offset..)?.get(..N)?.try_into().ok()
}
pub fn read_u8(bytes: &[u8], offset: usize) -> Option<u8> {
    bytes.get(offset).copied()
}
pub fn read_u32(bytes: &[u8], offset: usize) -> Option<u32> {
    Some(u32::from_le_bytes(bytes_at(bytes, offset)?))
}
pub fn read_u64(bytes: &[u8], offset: usize) -> Option<u64> {
    Some(u64::from_le_bytes(bytes_at(bytes, offset)?))
}
pub fn equal(bytes: &[u8], signature: &[u8]) -> bool {
    bytes.get(..signature.len()) == Some(signature)
}

pub fn checked_address(address: u64, offset: u64) -> Option<u64> {
    Some(
        PhysicalAddress::new(address)
            .checked_add(ByteCount::new(offset))?
            .get(),
    )
}
pub fn copy_allowed(address: u64, bytes: u32) -> bool {
    address != 0 && bytes != 0 && checked_address(address, u64::from(bytes)).is_some()
}
pub fn header_length_valid(length: u32) -> bool {
    (AcpiHeaderBytes..=AcpiMaximumTableBytes).contains(&length)
}
pub fn table_copy_address(address: u64, length: u32, offset: u32, bytes: u32) -> Option<u64> {
    if !header_length_valid(length) || bytes == 0 || offset > length || bytes > length - offset {
        return None;
    }
    let at = checked_address(address, u64::from(offset))?;
    copy_allowed(at, bytes).then_some(at)
}
pub fn s5_available(pm1a: u16) -> bool {
    pm1a != 0
}

/// Normalize only the documented uninitialized MADT bytes.
pub fn normalize_madt(madt: &mut [u8]) -> bool {
    const EntriesOffset: usize = 44;
    const ChecksumOffset: usize = 9;
    const LocalApicNmi: u8 = 4;
    const NmiEntryBytes: usize = 6;
    const NmiFlagsOffset: usize = 3;
    if madt.len() < EntriesOffset {
        return false;
    }
    let Some(checksum) = madt.get_mut(ChecksumOffset) else {
        return false;
    };
    *checksum = 0;
    let Some(mut entries) = madt.get_mut(EntriesOffset..) else {
        return false;
    };
    while !entries.is_empty() {
        let (Some(&entry_type), Some(&length)) = (entries.first(), entries.get(1)) else {
            return false;
        };
        let length = usize::from(length);
        if length < 2 || length > entries.len() {
            return false;
        }
        let Some((entry, remaining)) = entries.split_at_mut_checked(length) else {
            return false;
        };
        if entry_type == LocalApicNmi {
            if length != NmiEntryBytes {
                return false;
            }
            let Some(fields) = entry.get_mut(NmiFlagsOffset..NmiEntryBytes) else {
                return false;
            };
            fields.fill(0);
        }
        entries = remaining;
    }
    true
}

// Detect accidental cursor changes at the value boundary. This is not authentication;
// each operation also validates its lengths and phases before issuing a request.
pub fn stamp(state: u64, value: u64) -> u64 {
    const Rotate: u32 = 13;
    const Multiplier: u64 = 0x9e37_79b9_7f4a_7c15;
    (state ^ value).rotate_left(Rotate).wrapping_mul(Multiplier)
}
