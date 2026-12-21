//! Whether AHCI completion interrupts can still be trusted. Interrupt mode stays enabled only
//! while sleeping waiters observe their interrupt: a command that completed while its waiter slept
//! a whole safety tick without any interrupt counts as a miss, and `MissLimit` consecutive misses
//! revert to polling for good. A still-busy timeout (a long flush) is not a miss.
//! Concept: docs/os-concepts/ahci-command-lists.md.
#![forbid(unsafe_code)]

/// Consecutive misses after which interrupt mode is abandoned.
pub const MissLimit: u32 = 8;

/// The state the C++ keeps per controller; layout matches `AhciIrqHealth` (u32, bool).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciInterruptHealth {
    pub consecutive_misses: u32,
    pub disabled: bool,
}

/// Records one wait and returns the new state and whether interrupt mode remains usable.
pub fn record(
    health: AhciInterruptHealth,
    interrupted: bool,
    timed_out: bool,
    completed: bool,
) -> (AhciInterruptHealth, bool) {
    let mut next = health;
    if next.disabled {
        return (next, false);
    }
    if interrupted {
        next.consecutive_misses = 0;
    } else if timed_out && completed {
        // The C++ counter is a u32 that wraps; it cannot get near the wrap in practice because the
        // limit disables the mode at 8, but a state handed in from outside must not panic.
        next.consecutive_misses = next.consecutive_misses.wrapping_add(1);
        if next.consecutive_misses >= MissLimit {
            next.disabled = true;
        }
    }
    (next, !next.disabled)
}

#[cfg(test)]
mod tests {
    use super::*;

    const Healthy: AhciInterruptHealth = AhciInterruptHealth {
        consecutive_misses: 0,
        disabled: false,
    };

    #[test]
    fn an_interrupt_clears_the_misses() {
        let missed = AhciInterruptHealth {
            consecutive_misses: 5,
            disabled: false,
        };
        assert_eq!(record(missed, true, false, true), (Healthy, true));
    }

    #[test]
    fn misses_accumulate_until_the_limit_disables_interrupts() {
        let mut health = Healthy;
        for expected in 1..MissLimit {
            let (next, usable) = record(health, false, true, true);
            assert_eq!((next.consecutive_misses, usable), (expected, true));
            health = next;
        }
        let (last, usable) = record(health, false, true, true);
        assert_eq!((last.disabled, usable), (true, false));
    }

    #[test]
    fn a_busy_timeout_or_an_early_wake_is_not_a_miss() {
        assert_eq!(record(Healthy, false, true, false), (Healthy, true));
        assert_eq!(record(Healthy, false, false, true), (Healthy, true));
    }

    #[test]
    fn a_disabled_state_stays_disabled_and_unchanged() {
        let off = AhciInterruptHealth {
            consecutive_misses: 8,
            disabled: true,
        };
        assert_eq!(record(off, true, false, false), (off, false));
    }

    #[test]
    fn the_counter_wraps_like_the_cpp_one() {
        let edge = AhciInterruptHealth {
            consecutive_misses: u32::MAX,
            disabled: false,
        };
        assert_eq!(record(edge, false, true, true), (Healthy, true));
    }
}
