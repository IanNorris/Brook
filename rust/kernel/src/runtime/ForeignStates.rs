//! The sealed state-block boundary (unsafe-policy.md §7). A C++ owner lends
//! its constant-initialized storage under its existing lock for one call.
//! Only the raw tag is inspected before forming a typed borrow.

use core::mem::{align_of, needs_drop, size_of};

use super::ForeignBoundary::{ForeignBoundary, ForeignBoundaryError};
use crate::networking::address_resolution::ArpNeighborTable::ArpTable;

#[repr(C)]
#[derive(Debug)]
pub struct ForeignStateBlock {
    pub(crate) pointer: *mut u8,
    pub(crate) length: usize,
}

#[repr(C)]
#[derive(Debug)]
pub struct ForeignStateView {
    pub(crate) pointer: *const u8,
    pub(crate) length: usize,
}

mod sealed {
    pub trait Sealed {}
}

/// # Safety
/// The implementing type has no drop glue, live pointers or references, and
/// an all-zero object representation is a valid, semantically empty value.
/// Changes to representation require a new LayoutRevision.
// SAFETY: implementors vouch for the zero-valid and pointer-free layout so
// the state conversions need no temporary constructed Rust value.
pub unsafe trait ForeignStateType: sealed::Sealed {
    const StateTypeLiteral: u32;
    const LayoutRevision: u32;
}

#[repr(C)]
struct ForeignState<T> {
    tag: u64,
    value: T,
}

impl sealed::Sealed for ArpTable {}
// SAFETY: ArpTable is repr(C) and contains arrays of entries and slots,
// integer addresses/counters, byte arrays, bools valid at zero, the zero
// ArpNeighborState::Free variant, zero-valued Milliseconds, an opaque usize
// context token never dereferenced, and a zero-sized PhantomData. Zero state
// is empty and unbound to either shape. No pointers, references or drop glue.
unsafe impl ForeignStateType for ArpTable {
    const StateTypeLiteral: u32 = 0x41525031; // "ARP1"
    const LayoutRevision: u32 = 1;
}

/// C++ allocates precisely this much storage, with this alignment. Pin the
/// complete layout so the foreign block cannot shrink or silently change.
pub const ArpStateBytes: usize = 28552;
pub const ArpStateAlignment: usize = 8;
const _: () = assert!(size_of::<ForeignState<ArpTable>>() == ArpStateBytes);
const _: () = assert!(align_of::<ForeignState<ArpTable>>() == ArpStateAlignment);
const _: () = assert!(!needs_drop::<ArpTable>());

const TagTypeShift: u32 = 32;
fn state_tag<T: ForeignStateType>() -> u64 {
    (u64::from(T::StateTypeLiteral) << TagTypeShift) | u64::from(T::LayoutRevision)
}

fn check_block<T: ForeignStateType>(
    address: usize,
    length: usize,
) -> Result<(), ForeignBoundaryError> {
    if address == 0
        || length != size_of::<ForeignState<T>>()
        || length > isize::MAX as usize
        || address.checked_add(length).is_none()
    {
        return Err(ForeignBoundaryError::InvalidStateStorage);
    }
    if !address.is_multiple_of(align_of::<ForeignState<T>>()) {
        return Err(ForeignBoundaryError::InvalidStateStorage);
    }
    Ok(())
}

impl ForeignBoundary {
    /// # Safety
    /// If the numeric layout checks pass, storage designates one exclusive
    /// live allocation with an initialized raw tag word. A zero tag means
    /// untouched zero storage; a matching tag means T is valid and has been
    /// modified only by Rust. A different tag is refused before accessing T.
    /// The facade owns the allocation and holds the serializing lock; no
    /// other access occurs until the returned borrow ends.
    // SAFETY: only the owner and the facade contract can vouch for this
    // storage and its exclusive lifetime; the tag and layout are checked.
    pub unsafe fn exclusive_state<T: ForeignStateType>(
        storage: &mut ForeignStateBlock,
    ) -> Result<&mut T, ForeignBoundaryError> {
        check_block::<T>(storage.pointer.addr(), storage.length)?;
        let pointer = storage.pointer.cast::<ForeignState<T>>();
        // SAFETY: the numeric checks establish alignment and range; the
        // caller guarantees a live allocation and initialized first u64.
        // There is no typed T borrow yet.
        let tag = unsafe { storage.pointer.cast::<u64>().read() };
        let expected = state_tag::<T>();
        if tag != 0 && tag != expected {
            return Err(ForeignBoundaryError::StateNotInitialized);
        }
        if tag == 0 {
            // SAFETY: tag zero means the owner's untouched all-zero block;
            // this is already a valid empty T by the sealed trait. The sole
            // owner under the lock publishes the tag last without copying T.
            unsafe { storage.pointer.cast::<u64>().write(expected) };
        }
        // SAFETY: size, alignment and tag were checked. The sealed trait
        // permits zero, and the caller guarantees all subsequent values come
        // from Rust, with unique ownership throughout this borrow of storage.
        Ok(unsafe { &mut (*pointer).value })
    }

