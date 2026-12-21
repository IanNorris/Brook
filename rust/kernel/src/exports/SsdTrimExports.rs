//! Exports of Storage/Trim for the C++ facade src/kernel/src/rust_facade/SsdTrimPlan.h (task #48).
//! Value exports take scalars and return a repr(C) result with the status field last. The exports
//! that read C++ bytes take them as `ForeignBytes`, converted once through `ForeignBoundary`; a
//! buffer the boundary refuses is answered like a missing one, which every planner refuses.
#![deny(unsafe_code)]

use brook_shared::units::PhysicalAddress::PhysicalAddress;

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use crate::storage::ahci_commands::AhciCommandPlan::{AhciCommandPlan, EmptyPlan};
use crate::storage::trim::TrimAtaPlan::{payload_limit, plan_trim};
use crate::storage::trim::TrimPayloadPlan::{
    TrimPayloadResume, TrimPayloadStep, next_payload, plan_payloads,
};
use crate::storage::trim::TrimRange::TrimRange;
use crate::storage::trim::TrimRequest::{
    DefaultMinimumMiB, SsdTrimRequest, WholePartitionMiB, parse_request,
};
use brook_shared::units::SectorCount::SectorCount;

/// A parsed request. When `succeeded` is false the fields are the defaults the C++ resets to.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SsdTrimRequestResult {
    pub run: bool,
    pub minimum_mib: u32,
    pub maximum_mib: u32,
    pub succeeded: bool,
}

/// One payload's command. When `succeeded` is false the plan is the zero plan.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SsdTrimPlanResult {
    pub plan: AhciCommandPlan,
    pub succeeded: bool,
}

/// The payload block count for a scratch, once the whole range list has been checked.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SsdTrimPayloadBeginResult {
    pub payload_blocks: u16,
    pub succeeded: bool,
}

/// The next payload: `finished` when the list is done, otherwise `blocks` to submit and `next`.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SsdTrimPayloadNextResult {
    pub blocks: u16,
    pub next: TrimPayloadResume,
    pub finished: bool,
    pub succeeded: bool,
}

const MaximumStepBytes: usize = 256;
const _: () = assert!(size_of::<SsdTrimPlanResult>() <= MaximumStepBytes);
const _: () = assert!(size_of::<SsdTrimPayloadNextResult>() <= MaximumStepBytes);

const RequestRefused: SsdTrimRequestResult = SsdTrimRequestResult {
    run: false,
    minimum_mib: DefaultMinimumMiB,
    maximum_mib: WholePartitionMiB,
    succeeded: false,
};

const PlanRefused: SsdTrimPlanResult = SsdTrimPlanResult {
    plan: EmptyPlan,
    succeeded: false,
};

const BeginRefused: SsdTrimPayloadBeginResult = SsdTrimPayloadBeginResult {
    payload_blocks: 0,
    succeeded: false,
};

const NextRefused: SsdTrimPayloadNextResult = SsdTrimPayloadNextResult {
    blocks: 0,
    next: TrimPayloadResume {
        range_index: 0,
        sectors_done: SectorCount::new(0),
    },
    finished: false,
    succeeded: false,
};

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes and returns plain values, so there is no caller contract to
// uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_trim_range_inside(
    range: TrimRange,
    bounds: TrimRange,
) -> bool {
    range.inside(bounds)
}

/// A flag from C++: 0 or 1, and nothing else (an invalid bit pattern for a Rust bool is undefined).
fn inbound_flag(value: u8) -> Option<bool> {
    match value {
        0 => Some(false),
        1 => Some(true),
        _ => None,
    }
}

// SAFETY: the only unsafe here is the `no_mangle` attribute, which publishes this symbol under an
// unmangled name. The function takes plain values and returns plain values, so there is no caller
// contract to uphold; the name is unique among the brook_rust_ exports.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_trim_plan_command(
    payload_blocks: u16,
    identify_limit: u16,
    dma: u64,
    dma64: u8,
) -> SsdTrimPlanResult {
    // Inbound flags are u8 and validated: anything but 0 or 1 is refused, never read as a bool.
    let Some(dma64) = inbound_flag(dma64) else {
        return PlanRefused;
    };
    match plan_trim(
        payload_blocks,
        identify_limit,
        PhysicalAddress::new(dma),
        dma64,
    ) {
        Some(plan) => SsdTrimPlanResult {
            plan,
            succeeded: true,
        },
        None => PlanRefused,
    }
}

/// Parses a TRIM request lent by C++. `text` is the file's bytes, exactly its length.
///
/// # Safety
/// `text` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it points
/// into one live allocation readable for its length of initialized bytes, and nothing writes those
/// bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the request buffer its caller owns, with the caller's length.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#SsdTrimParseRequest
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_request_parse(
    text: ForeignBytes,
) -> SsdTrimRequestResult {
    // SAFETY: readable_bytes is sound here because:
    // - validity for text.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade, which lends its caller's
    //   file buffer and is blocked on it;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `text`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#SsdTrimParseRequest
    // A refused buffer (null with a length, or an overflowing range) is a refusal, not an empty file.
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&text) }) else {
        return RequestRefused;
    };
    match parse_request(bytes) {
        Some(SsdTrimRequest {
            run,
            minimum_mib,
            maximum_mib,
        }) => SsdTrimRequestResult {
            run,
            minimum_mib,
            maximum_mib,
            succeeded: true,
        },
        None => RequestRefused,
    }
}

