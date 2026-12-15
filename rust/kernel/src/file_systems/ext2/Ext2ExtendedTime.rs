//! ext2 extended inode timestamps: a signed 32-bit seconds field plus an "extra" field holding
//! two epoch bits and the nanoseconds. Pure value conversions: no I/O, and no check that the inode
//! is large enough to have the extra field.
//! Concepts: docs/os-concepts/ext2-on-disk-layout.md, section "Extended timestamps".
//! Ported from src/kernel/src/ext2_extended_time.h (task #33, the reference port).
#![forbid(unsafe_code)]

use brook_shared::units::Nanoseconds::{Nanoseconds, NanosecondsPerSecond};
use brook_shared::units::SecondsSinceEpoch::SecondsSinceEpoch;

/// Low bits of the extra field that extend the seconds beyond the signed 32-bit base.
const EpochBitCount: u32 = 2;

/// Selects the epoch bits of the extra field; the nanoseconds sit above them.
const EpochMask: u32 = (1 << EpochBitCount) - 1;

/// The largest epoch the two bits can hold.
const LatestEpoch: u32 = EpochMask;

/// Each epoch step moves the timestamp by the full range of the 32-bit base field.
const SecondsPerEpoch: i64 = 1 << u32::BITS;

/// The earliest encodable time: the most negative base with epoch 0 (1901-12-13).
const EarliestEncodableSeconds: i64 = i32::MIN as i64;

/// The latest encodable time: the most positive base with the latest epoch (2446-05-10).
const LatestEncodableSeconds: i64 = i32::MAX as i64 + LatestEpoch as i64 * SecondsPerEpoch;

/// A timestamp as Brook uses it: whole seconds since the epoch plus the sub-second part.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2Timestamp {
    pub seconds: SecondsSinceEpoch,
    /// Always below one second once decoded or accepted for encoding.
    pub nanoseconds: Nanoseconds,
}

/// The two on-disk 32-bit words of one timestamp: the base seconds field (for example
/// `i_mtime`) and its extra field (for example `i_mtime_extra`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2TimestampFields {
    pub base: u32,
    pub extra: u32,
}

/// Why a timestamp could not be decoded or encoded. Checked in the order the C++ checked them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ExtendedTimeError {
    /// The nanoseconds are one second or more.
    NanosecondsOutOfRange,
    /// The seconds fall outside `EarliestEncodableSeconds..=LatestEncodableSeconds`.
    SecondsOutOfRange,
    /// The seconds need an epoch above `LatestEpoch`. Unreachable after the range check; kept so
    /// a changed range constant fails with an error instead of writing a wrong epoch.
    EpochOutOfRange,
}

/// Reads the base field the way Linux does: as a signed 32-bit count of seconds.
fn signed_base_seconds(base: u32) -> i64 {
    i64::from(base.cast_signed())
}

/// Splits the extra field into its epoch (low bits) and nanoseconds (the rest).
fn split_extra_field(extra: u32) -> (u32, Nanoseconds) {
    (
        extra & EpochMask,
        Nanoseconds::new(u64::from(extra >> EpochBitCount)),
    )
}

/// Decodes one on-disk timestamp. Fails when the stored nanoseconds are one second or more.
pub fn decode_extended_time(
    fields: Ext2TimestampFields,
) -> Result<Ext2Timestamp, ExtendedTimeError> {
    let (epoch, nanoseconds) = split_extra_field(fields.extra);
    if nanoseconds.get() >= NanosecondsPerSecond {
        return Err(ExtendedTimeError::NanosecondsOutOfRange);
    }
    // At most i32::MAX + 3 * 2^32, so the sum cannot overflow an i64.
    let seconds = signed_base_seconds(fields.base) + i64::from(epoch) * SecondsPerEpoch;
    Ok(Ext2Timestamp {
        seconds: SecondsSinceEpoch::new(seconds),
        nanoseconds,
    })
}

/// Encodes one timestamp into its on-disk fields. Fails, without producing fields, when the
/// seconds are outside the encodable range or the nanoseconds are one second or more.
pub fn encode_extended_time(time: Ext2Timestamp) -> Result<Ext2TimestampFields, ExtendedTimeError> {
    let seconds = time.seconds.get();
    if !(EarliestEncodableSeconds..=LatestEncodableSeconds).contains(&seconds) {
        return Err(ExtendedTimeError::SecondsOutOfRange);
    }
    let Some(nanoseconds) = nanoseconds_below_one_second(time.nanoseconds) else {
        return Err(ExtendedTimeError::NanosecondsOutOfRange);
    };
    // The base field keeps the low 32 bits; the epoch counts how many whole 2^32-second steps
    // separate the full value from that sign-extended base.
    let base = seconds as u32; // keeps the low 32 bits, which is what the base field stores
    let epoch = (seconds - signed_base_seconds(base)) / SecondsPerEpoch;
    let epoch = match u32::try_from(epoch) {
        Ok(epoch) if epoch <= LatestEpoch => epoch,
        _ => return Err(ExtendedTimeError::EpochOutOfRange),
    };
    Ok(Ext2TimestampFields {
        base,
        extra: (nanoseconds << EpochBitCount) | epoch,
    })
}

