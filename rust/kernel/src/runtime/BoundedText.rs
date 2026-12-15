//! A fixed-capacity text buffer that formats without allocating and truncates
//! instead of failing, for the kernel log and the panic handler.

use core::fmt;

/// Collects formatted text into `Capacity` bytes on the stack. Text past the
/// capacity is dropped and counted, so formatting never fails or allocates.
pub struct BoundedText<const Capacity: usize> {
    bytes: [u8; Capacity],
    used: usize,
    dropped: usize,
}

impl<const Capacity: usize> BoundedText<Capacity> {
    pub const fn new() -> Self {
        Self {
            bytes: [0; Capacity],
            used: 0,
            dropped: 0,
        }
    }

    /// The text kept so far. Truncation can split a multi-byte character, so
    /// this is bytes, not `str`; the kernel log prints bytes as they are.
    pub fn as_bytes(&self) -> &[u8] {
        &self.bytes[..self.used]
    }

    /// Bytes that did not fit.
    pub fn dropped_bytes(&self) -> usize {
        self.dropped
    }

    /// Room left before text starts being dropped.
    pub fn remaining_bytes(&self) -> usize {
        Capacity - self.used
    }

    /// Empties the buffer, keeping the dropped count.
    pub fn clear(&mut self) {
        self.used = 0;
    }

    /// Appends as much of `text` as fits and returns how many bytes were taken.
    pub fn push_bytes(&mut self, text: &[u8]) -> usize {
        let taken = text.len().min(self.remaining_bytes());
        self.bytes[self.used..self.used + taken].copy_from_slice(&text[..taken]);
        self.used += taken;
        self.dropped += text.len() - taken;
        taken
    }
}

impl<const Capacity: usize> Default for BoundedText<Capacity> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const Capacity: usize> fmt::Write for BoundedText<Capacity> {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        self.push_bytes(text.as_bytes());
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::BoundedText;
    use core::fmt::Write;

    #[test]
    fn keeps_text_that_fits() {
        let mut text = BoundedText::<16>::new();
        assert!(write!(text, "cpu {} ok", 3).is_ok());
        assert_eq!(text.as_bytes(), b"cpu 3 ok");
        assert_eq!(text.dropped_bytes(), 0);
        assert_eq!(text.remaining_bytes(), 8);
    }

    #[test]
    fn truncates_and_counts_what_does_not_fit() {
        let mut text = BoundedText::<4>::default();
        assert_eq!(text.push_bytes(b"abcdef"), 4);
        assert_eq!(text.push_bytes(b"gh"), 0);
        assert_eq!(text.as_bytes(), b"abcd");
        assert_eq!(text.dropped_bytes(), 4);
    }

    #[test]
    fn clear_empties_but_keeps_the_dropped_count() {
        let mut text = BoundedText::<2>::new();
        text.push_bytes(b"xyz");
        text.clear();
        assert_eq!(text.as_bytes(), b"");
        assert_eq!(text.remaining_bytes(), 2);
        assert_eq!(text.dropped_bytes(), 1);
    }
}
