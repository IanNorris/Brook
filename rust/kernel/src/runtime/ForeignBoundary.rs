//! Byte buffers lent by C++ for one call, and the only conversions from their
//! raw pointers to Rust slices (docs/brook/unsafe-policy.md section 4).
//!
//! What is checked here: null only with length 0, length within isize::MAX,
//! no address wrap, and (when the export asks) that no exclusive buffer
//! overlaps another lent range. What the facade states and review checks: the range is
//! one live allocation, initialized unless it is lent as an output only, and
//! not touched by anyone else during the borrow.

use super::ForeignStates::ForeignStateBlock;
#[cfg(not(target_os = "none"))]
use super::ForeignStates::ForeignStateView;
use core::marker::PhantomData;
use core::mem::MaybeUninit;

/// Read-only bytes lent by C++ for the duration of one call.
#[repr(C)]
#[derive(Debug)]
pub struct ForeignBytes {
    pointer: *const u8,
    length: usize,
}

/// Writable bytes lent by C++ for the duration of one call.
#[repr(C)]
#[derive(Debug)]
pub struct ForeignBytesMut {
    pointer: *mut u8,
    length: usize,
}

/// Why a lent buffer was refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ForeignBoundaryError {
    /// The pointer is null but the length is not 0.
    NullWithLength,
    /// The length is above isize::MAX, or pointer + length wraps.
    LengthTooLarge,
    /// An exclusive buffer shares bytes with another lent buffer of the same call.
    Overlapping,
    /// Storage has the wrong size, alignment or an invalid range.
    InvalidStateStorage,
    /// The storage tag belongs to a different state layout.
    StateNotInitialized,
}

impl ForeignBytes {
    /// True when C++ passed no buffer at all, as opposed to an empty one.
    pub fn is_absent(&self) -> bool {
        self.pointer.is_null()
    }

    /// The length C++ passed, before any check.
    pub fn length(&self) -> usize {
        self.length
    }
}

impl ForeignBytesMut {
    /// True when C++ passed no buffer at all, as opposed to an empty one.
    pub fn is_absent(&self) -> bool {
        self.pointer.is_null()
    }

    /// The length C++ passed, before any check.
    pub fn length(&self) -> usize {
        self.length
    }
}

/// What a lent range turned out to be once checked.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CheckedRange {
    /// Null pointer with length 0: an empty slice, never dereferenced.
    Empty,
    /// Non-null, length within isize::MAX, end address does not wrap.
    Bytes,
}

/// The checks every lent range must pass. Pure: looks at the address only.
fn check_range(address: usize, length: usize) -> Result<CheckedRange, ForeignBoundaryError> {
    if address == 0 {
        return if length == 0 {
            Ok(CheckedRange::Empty)
        } else {
            Err(ForeignBoundaryError::NullWithLength)
        };
    }
    if length > isize::MAX as usize || address.checked_add(length).is_none() {
        return Err(ForeignBoundaryError::LengthTooLarge);
    }
    Ok(CheckedRange::Bytes)
}

/// True when the non-empty ranges [first, first + first_length) and
/// [second, second + second_length) share at least one byte. Empty ranges
/// overlap nothing. Pure: looks at the addresses only.
fn ranges_overlap(
    first: usize,
    first_length: usize,
    second: usize,
    second_length: usize,
) -> Result<bool, ForeignBoundaryError> {
    if first_length == 0 || second_length == 0 {
        return Ok(false);
    }
    let first_end = first
        .checked_add(first_length)
        .ok_or(ForeignBoundaryError::LengthTooLarge)?;
    let second_end = second
        .checked_add(second_length)
        .ok_or(ForeignBoundaryError::LengthTooLarge)?;
    Ok(first < second_end && second < first_end)
}

/// The central pointer-to-slice conversions. All unsafe use of lent buffers
/// in the kernel goes through these.
pub struct ForeignBoundary;

