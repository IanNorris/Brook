//! A number of block groups in an ext2 volume. A count, not a group number: a volume with N groups numbers them 0 to N-1.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md and docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Ext2GroupCount(u32);

impl Ext2GroupCount {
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
        assert_eq!(Ext2GroupCount::new(SampleCount).get(), SampleCount);
    }

    #[test]
    fn zero_is_the_empty_count() {
        assert_eq!(Ext2GroupCount::new(0).get(), 0);
    }
}
