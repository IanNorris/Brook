//! Input/Injection: the arguments of the debug channel's `inject button` and `inject rel` verbs,
//! which let automated tests press mouse buttons and move the pointer as a USB mouse would.
//! Pure parsing of bytes the caller lends; no I/O.
//! Concepts: docs/os-concepts/input-injection.md.
//! Ported from src/kernel/src/inject_parse.h (task #49, the C-string example of #103).
#![forbid(unsafe_code)]

/// Longest argument text accepted, in bytes, not counting a terminating NUL. Every debug command
/// arrives in a buffer of 256 bytes that also holds its NUL (`buf` in net.cpp's debug socket poll,
/// `cmdBuf` in debug_overlay.cpp, `DebugBridgeV3CommandBytes` for the bridge), and the arguments
/// are what follows the verb, so real text is always shorter. Longer text is refused before it is
/// parsed. The C++ facade measures C strings against this bound (generated header:
/// `BrookRustInjectParseMaximumTextBytes`).
pub const InjectParseMaximumTextBytes: usize = 255;

/// A number whose magnitude goes above this while its digits are read is refused at once, so a
/// long run of digits never overflows (the C++ guard, kept as it was).
const NumberGuard: u32 = 1_000_000;

/// Largest relative motion per axis in one `inject rel`, in either direction.
const MaximumMotion: i32 = 4096;

const DecimalBase: u32 = 10;
const MinusSign: u8 = b'-';
const PlusSign: u8 = b'+';
/// The one byte between arguments: a single space, not a tab and not a run of spaces.
const ArgumentSeparator: u8 = b' ';
/// Button digits name the buttons in USB HID order: '0' left, '1' right, '2' middle.
const FirstButtonDigit: u8 = b'0';
const PressWord: &[u8] = b"down";
const ReleaseWord: &[u8] = b"up";

/// Why argument text was refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum InjectParseError {
    /// Longer than `InjectParseMaximumTextBytes`; nothing was parsed.
    TooLong,
    /// No digit where a number starts (after its optional sign).
    NoDigits,
    /// The magnitude went above `NumberGuard`.
    AboveGuard,
    /// The first number of `inject rel` is not followed by exactly one space.
    MissingSeparator,
    /// Text after the last argument.
    TrailingText,
    /// A relative motion beyond `MaximumMotion` on either axis.
    MotionOutOfRange,
    /// Not a button digit, or the digit is not followed by a space.
    UnknownButton,
    /// Neither "down" nor "up", exactly.
    UnknownDirection,
}

/// A signed decimal read from the start of some text.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LeadingNumber {
    pub value: i32,
    /// Bytes the number took, sign included; the text may go on after them.
    pub consumed: usize,
}

/// The arguments of `inject rel <dx> <dy>`: pointer motion in mouse counts.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RelativeMotion {
    pub delta_x: i32,
    pub delta_y: i32,
}

/// The mouse buttons `inject button` can press, numbered as the command numbers them.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MouseButton {
    Left = 0,
    Right = 1,
    Middle = 2,
}

impl MouseButton {
    /// The button a command digit names, if any.
    fn from_digit(digit: u8) -> Option<MouseButton> {
        match digit.checked_sub(FirstButtonDigit)? {
            0 => Some(MouseButton::Left),
            1 => Some(MouseButton::Right),
            2 => Some(MouseButton::Middle),
            _ => None,
        }
    }

    /// The button's number, as the command and the input event carry it.
    pub fn index(self) -> u8 {
        self as u8
    }
}

/// Whether `inject button` presses or releases its button.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ButtonDirection {
    Press,
    Release,
}

/// The arguments of `inject button <0|1|2> down|up`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ButtonChange {
    pub button: MouseButton,
    pub direction: ButtonDirection,
}

/// Refuses text longer than the bound before anything reads it.
fn check_text_length(text: &[u8]) -> Result<(), InjectParseError> {
    if text.len() > InjectParseMaximumTextBytes {
        Err(InjectParseError::TooLong)
    } else {
        Ok(())
    }
}

/// Splits off one leading '-' or '+': (is negative, the rest).
fn split_sign(text: &[u8]) -> (bool, &[u8]) {
    match text.split_first() {
        Some((&MinusSign, rest)) => (true, rest),
        Some((&PlusSign, rest)) => (false, rest),
        _ => (false, text),
    }
}

