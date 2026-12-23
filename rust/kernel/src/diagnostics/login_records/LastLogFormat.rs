//! Last-log records: fixed-size slot files that survive a hang. Each file is exactly
//! `LastLogFileBytes`: a 64-byte header, then the text payload, zero padded. Files are created
//! once at full size and afterwards only overwritten in place. Writers alternate between two slots
//! by sequence parity, so a torn write fails its CRC and leaves the other slot readable, and
//! sequence numbers continue across boots. Pure: encodes into and decodes from bytes the caller
//! lends; no I/O.
//! Concepts: docs/os-concepts/crash-surviving-records.md.
//! Ported from src/kernel/src/lastlog_format.h (task #53, the out-buffer example of #104).
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

use brook_shared::utilities::checksums::Crc32::crc32;

/// Size of every slot file, header included.
pub const LastLogFileBytes: usize = 65536;
/// Size of the header at the start of the file.
pub const LastLogHeaderBytes: usize = 64;
/// The most payload a file holds: everything after the header.
pub const LastLogPayloadMaximum: usize = LastLogFileBytes - LastLogHeaderBytes;
/// Boot ids are stored as up to 32 ASCII bytes, zero padded.
pub const LastLogBootIdBytes: usize = 32;

/// The header starts with this magic.
const Magic: [u8; 8] = *b"BRKLLOG1";
/// The only format version written and accepted.
const FormatVersion: u32 = 1;

// Header layout, little-endian: magic [0,8), version [8,12), payload bytes [12,16), sequence
// [16,24), boot id [24,56), payload CRC [56,60), header CRC over [0,60) at [60,64).
const VersionOffset: usize = 8;
const PayloadBytesOffset: usize = 12;
const SequenceOffset: usize = 16;
const BootIdOffset: usize = 24;
const PayloadCrcOffset: usize = 56;
/// Where the header CRC sits; it covers every header byte before it.
const HeaderCrcOffset: usize = 60;

/// Boot id bytes outside this range decode as 0, so a corrupted id never prints control bytes.
const PrintableAscii: core::ops::Range<u8> = 0x20..0x7f;

const _: () = assert!(LastLogHeaderBytes < LastLogFileBytes);
const _: () = assert!(BootIdOffset + LastLogBootIdBytes == PayloadCrcOffset);
const _: () = assert!(HeaderCrcOffset + size_of::<u32>() == LastLogHeaderBytes);

/// What a valid slot says.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LastLogRecord {
    pub sequence: u64,
    pub payload_bytes: u32,
    pub payload_crc: u32,
    /// Printable ASCII up to the first zero byte; zeros after it. A byte outside printable ASCII
    /// is stored as 0 and decoding carries on with the next byte, as the C++ did.
    pub boot_id: [u8; LastLogBootIdBytes],
}

/// Why a file was not a valid slot, checked in the order the C++ checked them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LastLogDecodeError {
    /// Shorter than a header.
    TooShort,
    WrongMagic,
    WrongVersion,
    HeaderChecksumMismatch,
    /// Sequence 0 is never written: blank media reads as zeros.
    ZeroSequence,
    /// The header claims more payload than a file holds or than the caller lent.
    PayloadTooLong,
    PayloadChecksumMismatch,
}

/// Why an encode was refused. Each is a broken facade contract, not a C++ behaviour: the facade
/// clamps the payload and measures the boot id as the C++ did, and lends the full file.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LastLogEncodeError {
    PayloadTooLong,
    BootIdTooLong,
    /// The output is not exactly `LastLogFileBytes` long.
    WrongFileSize,
}

/// A validated encode: the finished header and the payload to copy after it. Holds no bulk
/// bytes (80 bytes in all), so it fits any kernel stack; the payload goes from the caller's
/// buffer straight to the output in `write`.
#[derive(Debug)]
pub struct LastLogEncodePlan<'source> {
    header: [u8; LastLogHeaderBytes],
    payload: &'source [u8],
}

/// The output file, checked to be exactly `LastLogFileBytes` before anything is written. Its
/// bytes may be uninitialized (`ForeignBoundary::output_bytes`), so nothing here reads them.
#[derive(Debug)]
pub struct LastLogFileOutput<'call> {
    bytes: &'call mut [MaybeUninit<u8>; LastLogFileBytes],
}

