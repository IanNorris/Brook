//! AHCI slot-zero completion waiting, with the spin and scheduling policy of ahci_completion.h.
//! Each step returns before the facade touches the device, sleeps or yields. See
//! docs/os-concepts/ahci-command-lists.md and docs/brook/locking.md.
#![forbid(unsafe_code)]

use brook_shared::units::Nanoseconds::Nanoseconds;

const DeviceAbsent: u64 = u32::MAX as u64;
const SlotZeroBusy: u64 = 1;
// The original pause-count approximation when the initial nanosecond clock is unavailable.
const NanosecondsPerPause: u64 = 16;
const ModeSleep: u64 = 0;
const ModeYield: u64 = 1;
const ModeSpin: u64 = 2;

#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AhciWaitRequest {
    ReadTicks,
    ReadNanoseconds,
    ReadCommandIssue,
    ReadMode,
    Pause,
    Sleep,
    Yield,
    Finished,
}

#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AhciWaitResult {
    Complete,
    Timeout,
    Absent,
}

// A phase specifies how to interpret the answer from the previous request.
#[repr(u32)]
#[derive(Clone, Copy)]
enum AhciWaitPhase {
    StartTicks,
    StartNanoseconds,
    CommandIssue,
    DeadlineTicks,
    SpinNanoseconds,
    Mode,
    Waited,
    Finished,
}

