//! Snapshot-only signal FP image exports. The caller must lend initialized input storage.
//! The output is write-only and may be uninitialized. Live signal callers remain in C++.
#![deny(unsafe_code)]

use crate::processes::signals::SignalFpState::{
    ImageOutput, SignalFpImageBytes, SignalFpMetadata, Snapshot, export_image, extended_metadata,
    import_image, reset, state_size, user_address,
};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use brook_shared::units::{ByteCount::ByteCount, VirtualAddress::VirtualAddress};

// SAFETY: only the unique unmangled symbol attribute is unsafe. Value inputs and result only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_signal_fp_state_size(features: u64) -> usize {
    state_size(features)
}

// SAFETY: only the unique unmangled symbol attribute is unsafe. Value inputs and result only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_processes_signal_fp_user_address(
    frame: VirtualAddress,
    bytes: ByteCount,
) -> VirtualAddress {
    user_address(frame, bytes)
}

/// # Safety
/// A non-null output points into one live allocation valid for its indicated length of writes,
/// exclusively lent for this call. The bytes may be uninitialized.
// SAFETY: the unique name is published and the facade upholds the output-only loan contract.
// FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpReset
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_processes_signal_fp_reset(mut output: ForeignBytesMut) -> bool {
    if output.length() != SignalFpImageBytes {
        return false;
    }
    // SAFETY: exclusive writable allocation for this call is the contract above. The approved
    // helper checks the range and permits uninitialized bytes through MaybeUninit.
    // FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpReset
    let Ok(output) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return false;
    };
    let Ok(output): Result<&mut ImageOutput, _> = output.try_into() else {
        return false;
    };
    reset(output);
    true
}

/// # Safety
/// A non-null input is readable for its indicated length of initialized bytes in one live
/// allocation, with no writes during the call.
// SAFETY: the unique name is published and the snapshot facade upholds the readable loan contract.
// FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpExtendedMetadata
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_processes_signal_fp_extended_metadata(
    input: ForeignBytes,
    features: u64,
) -> SignalFpMetadata {
    if input.length() != SignalFpImageBytes {
        return SignalFpMetadata::default();
    }
    // SAFETY: the facade lends a fully initialized snapshot per the contract above; the helper
    // checks range validity and the returned slice is tied to this by-value loan.
    // FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpExtendedMetadata
    let Ok(input) = (unsafe { ForeignBoundary::readable_bytes(&input) }) else {
        return SignalFpMetadata::default();
    };
    let Ok(input): Result<&Snapshot, _> = input.try_into() else {
        return SignalFpMetadata::default();
    };
    extended_metadata(input, features).unwrap_or_default()
}

/// # Safety
/// The input is a live, fully initialized snapshot, not the raw saved entry image. It is readable
/// for its stated length with no concurrent writes. Output is a live allocation valid for its
/// stated length of writes, exclusively lent, and may be uninitialized.
// SAFETY: the facade lends these exact snapshot/output buffers; the unique unmangled symbol is
// published under its explicit loan contract.
// FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpExport
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_processes_signal_fp_export(
    mut output: ForeignBytesMut,
    input: ForeignBytes,
    features: u64,
    mxcsr_mask: u32,
) -> bool {
    if output.length() != SignalFpImageBytes
        || input.length() != SignalFpImageBytes
        || ForeignBoundary::disjoint(&input, &output).is_err()
    {
        return false;
    }
    // SAFETY: the facade's contract supplies initialized readable bytes and exclusive writable
    // bytes, disjoint above. The helpers check ranges and the output helper permits uninitialized
    // bytes. Both references are tied to the loans for this call.
    // FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpExport
    let (Ok(output), Ok(input)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&input),
        )
    }) else {
        return false;
    };
    let (Ok(output), Ok(input)): (Result<&mut ImageOutput, _>, Result<&Snapshot, _>) =
        (output.try_into(), input.try_into())
    else {
        return false;
    };
    export_image(output, input, features, mxcsr_mask).is_some()
}

/// # Safety
/// The input is a live fully initialized snapshot, readable for its stated length with no
/// concurrent writes. Output is valid for its stated length of exclusive writes in one live
/// allocation and may be uninitialized. The logical frame length is separate from the snapshot.
/// The caller copies the snapshot before this call.
// SAFETY: the unique unmangled name is published and the facade upholds both loan contracts.
// FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpImport
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_processes_signal_fp_import(
    mut output: ForeignBytesMut,
    input: ForeignBytes,
    bytes: usize,
    features: u64,
    mxcsr_mask: u32,
) -> bool {
    if output.length() != SignalFpImageBytes
        || input.length() != SignalFpImageBytes
        || ForeignBoundary::disjoint(&input, &output).is_err()
    {
        return false;
    }
    // SAFETY: the initialized input and exclusive output contracts above hold; disjointness is
    // checked before references exist, the approved helpers check ranges and permit an uninitialized
    // output; both references are tied to this call.
    // FACADE: src/kernel/src/rust_facade/SignalFpState.h#SignalFpImport
    let (Ok(output), Ok(input)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&input),
        )
    }) else {
        return false;
    };
    let (Ok(output), Ok(input)): (Result<&mut ImageOutput, _>, Result<&Snapshot, _>) =
        (output.try_into(), input.try_into())
    else {
        return false;
    };
    import_image(output, input, bytes, features, mxcsr_mask).is_some()
}