/// Reads the run of ASCII digits at the start of `digits`: (magnitude, digits read).
fn read_magnitude(digits: &[u8]) -> Result<(u32, usize), InjectParseError> {
    let mut magnitude: u32 = 0;
    let mut count = 0;
    for &byte in digits.iter().take_while(|byte| byte.is_ascii_digit()) {
        // magnitude <= NumberGuard here, so this is at most 10 * 1_000_000 + 9: no overflow; and
        // `byte` is an ASCII digit, so `byte - b'0'` is 0..=9.
        magnitude = magnitude * DecimalBase + u32::from(byte - b'0');
        if magnitude > NumberGuard {
            return Err(InjectParseError::AboveGuard);
        }
        count += 1;
    }
    if count == 0 {
        return Err(InjectParseError::NoDigits);
    }
    Ok((magnitude, count))
}

/// Reads an optionally signed decimal from the start of `text`, which may go on after it.
/// The length bound is the caller's to check.
// inline(always): two exports reach this helper, and the kernel-dev profile puts them in different
// codegen units, so rustc promoted it to a global `...read_leading_number...llvm.<hash>` symbol
// shared between them, which the objects audit (scripts/check_rust_objects.py) refuses as a
// non-brook_rust_ global. Plain #[inline] still left the shared copy; inlining it at both callers
// leaves nothing to share.
#[inline(always)]
fn read_leading_number(text: &[u8]) -> Result<LeadingNumber, InjectParseError> {
    let (negative, digits) = split_sign(text);
    let (magnitude, digit_count) = read_magnitude(digits)?;
    // read_magnitude never returns more than NumberGuard, which fits an i32.
    let magnitude = i32::try_from(magnitude).map_err(|_| InjectParseError::AboveGuard)?;
    Ok(LeadingNumber {
        value: if negative { -magnitude } else { magnitude },
        consumed: text.len() - digits.len() + digit_count,
    })
}

/// The C++ `InjectParseInt`: an optionally signed decimal at the start of `text`.
pub fn parse_leading_number(text: &[u8]) -> Result<LeadingNumber, InjectParseError> {
    check_text_length(text)?;
    read_leading_number(text)
}

/// Refuses a motion beyond `MaximumMotion` on either axis.
fn check_motion_range(motion: RelativeMotion) -> Result<RelativeMotion, InjectParseError> {
    let range = -MaximumMotion..=MaximumMotion;
    if range.contains(&motion.delta_x) && range.contains(&motion.delta_y) {
        Ok(motion)
    } else {
        Err(InjectParseError::MotionOutOfRange)
    }
}

/// The C++ `InjectParseRel`: "<dx> <dy>", one space between, nothing after, |d| <= 4096.
pub fn parse_relative_motion(text: &[u8]) -> Result<RelativeMotion, InjectParseError> {
    check_text_length(text)?;
    let first = read_leading_number(text)?;
    let (_, after_first) = text
        .split_at_checked(first.consumed)
        .ok_or(InjectParseError::MissingSeparator)?;
    let Some((&ArgumentSeparator, second_text)) = after_first.split_first() else {
        return Err(InjectParseError::MissingSeparator);
    };
    let second = read_leading_number(second_text)?;
    if second.consumed != second_text.len() {
        return Err(InjectParseError::TrailingText);
    }
    check_motion_range(RelativeMotion {
        delta_x: first.value,
        delta_y: second.value,
    })
}

/// "down" presses, "up" releases; nothing else, and nothing after the word.
fn parse_direction(word: &[u8]) -> Result<ButtonDirection, InjectParseError> {
    if word == PressWord {
        Ok(ButtonDirection::Press)
    } else if word == ReleaseWord {
        Ok(ButtonDirection::Release)
    } else {
        Err(InjectParseError::UnknownDirection)
    }
}

