//! An address inside a GPU's video memory, which is not system physical memory.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

use super::AddressArithmetic::{align_down_value, align_up_value};
use super::ByteCount::ByteCount;

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct VideoMemoryPhysicalAddress(u64);

impl VideoMemoryPhysicalAddress {
    pub const fn new(value: u64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u64 {
        self.0
    }

    /// Address `offset` bytes further on. None when it would wrap around the address space.
    pub fn checked_add(self, offset: ByteCount) -> Option<Self> {
        self.0.checked_add(offset.get()).map(Self)
    }

    /// Address `offset` bytes earlier. None when it would go below zero.
    pub fn checked_sub(self, offset: ByteCount) -> Option<Self> {
        self.0.checked_sub(offset.get()).map(Self)
    }

    /// Bytes from `base` up to this address. None when `base` is above this address.
    pub fn distance_from(self, base: Self) -> Option<ByteCount> {
        self.0.checked_sub(base.0).map(ByteCount::new)
    }

    /// False for an alignment that is not a power of two: such a boundary does not exist.
    pub fn is_aligned(self, alignment: ByteCount) -> bool {
        align_down_value(self.0, alignment) == Some(self.0)
    }

    /// Largest aligned address at or below this one. None for a non-power-of-two alignment.
    pub fn align_down(self, alignment: ByteCount) -> Option<Self> {
        align_down_value(self.0, alignment).map(Self)
    }

    /// Smallest aligned address at or above this one. None for a non-power-of-two alignment or
    /// when rounding up would wrap around the address space.
    pub fn align_up(self, alignment: ByteCount) -> Option<Self> {
        align_up_value(self.0, alignment).map(Self)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::units::ByteCount::PageSize;

    const BaseAddress: u64 = 0x1000;
    const UnalignedAddress: u64 = 0x1234;
    const OffsetBytes: u64 = 0x200;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(
            VideoMemoryPhysicalAddress::new(UnalignedAddress).get(),
            UnalignedAddress
        );
    }

    #[test]
    fn checked_add_moves_forward_and_detects_wrap() {
        let base = VideoMemoryPhysicalAddress::new(BaseAddress);
        assert_eq!(
            base.checked_add(ByteCount::new(OffsetBytes)),
            Some(VideoMemoryPhysicalAddress::new(BaseAddress + OffsetBytes))
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(u64::MAX).checked_add(ByteCount::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_moves_back_and_detects_underflow() {
        let base = VideoMemoryPhysicalAddress::new(BaseAddress);
        assert_eq!(
            base.checked_sub(ByteCount::new(OffsetBytes)),
            Some(VideoMemoryPhysicalAddress::new(BaseAddress - OffsetBytes))
        );
        assert_eq!(base.checked_sub(ByteCount::new(BaseAddress + 1)), None);
    }

    #[test]
    fn distance_from_measures_forward_only() {
        let low = VideoMemoryPhysicalAddress::new(BaseAddress);
        let high = VideoMemoryPhysicalAddress::new(BaseAddress + OffsetBytes);
        assert_eq!(high.distance_from(low), Some(ByteCount::new(OffsetBytes)));
        assert_eq!(low.distance_from(high), None);
    }

    #[test]
    fn is_aligned_checks_the_boundary_and_rejects_bad_alignments() {
        assert!(VideoMemoryPhysicalAddress::new(BaseAddress).is_aligned(PageSize));
        assert!(!VideoMemoryPhysicalAddress::new(UnalignedAddress).is_aligned(PageSize));
        assert!(!VideoMemoryPhysicalAddress::new(BaseAddress).is_aligned(ByteCount::new(0)));
        assert!(
            !VideoMemoryPhysicalAddress::new(BaseAddress)
                .is_aligned(ByteCount::new(OffsetBytes + 1))
        );
    }

    #[test]
    fn align_down_rounds_towards_zero() {
        assert_eq!(
            VideoMemoryPhysicalAddress::new(UnalignedAddress).align_down(PageSize),
            Some(VideoMemoryPhysicalAddress::new(BaseAddress))
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(BaseAddress).align_down(PageSize),
            Some(VideoMemoryPhysicalAddress::new(BaseAddress))
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(UnalignedAddress).align_down(ByteCount::new(0)),
            None
        );
    }

    #[test]
    fn align_up_rounds_away_from_zero_and_detects_wrap() {
        assert_eq!(
            VideoMemoryPhysicalAddress::new(UnalignedAddress).align_up(PageSize),
            Some(VideoMemoryPhysicalAddress::new(
                BaseAddress + PageSize.get()
            ))
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(BaseAddress).align_up(PageSize),
            Some(VideoMemoryPhysicalAddress::new(BaseAddress))
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(UnalignedAddress)
                .align_up(ByteCount::new(OffsetBytes + 1)),
            None
        );
        assert_eq!(
            VideoMemoryPhysicalAddress::new(u64::MAX).align_up(PageSize),
            None
        );
    }
}