impl ForeignBoundary {
    /// Borrows lent read-only bytes as a slice for the rest of the call.
    ///
    /// # Safety
    /// If `bytes.pointer` is non-null, it points into one live allocation
    /// valid for reads of `bytes.length` initialized bytes, and nothing (C++,
    /// another CPU, a callback, DMA) writes them until the returned borrow
    /// ends.
    #[allow(
        clippy::needless_lifetimes,
        reason = "the named lifetime documents that the slice lives only for the call"
    )]
    // SAFETY: unsafe because only the caller can vouch for the memory behind
    // the pointer (# Safety above); the body checks everything else.
    pub unsafe fn readable_bytes<'call>(
        bytes: &'call ForeignBytes,
    ) -> Result<&'call [u8], ForeignBoundaryError> {
        if check_range(bytes.pointer.addr(), bytes.length)? == CheckedRange::Empty {
            return Ok(&[]);
        }
        // SAFETY: from_raw_parts is sound here because:
        // - non-null, length within isize::MAX, no wrap: check_range just above;
        // - u8 has alignment 1, so any address is aligned;
        // - one live allocation of initialized bytes, not written while
        //   borrowed: the caller's contract (# Safety above), stated by the
        //   facade;
        // - the slice lives no longer than the borrow of `bytes`.
        Ok(unsafe { core::slice::from_raw_parts(bytes.pointer, bytes.length) })
    }

    /// Borrows lent writable bytes as a mutable slice for the rest of the call.
    ///
    /// # Safety
    /// If `bytes.pointer` is non-null, it points into one live allocation
    /// valid for reads and writes of `bytes.length` initialized bytes, and
    /// nothing else (Rust or C++, another CPU, a callback, DMA) reads or writes
    /// them until the returned borrow ends.
    #[allow(
        clippy::needless_lifetimes,
        reason = "the named lifetime documents that the slice lives only for the call"
    )]
    // SAFETY: unsafe because only the caller can vouch for the memory behind
    // the pointer and its exclusivity (# Safety above); the body checks
    // everything else.
    pub unsafe fn writable_bytes<'call>(
        bytes: &'call mut ForeignBytesMut,
    ) -> Result<&'call mut [u8], ForeignBoundaryError> {
        if check_range(bytes.pointer.addr(), bytes.length)? == CheckedRange::Empty {
            return Ok(&mut []);
        }
        // SAFETY: from_raw_parts_mut is sound here because:
        // - non-null, length within isize::MAX, no wrap: check_range just above;
        // - u8 has alignment 1, so any address is aligned;
        // - one live allocation of initialized bytes with no other access
        //   while borrowed: the caller's contract (# Safety above), stated by
        //   the facade;
        // - the slice lives no longer than the exclusive borrow of `bytes`.
        Ok(unsafe { core::slice::from_raw_parts_mut(bytes.pointer, bytes.length) })
    }

    /// Borrows a lent output-only buffer for the rest of the call, as bytes
    /// that may be uninitialized. Safe code can write each byte with
    /// `MaybeUninit::write` but can never read one back, so a C++ caller may
    /// lend an uninitialized stack or heap buffer. Use `writable_bytes`
    /// instead when the export also reads the buffer (read-modify-write).
    ///
    /// # Safety
    /// If `bytes.pointer` is non-null, it points into one live allocation
    /// valid for writes of `bytes.length` bytes, and nothing else (Rust or
    /// C++, another CPU, a callback, DMA) reads or writes them until the
    /// returned borrow ends. The bytes need not be initialized.
    #[allow(
        clippy::needless_lifetimes,
        reason = "the named lifetime documents that the slice lives only for the call"
    )]
    // SAFETY: unsafe because only the caller can vouch for the memory behind
    // the pointer and its exclusivity (# Safety above); the body checks
    // everything else.
    pub unsafe fn output_bytes<'call>(
        bytes: &'call mut ForeignBytesMut,
    ) -> Result<&'call mut [MaybeUninit<u8>], ForeignBoundaryError> {
        if check_range(bytes.pointer.addr(), bytes.length)? == CheckedRange::Empty {
            return Ok(&mut []);
        }
        // SAFETY: from_raw_parts_mut is sound here because:
        // - non-null, length within isize::MAX, no wrap: check_range just above;
        // - MaybeUninit<u8> has the size and alignment of u8 (alignment 1), so
        //   the cast pointer is aligned and covers the same bytes;
        // - MaybeUninit<u8> has no validity invariant, so uninitialized bytes
        //   are valid values of it;
        // - one live allocation valid for writes, with no other access while
        //   borrowed: the caller's contract (# Safety above), stated by the
        //   facade;
        // - the slice lives no longer than the exclusive borrow of `bytes`.
        Ok(unsafe {
            core::slice::from_raw_parts_mut(bytes.pointer.cast::<MaybeUninit<u8>>(), bytes.length)
        })
    }

    /// Refuses an input overlapping a state block before either is borrowed.
    pub fn state_input_disjoint(
        state: &ForeignStateBlock,
        input: &ForeignBytes,
    ) -> Result<(), ForeignBoundaryError> {
        check_range(input.pointer.addr(), input.length)?;
        if ranges_overlap(
            state.pointer.addr(),
            state.length,
            input.pointer.addr(),
            input.length,
        )? {
            return Err(ForeignBoundaryError::Overlapping);
        }
        Ok(())
    }

    /// Refuses an output overlapping the exclusive state block.
    pub fn state_output_disjoint(
        state: &ForeignStateBlock,
        output: &ForeignBytesMut,
    ) -> Result<(), ForeignBoundaryError> {
        check_range(output.pointer.addr(), output.length)?;
        if ranges_overlap(
            state.pointer.addr(),
            state.length,
            output.pointer.addr(),
            output.length,
        )? {
            return Err(ForeignBoundaryError::Overlapping);
        }
        Ok(())
    }

    /// Host snapshot output must be separate from the read-only state view.
    #[cfg(not(target_os = "none"))]
    pub fn view_output_disjoint(
        state: &ForeignStateView,
        output: &ForeignBytesMut,
    ) -> Result<(), ForeignBoundaryError> {
        check_range(output.pointer.addr(), output.length)?;
        if ranges_overlap(
            state.pointer.addr(),
            state.length,
            output.pointer.addr(),
            output.length,
        )? {
            return Err(ForeignBoundaryError::Overlapping);
        }
        Ok(())
    }

    /// Refuses an output that shares bytes with an input of the same call,
    /// before either is converted (a `&[u8]` and a `&mut` over the same byte
    /// is undefined behaviour). This sees only the two ranges: it cannot see
    /// another CPU, a callback or DMA touching them, so the facade's
    /// exclusivity contract still stands.
    pub fn disjoint(
        input: &ForeignBytes,
        output: &ForeignBytesMut,
    ) -> Result<(), ForeignBoundaryError> {
        if ranges_overlap(
            input.pointer.addr(),
            input.length,
            output.pointer.addr(),
            output.length,
        )? {
            return Err(ForeignBoundaryError::Overlapping);
        }
        Ok(())
    }

    /// Refuses overlapping exclusive buffers before either is converted.
    /// Like `disjoint`, this proves only that the two supplied address ranges do not overlap.
    pub fn disjoint_mut(
        first: &ForeignBytesMut,
        second: &ForeignBytesMut,
    ) -> Result<(), ForeignBoundaryError> {
        if ranges_overlap(
            first.pointer.addr(),
            first.length,
            second.pointer.addr(),
            second.length,
        )? {
            return Err(ForeignBoundaryError::Overlapping);
        }
        Ok(())
    }
}