/// The C++ `InjectParseButton`: "<0|1|2> down|up".
pub fn parse_button_change(text: &[u8]) -> Result<ButtonChange, InjectParseError> {
    check_text_length(text)?;
    let [digit, ArgumentSeparator, word @ ..] = text else {
        return Err(InjectParseError::UnknownButton);
    };
    let button = MouseButton::from_digit(*digit).ok_or(InjectParseError::UnknownButton)?;
    Ok(ButtonChange {
        button,
        direction: parse_direction(word)?,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// `filler` repeated to exactly `length` bytes, then `tail`.
    fn padded(filler: u8, length: usize, tail: &[u8]) -> Vec<u8> {
        let mut text = vec![filler; length - tail.len()];
        text.extend_from_slice(tail);
        text
    }

    #[test]
    fn check_text_length_refuses_one_byte_past_the_bound() {
        assert_eq!(check_text_length(b""), Ok(()));
        assert_eq!(
            check_text_length(&padded(b'x', InjectParseMaximumTextBytes, b"")),
            Ok(())
        );
        assert_eq!(
            check_text_length(&padded(b'x', InjectParseMaximumTextBytes + 1, b"")),
            Err(InjectParseError::TooLong)
        );
    }

    #[test]
    fn split_sign_takes_at_most_one_sign() {
        assert_eq!(split_sign(b"-5"), (true, &b"5"[..]));
        assert_eq!(split_sign(b"+5"), (false, &b"5"[..]));
        assert_eq!(split_sign(b"--5"), (true, &b"-5"[..]));
        assert_eq!(split_sign(b"5"), (false, &b"5"[..]));
        assert_eq!(split_sign(b""), (false, &b""[..]));
    }

    #[test]
    fn read_magnitude_stops_at_the_first_non_digit_and_at_the_guard() {
        assert_eq!(read_magnitude(b"0"), Ok((0, 1)));
        assert_eq!(read_magnitude(b"4096 7"), Ok((4096, 4)));
        assert_eq!(read_magnitude(b"1000000"), Ok((1_000_000, 7)));
        assert_eq!(
            read_magnitude(b"1000001"),
            Err(InjectParseError::AboveGuard)
        );
        // Leading zeros never reach the guard, however many there are.
        assert_eq!(read_magnitude(&padded(b'0', 200, b"7")), Ok((7, 200)));
        for text in [&b""[..], b" 1", b"x", b"/", b":", b"\x80", b"\0"] {
            assert_eq!(
                read_magnitude(text),
                Err(InjectParseError::NoDigits),
                "{text:?}"
            );
        }
    }

    #[test]
    fn read_leading_number_counts_the_sign() {
        assert_eq!(
            read_leading_number(b"-7x"),
            Ok(LeadingNumber {
                value: -7,
                consumed: 2
            })
        );
        assert_eq!(
            read_leading_number(b"+0"),
            Ok(LeadingNumber {
                value: 0,
                consumed: 2
            })
        );
        assert_eq!(read_leading_number(b"-"), Err(InjectParseError::NoDigits));
        assert_eq!(read_leading_number(b"- 6"), Err(InjectParseError::NoDigits));
        assert_eq!(
            read_leading_number(b"-1000000"),
            Ok(LeadingNumber {
                value: -1_000_000,
                consumed: 8
            })
        );
    }

    #[test]
    fn parse_leading_number_checks_the_bound_first() {
        assert_eq!(
            parse_leading_number(b"15 -7"),
            Ok(LeadingNumber {
                value: 15,
                consumed: 2
            })
        );
        let longest = padded(b'0', InjectParseMaximumTextBytes, b"9");
        assert_eq!(
            parse_leading_number(&longest),
            Ok(LeadingNumber {
                value: 9,
                consumed: InjectParseMaximumTextBytes
            })
        );
        let too_long = padded(b'0', InjectParseMaximumTextBytes + 1, b"9");
        assert_eq!(
            parse_leading_number(&too_long),
            Err(InjectParseError::TooLong)
        );
    }

    #[test]
    fn check_motion_range_is_inclusive() {
        let motion = |delta_x, delta_y| RelativeMotion { delta_x, delta_y };
        assert_eq!(
            check_motion_range(motion(-4096, 4096)),
            Ok(motion(-4096, 4096))
        );
        assert_eq!(
            check_motion_range(motion(4097, 0)),
            Err(InjectParseError::MotionOutOfRange)
        );
        assert_eq!(
            check_motion_range(motion(0, -4097)),
            Err(InjectParseError::MotionOutOfRange)
        );
    }

    // The cases of src/tests/test_inject_parse, then the bound.
    #[test]
    fn parse_relative_motion_matches_the_cpp_host_test() {
        let motion = |delta_x, delta_y| Ok(RelativeMotion { delta_x, delta_y });
        assert_eq!(parse_relative_motion(b"15 -7"), motion(15, -7));
        assert_eq!(parse_relative_motion(b"-4096 +4096"), motion(-4096, 4096));
        assert_eq!(
            parse_relative_motion(b"4097 0"),
            Err(InjectParseError::MotionOutOfRange)
        );
        assert_eq!(
            parse_relative_motion(b"5"),
            Err(InjectParseError::MissingSeparator)
        );
        assert_eq!(
            parse_relative_motion(b"5 6 7"),
            Err(InjectParseError::TrailingText)
        );
        assert_eq!(
            parse_relative_motion(b"- 6"),
            Err(InjectParseError::NoDigits)
        );
        assert_eq!(
            parse_relative_motion(b"99999999 1"),
            Err(InjectParseError::AboveGuard)
        );
        assert_eq!(
            parse_relative_motion(b"5  6"),
            Err(InjectParseError::NoDigits)
        );
        assert_eq!(
            parse_relative_motion(b"5\t6"),
            Err(InjectParseError::MissingSeparator)
        );
        assert_eq!(
            parse_relative_motion(b"5 "),
            Err(InjectParseError::NoDigits)
        );
        // A NUL is never lent by the facade; if one were, it is text like any other byte.
        assert_eq!(
            parse_relative_motion(b"5 6\0"),
            Err(InjectParseError::TrailingText)
        );
        let longest = padded(b'0', InjectParseMaximumTextBytes, b"1 2");
        assert_eq!(parse_relative_motion(&longest), motion(1, 2));
        let too_long = padded(b'0', InjectParseMaximumTextBytes + 1, b"1 2");
        assert_eq!(
            parse_relative_motion(&too_long),
            Err(InjectParseError::TooLong)
        );
    }

    #[test]
    fn mouse_button_from_digit_knows_three_buttons() {
        assert_eq!(MouseButton::from_digit(b'0'), Some(MouseButton::Left));
        assert_eq!(MouseButton::from_digit(b'1'), Some(MouseButton::Right));
        assert_eq!(MouseButton::from_digit(b'2'), Some(MouseButton::Middle));
        for digit in [b'3', b'9', b'/', b' ', 0, 0xff] {
            assert_eq!(MouseButton::from_digit(digit), None, "{digit}");
        }
    }

    #[test]
    fn mouse_button_index_is_the_command_digit() {
        assert_eq!(MouseButton::Left.index(), 0);
        assert_eq!(MouseButton::Right.index(), 1);
        assert_eq!(MouseButton::Middle.index(), 2);
    }

    #[test]
    fn parse_direction_takes_exact_words() {
        assert_eq!(parse_direction(b"down"), Ok(ButtonDirection::Press));
        assert_eq!(parse_direction(b"up"), Ok(ButtonDirection::Release));
        for word in [
            &b""[..],
            b"dow",
            b"downx",
            b"down ",
            b"Down",
            b"UP",
            b"up\0",
        ] {
            assert_eq!(
                parse_direction(word),
                Err(InjectParseError::UnknownDirection),
                "{word:?}"
            );
        }
    }

    // The cases of src/tests/test_inject_parse, then the bound.
    #[test]
    fn parse_button_change_matches_the_cpp_host_test() {
        let change = |button, direction| Ok(ButtonChange { button, direction });
        assert_eq!(
            parse_button_change(b"1 down"),
            change(MouseButton::Right, ButtonDirection::Press)
        );
        assert_eq!(
            parse_button_change(b"2 up"),
            change(MouseButton::Middle, ButtonDirection::Release)
        );
        assert_eq!(
            parse_button_change(b"0 down"),
            change(MouseButton::Left, ButtonDirection::Press)
        );
        assert_eq!(
            parse_button_change(b"3 down"),
            Err(InjectParseError::UnknownButton)
        );
        assert_eq!(
            parse_button_change(b"1 press"),
            Err(InjectParseError::UnknownDirection)
        );
        assert_eq!(
            parse_button_change(b"1"),
            Err(InjectParseError::UnknownButton)
        );
        assert_eq!(
            parse_button_change(b"1down"),
            Err(InjectParseError::UnknownButton)
        );
        assert_eq!(
            parse_button_change(b""),
            Err(InjectParseError::UnknownButton)
        );
        let too_long = padded(b' ', InjectParseMaximumTextBytes + 1, b"");
        assert_eq!(
            parse_button_change(&too_long),
            Err(InjectParseError::TooLong)
        );
    }
}
