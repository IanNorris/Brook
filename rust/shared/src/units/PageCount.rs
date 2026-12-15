//! A number of whole pages. Convert to bytes only through `to_byte_count`.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::ByteCount::{ByteCount, PageSize};

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct PageCount(u64);

impl PageCount {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }

    /// None on overflow: a wrapped count is a bug the caller must see.
    pub fn checked_add(self, other: Self) -> Option<Self> {
        self.0.checked_add(other.0).map(Self)
    }

    /// None when `other` is larger, so a count never goes negative.
    pub fn checked_sub(self, other: Self) -> Option<Self> {
        self.0.checked_sub(other.0).map(Self)
    }

    /// Size of this many pages. None when it does not fit in 64 bits.
    pub fn to_byte_count(self) -> Option<ByteCount> {
        self.0.checked_mul(PageSize.get()).map(ByteCount::new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(PageCount::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = PageCount::new(LowValue);
        assert_eq!(
            low.checked_add(PageCount::new(HighValue)),
            Some(PageCount::new(LowValue + HighValue))
        );
        assert_eq!(
            PageCount::new(u64::MAX).checked_add(PageCount::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = PageCount::new(HighValue);
        assert_eq!(
            high.checked_sub(PageCount::new(LowValue)),
            Some(PageCount::new(HighValue - LowValue))
        );
        assert_eq!(PageCount::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn to_byte_count_multiplies_by_the_page_size_and_detects_overflow() {
        assert_eq!(PageCount::new(0).to_byte_count(), Some(ByteCount::new(0)));
        assert_eq!(
            PageCount::new(HighValue).to_byte_count(),
            Some(ByteCount::new(HighValue * PageSize.get()))
        );
        assert_eq!(PageCount::new(u64::MAX).to_byte_count(), None);
    }
}