impl<'call> LastLogFileOutput<'call> {
    pub fn new(bytes: &'call mut [MaybeUninit<u8>]) -> Result<Self, LastLogEncodeError> {
        let bytes = bytes
            .try_into()
            .map_err(|_| LastLogEncodeError::WrongFileSize)?;
        Ok(Self { bytes })
    }
}

fn put_u32(header: &mut [u8; LastLogHeaderBytes], offset: usize, value: u32) {
    if let Some(field) = header.get_mut(offset..offset + size_of::<u32>()) {
        field.copy_from_slice(&value.to_le_bytes());
    }
}

fn put_u64(header: &mut [u8; LastLogHeaderBytes], offset: usize, value: u64) {
    if let Some(field) = header.get_mut(offset..offset + size_of::<u64>()) {
        field.copy_from_slice(&value.to_le_bytes());
    }
}

fn get_u32(header: &[u8; LastLogHeaderBytes], offset: usize) -> Option<u32> {
    let field = header
        .get(offset..)?
        .first_chunk::<{ size_of::<u32>() }>()?;
    Some(u32::from_le_bytes(*field))
}

fn get_u64(header: &[u8; LastLogHeaderBytes], offset: usize) -> Option<u64> {
    let field = header
        .get(offset..)?
        .first_chunk::<{ size_of::<u64>() }>()?;
    Some(u64::from_le_bytes(*field))
}

/// Builds the header for `sequence`, `boot_id` and `payload`, refusing what the facade should
/// already have bounded. Every check is here, before the output is touched.
pub fn plan_last_log_encode<'source>(
    sequence: u64,
    boot_id: &[u8],
    payload: &'source [u8],
) -> Result<LastLogEncodePlan<'source>, LastLogEncodeError> {
    if payload.len() > LastLogPayloadMaximum {
        return Err(LastLogEncodeError::PayloadTooLong);
    }
    if boot_id.len() > LastLogBootIdBytes {
        return Err(LastLogEncodeError::BootIdTooLong);
    }
    // Both lengths fit a u32: the payload is at most LastLogPayloadMaximum (checked above).
    let payload_bytes =
        u32::try_from(payload.len()).map_err(|_| LastLogEncodeError::PayloadTooLong)?;
    let mut header = [0_u8; LastLogHeaderBytes];
    if let Some(magic) = header.first_chunk_mut::<{ Magic.len() }>() {
        *magic = Magic;
    }
    put_u32(&mut header, VersionOffset, FormatVersion);
    put_u32(&mut header, PayloadBytesOffset, payload_bytes);
    put_u64(&mut header, SequenceOffset, sequence);
    if let Some(field) = header.get_mut(BootIdOffset..BootIdOffset + boot_id.len()) {
        field.copy_from_slice(boot_id);
    }
    // The C++ computed both CRCs by reading back the file it had just written. The output may be
    // uninitialized and is never read, so they come from the sources instead, over exactly the
    // same bytes: the payload CRC over the payload alone (the zero fill after it is not covered),
    // and the header CRC over header bytes [0, 60) including the boot id's zero fill.
    put_u32(&mut header, PayloadCrcOffset, crc32(payload));
    let header_crc = header.get(..HeaderCrcOffset).map_or(0, crc32);
    put_u32(&mut header, HeaderCrcOffset, header_crc);
    Ok(LastLogEncodePlan { header, payload })
}

impl LastLogEncodePlan<'_> {
    /// Writes the whole file: header, payload, zeros to the end. Returns nothing on purpose: no
    /// function that touches the output may fail, so a refused encode never leaves it half
    /// written (playbook step 1b).
    pub fn write(self, output: LastLogFileOutput<'_>) {
        let (header, rest) = output.bytes.split_at_mut(LastLogHeaderBytes);
        for (slot, &byte) in header.iter_mut().zip(&self.header) {
            slot.write(byte);
        }
        let mut payload = self.payload.iter().copied();
        for slot in rest {
            slot.write(payload.next().unwrap_or(0));
        }
    }
}

