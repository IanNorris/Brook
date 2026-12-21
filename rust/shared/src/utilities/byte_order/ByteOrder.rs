//! Read and write fixed-width integers in a byte slice, at an explicit byte offset.
//! Invalid offsets and incomplete fields return None, leaving the buffer unchanged on
//! failed writes. No alignment is required, and the caller chooses the wire byte order.
#![forbid(unsafe_code)]

/// Reads a little-endian 16-bit field.
pub fn read_u16_le(bytes: &[u8], offset: usize) -> Option<u16> {
    let field = bytes.get(offset..)?.first_chunk()?;
    Some(u16::from_le_bytes(*field))
}

/// Reads a little-endian 32-bit field.
pub fn read_u32_le(bytes: &[u8], offset: usize) -> Option<u32> {
    let field = bytes.get(offset..)?.first_chunk()?;
    Some(u32::from_le_bytes(*field))
}

/// Reads a little-endian 64-bit field.
pub fn read_u64_le(bytes: &[u8], offset: usize) -> Option<u64> {
    let field = bytes.get(offset..)?.first_chunk()?;
    Some(u64::from_le_bytes(*field))
}

/// Writes a little-endian 16-bit field.
pub fn write_u16_le(bytes: &mut [u8], offset: usize, value: u16) -> Option<()> {
    let field = bytes.get_mut(offset..)?.first_chunk_mut()?;
    *field = value.to_le_bytes();
    Some(())
}

/// Writes a little-endian 32-bit field.
pub fn write_u32_le(bytes: &mut [u8], offset: usize, value: u32) -> Option<()> {
    let field = bytes.get_mut(offset..)?.first_chunk_mut()?;
    *field = value.to_le_bytes();
    Some(())
}

/// Writes a little-endian 64-bit field.
pub fn write_u64_le(bytes: &mut [u8], offset: usize, value: u64) -> Option<()> {
    let field = bytes.get_mut(offset..)?.first_chunk_mut()?;
    *field = value.to_le_bytes();
    Some(())
}

/// Reads a big-endian 32-bit field.
pub fn read_u32_be(bytes: &[u8], offset: usize) -> Option<u32> {
    let field = bytes.get(offset..)?.first_chunk()?;
    Some(u32::from_be_bytes(*field))
}

/// Writes a big-endian 32-bit field.
pub fn write_u32_be(bytes: &mut [u8], offset: usize, value: u32) -> Option<()> {
    let field = bytes.get_mut(offset..)?.first_chunk_mut()?;
    *field = value.to_be_bytes();
    Some(())
}

#[cfg(test)]
mod tests {
    use super::*;

    // Fixed examples also serve as independent byte-order oracles: a round trip alone
    // could pass with readers and writers that both use the opposite order.
    const Example: [u8; 10] = [0xfe, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0xff];
    const Sentinel: u8 = 0xa5;

    fn check_read_failures<T: core::fmt::Debug + PartialEq>(
        read: impl Fn(&[u8], usize) -> Option<T>,
        width: usize,
    ) {
        assert_eq!(read(&[], 0), None);
        assert_eq!(read(&Example[..width - 1], 0), None);
        assert_eq!(read(&Example, Example.len() - width + 1), None);
        assert_eq!(read(&Example, Example.len()), None);
        assert_eq!(read(&Example, Example.len() + 1), None);
        assert_eq!(read(&Example, usize::MAX - width + 1), None);
        assert_eq!(read(&Example, usize::MAX), None);
    }

    fn check_write_failures(write: impl Fn(&mut [u8], usize) -> Option<()>, width: usize) {
        assert_eq!(write(&mut [], 0), None);
        let mut bytes = [Sentinel; Example.len()];
        let expected = bytes;
        assert_eq!(write(&mut bytes[..width - 1], 0), None);
        assert_eq!(bytes, expected);
        for offset in [
            bytes.len() - width + 1,
            bytes.len(),
            bytes.len() + 1,
            usize::MAX - width + 1,
            usize::MAX,
        ] {
            assert_eq!(write(&mut bytes, offset), None);
            assert_eq!(bytes, expected);
        }
    }

    #[test]
    fn read_u16_le_checks_field_bounds() {
        assert_eq!(read_u16_le(&Example, 1), Some(0x3412));
        assert_eq!(read_u16_le(&Example[1..3], 0), Some(0x3412));
        assert_eq!(read_u16_le(&Example, 8), Some(0xfff0));
        check_read_failures(read_u16_le, size_of::<u16>());
    }

