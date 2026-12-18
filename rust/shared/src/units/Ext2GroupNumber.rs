//! The number of a block group inside an ext2 volume. Group numbers index the descriptor table
//! and decide which groups carry superblock backups; they never mix with block numbers. 32 bits,
//! like the block count they divide.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md and docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Ext2GroupNumber(u32);

impl Ext2GroupNumber {
    pub const fn new(value: u32) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u32 {
        self.0
    }

    /// The following group. None past the last representable group.
    pub fn next(self) -> Option<Self> {
        self.0.checked_add(1).map(Self)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const SampleGroup: u32 = 9;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Ext2GroupNumber::new(SampleGroup).get(), SampleGroup);
    }

    #[test]
    fn next_advances_and_detects_the_last_group() {
        assert_eq!(
            Ext2GroupNumber::new(SampleGroup).next(),
            Some(Ext2GroupNumber::new(SampleGroup + 1))
        );
        assert_eq!(Ext2GroupNumber::new(u32::MAX).next(), None);
    }
}
