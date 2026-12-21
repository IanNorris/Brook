//! Signed file-position arithmetic for Linux-compatible seek. Concept: docs/os-concepts/file-position.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::ByteCount;

const MaximumPosition: u64 = i64::MAX as u64;

/// Adds a signed offset to an admitted position, refusing underrun, overflow, and positions
/// outside the nonnegative off_t range.
pub fn seek_position(base: ByteCount, delta: i64) -> Option<ByteCount> {
    if base.get() > MaximumPosition {
        return None;
    }
    let position = base.get().checked_add_signed(delta)?;
    if position > MaximumPosition {
        None
    } else {
        Some(ByteCount::new(position))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn seek_adds_and_subtracts_within_the_position_range() {
        let zero = ByteCount::new(0);
        assert_eq!(seek_position(zero, 4096), Some(ByteCount::new(4096)));
        assert_eq!(
            seek_position(ByteCount::new(4096), -512),
            Some(ByteCount::new(3584))
        );
        assert_eq!(seek_position(ByteCount::new(1), -1), Some(zero));
        assert_eq!(
            seek_position(zero, i64::MAX),
            Some(ByteCount::new(MaximumPosition))
        );
        assert_eq!(
            seek_position(ByteCount::new(MaximumPosition), -i64::MAX),
            Some(zero)
        );
    }

    #[test]
    fn seek_refuses_out_of_range_base_delta_and_result() {
        assert_eq!(seek_position(ByteCount::new(0), -1), None);
        assert_eq!(
            seek_position(ByteCount::new(MaximumPosition), i64::MIN),
            None
        );
        assert_eq!(seek_position(ByteCount::new(MaximumPosition), 1), None);
        assert_eq!(seek_position(ByteCount::new(MaximumPosition + 1), -1), None);
        assert_eq!(seek_position(ByteCount::new(u64::MAX), 0), None);
    }
}