/// The payload limit an IDENTIFY DEVICE response allows, lent by C++ as `identify`.
///
/// # Safety
/// `identify` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for its length of initialized bytes, and nothing writes
/// those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the identify buffer its caller owns, with the caller's length.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#AtaTrimPayloadLimit
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_payload_limit(identify: ForeignBytes) -> u16 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for identify.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade, which lends its caller's
    //   identify buffer and is blocked on it;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `identify`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#AtaTrimPayloadLimit
    let bytes = unsafe { ForeignBoundary::readable_bytes(&identify) }.unwrap_or(&[]);
    payload_limit(bytes)
}

/// Checks a whole TRIM range list lent by C++ before any payload goes out, and returns the payload
/// block count for the scratch.
///
/// # Safety
/// `ranges` and `reserved` each satisfy the `ForeignBytes` contract for this call: if its pointer
/// is non-null, it points into one live allocation readable for its length of initialized bytes,
/// and nothing writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the range and reserved buffers its caller owns, with their lengths.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitPayloads
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_payload_begin(
    ranges: ForeignBytes,
    partition: TrimRange,
    reserved: ForeignBytes,
    scratch_bytes: u32,
    identify_limit: u16,
) -> SsdTrimPayloadBeginResult {
    // SAFETY: readable_bytes is sound here because:
    // - validity for each buffer's length of initialized bytes in one allocation, and no writes
    //   during the call: this function's # Safety contract, upheld by the facade, which lends
    //   buffers its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - both slices borrow by-value parameters, so they cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitPayloads
    let (range_bytes, reserved_bytes) = unsafe {
        (
            ForeignBoundary::readable_bytes(&ranges),
            ForeignBoundary::readable_bytes(&reserved),
        )
    };
    let (Ok(range_bytes), Ok(reserved_bytes)) = (range_bytes, reserved_bytes) else {
        return BeginRefused;
    };
    match plan_payloads(
        range_bytes,
        partition,
        reserved_bytes,
        usize::try_from(scratch_bytes).unwrap_or(usize::MAX),
        identify_limit,
    ) {
        Some(payload_blocks) => SsdTrimPayloadBeginResult {
            payload_blocks,
            succeeded: true,
        },
        None => BeginRefused,
    }
}

/// The next payload of a checked list: fills `scratch` (lent writable and initialized by C++) and
/// says how many blocks to submit, or that the list is done.
///
/// # Safety
/// `ranges` satisfies the `ForeignBytes` contract, and `scratch` the `ForeignBytesMut` contract, for
/// this call: each pointer is non-null only for its length of bytes in one live allocation; `ranges`
/// is read-only, `scratch` is written only by this call, and neither is touched by anyone else until
/// this function returns. The two must not overlap, which the function checks before converting.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the range list read-only and its own scratch buffer writable, with
// their exact lengths, and fills the scratch with initialized bytes first.
// FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitPayloads
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_trim_payload_next(
    ranges: ForeignBytes,
    resume: TrimPayloadResume,
    identify_limit: u16,
    mut scratch: ForeignBytesMut,
) -> SsdTrimPayloadNextResult {
    if ForeignBoundary::disjoint(&ranges, &scratch).is_err() {
        return NextRefused;
    }
    // SAFETY: readable_bytes and writable_bytes are sound here because:
    // - validity for each buffer's length in one allocation, the scratch initialized (the facade
    //   zero-fills it before lending), and no other access during the call: this function's # Safety
    //   contract, upheld by the facade, which lends buffers its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by the
    //   conversions, and the two ranges were checked disjoint just above;
    // - the slices borrow `ranges` and `scratch`, by-value parameters, so they cannot outlive this
    //   call.
    // FACADE: src/kernel/src/rust_facade/SsdTrimPlan.h#TrimVisitPayloads
    let (range_bytes, scratch_bytes) = unsafe {
        (
            ForeignBoundary::readable_bytes(&ranges),
            ForeignBoundary::writable_bytes(&mut scratch),
        )
    };
    let (Ok(range_bytes), Ok(scratch_bytes)) = (range_bytes, scratch_bytes) else {
        return NextRefused;
    };
    match next_payload(range_bytes, resume, identify_limit, scratch_bytes) {
        Some(TrimPayloadStep::Submit { blocks, next }) => SsdTrimPayloadNextResult {
            blocks,
            next,
            finished: false,
            succeeded: true,
        },
        Some(TrimPayloadStep::Finished) => SsdTrimPayloadNextResult {
            finished: true,
            succeeded: true,
            ..NextRefused
        },
        None => NextRefused,
    }
}