impl TryFrom<u32> for AhciWaitPhase {
    type Error = ();

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        match value {
            phase if phase == Self::StartTicks as u32 => Ok(Self::StartTicks),
            phase if phase == Self::StartNanoseconds as u32 => Ok(Self::StartNanoseconds),
            phase if phase == Self::CommandIssue as u32 => Ok(Self::CommandIssue),
            phase if phase == Self::DeadlineTicks as u32 => Ok(Self::DeadlineTicks),
            phase if phase == Self::SpinNanoseconds as u32 => Ok(Self::SpinNanoseconds),
            phase if phase == Self::Mode as u32 => Ok(Self::Mode),
            phase if phase == Self::Waited as u32 => Ok(Self::Waited),
            phase if phase == Self::Finished as u32 => Ok(Self::Finished),
            _ => Err(()),
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciWaitCursor {
    pub start_tick: u64,
    pub start_nanoseconds: Nanoseconds,
    pub timeout_ticks: u64,
    pub spin_nanoseconds: Nanoseconds,
    pub maximum_polls: u64,
    pub polls: u64,
    pub spins: u32,
    pub sleeps: u32,
    pub yields: u32,
    pub phase: u32,
    pub spun_out: u8,
}

// The value-state facade keeps its cursor within the reviewed stack-size bound.
const MaximumAhciWaitCursorBytes: usize = 256;
const _: () = assert!(size_of::<AhciWaitCursor>() <= MaximumAhciWaitCursorBytes);

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AhciWaitStep {
    pub cursor: AhciWaitCursor,
    pub request: AhciWaitRequest,
    pub result: AhciWaitResult,
}

fn request(
    mut cursor: AhciWaitCursor,
    phase: AhciWaitPhase,
    request: AhciWaitRequest,
) -> AhciWaitStep {
    cursor.phase = phase as u32;
    AhciWaitStep {
        cursor,
        request,
        result: AhciWaitResult::Timeout,
    }
}

fn finished(mut cursor: AhciWaitCursor, result: AhciWaitResult) -> AhciWaitStep {
    cursor.phase = AhciWaitPhase::Finished as u32;
    AhciWaitStep {
        cursor,
        request: AhciWaitRequest::Finished,
        result,
    }
}

fn poll(cursor: AhciWaitCursor) -> AhciWaitStep {
    if cursor.polls < cursor.maximum_polls {
        request(
            cursor,
            AhciWaitPhase::CommandIssue,
            AhciWaitRequest::ReadCommandIssue,
        )
    } else {
        finished(cursor, AhciWaitResult::Timeout)
    }
}

/// The two initial clock reads happen even for a zero poll budget.
pub fn begin(
    timeout_ticks: u64,
    spin_nanoseconds: Nanoseconds,
    maximum_polls: u64,
) -> AhciWaitStep {
    let cursor = AhciWaitCursor {
        start_tick: 0,
        start_nanoseconds: Nanoseconds::new(0),
        timeout_ticks,
        spin_nanoseconds,
        maximum_polls,
        polls: 0,
        spins: 0,
        sleeps: 0,
        yields: 0,
        phase: AhciWaitPhase::StartTicks as u32,
        spun_out: 0,
    };
    request(
        cursor,
        AhciWaitPhase::StartTicks,
        AhciWaitRequest::ReadTicks,
    )
}

/// Consumes exactly the answer to the previous request; no external state is retained.
pub fn advance(mut cursor: AhciWaitCursor, answer: u64) -> AhciWaitStep {
    use AhciWaitPhase as Phase;
    use AhciWaitRequest as Request;
    use AhciWaitResult as Outcome;

    if cursor.spun_out > 1 {
        return finished(cursor, Outcome::Timeout);
    }
    let Ok(phase) = Phase::try_from(cursor.phase) else {
        return finished(cursor, Outcome::Timeout);
    };
    match phase {
        Phase::StartTicks => {
            cursor.start_tick = answer;
            request(cursor, Phase::StartNanoseconds, Request::ReadNanoseconds)
        }
        Phase::StartNanoseconds => {
            cursor.start_nanoseconds = Nanoseconds::new(answer);
            poll(cursor)
        }
        Phase::CommandIssue => {
            if answer > DeviceAbsent {
                finished(cursor, Outcome::Timeout)
            } else if answer == DeviceAbsent {
                finished(cursor, Outcome::Absent)
            } else if answer & SlotZeroBusy == 0 {
                finished(cursor, Outcome::Complete)
            } else {
                request(cursor, Phase::DeadlineTicks, Request::ReadTicks)
            }
        }
        Phase::DeadlineTicks => {
            // A backwards tick clock cannot expire the command.
            if answer
                .checked_sub(cursor.start_tick)
                .is_some_and(|elapsed| elapsed >= cursor.timeout_ticks)
            {
                finished(cursor, Outcome::Timeout)
            } else if cursor.spun_out == 0 {
                request(cursor, Phase::SpinNanoseconds, Request::ReadNanoseconds)
            } else {
                request(cursor, Phase::Mode, Request::ReadMode)
            }
        }
        Phase::SpinNanoseconds => {
            let spinning = if cursor.start_nanoseconds.get() == 0 {
                u64::from(cursor.spins) < cursor.spin_nanoseconds.get() / NanosecondsPerPause
            } else {
                // Unlike the tick deadline, a backwards nanosecond clock ends the spin phase.
                Nanoseconds::new(answer)
                    .checked_sub(cursor.start_nanoseconds)
                    .is_some_and(|elapsed| elapsed < cursor.spin_nanoseconds)
            };
            if spinning {
                cursor.spins = cursor.spins.wrapping_add(1);
                request(cursor, Phase::Waited, Request::Pause)
            } else {
                cursor.spun_out = 1;
                request(cursor, Phase::Mode, Request::ReadMode)
            }
        }
        Phase::Mode => match answer {
            ModeSleep => {
                cursor.sleeps = cursor.sleeps.wrapping_add(1);
                request(cursor, Phase::Waited, Request::Sleep)
            }
            ModeYield => {
                cursor.yields = cursor.yields.wrapping_add(1);
                request(cursor, Phase::Waited, Request::Yield)
            }
            ModeSpin => request(cursor, Phase::Waited, Request::Pause),
            _ => finished(cursor, Outcome::Timeout),
        },
        Phase::Waited => {
            // The genuine loop cannot increment at u64::MAX; refuse a forged out-of-range cursor.
            if cursor.polls >= cursor.maximum_polls {
                return finished(cursor, Outcome::Timeout);
            }
            cursor.polls = cursor.polls.wrapping_add(1);
            poll(cursor)
        }
        Phase::Finished => finished(cursor, Outcome::Timeout),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use AhciWaitRequest as Request;
    use AhciWaitResult as Outcome;

    fn first_poll(timeout: u64, spin: u64, maximum: u64, ticks: u64, ns: u64) -> AhciWaitStep {
        let start = begin(timeout, Nanoseconds::new(spin), maximum);
        assert_eq!(start.request, Request::ReadTicks);
        let start = advance(start.cursor, ticks);
        assert_eq!(start.request, Request::ReadNanoseconds);
        advance(start.cursor, ns)
    }

    #[test]
    fn no_poll_budget_still_reads_both_clocks() {
        let step = first_poll(0, 0, 0, u64::MAX, u64::MAX);
        assert_eq!(
            (step.request, step.result),
            (Request::Finished, Outcome::Timeout)
        );
        assert_eq!(advance(step.cursor, 0).request, Request::Finished);
    }

    #[test]
    fn command_issue_precedes_the_deadline() {
        let step = first_poll(0, 0, 1, 100, 100);
        assert_eq!(step.request, Request::ReadCommandIssue);
        assert_eq!(advance(step.cursor, DeviceAbsent).result, Outcome::Absent);
        assert_eq!(advance(step.cursor, 2).result, Outcome::Complete);
        let busy = advance(step.cursor, SlotZeroBusy);
        assert_eq!(busy.request, Request::ReadTicks);
        assert_eq!(advance(busy.cursor, 100).result, Outcome::Timeout);
    }

    #[test]
    fn backwards_clocks_and_mode_changes() {
        let step = first_poll(1, 16, 4, u64::MAX, u64::MAX);
        let busy = advance(step.cursor, SlotZeroBusy);
        let spin = advance(busy.cursor, 0);
        assert_eq!(spin.request, Request::ReadNanoseconds);
        let mode = advance(spin.cursor, 0);
        assert_eq!(mode.request, Request::ReadMode);
        assert_eq!(mode.cursor.spun_out, 1);
        let mut cursor = mode.cursor;
        for (mode, expected) in [
            (ModeSleep, Request::Sleep),
            (ModeYield, Request::Yield),
            (ModeSpin, Request::Pause),
        ] {
            let wait = advance(cursor, mode);
            assert_eq!(wait.request, expected);
            let next = advance(wait.cursor, 0);
            assert_eq!(next.request, Request::ReadCommandIssue);
            let busy = advance(next.cursor, SlotZeroBusy);
            let mode = advance(busy.cursor, 0);
            assert_eq!(mode.request, Request::ReadMode);
            cursor = mode.cursor;
        }
        assert_eq!((cursor.spins, cursor.sleeps, cursor.yields), (0, 1, 1));
        assert_eq!(advance(cursor, 3).request, Request::Finished);
    }

    #[test]
    fn counter_wraps_and_clockless_budget() {
        let first = first_poll(10, u64::MAX, u64::MAX, 100, 0);
        let busy = advance(first.cursor, SlotZeroBusy);
        let spin = advance(busy.cursor, 100);
        let mut cursor = spin.cursor;
        cursor.spins = u32::MAX;
        let pause = advance(cursor, 0);
        assert_eq!((pause.request, pause.cursor.spins), (Request::Pause, 0));
        cursor = pause.cursor;
        cursor.polls = u64::MAX - 1;
        let end = advance(cursor, 0);
        assert_eq!(
            (end.request, end.cursor.polls),
            (Request::Finished, u64::MAX)
        );
        cursor.polls = u64::MAX;
        let refused = advance(cursor, 0);
        assert_eq!(
            (refused.request, refused.result),
            (Request::Finished, Outcome::Timeout)
        );
        let mut cursor = spin.cursor;
        cursor.phase = AhciWaitPhase::Mode as u32;
        cursor.sleeps = u32::MAX;
        cursor.yields = u32::MAX;
        assert_eq!(advance(cursor, ModeSleep).cursor.sleeps, 0);
        assert_eq!(advance(cursor, ModeYield).cursor.yields, 0);
    }

    #[test]
    fn invalid_cursor_and_mode_fail_closed() {
        let mut cursor = begin(10, Nanoseconds::new(10), 1).cursor;
        cursor.phase = u32::MAX;
        let refused = advance(cursor, 0);
        assert_eq!(
            (refused.request, refused.result),
            (Request::Finished, Outcome::Timeout)
        );
        cursor.phase = AhciWaitPhase::Mode as u32;
        let step = advance(cursor, u64::MAX);
        assert_eq!(
            (step.request, step.result),
            (Request::Finished, Outcome::Timeout)
        );
        cursor.spun_out = 2;
        assert_eq!(advance(cursor, ModeSleep).request, Request::Finished);
    }

    #[test]
    fn command_issue_rejects_answers_wider_than_the_register() {
        let poll = first_poll(10, 10, 1, 100, 100);
        assert_eq!(poll.request, Request::ReadCommandIssue);
        for answer in [DeviceAbsent + 2, DeviceAbsent + 1, u64::MAX] {
            let refused = advance(poll.cursor, answer);
            assert_eq!(
                (refused.request, refused.result),
                (Request::Finished, Outcome::Timeout)
            );
        }
    }

    #[test]
    fn waited_cursor_at_or_past_the_budget_fails_without_advancing() {
        let poll = first_poll(10, 0, 1, 100, 0);
        let deadline = advance(poll.cursor, SlotZeroBusy);
        let spin = advance(deadline.cursor, 100);
        let mode = advance(spin.cursor, 0);
        let wait = advance(mode.cursor, ModeSleep);
        assert_eq!(wait.request, Request::Sleep);
        for (polls, maximum_polls) in [(u64::MAX, u64::MAX), (1, 1), (2, 1)] {
            let mut cursor = wait.cursor;
            cursor.polls = polls;
            cursor.maximum_polls = maximum_polls;
            let refused = advance(cursor, 0);
            assert_eq!(
                (refused.request, refused.result),
                (Request::Finished, Outcome::Timeout)
            );
            assert_eq!(refused.cursor.polls, polls);
        }
    }

    #[test]
    fn finished_cursor_remains_terminal_with_poll_budget_remaining() {
        let poll = first_poll(10, 10, 1, 100, 100);
        let complete = advance(poll.cursor, 0);
        assert_eq!(
            (complete.request, complete.result),
            (Request::Finished, Outcome::Complete)
        );
        assert!(complete.cursor.polls < complete.cursor.maximum_polls);
        for answer in [0, SlotZeroBusy, u64::MAX] {
            let repeated = advance(complete.cursor, answer);
            assert_eq!(
                (repeated.request, repeated.result),
                (Request::Finished, Outcome::Timeout)
            );
            assert_eq!(repeated.cursor, complete.cursor);
        }
    }
}
