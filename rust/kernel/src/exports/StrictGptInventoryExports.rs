//! Exports of Storage/Partitions strict GPT validation, for the C++ facade
//! src/kernel/src/rust_facade/StrictGptInventory.h. The checks themselves are the Rust twin in
//! `brook_shared::storage::partitions::StrictGptInventory` (the loader includes the C++ header, so
//! there is no cutover before M3; these exports exist for the permanent parity test and for the
//! day the kernel cuts over). Every buffer is lent by C++ as `ForeignBytes`, read only, with its
//! exact length; the results come back by value.
//!
//! A buffer the boundary refuses (null with a length, an impossible length) is answered with the
//! result the C++ gave for a missing buffer.
#![deny(unsafe_code)]

use brook_shared::storage::partitions::StrictGptInventory::{
    HeaderCheck, StrictGptHeader, StrictGptResult, StrictMbrResult, check_copies, check_header,
    crc32, protective_mbr,
};
use brook_shared::units::SectorCount::SectorCount;

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// A checksum and whether it was computed (false: the buffer was refused, `value` is 0).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StrictGptCrc32Outcome {
    pub value: u32,
    pub succeeded: bool,
}

/// The header check result and the decoded header. `header_decoded` is true when the C++ wrote
/// its output header (after the checksum passed), also for an `InvalidLayout` result; the header
/// is all zero otherwise.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StrictGptHeaderOutcome {
    pub header: StrictGptHeader,
    pub header_decoded: bool,
    pub result: StrictGptResult,
}

/// CRC-32 of the lent bytes; with `header_mode` non-zero the checksum field (bytes 16 to 19) counts
/// as zero.
///
/// # Safety
/// `data` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `data.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's buffer with the caller's exact length.
// FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictCrc32
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_strict_gpt_crc32(
    data: ForeignBytes,
    header_mode: u8,
) -> StrictGptCrc32Outcome {
    // SAFETY: readable_bytes is sound here because:
    // - validity for data.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   buffer its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `data`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictCrc32
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&data) }) else {
        return StrictGptCrc32Outcome {
            value: 0,
            succeeded: false,
        };
    };
    StrictGptCrc32Outcome {
        value: crc32(bytes, header_mode != 0),
        succeeded: true,
    }
}

/// Classifies the protective MBR sector `mbr` of a disk of `sectors`.
///
/// # Safety
/// `mbr` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `mbr.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the 512-byte sector its caller owns, or null with length 0.
// FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptProtectiveMbr
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_strict_gpt_protective_mbr(
    mbr: ForeignBytes,
    sectors: SectorCount,
) -> StrictMbrResult {
    let absent = mbr.is_absent();
    // SAFETY: readable_bytes is sound here because:
    // - validity for mbr.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   sector its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `mbr`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptProtectiveMbr
    let Ok(sector) = (unsafe { ForeignBoundary::readable_bytes(&mbr) }) else {
        return StrictMbrResult::Invalid;
    };
    protective_mbr((!absent).then_some(sector), sectors)
}

/// Checks one GPT header sector (`header` holds `sector_size` bytes) of a disk of `sectors`.
///
/// # Safety
/// `header` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `header.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the sector its caller read, with the sector size as length.
// FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptCheckHeader
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_strict_gpt_check_header(
    header: ForeignBytes,
    sector_size: u32,
    sectors: SectorCount,
    backup: u8,
) -> StrictGptHeaderOutcome {
    let absent = header.is_absent();
    // SAFETY: readable_bytes is sound here because:
    // - validity for header.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   sector its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `header`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptCheckHeader
    let Ok(sector) = (unsafe { ForeignBoundary::readable_bytes(&header) }) else {
        return header_outcome(HeaderCheck {
            result: StrictGptResult::UnsupportedGeometry,
            header: None,
        });
    };
    header_outcome(check_header(
        (!absent).then_some(sector),
        sector_size,
        sectors,
        backup != 0,
    ))
}

fn header_outcome(check: HeaderCheck) -> StrictGptHeaderOutcome {
    use brook_shared::storage::partitions::StrictGptInventory::EmptyHeader;
    StrictGptHeaderOutcome {
        header: check.header.unwrap_or(EmptyHeader),
        header_decoded: check.header.is_some(),
        result: check.result,
    }
}

/// Compares the primary and backup copies of the entry array and validates the partitions. Both
/// headers passed `check_header`; each array is lent with exactly `count * entry_size` bytes.
///
/// # Safety
/// `first_entries` and `second_entries` each satisfy the `ForeignBytes` contract for this call: if
/// the pointer is non-null, it points into one live allocation readable for its `length`
/// initialized bytes, and nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the two arrays its caller read, with the caller's byte count.
// FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptCheckCopies
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_strict_gpt_check_copies(
    first: StrictGptHeader,
    first_entries: ForeignBytes,
    second: StrictGptHeader,
    second_entries: ForeignBytes,
) -> StrictGptResult {
    let (first_absent, second_absent) = (first_entries.is_absent(), second_entries.is_absent());
    // SAFETY: the conversions are sound because:
    // - each array is readable for its length initialized bytes in one allocation, and nothing
    //   writes them during the call: this function's # Safety contract, upheld by the facade
    //   below, which lends the arrays its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slices borrow the by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/StrictGptInventory.h#StrictGptCheckCopies
    let converted = unsafe {
        (
            ForeignBoundary::readable_bytes(&first_entries),
            ForeignBoundary::readable_bytes(&second_entries),
        )
    };
    let (Ok(first_bytes), Ok(second_bytes)) = converted else {
        return StrictGptResult::CopiesDiffer;
    };
    check_copies(
        &first,
        (!first_absent).then_some(first_bytes),
        &second,
        (!second_absent).then_some(second_bytes),
    )
}
