//! Exports of Input/Injection argument parsing, for the C++ facade
//! src/kernel/src/rust_facade/InjectParse.h. The C-string example (#103): the C++ takes
//! NUL-terminated text, so the facade measures it with a bounded scan
//! (src/kernel/src/rust_facade/ForeignText.h) and lends the bytes without the NUL as
//! `ForeignBytes`. Rust never looks for a NUL; text longer than `InjectParseMaximumTextBytes`
//! arrives as one byte more than the bound and is refused.
//!
//! Results come back by value with `succeeded` last; the facade writes the C++ out-parameters only
//! when it is true. A buffer the boundary refuses is a failed parse.
#![deny(unsafe_code)]

use crate::input::injection::InjectParse::{
    ButtonDirection, parse_button_change, parse_leading_number, parse_relative_motion,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// A number read from the start of the text. When `succeeded` is false the other fields are zero.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InjectParsedNumber {
    pub value: i32,
    /// Bytes the number took, sign included (at most the text's length).
    pub consumed: u32,
    pub succeeded: bool,
}

/// The two deltas of `inject rel`. When `succeeded` is false both are zero.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InjectParsedMotion {
    pub delta_x: i32,
    pub delta_y: i32,
    pub succeeded: bool,
}

/// The button and direction of `inject button`. When `succeeded` is false the other fields are
/// zero and false.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InjectParsedButton {
    /// 0 left, 1 right, 2 middle.
    pub button: u8,
    /// True for "down", false for "up".
    pub pressed: bool,
    pub succeeded: bool,
}

const NumberFailed: InjectParsedNumber = InjectParsedNumber {
    value: 0,
    consumed: 0,
    succeeded: false,
};

const MotionFailed: InjectParsedMotion = InjectParsedMotion {
    delta_x: 0,
    delta_y: 0,
    succeeded: false,
};

const ButtonFailed: InjectParsedButton = InjectParsedButton {
    button: 0,
    pressed: false,
    succeeded: false,
};

/// Reads an optionally signed decimal from the start of `text`.
///
/// # Safety
/// `text` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `text.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named first below, upholds: it lends the caller's string as measured by LendNulTerminatedText
// (named second), which reads no further than the string's NUL or one byte past the bound,
// whichever comes first, and counts only bytes before the NUL.
// FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseInt
// FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_input_inject_parse_number(
    text: ForeignBytes,
) -> InjectParsedNumber {
    // SAFETY: readable_bytes is sound here because:
    // - validity for text.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facades below: the length counts
    //   only bytes of the caller's string before its NUL, and the caller is blocked on the call;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `text`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseInt
    // FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&text) }) else {
        return NumberFailed;
    };
    let Ok(number) = parse_leading_number(bytes) else {
        return NumberFailed;
    };
    // The number lies inside text no longer than InjectParseMaximumTextBytes.
    let Ok(consumed) = u32::try_from(number.consumed) else {
        return NumberFailed;
    };
    InjectParsedNumber {
        value: number.value,
        consumed,
        succeeded: true,
    }
}

/// Parses the "<dx> <dy>" arguments of `inject rel`.
///
/// # Safety
/// `text` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `text.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named first below, upholds: it lends the caller's string as measured by LendNulTerminatedText
// (named second), which reads no further than the string's NUL or one byte past the bound,
// whichever comes first, and counts only bytes before the NUL.
// FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseRel
// FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_input_inject_parse_relative_motion(
    text: ForeignBytes,
) -> InjectParsedMotion {
    // SAFETY: readable_bytes is sound here because:
    // - validity for text.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facades below: the length counts
    //   only bytes of the caller's string before its NUL, and the caller is blocked on the call;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `text`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseRel
    // FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&text) }) else {
        return MotionFailed;
    };
    match parse_relative_motion(bytes) {
        Ok(motion) => InjectParsedMotion {
            delta_x: motion.delta_x,
            delta_y: motion.delta_y,
            succeeded: true,
        },
        Err(_) => MotionFailed,
    }
}

/// Parses the "<0|1|2> down|up" arguments of `inject button`.
///
/// # Safety
/// `text` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `text.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named first below, upholds: it lends the caller's string as measured by LendNulTerminatedText
// (named second), which reads no further than the string's NUL or one byte past the bound,
// whichever comes first, and counts only bytes before the NUL.
// FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseButton
// FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_input_inject_parse_button(
    text: ForeignBytes,
) -> InjectParsedButton {
    // SAFETY: readable_bytes is sound here because:
    // - validity for text.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facades below: the length counts
    //   only bytes of the caller's string before its NUL, and the caller is blocked on the call;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `text`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/InjectParse.h#InjectParseButton
    // FACADE: src/kernel/src/rust_facade/ForeignText.h#LendNulTerminatedText
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&text) }) else {
        return ButtonFailed;
    };
    match parse_button_change(bytes) {
        Ok(change) => InjectParsedButton {
            button: change.button.index(),
            pressed: change.direction == ButtonDirection::Press,
            succeeded: true,
        },
        Err(_) => ButtonFailed,
    }
}
