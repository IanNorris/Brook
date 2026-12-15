//! Byte buffers lent by C++ for one call, and the only conversions from their
//! raw pointers to Rust slices (docs/brook/unsafe-policy.md section 4).
//!
//! What is checked here: null only with length 0, length within isize::MAX,
//! no address wrap. What the facade states and review checks: the range is one
//! live allocation, fully initialized, not written by anyone else during the
//! borrow, and not overlapping another buffer of the same call.

use core::marker::PhantomData;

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
        ForeignBytesMut, check_range,
    };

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

    /// Lends `source` and `destination` the way a facade does, converts both
    /// and copies through the slices.
    fn lend_and_copy(source: &[u8], destination: &mut [u8]) -> Result<usize, ForeignBoundaryError> {
        let input = ForeignBytes {
            pointer: source.as_ptr(),
            length: source.len(),
        };
        let mut output = ForeignBytesMut {
            pointer: destination.as_mut_ptr(),
            length: destination.len(),
        };
        // SAFETY: both buffers are live slices borrowed for this whole
        // function, so each is one allocation of initialized bytes valid for
        // its length; they are distinct borrows, so they do not overlap and
        // nothing else touches them.
        let (readable, writable) = unsafe {
            (
                ForeignBoundary::readable_bytes(&input)?,
                ForeignBoundary::writable_bytes(&mut output)?,
            )
        };
        let copied = readable.len().min(writable.len());
        writable[..copied].copy_from_slice(&readable[..copied]);
        Ok(copied)
    }

    #[test]
    fn conversions_lend_the_bytes() {
        let mut destination = [0_u8; 4];
        assert_eq!(lend_and_copy(b"abc", &mut destination), Ok(3));
        assert_eq!(&destination, b"abc\0");
        assert_eq!(lend_and_copy(b"", &mut destination), Ok(0));
    }

    /// Null buffers never reach from_raw_parts: these are refused or empty
    /// before any dereference, so no borrowed memory is needed.
    fn convert_null(
        input_length: usize,
        output_length: usize,
    ) -> (
        Result<usize, ForeignBoundaryError>,
        Result<usize, ForeignBoundaryError>,
    ) {
        let input = ForeignBytes {
            pointer: core::ptr::null(),
            length: input_length,
        };
        let mut output = ForeignBytesMut {
            pointer: core::ptr::null_mut(),
            length: output_length,
        };
        assert!(input.is_absent() && output.is_absent());
        assert_eq!(
            (input.length(), output.length()),
            (input_length, output_length)
        );
        // SAFETY: both pointers are null, so the conversions only run their
        // checks and dereference nothing.
        unsafe {
            (
                ForeignBoundary::readable_bytes(&input).map(<[u8]>::len),
                ForeignBoundary::writable_bytes(&mut output).map(|bytes| bytes.len()),
            )
        }
    }

    #[test]
    fn null_is_empty_only_with_length_zero() {
        assert_eq!(convert_null(0, 0), (Ok(0), Ok(0)));
        assert_eq!(
            convert_null(1, 2),
            (
                Err(ForeignBoundaryError::NullWithLength),
                Err(ForeignBoundaryError::NullWithLength)
            )
        );
    }

    #[test]
    fn export_frame_is_zero_sized() {
        assert_eq!(core::mem::size_of::<ExportFrame>(), 0);
        let _frame = ExportFrame::default();
    }
}
