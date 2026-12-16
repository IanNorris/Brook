//! Exports of Diagnostics/DebugBridge (the structured job request), for the C++ facade
//! src/kernel/src/rust_facade/DebugJobWire.h. The C++ decoder returned pointers into the
//! request; Rust returns offsets instead, by value in one bounded result (64 argv, 64
//! environment, the cwd), and the facade turns them back into pointers into the caller's buffer
//! (design note N903, #113). Rust keeps no pointer to the request.
#![deny(unsafe_code)]

use crate::diagnostics::debug_bridge::DebugJobWire::{DebugJobRequestLayout, decode_debug_job};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// A decoded request; `layout` is meaningful only when `succeeded`, and is all zeros otherwise.
/// Each offset names the first byte of a NUL-terminated string inside the lent request; offsets
/// past the counts are 0.
///
/// Returned by value, 280 bytes: a stated exception to the 256-byte stack guidance (Fable,
/// N911), because the table is bounded and this replaces an out-buffer of offsets and a second
/// unsafe site. The layout is decoded in place, inside this result.
#[repr(C)]
pub struct DebugJobDecoded {
    pub layout: DebugJobRequestLayout,
    pub succeeded: bool,
}

/// Validates one whole BJ01/BJ02 request and returns where its strings are. A buffer the
/// boundary refuses is refused, as is every request the C++ `DebugJobDecode` refused.
///
/// # Safety
/// `request` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `request.length` initialized bytes, and nothing
/// writes them until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's request with the caller's explicit size. The
// offsets returned become pointers only through the helper named second, which refuses a
// count above a table or an offset at or past that size.
// FACADE: src/kernel/src/rust_facade/DebugJobWire.h#DebugJobDecode
// FACADE: src/kernel/src/rust_facade/DebugJobWire.h#DebugJobRebuildRequest
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_debug_job_wire_decode(
    request: ForeignBytes,
) -> DebugJobDecoded {
    // The result is built where it is returned; a refusal returns it as it starts, all zeros.
    let mut decoded = DebugJobDecoded {
        layout: DebugJobRequestLayout::Empty,
        succeeded: false,
    };
    // SAFETY: readable_bytes is sound here because:
    // - validity for request.length initialized bytes in one allocation, and no writes during
    //   the call: this function's # Safety contract, upheld by the facade below;
    // - null with a length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `request`, a by-value parameter, so it cannot outlive this call, and
    //   only offsets (plain integers) leave it.
    // FACADE: src/kernel/src/rust_facade/DebugJobWire.h#DebugJobDecode
    // FACADE: src/kernel/src/rust_facade/DebugJobWire.h#DebugJobRebuildRequest
    let Ok(bytes) = (unsafe { ForeignBoundary::readable_bytes(&request) }) else {
        return decoded;
    };
    decoded.succeeded = decode_debug_job(bytes, &mut decoded.layout).is_ok();
    decoded
}

#[cfg(test)]
mod tests {
    use super::*;

    // The layout is checked in DebugJobWire.rs and the export through the facade by the parity
    // test (src/tests/rust_parity/debug_job_wire), which lends real and guarded buffers. This pins
    // the size accepted in N911: 16 bytes of scalars, 2 + 2 * 64 * 2 bytes of offsets (274, padded
    // to 276 for the u32 fields), then `succeeded` padded to the struct's alignment.
    #[test]
    fn the_result_stays_within_the_accepted_size() {
        const AcceptedResultBytes: usize = 280;
        assert_eq!(core::mem::size_of::<DebugJobDecoded>(), AcceptedResultBytes);
    }
}
