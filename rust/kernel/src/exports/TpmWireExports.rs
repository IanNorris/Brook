//! Exports of the TPM 2.0 wire format, for the C++ facade src/kernel/src/rust_facade/TpmWire.h. The
//! command writers (`PutBe`, `Header`, `MakeGet`, `MakeShutdown`, task #109) take the caller's buffer
//! as `ForeignBytesMut`, converted with `ForeignBoundary::output_bytes` (it may be uninitialized), and
//! write it only after the size is checked; a refused call leaves it untouched. The readers' buffers
//! are lent by C++ as `ForeignBytes`, read only, with
//! the exact length the format needs; results come back by value, and every number the C++ wrote
//! through an out-parameter comes with a flag that says whether the C++ wrote it.
//!
//! A buffer the boundary refuses (null with a length, an impossible length) is answered like a buffer
//! of the wrong size: false, zero, or `InvalidResponse`.
#![deny(unsafe_code)]

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use crate::security::trusted_platform_module::TpmWire::{
    CommandOutput, ParsedResponse, ResponseSizeCheck, SizePrefixBytes, TpmResult, allowed_command,
    allowed_property, fixed_locality_zero, get_be, get_le, parse_response, parse_tpm2_prefix,
    plan_get_capability, plan_header, plan_shutdown, response_size, write_big_endian,
};

/// A response's advertised size and whether it is acceptable. `size` is zero when the buffer was
/// refused; the C++ wrote its size out-parameter on every call.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TpmResponseSizeOutcome {
    pub size: u32,
    pub acceptable: bool,
}

/// What `ParseResponse` delivers. `tpm_rc` is meaningful only when `tpm_rc_written`, `value` only
/// when `value_written`; the C++ left the caller's variables alone otherwise.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TpmParseOutcome {
    pub tpm_rc: u32,
    pub value: u32,
    pub tpm_rc_written: bool,
    pub value_written: bool,
    pub result: TpmResult,
}

/// The start method and control area of an ACPI TPM2 table prefix; `parsed` is false when the
/// prefix was refused (the C++ left its table alone then).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TpmTablePrefixOutcome {
    pub control: u64,
    pub method: u32,
    pub parsed: bool,
}

/// Whether a command writer wrote its buffer. When it did not, not one byte was written.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TpmWriteOutcome {
    pub succeeded: bool,
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_security_tpm_wire_allowed_property(value: u32) -> bool {
    allowed_property(value)
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_security_tpm_wire_fixed_locality_zero(
    method: u32,
    control: u64,
) -> bool {
    fixed_locality_zero(method, control)
}

/// Big-endian value of the lent bytes (the last four count, as in C++ `uint32_t`).
///
/// # Safety
/// `bytes` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `bytes.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's buffer with the caller's byte count.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#GetBe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_get_be(bytes: ForeignBytes) -> u32 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for bytes.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `bytes`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#GetBe
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return 0;
    };
    get_be(lent)
}

/// Little-endian value of the lent bytes (at most eight can count).
///
/// # Safety
/// `bytes` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `bytes.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's buffer with the caller's byte count.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#GetLe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_get_le(bytes: ForeignBytes) -> u64 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for bytes.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `bytes`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#GetLe
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&bytes) }) else {
        return 0;
    };
    get_le(lent)
}

/// Whether the lent bytes are exactly one of the two commands Brook may send (its length is the
/// command's size).
///
/// # Safety
/// `command` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `command.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the command its caller built, with the caller's size.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#AllowedCommand
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_allowed_command(
    command: ForeignBytes,
) -> bool {
    // SAFETY: readable_bytes is sound here because:
    // - validity for command.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   command its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `command`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#AllowedCommand
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&command) }) else {
        return false;
    };
    allowed_command(lent)
}

/// Reads the advertised size from the first six bytes of a response (exactly those six are lent).
///
/// # Safety
/// `prefix` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `prefix.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the first six bytes of the response its caller read.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#ResponseSize
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_response_size(
    prefix: ForeignBytes,
) -> TpmResponseSizeOutcome {
    // SAFETY: readable_bytes is sound here because:
    // - validity for prefix.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   response its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `prefix`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#ResponseSize
    let Ok(lent) = (unsafe { ForeignBoundary::readable_bytes(&prefix) }) else {
        return refused_size();
    };
    // Exactly the prefix: a longer lend would mean the facade read past what the format needs.
    if lent.len() != SizePrefixBytes {
        return refused_size();
    }
    let ResponseSizeCheck { size, acceptable } = response_size(lent);
    TpmResponseSizeOutcome { size, acceptable }
}

fn refused_size() -> TpmResponseSizeOutcome {
    TpmResponseSizeOutcome {
        size: 0,
        acceptable: false,
    }
}

