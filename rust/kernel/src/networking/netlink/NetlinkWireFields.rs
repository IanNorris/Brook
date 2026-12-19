//! Fixed-layout netlink structures as bytes. The Linux headers Brook mirrors (nlmsghdr, rtattr,
//! ifinfomsg, ifaddrmsg, rtmsg) are native endian and have no padding, so each one is built field
//! by field in declaration order, and read back with bounds-checked loads that never panic.
//! Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

/// Builds one fixed-size structure field by field, in declaration order.
#[derive(Clone, Copy, Debug)]
pub struct WireRecordBuilder<const Size: usize> {
    bytes: [u8; Size],
    filled: usize,
}

impl<const Size: usize> Default for WireRecordBuilder<Size> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const Size: usize> WireRecordBuilder<Size> {
    pub const fn new() -> Self {
        Self {
            bytes: [0; Size],
            filled: 0,
        }
    }

    /// Appends raw bytes. A field past `Size` is dropped rather than panicking; every layout has a
    /// test pinning its bytes, so a dropped field fails that test.
    pub fn bytes(mut self, value: &[u8]) -> Self {
        let end = self.filled.saturating_add(value.len());
        if let Some(target) = self.bytes.get_mut(self.filled..end) {
            target.copy_from_slice(value);
        }
        self.filled = end;
        self
    }

    pub fn u8(self, value: u8) -> Self {
        self.bytes(&[value])
    }

    pub fn u16(self, value: u16) -> Self {
        self.bytes(&value.to_ne_bytes())
    }

    pub fn u32(self, value: u32) -> Self {
        self.bytes(&value.to_ne_bytes())
    }

    pub fn i32(self, value: i32) -> Self {
        self.bytes(&value.to_ne_bytes())
    }

    pub fn build(self) -> [u8; Size] {
        self.bytes
    }
}

/// `N` bytes at `offset`, or None when they are not all inside `bytes`.
pub fn array_at<const N: usize>(bytes: &[u8], offset: usize) -> Option<[u8; N]> {
    let end = offset.checked_add(N)?;
    bytes.get(offset..end)?.try_into().ok()
}

pub fn u8_at(bytes: &[u8], offset: usize) -> Option<u8> {
    bytes.get(offset).copied()
}

/// A native-endian u16, as the C++ copied struct fields.
pub fn u16_at(bytes: &[u8], offset: usize) -> Option<u16> {
    array_at(bytes, offset).map(u16::from_ne_bytes)
}

/// A native-endian u32, as the C++ copied struct fields.
pub fn u32_at(bytes: &[u8], offset: usize) -> Option<u32> {
    array_at(bytes, offset).map(u32::from_ne_bytes)
}

/// A native-endian i32, as the C++ copied struct fields.
pub fn i32_at(bytes: &[u8], offset: usize) -> Option<i32> {
    array_at(bytes, offset).map(i32::from_ne_bytes)
}

/// A little-endian u16: the C++ decoded rtattr headers byte by byte in this order.
pub fn little_endian_u16_at(bytes: &[u8], offset: usize) -> Option<u16> {
    array_at(bytes, offset).map(u16::from_le_bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn builder_lays_fields_out_in_order() {
        let built = WireRecordBuilder::<11>::new()
            .u8(0x11)
            .u16(0x2233)
            .u32(0x4455_6677)
            .i32(-2)
            .build();
        let mut expected = [0u8; 11];
        expected[0] = 0x11;
        expected[1..3].copy_from_slice(&0x2233u16.to_ne_bytes());
        expected[3..7].copy_from_slice(&0x4455_6677u32.to_ne_bytes());
        expected[7..11].copy_from_slice(&(-2i32).to_ne_bytes());
        assert_eq!(built, expected);
    }

    #[test]
    fn builder_bytes_appends_slices_and_drops_overflow() {
        assert_eq!(
            WireRecordBuilder::<3>::new().bytes(&[1, 2]).build(),
            [1, 2, 0]
        );
        // The second field does not fit: it is dropped, the first stays.
        assert_eq!(
            WireRecordBuilder::<3>::new().u16(7).u16(9).build(),
            [7u16.to_ne_bytes()[0], 7u16.to_ne_bytes()[1], 0]
        );
        assert_eq!(WireRecordBuilder::<2>::default().build(), [0, 0]);
    }

    #[test]
    fn loads_read_inside_and_refuse_outside() {
        let bytes = [1u8, 2, 3, 4, 5];
        assert_eq!(array_at::<2>(&bytes, 3), Some([4, 5]));
        assert_eq!(array_at::<2>(&bytes, 4), None);
        assert_eq!(array_at::<2>(&bytes, usize::MAX), None);
        assert_eq!(u8_at(&bytes, 4), Some(5));
        assert_eq!(u8_at(&bytes, 5), None);
        assert_eq!(u16_at(&bytes, 0), Some(u16::from_ne_bytes([1, 2])));
        assert_eq!(u32_at(&bytes, 1), Some(u32::from_ne_bytes([2, 3, 4, 5])));
        assert_eq!(u32_at(&bytes, 2), None);
        assert_eq!(i32_at(&bytes, 0), Some(i32::from_ne_bytes([1, 2, 3, 4])));
        assert_eq!(little_endian_u16_at(&bytes, 0), Some(0x0201));
        assert_eq!(little_endian_u16_at(&bytes, 4), None);
    }
}