/// Decodes a slot file of the length the caller lent; the file may be longer than its payload.
pub fn decode_last_log(file: &[u8]) -> Result<LastLogRecord, LastLogDecodeError> {
    let header = file
        .first_chunk::<LastLogHeaderBytes>()
        .ok_or(LastLogDecodeError::TooShort)?;
    if !header.starts_with(&Magic) {
        return Err(LastLogDecodeError::WrongMagic);
    }
    if get_u32(header, VersionOffset) != Some(FormatVersion) {
        return Err(LastLogDecodeError::WrongVersion);
    }
    let header_crc = header.get(..HeaderCrcOffset).map(crc32);
    if header_crc != get_u32(header, HeaderCrcOffset) {
        return Err(LastLogDecodeError::HeaderChecksumMismatch);
    }
    let payload_bytes = get_u32(header, PayloadBytesOffset).unwrap_or(0);
    let sequence = get_u64(header, SequenceOffset).unwrap_or(0);
    if sequence == 0 {
        return Err(LastLogDecodeError::ZeroSequence);
    }
    // usize is at least 32 bits on every Brook target, so the conversion cannot fail; a failure
    // would still be refused as too long rather than truncated.
    let payload_length =
        usize::try_from(payload_bytes).map_err(|_| LastLogDecodeError::PayloadTooLong)?;
    if payload_length > LastLogPayloadMaximum {
        return Err(LastLogDecodeError::PayloadTooLong);
    }
    let payload = file
        .get(LastLogHeaderBytes..LastLogHeaderBytes + payload_length)
        .ok_or(LastLogDecodeError::PayloadTooLong)?;
    let payload_crc = get_u32(header, PayloadCrcOffset).unwrap_or(0);
    if crc32(payload) != payload_crc {
        return Err(LastLogDecodeError::PayloadChecksumMismatch);
    }
    Ok(LastLogRecord {
        sequence,
        payload_bytes,
        payload_crc,
        boot_id: printable_boot_id(header),
    })
}

/// The stored boot id up to its first zero byte, with bytes outside printable ASCII as 0.
fn printable_boot_id(header: &[u8; LastLogHeaderBytes]) -> [u8; LastLogBootIdBytes] {
    let mut boot_id = [0_u8; LastLogBootIdBytes];
    let stored = header
        .get(BootIdOffset..BootIdOffset + LastLogBootIdBytes)
        .unwrap_or(&[]);
    for (slot, &byte) in boot_id.iter_mut().zip(stored) {
        if byte == 0 {
            break;
        }
        if PrintableAscii.contains(&byte) {
            *slot = byte;
        }
    }
    boot_id
}

/// Which of the two slots holds the newest valid record.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NewestSlot {
    First,
    Second,
    /// Neither slot is valid.
    NoValidSlot,
    /// Both are valid with the same sequence, which one writer never produces.
    Ambiguous,
}

/// Picks the newest valid slot. Each argument is the slot's sequence when it decoded as valid.
pub fn newest_slot(first: Option<u64>, second: Option<u64>) -> NewestSlot {
    match (first, second) {
        (Some(first), Some(second)) if first == second => NewestSlot::Ambiguous,
        (Some(first), Some(second)) if first > second => NewestSlot::First,
        (Some(_), Some(_)) | (None, Some(_)) => NewestSlot::Second,
        (Some(_), None) => NewestSlot::First,
        (None, None) => NewestSlot::NoValidSlot,
    }
}

/// The sequence after everything on disk: 1 on blank media, and it saturates instead of
/// wrapping to 0, which would read as blank.
pub fn next_sequence(first: Option<u64>, second: Option<u64>) -> u64 {
    let newest = first.max(second).unwrap_or(0);
    newest.saturating_add(1)
}

/// The slot a sequence is written to: slots alternate by parity.
pub fn slot_for(sequence: u64) -> u32 {
    u32::from(sequence % 2 == 1)
}

