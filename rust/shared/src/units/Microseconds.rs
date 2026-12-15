//! A duration or timestamp in microseconds.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::Milliseconds::Milliseconds;
use super::Nanoseconds::{Nanoseconds, NanosecondsPerMicrosecond};
/// Microseconds in one millisecond.
pub const MicrosecondsPerMillisecond: u64 = 1000;

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Microseconds(u64);

impl Microseconds {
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
    pub fn to_nanoseconds(self) -> Option<Nanoseconds> {
        self.0
            .checked_mul(NanosecondsPerMicrosecond)
            .map(Nanoseconds::new)
    }

    /// Complete milliseconds; the remainder is dropped.
    pub const fn whole_milliseconds(self) -> Milliseconds {
        Milliseconds::new(self.0 / MicrosecondsPerMillisecond)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Microseconds::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = Microseconds::new(LowValue);
        assert_eq!(
            low.checked_add(Microseconds::new(HighValue)),
            Some(Microseconds::new(LowValue + HighValue))
        );
        assert_eq!(
            Microseconds::new(u64::MAX).checked_add(Microseconds::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = Microseconds::new(HighValue);
        assert_eq!(
            high.checked_sub(Microseconds::new(LowValue)),
            Some(Microseconds::new(HighValue - LowValue))
        );
        assert_eq!(Microseconds::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn to_nanoseconds_scales_and_detects_overflow() {
        assert_eq!(
            Microseconds::new(HighValue).to_nanoseconds(),
            Some(Nanoseconds::new(HighValue * NanosecondsPerMicrosecond))
        );
        assert_eq!(Microseconds::new(u64::MAX).to_nanoseconds(), None);
    }

    #[test]
    fn whole_milliseconds_drops_the_remainder() {
        assert_eq!(
            Microseconds::new(MicrosecondsPerMillisecond - 1).whole_milliseconds(),
            Milliseconds::new(0)
        );
        assert_eq!(
            Microseconds::new(MicrosecondsPerMillisecond * 2 + 1).whole_milliseconds(),
            Milliseconds::new(2)
        );
    }
}