    /// # Safety
    /// If the numeric layout checks pass, storage designates one live
    /// allocation with an initialized raw tag word. A zero tag means
    /// untouched zero storage; a matching tag means valid T. A different tag
    /// is refused before accessing T. The facade holds the serializing lock
    /// and no writer accesses or frees it while the returned borrow lives.
    // SAFETY: the caller vouches for allocation, initialization and the lock;
    // the conversion checks representation size, alignment and tag.
    pub unsafe fn shared_state<T: ForeignStateType>(
        storage: &ForeignStateView,
    ) -> Result<&T, ForeignBoundaryError> {
        check_block::<T>(storage.pointer.addr(), storage.length)?;
        let pointer = storage.pointer.cast::<ForeignState<T>>();
        // SAFETY: numeric layout checks establish alignment and range; the
        // facade ensures a live allocation and initialized readable tag.
        let tag = unsafe { storage.pointer.cast::<u64>().read() };
        if tag != 0 && tag != state_tag::<T>() {
            return Err(ForeignBoundaryError::StateNotInitialized);
        }
        // SAFETY: the tag permits the sealed zero or previously initialized
        // representation, and the facade holds the lock for the shared view.
        Ok(unsafe { &(*pointer).value })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::networking::address_resolution::ArpNeighborTable::{ArpNeighborStats, ArpShape};
    use core::mem::offset_of;

    #[test]
    fn state_tags_are_nonzero_and_unique() {
        // Keep this list in sync with the sealed ForeignStateType implementations above.
        let tags = [state_tag::<ArpTable>()];
        for (index, tag) in tags.iter().enumerate() {
            assert_ne!(*tag, 0);
            assert!(!tags[..index].contains(tag));
        }
    }

    #[test]
    fn layout_tag_and_zero_state() {
        assert_eq!(state_tag::<ArpTable>(), 0x4152503100000001);
        assert_eq!(offset_of!(ForeignState<ArpTable>, tag), 0);
        assert_eq!(offset_of!(ForeignState<ArpTable>, value), 8);
        // Heap only in the host test: the kernel's owner is BSS.
        let mut words = std::vec![0_u64; ArpStateBytes / size_of::<u64>()];
        let view = ForeignStateView {
            pointer: words.as_ptr().cast(),
            length: ArpStateBytes,
        };
        // SAFETY: untouched zeroed aligned words, no writers while the view lives.
        let result = unsafe { ForeignBoundary::shared_state::<ArpTable>(&view) };
        assert!(result.is_ok());
        if let Ok(table) = result {
            assert_eq!(table.count(ArpShape::Large), 0);
            assert_eq!(table.stats(), ArpNeighborStats::default());
        }
        assert_eq!(words[0], 0);
        let mut block = ForeignStateBlock {
            pointer: words.as_mut_ptr().cast(),
            length: ArpStateBytes,
        };
        // SAFETY: this is the sole mutable borrow of the same initialized aligned words.
        let result = unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut block) };
        assert!(result.is_ok());
        if let Ok(table) = result {
            assert!(table.bind_shape(ArpShape::Small));
        }
        assert_eq!(words[0], state_tag::<ArpTable>());
        let view = ForeignStateView {
            pointer: words.as_ptr().cast(),
            length: ArpStateBytes,
        };
        // SAFETY: the first borrow ended; the buffer contains a valid tagged table.
        let result = unsafe { ForeignBoundary::shared_state::<ArpTable>(&view) };
        assert!(result.is_ok());
        if let Ok(table) = result {
            assert!(table.matches_shape(ArpShape::Small));
            assert!(!table.matches_shape(ArpShape::Large));
        }
        words[0] = 7;
        let mut block = ForeignStateBlock {
            pointer: words.as_mut_ptr().cast(),
            length: ArpStateBytes,
        };
        // SAFETY: only the initialized raw tag is inspected before rejection;
        // this buffer is otherwise live, correctly sized, and exclusive.
        let result = unsafe { ForeignBoundary::exclusive_state::<ArpTable>(&mut block) };
        assert!(matches!(
            result,
            Err(ForeignBoundaryError::StateNotInitialized)
        ));
        let view = ForeignStateView {
            pointer: words.as_ptr().cast(),
            length: ArpStateBytes,
        };
        // SAFETY: the raw tag is initialized and read-only; rejection precedes typed access.
        let result = unsafe { ForeignBoundary::shared_state::<ArpTable>(&view) };
        assert!(matches!(
            result,
            Err(ForeignBoundaryError::StateNotInitialized)
        ));
        assert!(check_block::<ArpTable>(0, ArpStateBytes).is_err());
        assert!(check_block::<ArpTable>(words.as_ptr().addr(), ArpStateBytes - 1).is_err());
        assert!(check_block::<ArpTable>(words.as_ptr().addr() + 1, ArpStateBytes).is_err());
        assert!(check_block::<ArpTable>(usize::MAX - 7, ArpStateBytes).is_err());
    }
}
