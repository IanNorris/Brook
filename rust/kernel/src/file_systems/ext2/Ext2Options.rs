//! ext2 tuning options: a small decimal setting (write-behind size and age, stacked auto-sync,
//! sequential reads) read from QEMU fw_cfg (`opt/...`) or from a marker file in the initrd's
//! /etc, accepted only inside a range. Pure parsing of bytes the caller lends; no I/O.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md, section "Brook tuning options".
//! Ported from src/kernel/src/ext2_options.h (task #43, the pointer-export reference port #102).
#![forbid(unsafe_code)]

/// The longest accepted value has five digits (99999); longer text is refused before any digit is
/// read, which also keeps the arithmetic below far from overflowing a u32.
const MaximumOptionDigits: usize = 5;

/// Marker files are written with `echo`, which appends one newline that is not part of the value.
const TrailingNewline: u8 = b'\n';

const DecimalBase: u32 = 10;

/// The inclusive range of values a setting accepts.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OptionBounds {
    pub low: u32,
    pub high: u32,
}

/// Why option text was refused. Checked in the order the C++ checked them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OptionParseError {
    /// Nothing left after dropping the trailing newline.
    Empty,
    /// More than `MaximumOptionDigits` bytes after dropping the trailing newline.
    TooLong,
    /// A byte other than an ASCII digit.
    NotDecimal,
    /// A valid number outside the bounds (or bounds with `low > high`).
    OutOfRange,
}

/// Drops one trailing newline, and only one: "16\n\n" keeps its second newline and is refused.
fn without_trailing_newline(text: &[u8]) -> &[u8] {
    match text.split_last() {
        Some((&TrailingNewline, rest)) => rest,
        _ => text,
    }
}

/// Reads a short unsigned decimal number. Leading zeros are allowed; signs, spaces and any other
/// byte are not.
fn parse_decimal(text: &[u8]) -> Result<u32, OptionParseError> {
    if text.is_empty() {
        return Err(OptionParseError::Empty);
    }
    if text.len() > MaximumOptionDigits {
        return Err(OptionParseError::TooLong);
    }
    let mut value: u32 = 0;
    for &byte in text {
        let digit = char::from(byte)
            .to_digit(DecimalBase)
            .ok_or(OptionParseError::NotDecimal)?;
        // At most five digits, so at most 99999: no overflow.
        value = value * DecimalBase + digit;
    }
    Ok(value)
}

/// Parses an option value and checks it against its bounds.
pub fn parse_bounded_option(text: &[u8], bounds: OptionBounds) -> Result<u32, OptionParseError> {
    let value = parse_decimal(without_trailing_newline(text))?;
    if (bounds.low..=bounds.high).contains(&value) {
        Ok(value)
    } else {
        Err(OptionParseError::OutOfRange)
    }
}

/// The C++ contract: the parsed value, or `fallback` for anything refused.
pub fn parse_bounded_option_or(text: &[u8], bounds: OptionBounds, fallback: u32) -> u32 {
    parse_bounded_option(text, bounds).unwrap_or(fallback)
}

#[cfg(test)]
mod tests {
    use super::*;

    const Writeback: OptionBounds = OptionBounds { low: 0, high: 16 };

    #[test]
    fn without_trailing_newline_drops_exactly_one() {
        assert_eq!(without_trailing_newline(b"16\n"), b"16");
        assert_eq!(without_trailing_newline(b"16\n\n"), b"16\n");
        assert_eq!(without_trailing_newline(b"\n16"), b"\n16");
        assert_eq!(without_trailing_newline(b""), b"");
    }

    #[test]
    fn parse_decimal_accepts_up_to_five_digits() {
        assert_eq!(parse_decimal(b"0"), Ok(0));
        assert_eq!(parse_decimal(b"00016"), Ok(16));
        assert_eq!(parse_decimal(b"99999"), Ok(99_999));
        assert_eq!(parse_decimal(b""), Err(OptionParseError::Empty));
        assert_eq!(parse_decimal(b"000016"), Err(OptionParseError::TooLong));
        assert_eq!(parse_decimal(b"123456"), Err(OptionParseError::TooLong));
        for text in [&b"1 6"[..], b"-1", b"+1", b"1a", b"\x80", b"/", b":"] {
            assert_eq!(
                parse_decimal(text),
                Err(OptionParseError::NotDecimal),
                "{text:?}"
            );
        }
    }

    // The cases of src/tests/test_ext2_options.
    #[test]
    fn parse_bounded_option_or_matches_the_cpp_host_test() {
        assert_eq!(parse_bounded_option_or(b"16", Writeback, 0), 16);
        assert_eq!(parse_bounded_option_or(b"16\n", Writeback, 0), 16);
        assert_eq!(parse_bounded_option_or(b"8\n", Writeback, 0), 8);
        assert_eq!(parse_bounded_option_or(b"17\n", Writeback, 0), 0);
        assert_eq!(parse_bounded_option_or(b"", Writeback, 0), 0);
        assert_eq!(parse_bounded_option_or(b"\n", Writeback, 0), 0);
        assert_eq!(parse_bounded_option_or(b"1 6", Writeback, 0), 0);
        assert_eq!(parse_bounded_option_or(b"16\n\n", Writeback, 0), 0);
        assert_eq!(
            parse_bounded_option_or(
                b"123456",
                OptionBounds {
                    low: 0,
                    high: 99_999
                },
                7
            ),
            7
        );
        let age = OptionBounds {
            low: 250,
            high: 10_000,
        };
        assert_eq!(parse_bounded_option_or(b"1000\n", age, 1000), 1000);
        assert_eq!(parse_bounded_option_or(b"100", age, 1000), 1000);
    }

    #[test]
    fn parse_bounded_option_reports_why_in_order() {
        assert_eq!(
            parse_bounded_option(b"17", Writeback),
            Err(OptionParseError::OutOfRange)
        );
        assert_eq!(
            parse_bounded_option(b"5", OptionBounds { low: 9, high: 3 }),
            Err(OptionParseError::OutOfRange)
        );
        // Too long is decided before the bytes are looked at.
        assert_eq!(
            parse_bounded_option(b"abcdef", Writeback),
            Err(OptionParseError::TooLong)
        );
        assert_eq!(
            parse_bounded_option(b"\n", Writeback),
            Err(OptionParseError::Empty)
        );
    }
}