/// A zero-sized value created at the top of each pointer-bearing export.
/// Borrowing it bounds every converted reference and callback to the export's
/// own stack frame (docs/brook/unsafe-policy.md section 6).
pub struct ExportFrame {
    not_send: PhantomData<*mut ()>,
}

impl ExportFrame {
    pub fn new() -> Self {
        Self {
            not_send: PhantomData,
        }
    }
}

impl Default for ExportFrame {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::{
        CheckedRange, ExportFrame, ForeignBoundary, ForeignBoundaryError, ForeignBytes,
        ForeignBytesMut, ForeignStateBlock, ForeignStateView, check_range, ranges_overlap,
    };
    use core::mem::MaybeUninit;

    #[test]
    fn range_checks() {
        assert_eq!(check_range(0, 0), Ok(CheckedRange::Empty));
        assert_eq!(check_range(0, 1), Err(ForeignBoundaryError::NullWithLength));
        assert_eq!(check_range(0x1000, 0), Ok(CheckedRange::Bytes));
        assert_eq!(
            check_range(0x1000, isize::MAX as usize + 1),
            Err(ForeignBoundaryError::LengthTooLarge)
        );
        assert_eq!(
            check_range(usize::MAX - 3, 4),
            Err(ForeignBoundaryError::LengthTooLarge)
        );
        assert_eq!(check_range(usize::MAX - 4, 4), Ok(CheckedRange::Bytes));
    }

    /// Converts a lent pair the way an export's conversion block does and
    /// reports the slice lengths. Every caller below builds `input` and
    /// `output` either from two distinct live slices or from null pointers.
    fn convert(
        input: &ForeignBytes,
        output: &mut ForeignBytesMut,
    ) -> (
        Result<usize, ForeignBoundaryError>,
        Result<usize, ForeignBoundaryError>,
    ) {
        // SAFETY: the conversions are sound because each caller in this
        // module lends either null (only checks run, nothing is dereferenced)
        // or a live slice it keeps borrowed across this call: one initialized
        // allocation valid for its length, the two never overlap, and nothing
        // else touches them.
        unsafe {
            (
                ForeignBoundary::readable_bytes(input).map(<[u8]>::len),
                ForeignBoundary::writable_bytes(output).map(|bytes| {
                    bytes.fill(b'w');
                    bytes.len()
                }),
            )
        }
    }

