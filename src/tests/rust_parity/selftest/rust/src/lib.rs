//! Rust twin of `src/tests/rust_parity/selftest/ParitySelfTest.h`, plus a
//! deliberately wrong twin. The parity harness uses them to prove that a
//! matching pair passes and that a difference is caught and reported.
//! Test-only: never linked into the kernel.

/// Largest shift the product (64 bits wide) allows.
const MAXIMUM_SHIFT: u32 = 63;

/// The outcome of one call, by value so no pointer crosses the boundary.
/// Mirrors `ScaleOutcome` in `../main.cpp`.
#[repr(C)]
pub struct ScaleOutcome {
    /// `previous` unchanged when the call fails, as the C++ twin leaves its output alone.
    pub result: u64,
    /// 1 on success, 0 on failure.
    pub succeeded: u8,
}

/// `(value * multiplier) >> shift` in 64 bits; fails for shifts over 63.
fn scale_and_shift(
    value: u32,
    multiplier: u32,
    shift: u32,
    previous: u64,
    maximum_shift: u32,
) -> ScaleOutcome {
    if shift > maximum_shift {
        return ScaleOutcome {
            result: previous,
            succeeded: 0,
        };
    }
    let product = u64::from(value) * u64::from(multiplier);
    ScaleOutcome {
        result: product >> shift,
        succeeded: 1,
    }
}

/// The correct twin.
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_parity_selftest_scale_and_shift(
    value: u32,
    multiplier: u32,
    shift: u32,
    previous: u64,
) -> ScaleOutcome {
    scale_and_shift(value, multiplier, shift, previous, MAXIMUM_SHIFT)
}

/// The wrong twin: an off-by-one that rejects shift 63. Only the harness's
/// failure controls call it.
#[unsafe(no_mangle)]
pub extern "C" fn brook_rust_parity_selftest_scale_and_shift_wrong(
    value: u32,
    multiplier: u32,
    shift: u32,
    previous: u64,
) -> ScaleOutcome {
    scale_and_shift(value, multiplier, shift, previous, MAXIMUM_SHIFT - 1)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn correct_twin_accepts_the_largest_shift() {
        let outcome = brook_rust_parity_selftest_scale_and_shift(u32::MAX, u32::MAX, 63, 7);
        assert_eq!((outcome.succeeded, outcome.result), (1, 1));
    }

    #[test]
    fn failure_keeps_the_previous_result() {
        let outcome = brook_rust_parity_selftest_scale_and_shift(1, 1, 64, 7);
        assert_eq!((outcome.succeeded, outcome.result), (0, 7));
    }

    #[test]
    fn wrong_twin_differs_only_at_shift_63() {
        let wrong = brook_rust_parity_selftest_scale_and_shift_wrong(u32::MAX, u32::MAX, 63, 7);
        assert_eq!((wrong.succeeded, wrong.result), (0, 7));
        let agrees = brook_rust_parity_selftest_scale_and_shift_wrong(3, 5, 1, 7);
        assert_eq!((agrees.succeeded, agrees.result), (1, 7));
    }
}
