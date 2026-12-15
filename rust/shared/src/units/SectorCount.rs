//! A number of logical sectors. Convert to bytes only through `to_byte_count`.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::ByteCount::{ByteCount, SectorSize};

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SectorCount(u64);

impl SectorCount {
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

    /// Size of this many sectors. None when it does not fit in 64 bits.
    pub fn to_byte_count(self) -> Option<ByteCount> {
        self.0.checked_mul(SectorSize.get()).map(ByteCount::new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(SectorCount::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = SectorCount::new(LowValue);
        assert_eq!(
            low.checked_add(SectorCount::new(HighValue)),
            Some(SectorCount::new(LowValue + HighValue))
        );
        assert_eq!(
            SectorCount::new(u64::MAX).checked_add(SectorCount::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = SectorCount::new(HighValue);
        assert_eq!(
            high.checked_sub(SectorCount::new(LowValue)),
            Some(SectorCount::new(HighValue - LowValue))
        );
        assert_eq!(SectorCount::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn to_byte_count_multiplies_by_the_sector_size_and_detects_overflow() {
        assert_eq!(SectorCount::new(0).to_byte_count(), Some(ByteCount::new(0)));
        assert_eq!(
            SectorCount::new(HighValue).to_byte_count(),
            Some(ByteCount::new(HighValue * SectorSize.get()))
        );
        assert_eq!(SectorCount::new(u64::MAX).to_byte_count(), None);
    }
}
