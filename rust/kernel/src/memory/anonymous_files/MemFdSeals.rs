//! Policy arithmetic for anonymous file seals and mapping leases. The owning C++ memfd lock
//! serializes state changes; no I/O, mapping, or file storage is owned here.
//! Concept: docs/os-concepts/memfd-seals.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::ByteCount;

pub const MemFdSealSeal: u32 = 1;
pub const MemFdSealShrink: u32 = 2;
pub const MemFdSealGrow: u32 = 4;
pub const MemFdSealWrite: u32 = 8;
const AllSeals: u32 = MemFdSealSeal | MemFdSealShrink | MemFdSealGrow | MemFdSealWrite;
pub const MemFdWritableProtection: u32 = 2;

const Success: i32 = 0;
const OperationNotPermitted: i32 = -1;
pub const MemFdInvalidArgument: i32 = -22;
const ResourceBusy: i32 = -16;
const MappingCountOverflow: i32 = -75;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemFdSealState {
    pub bits: u32,
    pub mappings: u64,
}

const StateBytes: usize = 16;
const _: () = assert!(size_of::<MemFdSealState>() == StateBytes);

impl MemFdSealState {
    fn valid(&self) -> bool {
        self.bits & !AllSeals == 0
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemFdSealOutcome {
    pub state: MemFdSealState,
    pub result: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemFdMappingOutcome {
    pub state: MemFdSealState,
    pub maximum: u32,
    pub result: i32,
}

/// Publish all requested seals only when the complete addition is admissible.
pub fn add_seals(mut state: MemFdSealState, additions: u64, writable: bool) -> MemFdSealOutcome {
    let result = if !state.valid() {
        MemFdInvalidArgument
    } else if !writable {
        OperationNotPermitted
    } else if additions & !u64::from(AllSeals) != 0 {
        MemFdInvalidArgument
    } else if state.bits & MemFdSealSeal != 0 {
        OperationNotPermitted
    } else if additions & u64::from(MemFdSealWrite) != 0
        && state.bits & MemFdSealWrite == 0
        && state.mappings != 0
    {
        ResourceBusy
    } else {
        state.bits |= additions as u32;
        Success
    };
    MemFdSealOutcome { state, result }
}

/// Refuse writes for the write seal, or a write that extends a grow-sealed file.
pub fn sealed_write(state: MemFdSealState, size: ByteCount, end: ByteCount) -> MemFdSealOutcome {
    let result = if !state.valid() {
        MemFdInvalidArgument
    } else if state.bits & MemFdSealWrite != 0 || (state.bits & MemFdSealGrow != 0 && end > size) {
        OperationNotPermitted
    } else {
        Success
    };
    MemFdSealOutcome { state, result }
}

/// Refuse sealed resize directions, then refuse shrinking while any mapping lease remains.
pub fn sealed_resize(
    state: MemFdSealState,
    old_size: ByteCount,
    new_size: ByteCount,
) -> MemFdSealOutcome {
    let result = if !state.valid() {
        MemFdInvalidArgument
    } else if (new_size < old_size && state.bits & MemFdSealShrink != 0)
        || (new_size > old_size && state.bits & MemFdSealGrow != 0)
    {
        OperationNotPermitted
    } else if new_size < old_size && state.mappings != 0 {
        ResourceBusy
    } else {
        Success
    };
    MemFdSealOutcome { state, result }
}

/// Admit one mapping and, for a shared mapping of a write-sealed file, remove maximum write
/// permission. Failure does not change either the lease count or the permission mask.
pub fn admit_mapping(
    mut state: MemFdSealState,
    shared: bool,
    protection: u32,
    mut maximum: u32,
) -> MemFdMappingOutcome {
    let result = if !state.valid() {
        MemFdInvalidArgument
    } else if shared
        && protection & MemFdWritableProtection != 0
        && state.bits & MemFdSealWrite != 0
    {
        OperationNotPermitted
    } else if let Some(mappings) = state.mappings.checked_add(1) {
        if shared && state.bits & MemFdSealWrite != 0 {
            maximum &= !MemFdWritableProtection;
        }
        state.mappings = mappings;
        Success
    } else {
        MappingCountOverflow
    };
    MemFdMappingOutcome {
        state,
        maximum,
        result,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const Small: ByteCount = ByteCount::new(10);
    const Smaller: ByteCount = ByteCount::new(5);
    const Larger: ByteCount = ByteCount::new(15);
    const ReadWriteMask: u32 = 7;

    #[test]
    fn additions_observe_order_and_publish_as_one_state() {
        let state = MemFdSealState {
            bits: 0,
            mappings: 1,
        };
        let refused = add_seals(state, u64::from(AllSeals), true);
        assert_eq!((refused.result, refused.state), (ResourceBusy, state));
        assert_eq!(
            add_seals(state, u64::from(AllSeals) + 1, true).result,
            MemFdInvalidArgument
        );
        assert_eq!(
            add_seals(state, u64::MAX, false).result,
            OperationNotPermitted
        );
        let sealed = MemFdSealState {
            bits: MemFdSealSeal,
            mappings: 0,
        };
        assert_eq!(add_seals(sealed, 0, true).result, OperationNotPermitted);
        let first = add_seals(
            MemFdSealState {
                bits: 0,
                mappings: 0,
            },
            u64::from(MemFdSealWrite),
            true,
        );
        assert_eq!(first.result, Success);
        assert_eq!(first.state.bits, MemFdSealWrite);
        let mapped = MemFdSealState {
            mappings: 1,
            ..first.state
        };
        assert_eq!(
            add_seals(mapped, u64::from(MemFdSealWrite), true),
            MemFdSealOutcome {
                state: mapped,
                result: Success
            }
        );
    }

    #[test]
    fn writes_and_resize_follow_the_sealed_direction_and_mapping_lease() {
        for bits in 0..=AllSeals {
            let state = MemFdSealState { bits, mappings: 0 };
            assert_eq!(
                sealed_write(state, Small, Smaller).result,
                if bits & MemFdSealWrite != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_write(state, Small, Larger).result,
                if bits & (MemFdSealGrow | MemFdSealWrite) != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_resize(state, Small, Smaller).result,
                if bits & MemFdSealShrink != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_resize(state, Small, Larger).result,
                if bits & MemFdSealGrow != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(sealed_resize(state, Small, Small).result, Success);
        }
        let mapped = MemFdSealState {
            bits: 0,
            mappings: 1,
        };
        assert_eq!(sealed_resize(mapped, Small, Smaller).result, ResourceBusy);
    }

    #[test]
    fn mapping_updates_count_and_maximum_only_on_success() {
        let sealed = MemFdSealState {
            bits: MemFdSealWrite,
            mappings: 0,
        };
        let refused = admit_mapping(sealed, true, MemFdWritableProtection, ReadWriteMask);
        assert_eq!(
            refused,
            MemFdMappingOutcome {
                state: sealed,
                maximum: ReadWriteMask,
                result: OperationNotPermitted
            }
        );
        let admitted = admit_mapping(sealed, true, 1, ReadWriteMask);
        assert_eq!(admitted.state.mappings, 1);
        assert_eq!(admitted.maximum, ReadWriteMask & !MemFdWritableProtection);
        assert_eq!(admitted.result, Success);
        assert_eq!(
            admit_mapping(sealed, false, MemFdWritableProtection, ReadWriteMask).maximum,
            ReadWriteMask
        );
        let exhausted = MemFdSealState {
            bits: 0,
            mappings: u64::MAX,
        };
        assert_eq!(
            admit_mapping(exhausted, false, 1, ReadWriteMask),
            MemFdMappingOutcome {
                state: exhausted,
                maximum: ReadWriteMask,
                result: MappingCountOverflow
            }
        );
    }

    #[test]
    fn unknown_state_bits_are_refused_without_changing_state() {
        let state = MemFdSealState {
            bits: AllSeals + 1,
            mappings: 1,
        };
        let expected = MemFdSealOutcome {
            state,
            result: MemFdInvalidArgument,
        };
        assert_eq!(add_seals(state, 0, true), expected);
        assert_eq!(sealed_write(state, Small, Small), expected);
        assert_eq!(sealed_resize(state, Small, Small), expected);
        assert_eq!(
            admit_mapping(state, false, 1, ReadWriteMask),
            MemFdMappingOutcome {
                state,
                maximum: ReadWriteMask,
                result: MemFdInvalidArgument
            }
        );
    }
}