#[cfg(test)]
mod tests {
    use super::{
        HeaderCrcOffset, LastLogBootIdBytes, LastLogDecodeError, LastLogEncodeError,
        LastLogFileBytes, LastLogFileOutput, LastLogHeaderBytes, LastLogPayloadMaximum, NewestSlot,
        PayloadBytesOffset, PayloadCrcOffset, crc32, decode_last_log, get_u32, get_u64,
        newest_slot, next_sequence, plan_last_log_encode, printable_boot_id, put_u32, put_u64,
        slot_for,
    };
    use alloc::vec;
    use alloc::vec::Vec;
    use core::mem::MaybeUninit;

    const BootA: &[u8] = b"0123456789abcdef0123456789abcdef";

    /// The file a plan describes: its header, its payload, zeros to the end. Safe tests cannot
    /// read the MaybeUninit output back, so `write` itself is checked byte for byte by
    /// parity_lastlog_format against the C++, and here only for its shape.
    fn encode(
        sequence: u64,
        boot_id: &[u8],
        payload: &[u8],
    ) -> Result<Vec<u8>, LastLogEncodeError> {
        let plan = plan_last_log_encode(sequence, boot_id, payload)?;
        let mut file = Vec::with_capacity(LastLogFileBytes);
        file.extend_from_slice(&plan.header);
        file.extend_from_slice(plan.payload);
        file.resize(LastLogFileBytes, 0);
        Ok(file)
    }

    #[test]
    fn round_trip_matches_the_cpp_host_test() {
        let Ok(file) = encode(7, BootA, b"line one\nline two\n") else {
            unreachable!("valid inputs encode");
        };
        let Ok(record) = decode_last_log(&file) else {
            unreachable!("an encoded file decodes");
        };
        assert_eq!((record.sequence, record.payload_bytes), (7, 18));
        assert_eq!(&record.boot_id[..], BootA);
        assert!(
            file[LastLogHeaderBytes + 18..]
                .iter()
                .all(|&byte| byte == 0)
        );
    }

    #[test]
    fn plan_last_log_encode_refuses_what_the_facade_bounds() {
        let long_payload = vec![b'x'; LastLogPayloadMaximum + 1];
        assert_eq!(
            plan_last_log_encode(1, BootA, &long_payload).map(|_| ()),
            Err(LastLogEncodeError::PayloadTooLong)
        );
        assert_eq!(
            plan_last_log_encode(1, &[b'b'; LastLogBootIdBytes + 1], b"").map(|_| ()),
            Err(LastLogEncodeError::BootIdTooLong)
        );
        let full = vec![b'x'; LastLogPayloadMaximum];
        assert!(plan_last_log_encode(1, BootA, &full).is_ok());
    }

    #[test]
    fn output_must_be_exactly_one_file() {
        for length in [LastLogFileBytes - 1, LastLogFileBytes + 1, 0] {
            let mut storage = vec![MaybeUninit::<u8>::uninit(); length];
            assert_eq!(
                LastLogFileOutput::new(&mut storage).map(|_| ()),
                Err(LastLogEncodeError::WrongFileSize)
            );
        }
    }

    #[test]
    fn write_fills_uninitialized_storage() {
        // API shape only: never-initialized storage is written through MaybeUninit::write.
        // Without Miri this does not prove the absence of undefined behaviour.
        let Ok(plan) = plan_last_log_encode(2, b"boot", b"text") else {
            unreachable!("valid inputs encode");
        };
        let mut storage = vec![MaybeUninit::<u8>::uninit(); LastLogFileBytes];
        let Ok(output) = LastLogFileOutput::new(&mut storage) else {
            unreachable!("the storage is one file long");
        };
        plan.write(output);
    }