    #[test]
    fn read_u32_le_checks_field_bounds() {
        assert_eq!(read_u32_le(&Example, 1), Some(0x7856_3412));
        assert_eq!(read_u32_le(&Example[1..5], 0), Some(0x7856_3412));
        assert_eq!(read_u32_le(&Example, 6), Some(0xfff0_debc));
        check_read_failures(read_u32_le, size_of::<u32>());
    }

    #[test]
    fn read_u64_le_checks_field_bounds() {
        assert_eq!(read_u64_le(&Example, 1), Some(0xf0de_bc9a_7856_3412));
        assert_eq!(read_u64_le(&Example[1..9], 0), Some(0xf0de_bc9a_7856_3412));
        assert_eq!(read_u64_le(&Example, 2), Some(0xfff0_debc_9a78_5634));
        check_read_failures(read_u64_le, size_of::<u64>());
    }

    #[test]
    fn write_u16_le_checks_field_bounds() {
        let mut bytes = [Sentinel; 4];
        assert_eq!(write_u16_le(&mut bytes, 1, 0x3412), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0x34, Sentinel]);
        assert_eq!(write_u16_le(&mut bytes, 2, 0xabcd), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0xcd, 0xab]);
        assert_eq!(write_u16_le(&mut bytes[..2], 0, 0), Some(()));
        assert_eq!(bytes, [0, 0, 0xcd, 0xab]);
        check_write_failures(
            |bytes, offset| write_u16_le(bytes, offset, u16::MAX),
            size_of::<u16>(),
        );
    }

    #[test]
    fn write_u32_le_checks_field_bounds() {
        let mut bytes = [Sentinel; 6];
        assert_eq!(write_u32_le(&mut bytes, 1, 0x7856_3412), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0x34, 0x56, 0x78, Sentinel]);
        assert_eq!(write_u32_le(&mut bytes, 2, u32::MAX), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0xff, 0xff, 0xff, 0xff]);
        assert_eq!(write_u32_le(&mut bytes[..4], 0, 0), Some(()));
        assert_eq!(bytes, [0, 0, 0, 0, 0xff, 0xff]);
        check_write_failures(
            |bytes, offset| write_u32_le(bytes, offset, u32::MAX),
            size_of::<u32>(),
        );
    }

    #[test]
    fn write_u64_le_checks_field_bounds() {
        let mut bytes = [Sentinel; 10];
        assert_eq!(write_u64_le(&mut bytes, 1, 0xf0de_bc9a_7856_3412), Some(()));
        assert_eq!(
            bytes,
            [
                Sentinel, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, Sentinel
            ]
        );
        assert_eq!(write_u64_le(&mut bytes, 2, u64::MAX), Some(()));
        assert_eq!(
            bytes,
            [
                Sentinel, 0x12, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
            ]
        );
        assert_eq!(write_u64_le(&mut bytes[..8], 0, 0), Some(()));
        assert_eq!(bytes, [0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff]);
        check_write_failures(
            |bytes, offset| write_u64_le(bytes, offset, u64::MAX),
            size_of::<u64>(),
        );
    }

    #[test]
    fn read_u32_be_checks_field_bounds() {
        assert_eq!(read_u32_be(&Example, 1), Some(0x1234_5678));
        assert_eq!(read_u32_be(&Example[1..5], 0), Some(0x1234_5678));
        assert_eq!(read_u32_be(&Example, 6), Some(0xbcde_f0ff));
        check_read_failures(read_u32_be, size_of::<u32>());
    }

    #[test]
    fn write_u32_be_checks_field_bounds() {
        let mut bytes = [Sentinel; 6];
        assert_eq!(write_u32_be(&mut bytes, 1, 0x1234_5678), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0x34, 0x56, 0x78, Sentinel]);
        assert_eq!(write_u32_be(&mut bytes, 2, u32::MAX), Some(()));
        assert_eq!(bytes, [Sentinel, 0x12, 0xff, 0xff, 0xff, 0xff]);
        assert_eq!(write_u32_be(&mut bytes[..4], 0, 0), Some(()));
        assert_eq!(bytes, [0, 0, 0, 0, 0xff, 0xff]);
        check_write_failures(
            |bytes, offset| write_u32_be(bytes, offset, u32::MAX),
            size_of::<u32>(),
        );
    }
}
