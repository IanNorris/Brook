//! A bounded text writer over a caller's buffer, as the C++ `HwText` of hw_inventory_format.h: every
//! append that does not fit sets an overflow flag and stops, the text is always NUL terminated, and
//! the last byte of the buffer is never used for text. Used by every inventory formatter.
//! Concept: docs/os-concepts/pci-configuration-space.md.
//! Ported from src/kernel/src/hw_inventory_format.h (task #52).
//!
//! The buffer may be uninitialized memory (`ForeignBoundary::output_bytes`); nothing here reads it
//! back. No append can fail, so a refused call (a state that does not fit the buffer) is decided
//! before the first write, in `HwText::resume`.
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

/// Digits of a 64-bit value in hexadecimal.
const HexDigitsMaximum: usize = 16;
/// Digits of a 64-bit value in decimal.
const DecimalDigitsMaximum: usize = 20;
const HexBase: u64 = 16;
/// Hexadecimal digit values from this one up are the letters a to f.
const FirstLetterDigit: u8 = 10;
const DecimalBase: u64 = 10;
/// Bits of one hexadecimal digit, and of one size unit step (1024 = 2^10).
const HexDigitBits: u32 = 4;
const SizeUnitBits: u32 = 10;
/// The unit names `size` appends: bytes up to terabytes.
const SizeUnits: [&[u8]; 5] = [b"B", b"KB", b"MB", b"GB", b"TB"];
const LargestSizeUnit: usize = 4;
const SizeStep: u64 = 1024;
/// Bytes `raw` shows as themselves: printable ASCII, space through tilde.
const PrintableAscii: core::ops::Range<u8> = 0x20..0x7f;
const NotPrintable: u8 = b'.';
pub(crate) const Terminator: u8 = 0;
const HexPrefix: &[u8] = b"0x";

/// Where a writer stands: the bytes of text so far (not counting the terminator) and whether an
/// append has been cut short.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwTextState {
    pub length: u32,
    pub overflow: bool,
}

/// The state does not fit the buffer: a nonempty buffer holds at most `capacity - 1` bytes of text,
/// an empty one holds none.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HwTextError {
    StateOutsideBuffer,
}

/// The writer. Borrows the caller's buffer for one call.
#[derive(Debug)]
pub struct HwText<'call> {
    buffer: &'call mut [MaybeUninit<u8>],
    length: usize,
    overflow: bool,
}

impl<'call> HwText<'call> {
    /// A new writer over `buffer`: empty text, terminated when the buffer is not empty (the C++
    /// constructor wrote the first byte; the `BufferIsZeroed` one did not).
    pub fn begin(buffer: &'call mut [MaybeUninit<u8>]) -> Self {
        if let Some(first) = buffer.first_mut() {
            first.write(Terminator);
        }
        Self {
            buffer,
            length: 0,
            overflow: false,
        }
    }

    /// Continues a writer whose state the caller kept (the facade passes the C++ object's fields).
    /// Refuses a state that cannot be one of a writer over this buffer, writing nothing.
    pub fn resume(
        buffer: &'call mut [MaybeUninit<u8>],
        state: HwTextState,
    ) -> Result<Self, HwTextError> {
        let length = usize::try_from(state.length).map_err(|_| HwTextError::StateOutsideBuffer)?;
        let fits = if buffer.is_empty() {
            length == 0
        } else {
            length < buffer.len()
        };
        if !fits {
            return Err(HwTextError::StateOutsideBuffer);
        }
        Ok(Self {
            buffer,
            length,
            overflow: state.overflow,
        })
    }

    /// The state to hand back to the caller.
    pub fn state(&self) -> HwTextState {
        HwTextState {
            length: u32::try_from(self.length).unwrap_or(u32::MAX),
            overflow: self.overflow,
        }
    }

    pub fn length(&self) -> u32 {
        self.state().length
    }

    pub fn overflow(&self) -> bool {
        self.overflow
    }

    /// One character, if it and the terminator fit.
    pub fn ch(&mut self, c: u8) {
        if self.buffer.is_empty() || self.length + 1 >= self.buffer.len() {
            self.overflow = true;
            return;
        }
        if let Some(slot) = self.buffer.get_mut(self.length) {
            slot.write(c);
        }
        self.length += 1;
        if let Some(slot) = self.buffer.get_mut(self.length) {
            slot.write(Terminator);
        }
    }

    pub fn string(&mut self, text: &[u8]) {
        for &c in text {
            self.ch(c);
        }
    }

    /// `text` with every byte that is not printable ASCII shown as '.'.
    pub fn raw(&mut self, text: &[u8]) {
        for &c in text {
            self.ch(if PrintableAscii.contains(&c) {
                c
            } else {
                NotPrintable
            });
        }
    }

    /// Lowercase hexadecimal without a prefix, zero padded to `digits` (at most 16 digits).
    pub fn hex(&mut self, value: u64, digits: u32) {
        let mut reversed = [0u8; HexDigitsMaximum];
        let mut count = 0usize;
        let mut rest = value;
        loop {
            let digit = u8::try_from(rest % HexBase).unwrap_or(0);
            if let Some(slot) = reversed.get_mut(count) {
                *slot = if digit < FirstLetterDigit {
                    b'0' + digit
                } else {
                    b'a' + digit - FirstLetterDigit
                };
            }
            count += 1;
            rest >>= HexDigitBits;
            if rest == 0 || count >= HexDigitsMaximum {
                break;
            }
        }
        let wanted = usize::try_from(digits).map_or(HexDigitsMaximum, |d| d.min(HexDigitsMaximum));
        while count < wanted {
            if let Some(slot) = reversed.get_mut(count) {
                *slot = b'0';
            }
            count += 1;
        }
        self.emit_reversed(&reversed, count);
    }

