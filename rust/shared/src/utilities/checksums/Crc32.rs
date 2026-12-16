//! CRC-32 (CRC-32/ISO-HDLC): the reflected IEEE 802.3 polynomial, initial value all ones, final
//! value inverted. The same CRC as zlib and PNG. Brook's one implementation, used by the
//! crash-surviving records (the panic journal and the last-log slots) and by GPT headers and
//! partition arrays; it lives in brook_shared because the GPT checks are shared with the loader.
//! Concepts: docs/os-concepts/crash-surviving-records.md, section "Checksums".
//! Ported from src/kernel/src/panic_journal.h (PanicJournalCrcUpdate, PanicJournalCrc; task #53);
//! merged here with the strict GPT copy (#54) by task #117.
#![forbid(unsafe_code)]

/// The IEEE 802.3 polynomial 0x04c11db7 with its bits reversed, for least-significant-bit-first
/// processing.
const ReflectedPolynomial: u32 = 0xedb8_8320;

/// Every CRC starts from all ones, so leading zero bytes still change it.
pub const Crc32Initial: u32 = u32::MAX;

const BitsPerByte: u32 = 8;

/// Feeds `bytes` into a running CRC that has not been finalised. Lets a caller checksum data
/// that arrives in pieces (one disk sector at a time) and finish with `!crc`.
pub fn crc32_update(crc: u32, bytes: &[u8]) -> u32 {
    let mut crc = crc;
    for &byte in bytes {
        crc ^= u32::from(byte);
        for _ in 0..BitsPerByte {
            // Shift one bit out; when it was set, fold the polynomial back in. The mask is all
            // ones or all zeros, which avoids a branch (the C++ did the same).
            let low_bit_mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (ReflectedPolynomial & low_bit_mask);
        }
    }
    crc
}

/// The CRC-32 of `bytes` in one piece.
pub fn crc32(bytes: &[u8]) -> u32 {
    !crc32_update(Crc32Initial, bytes)
}

#[cfg(test)]
mod tests {
    use super::{Crc32Initial, crc32, crc32_update};

    #[test]
    fn crc32_matches_the_standard_check_value() {
        // The catalogue check value for CRC-32/ISO-HDLC is the CRC of "123456789".
        assert_eq!(crc32(b"123456789"), 0xcbf4_3926);
        assert_eq!(crc32(b""), 0);
        assert_eq!(crc32(&[0]), 0xd202_ef8d);
    }

    #[test]
    fn crc32_update_continues_across_pieces() {
        let whole = crc32(b"last log payload");
        let first = crc32_update(Crc32Initial, b"last log");
        assert_eq!(!crc32_update(first, b" payload"), whole);
    }
}