    #[test]
    fn conversions_lend_the_bytes() {
        let source = *b"abc";
        let mut destination = [0_u8; 2];
        let input = ForeignBytes {
            pointer: source.as_ptr(),
            length: source.len(),
        };
        let mut output = ForeignBytesMut {
            pointer: destination.as_mut_ptr(),
            length: destination.len(),
        };
        assert!(!input.is_absent() && !output.is_absent());
        assert_eq!(convert(&input, &mut output), (Ok(3), Ok(2)));
        assert_eq!(destination, *b"ww");
    }

    #[test]
    fn null_is_empty_only_with_length_zero() {
        for (length, expected) in [(0, Ok(0)), (5, Err(ForeignBoundaryError::NullWithLength))] {
            let input = ForeignBytes {
                pointer: core::ptr::null(),
                length,
            };
            let mut output = ForeignBytesMut {
                pointer: core::ptr::null_mut(),
                length,
            };
            assert!(input.is_absent() && output.is_absent());
            assert_eq!((input.length(), output.length()), (length, length));
            assert_eq!(convert(&input, &mut output), (expected, expected));
        }
    }

    /// Lends `storage` as an output-only buffer the way an export's
    /// conversion block does, writes `fill` into every byte and returns what
    /// each write produced. Every caller passes either a live slice it keeps
    /// borrowed across this call or (`lend_null`) no buffer at all.
    fn write_output(
        storage: &mut [MaybeUninit<u8>],
        lend_null: bool,
        fill: u8,
    ) -> Result<[u8; OutputTestBytes], ForeignBoundaryError> {
        let mut output = ForeignBytesMut {
            pointer: if lend_null {
                core::ptr::null_mut()
            } else {
                storage.as_mut_ptr().cast::<u8>()
            },
            length: storage.len(),
        };
        // SAFETY: the conversion is sound because `output` is either null
        // (only the checks run, nothing is dereferenced) or covers exactly
        // `storage`, one live allocation exclusively borrowed by this
        // function, valid for writes of its length; output_bytes does not
        // need the bytes initialized.
        let bytes = unsafe { ForeignBoundary::output_bytes(&mut output) }?;
        let mut written = [0_u8; OutputTestBytes];
        for (byte, record) in bytes.iter_mut().zip(written.iter_mut()) {
            *record = *byte.write(fill);
        }
        Ok(written)
    }

    /// Size of the never-initialized storage in the output-only tests.
    const OutputTestBytes: usize = 4;

    /// API shape only: storage that was never initialized is lent, written
    /// and each write observed through the reference `MaybeUninit::write`
    /// returns. Without Miri this does not prove the absence of undefined
    /// behaviour; the soundness argument is the SAFETY comment in
    /// output_bytes.
    #[test]
    fn output_bytes_writes_uninitialized_storage() {
        let mut storage = [MaybeUninit::<u8>::uninit(); OutputTestBytes];
        assert_eq!(write_output(&mut storage, false, b'o'), Ok(*b"oooo"));
        assert_eq!(
            write_output(&mut storage, true, b'o'),
            Err(ForeignBoundaryError::NullWithLength)
        );
        assert_eq!(
            write_output(&mut [], true, b'o'),
            Ok([0_u8; OutputTestBytes])
        );
    }

    #[test]
    fn overlap_checks() {
        assert_eq!(ranges_overlap(0x1000, 4, 0x1004, 4), Ok(false));
        assert_eq!(ranges_overlap(0x1004, 4, 0x1000, 4), Ok(false));
        assert_eq!(ranges_overlap(0x1000, 5, 0x1004, 4), Ok(true));
        assert_eq!(ranges_overlap(0x1002, 1, 0x1000, 8), Ok(true));
        assert_eq!(ranges_overlap(0x1000, 0, 0x1000, 8), Ok(false));
        assert_eq!(ranges_overlap(0, 0, 0, 0), Ok(false));
        assert_eq!(
            ranges_overlap(usize::MAX, 2, 0x1000, 1),
            Err(ForeignBoundaryError::LengthTooLarge)
        );
    }