    /// `0x` and then `hex`.
    pub fn hx(&mut self, value: u64, digits: u32) {
        self.string(HexPrefix);
        self.hex(value, digits);
    }

    pub fn dec(&mut self, value: u64) {
        let mut reversed = [0u8; DecimalDigitsMaximum];
        let mut count = 0usize;
        let mut rest = value;
        loop {
            let digit = u8::try_from(rest % DecimalBase).unwrap_or(0);
            if let Some(slot) = reversed.get_mut(count) {
                *slot = b'0' + digit;
            }
            count += 1;
            rest /= DecimalBase;
            if rest == 0 {
                break;
            }
        }
        self.emit_reversed(&reversed, count);
    }

    /// A byte count in the largest of B, KB, MB, GB and TB that divides it exactly.
    pub fn size(&mut self, bytes: u64) {
        let mut rest = bytes;
        let mut unit = 0usize;
        while unit < LargestSizeUnit && rest >= SizeStep && rest.is_multiple_of(SizeStep) {
            rest >>= SizeUnitBits;
            unit += 1;
        }
        self.dec(rest);
        if let Some(name) = SizeUnits.get(unit) {
            self.string(name);
        }
    }

    pub fn end(&mut self) {
        self.ch(b'\n');
    }

    /// Appends the first `count` bytes of `reversed` last to first.
    fn emit_reversed(&mut self, reversed: &[u8], count: usize) {
        for &c in reversed.iter().take(count).rev() {
            self.ch(c);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    /// Runs `build` over a buffer of `capacity` bytes. Safe tests cannot read MaybeUninit back, so
    /// the bytes are compared by parity_hw_inventory_tables against the C++; here only the state.
    fn state_of(capacity: usize, build: impl FnOnce(&mut HwText<'_>)) -> HwTextState {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); capacity];
        let mut text = HwText::begin(&mut storage);
        build(&mut text);
        text.state()
    }

    #[test]
    fn states_follow_the_cpp_writer() {
        let state = state_of(8, |t| t.string(b"abc"));
        assert_eq!(
            state,
            HwTextState {
                length: 3,
                overflow: false
            }
        );
        // Seven bytes fit in eight (one is the terminator); an eighth sets overflow.
        let state = state_of(8, |t| t.string(b"abcdefgh"));
        assert_eq!(
            state,
            HwTextState {
                length: 7,
                overflow: true
            }
        );
        let state = state_of(0, |t| t.ch(b'x'));
        assert_eq!(
            state,
            HwTextState {
                length: 0,
                overflow: true
            }
        );
        let state = state_of(1, |t| t.ch(b'x'));
        assert_eq!(
            state,
            HwTextState {
                length: 0,
                overflow: true
            }
        );
    }

    #[test]
    fn raw_shows_unprintable_bytes_as_dots_and_overflow_reads_back() {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 8];
        let mut text = HwText::begin(&mut storage);
        text.raw(&[b'a', 0x01, b'z', 0xff]);
        assert_eq!(text.length(), 4);
        assert!(!text.overflow());
        text.raw(b"0123456789");
        assert_eq!(text.length(), 7);
        assert!(text.overflow());
    }

    #[test]
    fn numbers_take_the_lengths_the_cpp_gave() {
        let length_of = |build: fn(&mut HwText<'_>)| state_of(64, build).length;
        assert_eq!(length_of(|t| t.hex(0, 0)), 1);
        assert_eq!(length_of(|t| t.hex(0xabc, 6)), 6);
        assert_eq!(length_of(|t| t.hex(u64::MAX, 0)), 16);
        assert_eq!(length_of(|t| t.hex(1, 20)), 16);
        assert_eq!(length_of(|t| t.hx(0x10, 0)), 4);
        assert_eq!(length_of(|t| t.dec(0)), 1);
        assert_eq!(length_of(|t| t.dec(u64::MAX)), 20);
        assert_eq!(length_of(|t| t.size(4096)), 3);
        assert_eq!(length_of(|t| t.size(1 << 40)), 3);
        assert_eq!(length_of(|t| t.size(1 << 50)), 6);
        assert_eq!(length_of(|t| t.size(1536)), 5);
    }

    #[test]
    fn resume_refuses_a_state_outside_the_buffer() {
        let mut storage = vec![MaybeUninit::<u8>::uninit(); 4];
        for length in [4u32, 5, u32::MAX] {
            assert!(
                HwText::resume(
                    &mut storage,
                    HwTextState {
                        length,
                        overflow: false
                    }
                )
                .is_err()
            );
        }
        assert!(
            HwText::resume(
                &mut storage,
                HwTextState {
                    length: 3,
                    overflow: true
                }
            )
            .is_ok()
        );
        let mut empty: Vec<MaybeUninit<u8>> = Vec::new();
        assert!(
            HwText::resume(
                &mut empty,
                HwTextState {
                    length: 1,
                    overflow: false
                }
            )
            .is_err()
        );
        assert!(
            HwText::resume(
                &mut empty,
                HwTextState {
                    length: 0,
                    overflow: true
                }
            )
            .is_ok()
        );
    }
}
