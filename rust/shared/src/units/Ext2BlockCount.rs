//! A number of blocks: the size of an ext2 volume, or of a metadata structure such as a descriptor table. A count, not a block number: a volume of N blocks has block numbers 0 to N-1, so N itself is the first block past the end.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md and docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Ext2BlockCount(u32);

impl Ext2BlockCount {
    pub const fn new(value: u32) -> Self {
        Self(value)
    }

    pub const fn get(self) -> u32 {
        self.0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const SampleCount: u32 = 4096;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Ext2BlockCount::new(SampleCount).get(), SampleCount);
    }

    #[test]
    fn zero_is_the_empty_count() {
        assert_eq!(Ext2BlockCount::new(0).get(), 0);
    }
}
