//! Exports of Diagnostics/LoginRecords (the last-log record format), for the C++ facade
//! src/kernel/src/rust_facade/LastLogFormat.h. The encode export is the first output-only
//! buffer (#104): the file is lent as `ForeignBytesMut` and converted with
//! `ForeignBoundary::output_bytes`, so the C++ caller may lend uninitialized memory, and it is
//! written only after every check has passed.
#![deny(unsafe_code)]

use crate::diagnostics::login_records::LastLogFormat::{
    LastLogBootIdBytes, LastLogFileOutput, NewestSlot, decode_last_log, newest_slot, next_sequence,
    plan_last_log_encode, slot_for,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

/// Whether an encode wrote the file. When it did not, not one byte of the file was written.
#[repr(C)]
pub struct LastLogEncodeOutcome {
    pub succeeded: bool,
}

/// A decoded slot; the fields are meaningful only when `succeeded`.
#[repr(C)]
pub struct LastLogDecoded {
    pub sequence: u64,
    pub payload_bytes: u32,
    pub payload_crc: u32,
    /// Printable ASCII, zero padded; not NUL-terminated when all 32 bytes are used.
    pub boot_id: [u8; LastLogBootIdBytes],
    pub succeeded: bool,
}

/// `LastLogNewest`'s result when no slot is the newest (none valid, or both equal).
const NoNewestSlot: i32 = -1;

/// Encodes one slot file into `file`: the header for `sequence` and `boot_id`, then `payload`,
/// zeros to the end. Refuses, writing nothing, when the file is not exactly one slot long, the
/// boot id or payload is longer than the format holds, a buffer is refused by the boundary, or
/// an input overlaps the file.
///
/// # Safety
/// `file` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `file.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns. `boot_id` and `payload` satisfy the `ForeignBytes` contract:
/// if non-null, readable for their length of initialized bytes in one allocation, and not
/// written until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's file at the fixed slot size, the boot id up to its
// NUL or 32 bytes (the truncating text helper named second), and the payload clamped as the C++
// clamped it.
// FACADE: src/kernel/src/rust_facade/LastLogFormat.h#LastLogEncode
// FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedTextTruncated
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_last_log_format_encode(
    mut file: ForeignBytesMut,
    sequence: u64,
    boot_id: ForeignBytes,
    payload: ForeignBytes,
) -> LastLogEncodeOutcome {
    let refused = LastLogEncodeOutcome { succeeded: false };
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&boot_id, &file).is_err()
        || ForeignBoundary::disjoint(&payload, &file).is_err()
    {
        return refused;
    }
    // SAFETY: the conversions are sound here because:
    // - `file` is valid for writes of its length in one allocation and exclusively ours for the
    //   call, and `boot_id` and `payload` are readable initialized bytes nobody writes: this
    //   function's # Safety contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the file need not be initialized;
    // - the inputs do not overlap the file: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - every slice borrows a by-value parameter, so none outlives this call.
    // FACADE: src/kernel/src/rust_facade/LastLogFormat.h#LastLogEncode
    // FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedTextTruncated
    let (Ok(output), Ok(boot_id), Ok(payload)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut file),
            ForeignBoundary::readable_bytes(&boot_id),
            ForeignBoundary::readable_bytes(&payload),
        )
    }) else {
        return refused;
    };
    let Ok(plan) = plan_last_log_encode(sequence, boot_id, payload) else {
        return refused;
    };
    let Ok(output) = LastLogFileOutput::new(output) else {
        return refused;
    };
    plan.write(output);
    LastLogEncodeOutcome { succeeded: true }
}

/// Decodes the slot file in `file` (the bytes the caller read; it may be longer than the
/// payload). A buffer the boundary refuses decodes as invalid, as a null file did in C++.
///
/// # Safety
/// `file` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `file.length` initialized bytes, and nothing
/// writes them until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's file buffer with the caller's length.
// FACADE: src/kernel/src/rust_facade/LastLogFormat.h#LastLogDecode
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_last_log_format_decode(
    file: ForeignBytes,
) -> LastLogDecoded {
    let invalid = LastLogDecoded {
        sequence: 0,
        payload_bytes: 0,
        payload_crc: 0,
        boot_id: [0; LastLogBootIdBytes],
        succeeded: false,
    };
    // SAFETY: readable_bytes is sound here because:
    // - validity for file.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - null with a length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `file`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/LastLogFormat.h#LastLogDecode
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&file) }) else {
        return invalid;
    };
    let Ok(record) = decode_last_log(bytes) else {
        return invalid;
    };
    LastLogDecoded {
        sequence: record.sequence,
        payload_bytes: record.payload_bytes,
        payload_crc: record.payload_crc,
        boot_id: record.boot_id,
        succeeded: true,
    }
}

/// A slot's sequence when its record is valid. `valid` comes from C++ as a byte, never a bool.
fn valid_sequence(valid: u8, sequence: u64) -> Option<u64> {
    (valid != 0).then_some(sequence)
}

/// Index of the slot holding the newest valid record (0 or 1), or -1 for none or a tie.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain integers, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_last_log_format_newest(
    first_valid: u8,
    first_sequence: u64,
    second_valid: u8,
    second_sequence: u64,
) -> i32 {
    match newest_slot(
        valid_sequence(first_valid, first_sequence),
        valid_sequence(second_valid, second_sequence),
    ) {
        NewestSlot::First => 0,
        NewestSlot::Second => 1,
        NewestSlot::NoValidSlot | NewestSlot::Ambiguous => NoNewestSlot,
    }
}

/// The sequence after every valid record in the two slots (1 on blank media).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain integers, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_last_log_format_next_sequence(
    first_valid: u8,
    first_sequence: u64,
    second_valid: u8,
    second_sequence: u64,
) -> u64 {
    next_sequence(
        valid_sequence(first_valid, first_sequence),
        valid_sequence(second_valid, second_sequence),
    )
}

/// The slot (0 or 1) that `sequence` is written to.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes and returns plain integers, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_last_log_format_slot_for(sequence: u64) -> u32 {
    slot_for(sequence)
}

#[cfg(test)]
mod tests {
    use super::{
        brook_rust_diagnostics_last_log_format_newest,
        brook_rust_diagnostics_last_log_format_next_sequence,
        brook_rust_diagnostics_last_log_format_slot_for, valid_sequence,
    };

    #[test]
    fn valid_sequence_reads_any_nonzero_byte_as_valid() {
        assert_eq!(valid_sequence(0, 5), None);
        assert_eq!(valid_sequence(1, 5), Some(5));
        assert_eq!(valid_sequence(0xff, 5), Some(5));
    }

    #[test]
    fn value_exports_match_the_cpp_host_test() {
        assert_eq!(brook_rust_diagnostics_last_log_format_newest(1, 4, 1, 5), 1);
        assert_eq!(
            brook_rust_diagnostics_last_log_format_newest(1, 5, 1, 5),
            -1
        );
        assert_eq!(
            brook_rust_diagnostics_last_log_format_newest(0, 5, 0, 9),
            -1
        );
        assert_eq!(brook_rust_diagnostics_last_log_format_newest(1, 9, 0, 5), 0);
        assert_eq!(
            brook_rust_diagnostics_last_log_format_next_sequence(1, 4, 1, 5),
            6
        );
        assert_eq!(brook_rust_diagnostics_last_log_format_slot_for(7), 1);
    }
}
