//! A signed count of whole seconds since the Unix epoch (1970-01-01 00:00:00 UTC). Signed because
//! file timestamps before 1970 are valid, as in the Linux `timespec`.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SecondsSinceEpoch(i64);

impl SecondsSinceEpoch {
    pub const fn new(value: i64) -> Self {
        Self(value)
    }

    pub const fn get(self) -> i64 {
        self.0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const BeforeEpoch: i64 = -1;

    #[test]
    fn new_and_get_round_trip_negative_values() {
        assert_eq!(SecondsSinceEpoch::new(BeforeEpoch).get(), BeforeEpoch);
        assert!(SecondsSinceEpoch::new(BeforeEpoch) < SecondsSinceEpoch::new(0));
    }
}