    #[test]
    fn state_buffer_disjoint_checks() {
        // Only address ranges are checked; these bytes do not form a typed state.
        let mut bytes = [0_u8; 16];
        let pointer = bytes.as_mut_ptr();
        let block = ForeignStateBlock { pointer, length: 8 };
        let view = ForeignStateView {
            pointer: pointer.cast_const(),
            length: 8,
        };
        let input = ForeignBytes {
            pointer: pointer.cast_const(),
            length: 1,
        };
        let output = ForeignBytesMut {
            pointer: pointer.wrapping_add(7),
            length: 2,
        };
        assert_eq!(
            ForeignBoundary::state_input_disjoint(&block, &input),
            Err(ForeignBoundaryError::Overlapping)
        );
        assert_eq!(
            ForeignBoundary::state_output_disjoint(&block, &output),
            Err(ForeignBoundaryError::Overlapping)
        );
        assert_eq!(
            ForeignBoundary::view_output_disjoint(&view, &output),
            Err(ForeignBoundaryError::Overlapping)
        );
        let adjacent = ForeignBytesMut {
            pointer: pointer.wrapping_add(8),
            length: 8,
        };
        let read = ForeignBytes {
            pointer: adjacent.pointer.cast_const(),
            length: adjacent.length,
        };
        assert_eq!(ForeignBoundary::state_input_disjoint(&block, &read), Ok(()));
        assert_eq!(
            ForeignBoundary::state_output_disjoint(&block, &adjacent),
            Ok(())
        );
        assert_eq!(
            ForeignBoundary::view_output_disjoint(&view, &adjacent),
            Ok(())
        );
        let invalid = ForeignBytesMut {
            pointer: core::ptr::null_mut(),
            length: 1,
        };
        let invalid_read = ForeignBytes {
            pointer: core::ptr::null(),
            length: 1,
        };
        assert_eq!(
            ForeignBoundary::state_input_disjoint(&block, &invalid_read),
            Err(ForeignBoundaryError::NullWithLength)
        );
        assert_eq!(
            ForeignBoundary::state_output_disjoint(&block, &invalid),
            Err(ForeignBoundaryError::NullWithLength)
        );
        assert_eq!(
            ForeignBoundary::view_output_disjoint(&view, &invalid),
            Err(ForeignBoundaryError::NullWithLength)
        );
    }

    #[test]
    fn disjoint_refuses_shared_bytes() {
        let mut storage = [0_u8; 8];
        let base = storage.as_mut_ptr();
        let input = ForeignBytes {
            pointer: base.cast_const(),
            length: 4,
        };
        let separate = ForeignBytesMut {
            pointer: base.wrapping_add(4),
            length: 4,
        };
        let shared = ForeignBytesMut {
            pointer: base.wrapping_add(3),
            length: 4,
        };
        assert_eq!(ForeignBoundary::disjoint(&input, &separate), Ok(()));
        assert_eq!(
            ForeignBoundary::disjoint(&input, &shared),
            Err(ForeignBoundaryError::Overlapping)
        );
    }

    #[test]
    fn disjoint_mut_refuses_shared_bytes() {
        let mut storage = [0_u8; 8];
        let base = storage.as_mut_ptr();
        let first = ForeignBytesMut {
            pointer: base,
            length: 4,
        };
        let adjacent = ForeignBytesMut {
            pointer: base.wrapping_add(4),
            length: 4,
        };
        let partial = ForeignBytesMut {
            pointer: base.wrapping_add(3),
            length: 4,
        };
        let empty = ForeignBytesMut {
            pointer: base,
            length: 0,
        };
        let wrapping = ForeignBytesMut {
            pointer: core::ptr::without_provenance_mut(usize::MAX),
            length: 2,
        };
        assert_eq!(ForeignBoundary::disjoint_mut(&first, &adjacent), Ok(()));
        assert_eq!(ForeignBoundary::disjoint_mut(&adjacent, &first), Ok(()));
        assert_eq!(ForeignBoundary::disjoint_mut(&first, &empty), Ok(()));
        for (left, right) in [(&first, &partial), (&partial, &first), (&first, &first)] {
            assert_eq!(
                ForeignBoundary::disjoint_mut(left, right),
                Err(ForeignBoundaryError::Overlapping)
            );
        }
        assert_eq!(
            ForeignBoundary::disjoint_mut(&first, &wrapping),
            Err(ForeignBoundaryError::LengthTooLarge)
        );
    }

    #[test]
    fn export_frame_is_zero_sized() {
        assert_eq!(core::mem::size_of::<ExportFrame>(), 0);
        let _frame = ExportFrame::default();
    }
}
