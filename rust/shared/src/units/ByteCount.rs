//! A size in bytes. Not an address and not a count of pages: those have their own types.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::PageCount::PageCount;
use super::SectorCount::SectorCount;
/// Size of one page of virtual or physical memory on x86-64.
pub const PageSize: ByteCount = ByteCount::new(4096);

/// Size of one logical sector as the ATA and AHCI layers address it.
pub const SectorSize: ByteCount = ByteCount::new(512);

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ByteCount(u64);

impl ByteCount {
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

    /// Alignment arguments must be a power of two; anything else cannot describe a boundary.
    pub const fn is_power_of_two(self) -> bool {
        self.0.is_power_of_two()
    }

    /// Complete pages contained in this size; the remainder is dropped.
    pub const fn whole_pages(self) -> PageCount {
        PageCount::new(self.0 / PageSize.0)
    }

    /// Pages needed to hold this size. None when rounding up would overflow.
    pub fn pages_rounding_up(self) -> Option<PageCount> {
        let rounded = self.0.checked_add(PageSize.0 - 1)?;
        Some(PageCount::new(rounded / PageSize.0))
    }

    /// Complete sectors contained in this size; the remainder is dropped.
    pub const fn whole_sectors(self) -> SectorCount {
        SectorCount::new(self.0 / SectorSize.0)
    }

    /// Sectors needed to hold this size. None when rounding up would overflow.
    pub fn sectors_rounding_up(self) -> Option<SectorCount> {
        let rounded = self.0.checked_add(SectorSize.0 - 1)?;
        Some(SectorCount::new(rounded / SectorSize.0))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(ByteCount::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = ByteCount::new(LowValue);
        assert_eq!(
            low.checked_add(ByteCount::new(HighValue)),
            Some(ByteCount::new(LowValue + HighValue))
        );
        assert_eq!(
            ByteCount::new(u64::MAX).checked_add(ByteCount::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = ByteCount::new(HighValue);
        assert_eq!(
            high.checked_sub(ByteCount::new(LowValue)),
            Some(ByteCount::new(HighValue - LowValue))
        );
        assert_eq!(ByteCount::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn page_and_sector_sizes_are_the_hardware_sizes() {
        assert_eq!(PageSize.get(), 4096);
        assert_eq!(SectorSize.get(), 512);
    }

    #[test]
    fn is_power_of_two_rejects_zero_and_composites() {
        assert!(PageSize.is_power_of_two());
        assert!(ByteCount::new(1).is_power_of_two());
        assert!(!ByteCount::new(0).is_power_of_two());
        assert!(!ByteCount::new(LowValue).is_power_of_two());
    }

    #[test]
    fn whole_pages_drops_the_remainder() {
        assert_eq!(ByteCount::new(0).whole_pages(), PageCount::new(0));
        assert_eq!(
            ByteCount::new(PageSize.get() - 1).whole_pages(),
            PageCount::new(0)
        );
        assert_eq!(
            ByteCount::new(PageSize.get() * 2 + 1).whole_pages(),
            PageCount::new(2)
        );
    }

    #[test]
    fn pages_rounding_up_covers_partial_pages_and_detects_overflow() {
        assert_eq!(
            ByteCount::new(0).pages_rounding_up(),
            Some(PageCount::new(0))
        );
        assert_eq!(
            ByteCount::new(1).pages_rounding_up(),
            Some(PageCount::new(1))
        );
        assert_eq!(PageSize.pages_rounding_up(), Some(PageCount::new(1)));
        assert_eq!(
            ByteCount::new(PageSize.get() + 1).pages_rounding_up(),
            Some(PageCount::new(2))
        );
        assert_eq!(ByteCount::new(u64::MAX).pages_rounding_up(), None);
    }

    #[test]
    fn whole_sectors_drops_the_remainder() {
        assert_eq!(
            ByteCount::new(SectorSize.get() - 1).whole_sectors(),
            SectorCount::new(0)
        );
        assert_eq!(
            ByteCount::new(SectorSize.get() * 2 + 1).whole_sectors(),
            SectorCount::new(2)
        );
    }

    #[test]
    fn sectors_rounding_up_covers_partial_sectors_and_detects_overflow() {
        assert_eq!(
            ByteCount::new(1).sectors_rounding_up(),
            Some(SectorCount::new(1))
        );
        assert_eq!(SectorSize.sectors_rounding_up(), Some(SectorCount::new(1)));
        assert_eq!(
            ByteCount::new(SectorSize.get() + 1).sectors_rounding_up(),
            Some(SectorCount::new(2))
        );
        assert_eq!(ByteCount::new(u64::MAX).sectors_rounding_up(), None);
    }
}