/// Checks a complete response against the command that asked for it.
///
/// # Safety
/// `response` and `command` each satisfy the `ForeignBytes` contract for this call: if the pointer
/// is non-null, it points into one live allocation readable for its `length` initialized bytes, and
/// nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the response and the command its caller holds, with their sizes.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#ParseResponse
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_parse_response(
    response: ForeignBytes,
    command: ForeignBytes,
) -> TpmParseOutcome {
    // SAFETY: the conversions are sound because:
    // - each buffer is readable for its length initialized bytes in one allocation, and nothing
    //   writes them during the call: this function's # Safety contract, upheld by the facade
    //   below, which lends the buffers its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slices borrow the by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#ParseResponse
    let converted = unsafe {
        (
            ForeignBoundary::readable_bytes(&response),
            ForeignBoundary::readable_bytes(&command),
        )
    };
    let (Ok(response_bytes), Ok(command_bytes)) = converted else {
        return outcome(ParsedResponse {
            result: TpmResult::InvalidResponse,
            tpm_rc: None,
            value: None,
        });
    };
    outcome(parse_response(response_bytes, command_bytes))
}

fn outcome(parsed: ParsedResponse) -> TpmParseOutcome {
    TpmParseOutcome {
        tpm_rc: parsed.tpm_rc.unwrap_or(0),
        value: parsed.value.unwrap_or(0),
        tpm_rc_written: parsed.tpm_rc.is_some(),
        value_written: parsed.value.is_some(),
        result: parsed.result,
    }
}

/// Reads the start method and control area from an ACPI TPM2 table prefix (exactly 52 bytes lent).
///
/// # Safety
/// `prefix` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `prefix.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the table prefix its caller read, with the caller's length.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#ParseTpm2Prefix
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_parse_tpm2_prefix(
    prefix: ForeignBytes,
) -> TpmTablePrefixOutcome {
    // SAFETY: readable_bytes is sound here because:
    // - validity for prefix.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   prefix its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `prefix`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#ParseTpm2Prefix
    let table = unsafe { ForeignBoundary::readable_bytes(&prefix) }
        .ok()
        .and_then(parse_tpm2_prefix);
    TpmTablePrefixOutcome {
        control: table.map_or(0, |parsed| parsed.control),
        method: table.map_or(0, |parsed| parsed.method),
        parsed: table.is_some(),
    }
}

/// Writes the low bytes of `value` big-endian over the whole of `output` (`PutBe`; its length is the C++ `count`). Refuses only a buffer the boundary refuses (null with a length).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffer with the length the C++ wrote.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#PutBe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_put_be(
    mut output: ForeignBytesMut,
    value: u32,
) -> TpmWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#PutBe
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return TpmWriteOutcome { succeeded: false };
    };
    write_big_endian(bytes, value);
    TpmWriteOutcome { succeeded: true }
}

/// Writes the ten-byte command header (`Header`) into exactly `HeaderBytes` of `output`; any other length is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffer with the length the C++ wrote.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#Header
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_header(
    mut output: ForeignBytesMut,
    size: u32,
    code: u32,
) -> TpmWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#Header
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return TpmWriteOutcome { succeeded: false };
    };
    let Ok(output) = CommandOutput::new(bytes) else {
        return TpmWriteOutcome { succeeded: false };
    };
    plan_header(size, code).write(output);
    TpmWriteOutcome { succeeded: true }
}

/// Writes a GetCapability(properties) command for `property` (`MakeGet`) into exactly `GetBytes` of `output`; any other length is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffer with the length the C++ wrote.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#MakeGet
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_make_get(
    mut output: ForeignBytesMut,
    property: u32,
) -> TpmWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#MakeGet
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return TpmWriteOutcome { succeeded: false };
    };
    let Ok(output) = CommandOutput::new(bytes) else {
        return TpmWriteOutcome { succeeded: false };
    };
    plan_get_capability(property).write(output);
    TpmWriteOutcome { succeeded: true }
}

/// Writes a Shutdown command (`MakeShutdown`) into exactly `ShutdownBytes` of `output`; any other length is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffer with the length the C++ wrote.
// FACADE: src/kernel/src/rust_facade/TpmWire.h#MakeShutdown
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_security_tpm_wire_make_shutdown(
    mut output: ForeignBytesMut,
) -> TpmWriteOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/TpmWire.h#MakeShutdown
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return TpmWriteOutcome { succeeded: false };
    };
    let Ok(output) = CommandOutput::new(bytes) else {
        return TpmWriteOutcome { succeeded: false };
    };
    plan_shutdown().write(output);
    TpmWriteOutcome { succeeded: true }
}
