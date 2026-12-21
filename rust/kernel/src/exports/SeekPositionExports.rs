//! By-value FFI for the signed file-position calculation.
#![deny(unsafe_code)]
use crate::file_systems::file_descriptors::SeekPosition::seek_position;
use brook_shared::units::ByteCount::ByteCount;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SeekPositionOutcome {
    pub position: ByteCount,
    pub succeeded: bool,
}

// SAFETY: only the attribute publishing a unique unmangled name is unsafe. The function
// receives and returns values only, with no borrowed or retained state.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_file_systems_seek_position(
    base: ByteCount,
    delta: i64,
) -> SeekPositionOutcome {
    let position = seek_position(base, delta);
    SeekPositionOutcome {
        position: position.unwrap_or(ByteCount::new(0)),
        succeeded: position.is_some(),
    }
}
