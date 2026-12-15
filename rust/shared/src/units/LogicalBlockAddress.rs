//! A sector number on a block device (LBA).
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

use super::SectorCount::SectorCount;

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LogicalBlockAddress(u64);

impl LogicalBlockAddress {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }

    /// Address `count` sectors further on. None on overflow.
    pub fn checked_add(self, count: SectorCount) -> Option<Self> {
        self.0.checked_add(count.get()).map(Self)
    }

    /// Address `count` sectors earlier. None when it would go below sector zero.
    pub fn checked_sub(self, count: SectorCount) -> Option<Self> {
        self.0.checked_sub(count.get()).map(Self)
    }

    /// Sectors from `base` up to this address. None when `base` is after this address.
    pub fn distance_from(self, base: Self) -> Option<SectorCount> {
        self.0.checked_sub(base.0).map(SectorCount::new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowSector: u64 = 3;
    const HighSector: u64 = 10;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(LogicalBlockAddress::new(LowSector).get(), LowSector);
    }

    #[test]
    fn checked_add_moves_forward_and_detects_overflow() {
        let low = LogicalBlockAddress::new(LowSector);
        assert_eq!(
            low.checked_add(SectorCount::new(HighSector)),
            Some(LogicalBlockAddress::new(LowSector + HighSector))
        );
        assert_eq!(
            LogicalBlockAddress::new(u64::MAX).checked_add(SectorCount::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_moves_back_and_detects_underflow() {
        let high = LogicalBlockAddress::new(HighSector);
        assert_eq!(
            high.checked_sub(SectorCount::new(LowSector)),
            Some(LogicalBlockAddress::new(HighSector - LowSector))
        );
        assert_eq!(high.checked_sub(SectorCount::new(HighSector + 1)), None);
    }

    #[test]
    fn distance_from_measures_forward_only() {
        let low = LogicalBlockAddress::new(LowSector);
        let high = LogicalBlockAddress::new(HighSector);
        assert_eq!(
            high.distance_from(low),
            Some(SectorCount::new(HighSector - LowSector))
        );
        assert_eq!(low.distance_from(high), None);
    }
}
