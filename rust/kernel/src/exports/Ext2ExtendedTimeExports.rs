//! Exports of FileSystems/Ext2 extended timestamps, for the C++ facade
//! src/kernel/src/rust_facade/Ext2ExtendedTime.h. Value exports: scalars in, a repr(C) result out.
#![deny(unsafe_code)]

use brook_shared::units::Nanoseconds::Nanoseconds;
use brook_shared::units::SecondsSinceEpoch::SecondsSinceEpoch;

use crate::file_systems::ext2::Ext2ExtendedTime::{
    Ext2Timestamp, Ext2TimestampFields, decode_extended_time, encode_extended_time,
};

/// A decoded timestamp. When `succeeded` is false the other fields are zero and the caller keeps
/// its previous value.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2DecodedTimestamp {
    pub seconds: SecondsSinceEpoch,
    pub nanoseconds: Nanoseconds,
    pub succeeded: bool,
}

/// The on-disk fields of an encoded timestamp. When `succeeded` is false the fields are zero and
/// the caller keeps its previous values.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ext2EncodedTimestamp {
    pub base: u32,
    pub extra: u32,
    pub succeeded: bool,
}

const DecodeFailed: Ext2DecodedTimestamp = Ext2DecodedTimestamp {
    seconds: SecondsSinceEpoch::new(0),
    nanoseconds: Nanoseconds::new(0),
    succeeded: false,
};

const EncodeFailed: Ext2EncodedTimestamp = Ext2EncodedTimestamp {
    base: 0,
    extra: 0,
    succeeded: false,
};

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_extended_time_decode(
    base: u32,
    extra: u32,
) -> Ext2DecodedTimestamp {
    match decode_extended_time(Ext2TimestampFields { base, extra }) {
        Ok(time) => Ext2DecodedTimestamp {
            seconds: time.seconds,
            nanoseconds: time.nanoseconds,
            succeeded: true,
        },
        Err(_) => DecodeFailed,
    }
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_ext2_extended_time_encode(
    seconds: SecondsSinceEpoch,
    nanoseconds: Nanoseconds,
) -> Ext2EncodedTimestamp {
    match encode_extended_time(Ext2Timestamp {
        seconds,
        nanoseconds,
    }) {
        Ok(fields) => Ext2EncodedTimestamp {
            base: fields.base,
            extra: fields.extra,
            succeeded: true,
        },
        Err(_) => EncodeFailed,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn decode_export_reports_success_and_failure() {
        let decoded = brook_rust_file_systems_ext2_extended_time_decode(0xffff_ffff, (5 << 2) | 1);
        assert_eq!(
            decoded,
            Ext2DecodedTimestamp {
                seconds: SecondsSinceEpoch::new(4_294_967_295),
                nanoseconds: Nanoseconds::new(5),
                succeeded: true,
            }
        );
        assert_eq!(
            brook_rust_file_systems_ext2_extended_time_decode(0, 4_000_000_000),
            DecodeFailed
        );
    }

    #[test]
    fn encode_export_reports_success_and_failure() {
        let encoded = brook_rust_file_systems_ext2_extended_time_encode(
            SecondsSinceEpoch::new(-1),
            Nanoseconds::new(7),
        );
        assert_eq!(
            encoded,
            Ext2EncodedTimestamp {
                base: 0xffff_ffff,
                extra: 7 << 2,
                succeeded: true
            }
        );
        let too_late = brook_rust_file_systems_ext2_extended_time_encode(
            SecondsSinceEpoch::new(15_032_385_536),
            Nanoseconds::new(0),
        );
        assert_eq!(too_late, EncodeFailed);
    }
}
