//! By-value FFI for the memfd seal and mapping lease policy.
#![deny(unsafe_code)]

use crate::memory::anonymous_files::MemfdSeals::{
    MemfdMappingOutcome, MemfdSealOutcome, MemfdSealState, add_seals, admit_mapping, sealed_resize,
    sealed_write,
};
use brook_shared::units::ByteCount::ByteCount;

// SAFETY: the only unsafe item is the attribute publishing a unique unmangled name.
// The call takes and returns plain values, with the inbound flag interpreted as a byte.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_memory_memfd_add_seals(
    state: MemfdSealState,
    additions: u64,
    writable: u8,
) -> MemfdSealOutcome {
    add_seals(state, additions, writable != 0)
}

// SAFETY: the attribute publishes a unique unmangled name; no borrowed or retained state.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_memory_memfd_sealed_write(
    state: MemfdSealState,
    size: ByteCount,
    end: ByteCount,
) -> MemfdSealOutcome {
    sealed_write(state, size, end)
}

// SAFETY: the attribute publishes a unique unmangled name; no borrowed or retained state.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_memory_memfd_sealed_resize(
    state: MemfdSealState,
    old_size: ByteCount,
    new_size: ByteCount,
) -> MemfdSealOutcome {
    sealed_resize(state, old_size, new_size)
}

// SAFETY: the attribute publishes a unique unmangled name. All parameters and results are
// plain values, with the inbound flag interpreted as a byte and no borrowed state.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_memory_memfd_admit_mapping(
    state: MemfdSealState,
    shared: u8,
    protection: u32,
    maximum: u32,
) -> MemfdMappingOutcome {
    admit_mapping(state, shared != 0, protection, maximum)
}
