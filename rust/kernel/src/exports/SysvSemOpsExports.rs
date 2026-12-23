//! Scalar, value-only FFI. All array access remains with the C++ caller.
#![deny(unsafe_code)]

use crate::processes::interprocess_communication::SysvSemOps::{
    OperationResult, SysvSemError, preview_operation, validate_value, wake_tick,
};
use brook_shared::units::Nanoseconds::Nanoseconds;

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SysvSemPreviewState {
    Ready,
    Wait,
    Error,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SysvSemOperationOutcome {
    pub error: SysvSemError,
    pub value: u16,
    pub adjustment: i32,
    pub wait_zero: bool,
    pub state: SysvSemPreviewState,
}

// SAFETY: only the attribute is unsafe, publishing a unique unmangled symbol. Plain values only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_sysv_sem_wake_tick(
    deadline: Nanoseconds,
    now: Nanoseconds,
    tick: u64,
) -> u64 {
    wake_tick(deadline, now, tick)
}

// SAFETY: only the attribute is unsafe, publishing a unique unmangled symbol. Plain values only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_sysv_sem_validate_value(value: u16) -> SysvSemError {
    validate_value(value)
}

// SAFETY: only the attribute is unsafe, publishing a unique unmangled symbol. Plain values only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_sysv_sem_preview_operation(
    current: u16,
    adjustment: i32,
    delta: i16,
    flags: u16,
) -> SysvSemOperationOutcome {
    let mut outcome = SysvSemOperationOutcome {
        state: SysvSemPreviewState::Ready,
        error: SysvSemError::Success,
        value: current,
        adjustment,
        wait_zero: false,
    };
    match preview_operation(current, adjustment, delta, flags) {
        OperationResult::Ready { value, adjustment } => {
            outcome.value = value;
            outcome.adjustment = adjustment;
        }
        OperationResult::Wait { zero } => {
            outcome.state = SysvSemPreviewState::Wait;
            outcome.wait_zero = zero;
        }
        OperationResult::Error(error) => {
            outcome.state = SysvSemPreviewState::Error;
            outcome.error = error;
        }
    }
    outcome
}
