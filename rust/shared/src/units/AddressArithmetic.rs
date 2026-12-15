//! Alignment arithmetic shared by every address type, so it exists and is tested once.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

use super::ByteCount::ByteCount;

/// Largest multiple of `alignment` at or below `value`. None unless `alignment` is a power of two.
pub fn align_down_value(value: u64, alignment: ByteCount) -> Option<u64> {
    if !alignment.is_power_of_two() {
        return None;
    }
    Some(value & !(alignment.get() - 1))
}

/// Smallest multiple of `alignment` at or above `value`. None unless `alignment` is a power of two,
/// or when the result would wrap around 64 bits.
pub fn align_up_value(value: u64, alignment: ByteCount) -> Option<u64> {
    if !alignment.is_power_of_two() {
        return None;
    }
    let mask = alignment.get() - 1;
    Some(value.checked_add(mask)? & !mask)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::units::ByteCount::PageSize;

    const Unaligned: u64 = 0x1234;
    const AlignedDown: u64 = 0x1000;
    const AlignedUp: u64 = 0x2000;

    #[test]
    fn align_down_value_rounds_down_and_refuses_bad_alignments() {
        assert_eq!(align_down_value(Unaligned, PageSize), Some(AlignedDown));
        assert_eq!(align_down_value(AlignedDown, PageSize), Some(AlignedDown));
        assert_eq!(align_down_value(Unaligned, ByteCount::new(0)), None);
        assert_eq!(align_down_value(Unaligned, ByteCount::new(Unaligned)), None);
    }

    #[test]
    fn align_up_value_rounds_up_and_detects_wrap() {
        assert_eq!(align_up_value(Unaligned, PageSize), Some(AlignedUp));
        assert_eq!(align_up_value(AlignedDown, PageSize), Some(AlignedDown));
        assert_eq!(align_up_value(Unaligned, ByteCount::new(0)), None);
        assert_eq!(align_up_value(u64::MAX, PageSize), None);
    }
}
