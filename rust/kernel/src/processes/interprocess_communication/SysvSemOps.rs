//! Scalar System V semaphore arithmetic. The C++ service owns the arrays, transaction traversal,
//! wait registration and commit. Concept: docs/os-concepts/ipc-arithmetic.md.
#![forbid(unsafe_code)]

use brook_shared::units::Nanoseconds::{Nanoseconds, NanosecondsPerMillisecond};

const MaximumValue: u16 = 32767;
const MaximumAdjustment: i64 = 32767;
const Nowait: u16 = 0o4000;
const Undo: u16 = 0o10000;

/// Positive Linux errno values used by this IPC preview.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SysvSemError {
    Success = 0,
    TryAgain = 11,
    InvalidArgument = 22,
    FileTooLarge = 27,
    Range = 34,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OperationResult {
    Ready { value: u16, adjustment: i32 },
    Wait { zero: bool },
    Error(SysvSemError),
}

/// A coarse scheduler wake hint. The caller rechecks the absolute nanosecond deadline.
pub fn wake_tick(deadline: Nanoseconds, now: Nanoseconds, tick: u64) -> u64 {
    if deadline.get() == u64::MAX {
        return deadline.get();
    }
    let remaining = deadline.get().saturating_sub(now.get());
    let milliseconds = remaining.div_ceil(NanosecondsPerMillisecond);
    tick.saturating_add(milliseconds).min(u64::MAX - 1)
}

/// Initial value admission is performed before copying each element into caller scratch.
pub fn validate_value(value: u16) -> SysvSemError {
    if value > MaximumValue {
        SysvSemError::InvalidArgument
    } else {
        SysvSemError::Success
    }
}

/// Evaluate one operation on the current scratch values. A refusal changes neither scalar.
/// The caller applies a Ready result and keeps the completed prefix of operations on failure.
pub fn preview_operation(current: u16, adjustment: i32, delta: i16, flags: u16) -> OperationResult {
    if validate_value(current) != SysvSemError::Success {
        return OperationResult::Error(SysvSemError::InvalidArgument);
    }
    let current = i32::from(current);
    let delta = i32::from(delta);
    let blocked = if delta == 0 {
        current != 0
    } else {
        delta < 0 && current < -delta
    };
    if blocked {
        return if flags & Nowait != 0 {
            OperationResult::Error(SysvSemError::TryAgain)
        } else {
            OperationResult::Wait { zero: delta == 0 }
        };
    }
    let next = current + delta;
    if next > i32::from(MaximumValue) {
        return OperationResult::Error(SysvSemError::Range);
    }
    let adjustment = if flags & Undo != 0 {
        let candidate = i64::from(adjustment) - i64::from(delta);
        if !(-MaximumAdjustment..=MaximumAdjustment).contains(&candidate) {
            return OperationResult::Error(SysvSemError::Range);
        }
        candidate as i32
    } else {
        adjustment
    };
    OperationResult::Ready {
        value: next as u16,
        adjustment,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wake_hint_ceil_and_saturate_below_infinite() {
        let at = Nanoseconds::new;
        assert_eq!(wake_tick(at(u64::MAX), at(0), 0), u64::MAX);
        assert_eq!(wake_tick(at(0), at(1), 50), 50);
        assert_eq!(wake_tick(at(1_000_000), at(0), 10), 11);
        assert_eq!(wake_tick(at(1_000_001), at(0), 10), 12);
        assert_eq!(wake_tick(at(0), at(0), u64::MAX), u64::MAX - 1);
        assert_eq!(wake_tick(at(5_000_000), at(0), u64::MAX - 3), u64::MAX - 1);
    }

    #[test]
    fn wait_nowait_and_value_admission() {
        assert_eq!(validate_value(32767), SysvSemError::Success);
        assert_eq!(validate_value(32768), SysvSemError::InvalidArgument);
        assert_eq!(
            preview_operation(32768, 0, 0, 0),
            OperationResult::Error(SysvSemError::InvalidArgument)
        );
        assert_eq!(
            preview_operation(1, 0, 0, 0),
            OperationResult::Wait { zero: true }
        );
        assert_eq!(
            preview_operation(32767, 0, i16::MIN, 0),
            OperationResult::Wait { zero: false }
        );
        assert_eq!(
            preview_operation(0, i32::MAX, -1, Undo | Nowait),
            OperationResult::Error(SysvSemError::TryAgain)
        );
        assert_eq!(
            preview_operation(0, 0, 0, 0),
            OperationResult::Ready {
                value: 0,
                adjustment: 0
            }
        );
    }

    #[test]
    fn value_and_undo_updates_follow_linux_bounds() {
        assert_eq!(
            preview_operation(32767, 0, 1, Undo),
            OperationResult::Error(SysvSemError::Range)
        );
        assert_eq!(
            preview_operation(1, 32767, -1, Undo),
            OperationResult::Error(SysvSemError::Range)
        );
        assert_eq!(
            preview_operation(1, -32767, 1, Undo),
            OperationResult::Error(SysvSemError::Range)
        );
        assert_eq!(
            preview_operation(1, i32::MIN, 1, Undo),
            OperationResult::Error(SysvSemError::Range)
        );
        assert_eq!(
            preview_operation(1, 32766, -1, Undo),
            OperationResult::Ready {
                value: 0,
                adjustment: 32767
            }
        );
        assert_eq!(
            preview_operation(1, -32766, 1, Undo),
            OperationResult::Ready {
                value: 2,
                adjustment: -32767
            }
        );
        assert_eq!(
            preview_operation(1, i32::MAX, 1, 1),
            OperationResult::Ready {
                value: 2,
                adjustment: i32::MAX
            }
        );
    }
}