    #[test]
    fn decode_last_log_reports_why_in_order() {
        let Ok(good) = encode(7, BootA, b"payload") else {
            unreachable!("valid inputs encode");
        };
        assert_eq!(
            decode_last_log(&good[..32]),
            Err(LastLogDecodeError::TooShort)
        );
        let mut bad = good.clone();
        bad[0] = b'X';
        assert_eq!(decode_last_log(&bad), Err(LastLogDecodeError::WrongMagic));
        let mut bad = good.clone();
        bad[8] = 2;
        assert_eq!(decode_last_log(&bad), Err(LastLogDecodeError::WrongVersion));
        let mut bad = good.clone();
        bad[17] ^= 0x10;
        assert_eq!(
            decode_last_log(&bad),
            Err(LastLogDecodeError::HeaderChecksumMismatch)
        );
        let mut bad = good.clone();
        bad[LastLogHeaderBytes + 3] ^= 1;
        assert_eq!(
            decode_last_log(&bad),
            Err(LastLogDecodeError::PayloadChecksumMismatch)
        );
        assert_eq!(
            decode_last_log(&good[..LastLogHeaderBytes + 6]),
            Err(LastLogDecodeError::PayloadTooLong)
        );
        let Ok(blank) = encode(0, BootA, b"") else {
            unreachable!("sequence 0 still encodes");
        };
        assert_eq!(
            decode_last_log(&blank),
            Err(LastLogDecodeError::ZeroSequence)
        );
    }

    #[test]
    fn printable_boot_id_filters_and_stops_at_zero() {
        let mut header = [0_u8; LastLogHeaderBytes];
        header[24..30].copy_from_slice(&[b'a', 0x01, b'b', 0x7f, 0, b'c']);
        let boot_id = printable_boot_id(&header);
        assert_eq!(&boot_id[..6], &[b'a', 0, b'b', 0, 0, 0]);
    }

    #[test]
    fn header_fields_round_trip() {
        let mut header = [0_u8; LastLogHeaderBytes];
        put_u32(&mut header, 12, 0x1234_5678);
        put_u64(&mut header, 16, 0x0123_4567_89ab_cdef);
        assert_eq!(get_u32(&header, 12), Some(0x1234_5678));
        assert_eq!(get_u64(&header, 16), Some(0x0123_4567_89ab_cdef));
        assert_eq!(get_u32(&header, LastLogHeaderBytes - 2), None);
    }

    #[test]
    fn newest_slot_matches_the_cpp_host_test() {
        assert_eq!(newest_slot(Some(4), Some(5)), NewestSlot::Second);
        assert_eq!(newest_slot(Some(6), Some(5)), NewestSlot::First);
        assert_eq!(newest_slot(None, Some(5)), NewestSlot::Second);
        assert_eq!(newest_slot(Some(5), None), NewestSlot::First);
        assert_eq!(newest_slot(None, None), NewestSlot::NoValidSlot);
        assert_eq!(newest_slot(Some(5), Some(5)), NewestSlot::Ambiguous);
    }

    #[test]
    fn next_sequence_continues_and_saturates() {
        assert_eq!(next_sequence(Some(4), Some(5)), 6);
        assert_eq!(next_sequence(None, Some(5)), 6);
        assert_eq!(next_sequence(None, None), 1);
        assert_eq!(next_sequence(Some(u64::MAX), None), u64::MAX);
    }

    #[test]
    fn slot_for_alternates_by_parity() {
        assert_eq!((slot_for(5), slot_for(6), slot_for(7)), (1, 0, 1));
    }

    #[test]
    fn a_header_that_claims_more_than_a_file_holds_is_refused() {
        // Both checksums are right and the caller lent enough bytes, so only the maximum refuses it.
        const ClaimedBytes: usize = LastLogPayloadMaximum + 1;
        let Ok(mut file) = encode(7, BootA, b"") else {
            unreachable!("valid inputs encode");
        };
        let mut header = [0_u8; LastLogHeaderBytes];
        header.copy_from_slice(&file[..LastLogHeaderBytes]);
        file.resize(LastLogHeaderBytes + ClaimedBytes, 0);
        put_u32(&mut header, PayloadBytesOffset, ClaimedBytes as u32);
        put_u32(
            &mut header,
            PayloadCrcOffset,
            crc32(&file[LastLogHeaderBytes..]),
        );
        let header_crc = crc32(&header[..HeaderCrcOffset]);
        put_u32(&mut header, HeaderCrcOffset, header_crc);
        file[..LastLogHeaderBytes].copy_from_slice(&header);
        assert_eq!(
            decode_last_log(&file),
            Err(LastLogDecodeError::PayloadTooLong)
        );
    }
}
