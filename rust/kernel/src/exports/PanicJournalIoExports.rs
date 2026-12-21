//! Panic journal steps. All buffers stay with the caller between requests.
#![deny(unsafe_code)]

use crate::diagnostics::panic_journal::PanicJournalIo::{
    MaximumBytes, PanicJournalCursor, PanicJournalStep, SectorBytes, advance, begin_inspect,
    begin_read, begin_write, invalid,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

// SAFETY: unique brook_rust_ export name. Only an integer and a by-value result cross the ABI.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_panic_journal_begin_inspect(
    slot: u32,
) -> PanicJournalStep {
    begin_inspect(slot)
}

// SAFETY: unique brook_rust_ export name. Rank, capacity and the result are plain values.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_panic_journal_begin_read(
    rank: u32,
    capacity: u32,
) -> PanicJournalStep {
    begin_read(rank, capacity)
}

// SAFETY: unique brook_rust_ export name. Length and the result are plain values.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_panic_journal_begin_write(bytes: u32) -> PanicJournalStep {
    begin_write(bytes)
}

/// # Safety
/// Each non-null range lies in one live allocation for its stated length. Sector is initialized,
/// exclusive and writable. Payload is initialized and immutable. Output is exclusively writable
/// and may be uninitialized. Overlapping ranges are refused before any borrow. No DMA or other
/// access to mutable storage may occur during this call. Across steps, callers must preserve
/// the returned cursor, the original payload/output ranges and bytes already copied to
/// output, and supply the result of each requested I/O exactly once. Only a completed
/// successful read with the full initialized prefix permits reading the output. The
/// cursor check word is an accidental corruption check, not authentication.
// SAFETY: unique brook_rust_ name. The facade owns its scratch sector and borrows at most one
// caller buffer under the above contract. There are no device calls or escaping borrows.
// FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#DriveJournal
// FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalInspect
// FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalReadRanked
// FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalWrite
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_panic_journal_advance(
    cursor: PanicJournalCursor,
    mut sector: ForeignBytesMut,
    payload: ForeignBytes,
    mut output: ForeignBytesMut,
) -> PanicJournalStep {
    // Check the format bounds before forming slices, including in kernel-dev builds.
    if sector.length() != SectorBytes as usize
        || payload.length() > MaximumBytes as usize
        || output.length() > MaximumBytes as usize
        || ForeignBoundary::disjoint(&payload, &sector).is_err()
        || ForeignBoundary::disjoint(&payload, &output).is_err()
        || ForeignBoundary::disjoint_mut(&sector, &output).is_err()
    {
        return invalid();
    }
    // SAFETY: the facade lends its own initialized sector separately from the caller's
    // immutable payload or exclusive output. The # Safety contract gives allocation validity
    // and exclusivity for this call only. All three overlap checks above precede conversion.
    // ForeignBoundary checks null, lengths and wrap, returns MaybeUninit for the output and
    // ties borrows to the local descriptors.
    // FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#DriveJournal
    // FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalInspect
    // FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalReadRanked
    // FACADE: src/kernel/src/rust_facade/PanicJournalIo.h#PanicJournalWrite
    let (sector, payload, output) = unsafe {
        (
            ForeignBoundary::writable_bytes(&mut sector),
            ForeignBoundary::readable_bytes(&payload),
            ForeignBoundary::output_bytes(&mut output),
        )
    };
    let (Ok(sector), Ok(payload), Ok(output)) = (sector, payload, output) else {
        return invalid();
    };
    advance(cursor, sector, payload, output)
}
