//! Exports of the panic journal's record format, for the C++ facade
//! src/kernel/src/rust_facade/PanicJournalFormat.h (task #119). The two writers take the caller's
//! buffer as `ForeignBytesMut`, converted with `ForeignBoundary::output_bytes` (it may be
//! uninitialized), and write it only after its width is checked; a refused call leaves it untouched.
//! The readers' buffers are lent as `ForeignBytes`, read only. A buffer the boundary refuses (null with
//! a length, an impossible length) or of the wrong width is answered with zero, or `succeeded: false`.
#![deny(unsafe_code)]

use crate::diagnostics::panic_journal::PanicJournalFormat::{
    FieldOutput, SlotSummary, Word32Bytes, Word64Bytes, get_32, get_64, journal_writable,
    plan_put_32, plan_put_64,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

/// One slot as C++ reports it. The flags are `u8` (zero or one), because a C++ `bool` read by Rust
/// from memory of another language must not be assumed to hold only 0 or 1.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PanicSlotIn {
    pub sequence: u64,
    pub valid: u8,
    pub blank: u8,
    pub recognized: u8,
}

impl PanicSlotIn {
    fn summary(self) -> SlotSummary {
        SlotSummary {
            valid: self.valid != 0,
            blank: self.blank != 0,
            recognized: self.recognized != 0,
            sequence: self.sequence,
        }
    }
}

/// Whether a field writer wrote its buffer. When it did not, not one byte was written.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PanicWriteOutcome {
    pub succeeded: bool,
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_panic_journal_writable(
    first: PanicSlotIn,
    second: PanicSlotIn,
) -> bool {
    journal_writable(&first.summary(), &second.summary())
}

/// The little-endian 32-bit value in the four lent bytes; zero for any other length (the facade lends exactly the width).
///
/// # Safety
/// `bytes` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `bytes.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's field with the width the C++ read.
// FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalGet32
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_panic_journal_get_u32(bytes: ForeignBytes) -> u32 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for bytes.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `bytes`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalGet32
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return 0;
    };
    get_32(lent).unwrap_or(0)
}

/// The little-endian 64-bit value in the eight lent bytes; zero for any other length (the facade lends exactly the width).
///
/// # Safety
/// `bytes` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `bytes.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's field with the width the C++ read.
// FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalGet64
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_panic_journal_get_u64(bytes: ForeignBytes) -> u64 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for bytes.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `bytes`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalGet64
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return 0;
    };
    get_64(lent).unwrap_or(0)
}

/// Writes `value` little-endian over exactly four bytes; any other length is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own field with the width the C++ wrote.
// FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalPut32
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_panic_journal_put_u32(
    mut output: ForeignBytesMut,
    value: u32,
) -> PanicWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalPut32
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return PanicWriteOutcome { succeeded: false };
    };
    let Ok(field) = FieldOutput::<Word32Bytes>::new(bytes) else {
        return PanicWriteOutcome { succeeded: false };
    };
    plan_put_32(value).write(field);
    PanicWriteOutcome { succeeded: true }
}

/// Writes `value` little-endian over exactly eight bytes; any other length is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own field with the width the C++ wrote.
// FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalPut64
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_panic_journal_put_u64(
    mut output: ForeignBytesMut,
    value: u64,
) -> PanicWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/PanicJournalFormat.h#PanicJournalPut64
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return PanicWriteOutcome { succeeded: false };
    };
    let Ok(field) = FieldOutput::<Word64Bytes>::new(bytes) else {
        return PanicWriteOutcome { succeeded: false };
    };
    plan_put_64(value).write(field);
    PanicWriteOutcome { succeeded: true }
}
