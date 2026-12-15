//! A duration or timestamp in milliseconds.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::Microseconds::{Microseconds, MicrosecondsPerMillisecond};
use super::Nanoseconds::{Nanoseconds, NanosecondsPerMillisecond};

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Milliseconds(u64);

impl Milliseconds {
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

    /// Finer-grained duration. None when it does not fit in 64 bits.
    pub fn to_microseconds(self) -> Option<Microseconds> {
        self.0
            .checked_mul(MicrosecondsPerMillisecond)
            .map(Microseconds::new)
    }

    /// Finer-grained duration. None when it does not fit in 64 bits.
    pub fn to_nanoseconds(self) -> Option<Nanoseconds> {
        self.0
            .checked_mul(NanosecondsPerMillisecond)
            .map(Nanoseconds::new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Milliseconds::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = Milliseconds::new(LowValue);
        assert_eq!(
            low.checked_add(Milliseconds::new(HighValue)),
            Some(Milliseconds::new(LowValue + HighValue))
        );
        assert_eq!(
            Milliseconds::new(u64::MAX).checked_add(Milliseconds::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = Milliseconds::new(HighValue);
        assert_eq!(
            high.checked_sub(Milliseconds::new(LowValue)),
            Some(Milliseconds::new(HighValue - LowValue))
        );
        assert_eq!(Milliseconds::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn to_microseconds_scales_and_detects_overflow() {
        assert_eq!(
            Milliseconds::new(HighValue).to_microseconds(),
            Some(Microseconds::new(HighValue * MicrosecondsPerMillisecond))
        );
        assert_eq!(Milliseconds::new(u64::MAX).to_microseconds(), None);
    }

    #[test]
    fn to_nanoseconds_scales_and_detects_overflow() {
        assert_eq!(
            Milliseconds::new(HighValue).to_nanoseconds(),
            Some(Nanoseconds::new(HighValue * NanosecondsPerMillisecond))
        );
        assert_eq!(Milliseconds::new(u64::MAX).to_nanoseconds(), None);
    }
}
