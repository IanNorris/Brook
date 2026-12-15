//! Raw timestamp-counter ticks. Their length in time depends on the measured TSC frequency, so
//! there is deliberately no conversion to `Nanoseconds` here.
//! Concepts: docs/brook/strong-types.md.
#![forbid(unsafe_code)]

#[repr(transparent)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct TscTicks(u64);

impl TscTicks {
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
}

#[cfg(test)]
mod tests {
    use super::*;

    const LowValue: u64 = 3;
    const HighValue: u64 = 7;

    #[test]
    fn new_and_get_round_trip() {
        assert_eq!(TscTicks::new(LowValue).get(), LowValue);
    }

    #[test]
    fn checked_add_adds_and_detects_overflow() {
        let low = TscTicks::new(LowValue);
        assert_eq!(
            low.checked_add(TscTicks::new(HighValue)),
            Some(TscTicks::new(LowValue + HighValue))
        );
        assert_eq!(TscTicks::new(u64::MAX).checked_add(TscTicks::new(1)), None);
    }

    #[test]
    fn checked_sub_subtracts_and_refuses_to_go_negative() {
        let high = TscTicks::new(HighValue);
        assert_eq!(
            high.checked_sub(TscTicks::new(LowValue)),
            Some(TscTicks::new(HighValue - LowValue))
        );
        assert_eq!(TscTicks::new(LowValue).checked_sub(high), None);
    }
}
