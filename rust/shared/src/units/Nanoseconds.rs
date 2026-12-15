//! A duration or timestamp in nanoseconds.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]
use super::Microseconds::Microseconds;
use super::Milliseconds::Milliseconds;
/// Nanoseconds in one microsecond.
pub const NanosecondsPerMicrosecond: u64 = 1000;

/// Nanoseconds in one millisecond.
pub const NanosecondsPerMillisecond: u64 = 1_000_000;

/// Nanoseconds in one second.
pub const NanosecondsPerSecond: u64 = 1_000_000_000;

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Nanoseconds(u64);

impl Nanoseconds {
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

    /// Complete microseconds; the remainder is dropped.
    pub const fn whole_microseconds(self) -> Microseconds {
        Microseconds::new(self.0 / NanosecondsPerMicrosecond)
    }

    /// Complete milliseconds; the remainder is dropped.
    pub const fn whole_milliseconds(self) -> Milliseconds {
        Milliseconds::new(self.0 / NanosecondsPerMillisecond)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(Nanoseconds::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = Nanoseconds::new(LowValue);
        assert_eq!(
            low.checked_add(Nanoseconds::new(HighValue)),
            Some(Nanoseconds::new(LowValue + HighValue))
        );
        assert_eq!(
            Nanoseconds::new(u64::MAX).checked_add(Nanoseconds::new(1)),
            None
        );
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = Nanoseconds::new(HighValue);
        assert_eq!(
            high.checked_sub(Nanoseconds::new(LowValue)),
            Some(Nanoseconds::new(HighValue - LowValue))
        );
        assert_eq!(Nanoseconds::new(LowValue).checked_sub(high), None);
    }

    #[test]
    fn whole_microseconds_drops_the_remainder() {
        assert_eq!(
            Nanoseconds::new(NanosecondsPerMicrosecond - 1).whole_microseconds(),
            Microseconds::new(0)
        );
        assert_eq!(
            Nanoseconds::new(NanosecondsPerMicrosecond * 2 + 1).whole_microseconds(),
            Microseconds::new(2)
        );
    }

    #[test]
    fn whole_milliseconds_drops_the_remainder() {
        assert_eq!(
            Nanoseconds::new(NanosecondsPerMillisecond - 1).whole_milliseconds(),
            Milliseconds::new(0)
        );
        assert_eq!(
            Nanoseconds::new(NanosecondsPerMillisecond * 2 + 1).whole_milliseconds(),
            Milliseconds::new(2)
        );
    }
}