/// The nanoseconds as the 30-bit field value, or None when they are one second or more.
fn nanoseconds_below_one_second(nanoseconds: Nanoseconds) -> Option<u32> {
    if nanoseconds.get() >= NanosecondsPerSecond {
        return None;
    }
    u32::try_from(nanoseconds.get()).ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn fields(base: u32, extra: u32) -> Ext2TimestampFields {
        Ext2TimestampFields { base, extra }
    }

    fn timestamp(seconds: i64, nanoseconds: u64) -> Ext2Timestamp {
        Ext2Timestamp {
            seconds: SecondsSinceEpoch::new(seconds),
            nanoseconds: Nanoseconds::new(nanoseconds),
        }
    }

    #[test]
    fn encodable_range_matches_the_two_epoch_bits() {
        assert_eq!(EarliestEncodableSeconds, -2_147_483_648);
        assert_eq!(LatestEncodableSeconds, 15_032_385_535);
    }

    #[test]
    fn signed_base_seconds_sign_extends() {
        assert_eq!(signed_base_seconds(0), 0);
        assert_eq!(signed_base_seconds(0x7fff_ffff), 2_147_483_647);
        assert_eq!(signed_base_seconds(0x8000_0000), -2_147_483_648);
        assert_eq!(signed_base_seconds(0xffff_ffff), -1);
    }

    #[test]
    fn split_extra_field_separates_epoch_and_nanoseconds() {
        assert_eq!(split_extra_field(0), (0, Nanoseconds::new(0)));
        assert_eq!(
            split_extra_field((999_999_999 << 2) | 3),
            (3, Nanoseconds::new(999_999_999))
        );
        assert_eq!(
            split_extra_field(u32::MAX),
            (3, Nanoseconds::new(0x3fff_ffff))
        );
    }

    #[test]
    fn nanoseconds_below_one_second_accepts_only_sub_second_values() {
        assert_eq!(nanoseconds_below_one_second(Nanoseconds::new(0)), Some(0));
        assert_eq!(
            nanoseconds_below_one_second(Nanoseconds::new(999_999_999)),
            Some(999_999_999)
        );
        assert_eq!(
            nanoseconds_below_one_second(Nanoseconds::new(1_000_000_000)),
            None
        );
        assert_eq!(
            nanoseconds_below_one_second(Nanoseconds::new(u64::MAX)),
            None
        );
    }

    // The same table as src/tests/test_ext2_extended_time: every epoch boundary.
    const Boundaries: [(i64, u32, u32); 14] = [
        (-2_147_483_648, 0x8000_0000, 0),
        (-1, 0xffff_ffff, 0),
        (0, 0, 0),
        (2_147_483_647, 0x7fff_ffff, 0),
        (2_147_483_648, 0x8000_0000, 1),
        (4_294_967_295, 0xffff_ffff, 1),
        (4_294_967_296, 0, 1),
        (6_442_450_943, 0x7fff_ffff, 1),
        (6_442_450_944, 0x8000_0000, 2),
        (8_589_934_592, 0, 2),
        (10_737_418_239, 0x7fff_ffff, 2),
        (10_737_418_240, 0x8000_0000, 3),
        (12_884_901_888, 0, 3),
        (15_032_385_535, 0x7fff_ffff, 3),
    ];

    #[test]
    fn encode_and_decode_round_trip_every_epoch_boundary() {
        for (seconds, base, epoch) in Boundaries {
            for nanoseconds in [0, 1, 999_999_999] {
                let encoded = encode_extended_time(timestamp(seconds, nanoseconds));
                let expected = fields(base, ((nanoseconds as u32) << 2) | epoch);
                assert_eq!(encoded, Ok(expected), "seconds {seconds}");
                assert_eq!(
                    decode_extended_time(expected),
                    Ok(timestamp(seconds, nanoseconds))
                );
            }
        }
    }

    #[test]
    fn decode_rejects_nanoseconds_of_one_second_or_more() {
        assert_eq!(
            decode_extended_time(fields(0, 1_000_000_000 << 2)),
            Err(ExtendedTimeError::NanosecondsOutOfRange)
        );
        assert_eq!(
            decode_extended_time(fields(0, 4_000_000_000)),
            Err(ExtendedTimeError::NanosecondsOutOfRange)
        );
    }

    #[test]
    fn encode_rejects_out_of_range_values_seconds_first() {
        let error = Err(ExtendedTimeError::SecondsOutOfRange);
        assert_eq!(encode_extended_time(timestamp(-2_147_483_649, 0)), error);
        assert_eq!(encode_extended_time(timestamp(15_032_385_536, 0)), error);
        assert_eq!(encode_extended_time(timestamp(i64::MIN, 0)), error);
        assert_eq!(encode_extended_time(timestamp(i64::MAX, 0)), error);
        // Both out of range: the C++ tested the seconds first, and so does the port.
        assert_eq!(
            encode_extended_time(timestamp(i64::MAX, 1_000_000_000)),
            error
        );
        assert_eq!(
            encode_extended_time(timestamp(0, 1_000_000_000)),
            Err(ExtendedTimeError::NanosecondsOutOfRange)
        );
    }
}
