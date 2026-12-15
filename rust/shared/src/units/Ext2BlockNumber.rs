//! A block number inside an ext2 volume. The on-disk field is 32 bits, so the type is too.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md and docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Ext2BlockNumber(u32);

impl Ext2BlockNumber {
    pub const fn new(value: u32) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u32 {
        self.0
    }

    /// The following block. None past the last representable block.
    pub fn next(self) -> Option<Self> {
        self.0.checked_add(1).map(Self)
    }

    /// The preceding block. None before block zero.
    pub fn previous(self) -> Option<Self> {
        self.0.checked_sub(1).map(Self)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const SampleBlock: u32 = 40;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Ext2BlockNumber::new(SampleBlock).get(), SampleBlock);
    }

    #[test]
    fn next_advances_and_detects_the_last_block() {
        assert_eq!(
            Ext2BlockNumber::new(SampleBlock).next(),
            Some(Ext2BlockNumber::new(SampleBlock + 1))
        );
        assert_eq!(Ext2BlockNumber::new(u32::MAX).next(), None);
    }

    #[test]
    fn previous_steps_back_and_detects_block_zero() {
        assert_eq!(
            Ext2BlockNumber::new(SampleBlock).previous(),
            Some(Ext2BlockNumber::new(SampleBlock - 1))
        );
        assert_eq!(Ext2BlockNumber::new(0).previous(), None);
    }
}
