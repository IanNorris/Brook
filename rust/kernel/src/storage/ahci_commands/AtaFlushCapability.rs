//! Whether an ATA IDENTIFY DEVICE answer advertises FLUSH CACHE EXT, which durable writes require.
//! The 512-byte identify sector is an array of little-endian 16-bit words; word 83 holds the
//! command-set support bits. Concept: docs/os-concepts/ahci-command-lists.md.
#![forbid(unsafe_code)]

/// Bytes of one IDENTIFY DEVICE answer; a shorter buffer cannot be trusted to hold word 83.
pub const IdentifyBytes: usize = 512;
/// Word 83: command set supported, part 2.
const CommandSetWord: usize = 83;
const BytesPerWord: usize = 2;
/// Bits 15 and 14 say the word is valid (bit 15 clear, bit 14 set); bit 13 is FLUSH CACHE EXT.
/// All three together: an explicitly advertised, valid capability.
const ValidityAndFlushExtMask: u16 = 0xe000;
const ValidAndFlushExt: u16 = 0x6000;

/// Requires an explicitly advertised, valid FLUSH CACHE EXT capability. A missing or short identify
/// buffer is not capable.
pub fn supports_flush_ext(identify: Option<&[u8]>) -> bool {
    let Some(identify) = identify else {
        return false;
    };
    if identify.len() < IdentifyBytes {
        return false;
    }
    let offset = CommandSetWord * BytesPerWord;
    let (Some(&low), Some(&high)) = (identify.get(offset), identify.get(offset + 1)) else {
        return false;
    };
    let word = u16::from_le_bytes([low, high]);
    word & ValidityAndFlushExtMask == ValidAndFlushExt
}

#[cfg(test)]
mod tests {
    use super::*;

    fn identify_with(word: u16) -> Vec<u8> {
        let mut data = vec![0u8; IdentifyBytes];
        data[166] = word as u8;
        data[167] = (word >> 8) as u8;
        data
    }

    #[test]
    fn valid_flush_ext_word_is_supported() {
        assert!(supports_flush_ext(Some(&identify_with(0x6000))));
        assert!(supports_flush_ext(Some(&identify_with(0x7fff))));
    }

    #[test]
    fn invalid_or_missing_bits_are_not_supported() {
        for word in [
            0x0000, 0x2000, 0x4000, 0x8000, 0xa000, 0xc000, 0xe000, 0xffff, 0x5fff,
        ] {
            assert!(!supports_flush_ext(Some(&identify_with(word))), "{word:#x}");
        }
    }

    #[test]
    fn short_and_missing_buffers_are_not_supported() {
        assert!(!supports_flush_ext(None));
        assert!(!supports_flush_ext(Some(&[])));
        let mut short = identify_with(0x6000);
        short.truncate(IdentifyBytes - 1);
        assert!(!supports_flush_ext(Some(&short)));
    }

    #[test]
    fn only_word_83_is_read() {
        let mut data = vec![0xffu8; IdentifyBytes];
        data[166] = 0;
        data[167] = 0;
        assert!(!supports_flush_ext(Some(&data)));
        data[167] = 0x60;
        assert!(supports_flush_ext(Some(&data)));
    }
}
