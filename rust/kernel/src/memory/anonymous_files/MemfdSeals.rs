//! Policy arithmetic for anonymous file seals and mapping leases. The owning C++ memfd lock
//! serializes state changes; no I/O, mapping, or file storage is owned here.
//! Concept: docs/os-concepts/memfd-seals.md.
#![forbid(unsafe_code)]

use brook_shared::units::ByteCount::ByteCount;

pub const MemfdSealSeal: u32 = 1;
pub const MemfdSealShrink: u32 = 2;
pub const MemfdSealGrow: u32 = 4;
pub const MemfdSealWrite: u32 = 8;
const AllSeals: u32 = MemfdSealSeal | MemfdSealShrink | MemfdSealGrow | MemfdSealWrite;
pub const MemfdWritableProtection: u32 = 2;

const Success: i32 = 0;
const OperationNotPermitted: i32 = -1;
pub const MemfdInvalidArgument: i32 = -22;
const ResourceBusy: i32 = -16;
const MappingCountOverflow: i32 = -75;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemfdSealState {
    pub bits: u32,
    pub mappings: u64,
}

const StateBytes: usize = 16;
const _: () = assert!(size_of::<MemfdSealState>() == StateBytes);

impl MemfdSealState {
    fn valid(&self) -> bool {
        self.bits & !AllSeals == 0
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemfdSealOutcome {
    pub state: MemfdSealState,
    pub result: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemfdMappingOutcome {
    pub state: MemfdSealState,
    pub maximum: u32,
    pub result: i32,
}

/// Publish all requested seals only when the complete addition is admissible.
pub fn add_seals(mut state: MemfdSealState, additions: u64, writable: bool) -> MemfdSealOutcome {
    let result = if !state.valid() {
        MemfdInvalidArgument
    } else if !writable {
        OperationNotPermitted
    } else if additions & !u64::from(AllSeals) != 0 {
        MemfdInvalidArgument
    } else if state.bits & MemfdSealSeal != 0 {
        OperationNotPermitted
    } else if additions & u64::from(MemfdSealWrite) != 0
        && state.bits & MemfdSealWrite == 0
        && state.mappings != 0
    {
        ResourceBusy
    } else {
        state.bits |= additions as u32;
        Success
    };
    MemfdSealOutcome { state, result }
}

/// Refuse writes for the write seal, or a write that extends a grow-sealed file.
pub fn sealed_write(state: MemfdSealState, size: ByteCount, end: ByteCount) -> MemfdSealOutcome {
    let result = if !state.valid() {
        MemfdInvalidArgument
    } else if state.bits & MemfdSealWrite != 0 || (state.bits & MemfdSealGrow != 0 && end > size) {
        OperationNotPermitted
    } else {
        Success
    };
    MemfdSealOutcome { state, result }
}

/// Refuse sealed resize directions, then refuse shrinking while any mapping lease remains.
pub fn sealed_resize(
    state: MemfdSealState,
    old_size: ByteCount,
    new_size: ByteCount,
) -> MemfdSealOutcome {
    let result = if !state.valid() {
        MemfdInvalidArgument
    } else if (new_size < old_size && state.bits & MemfdSealShrink != 0)
        || (new_size > old_size && state.bits & MemfdSealGrow != 0)
    {
        OperationNotPermitted
    } else if new_size < old_size && state.mappings != 0 {
        ResourceBusy
    } else {
        Success
    };
    MemfdSealOutcome { state, result }
}

/// Admit one mapping and, for a shared mapping of a write-sealed file, remove maximum write
/// permission. Failure does not change either the lease count or the permission mask.
pub fn admit_mapping(
    mut state: MemfdSealState,
    shared: bool,
    protection: u32,
    mut maximum: u32,
) -> MemfdMappingOutcome {
    let result = if !state.valid() {
        MemfdInvalidArgument
    } else if shared
        && protection & MemfdWritableProtection != 0
        && state.bits & MemfdSealWrite != 0
    {
        OperationNotPermitted
    } else if let Some(mappings) = state.mappings.checked_add(1) {
        if shared && state.bits & MemfdSealWrite != 0 {
            maximum &= !MemfdWritableProtection;
        }
        state.mappings = mappings;
        Success
    } else {
        MappingCountOverflow
    };
    MemfdMappingOutcome {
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
        let state = MemfdSealState {
            bits: 0,
            mappings: 1,
        };
        let refused = add_seals(state, u64::from(AllSeals), true);
        assert_eq!((refused.result, refused.state), (ResourceBusy, state));
        assert_eq!(
            add_seals(state, u64::from(AllSeals) + 1, true).result,
            MemfdInvalidArgument
        );
        assert_eq!(
            add_seals(state, u64::MAX, false).result,
            OperationNotPermitted
        );
        let sealed = MemfdSealState {
            bits: MemfdSealSeal,
            mappings: 0,
        };
        assert_eq!(add_seals(sealed, 0, true).result, OperationNotPermitted);
        let first = add_seals(
            MemfdSealState {
                bits: 0,
                mappings: 0,
            },
            u64::from(MemfdSealWrite),
            true,
        );
        assert_eq!(first.result, Success);
        assert_eq!(first.state.bits, MemfdSealWrite);
        let mapped = MemfdSealState {
            mappings: 1,
            ..first.state
        };
        assert_eq!(
            add_seals(mapped, u64::from(MemfdSealWrite), true),
            MemfdSealOutcome {
                state: mapped,
                result: Success
            }
        );
    }

    #[test]
    fn writes_and_resize_follow_the_sealed_direction_and_mapping_lease() {
        for bits in 0..=AllSeals {
            let state = MemfdSealState { bits, mappings: 0 };
            assert_eq!(
                sealed_write(state, Small, Smaller).result,
                if bits & MemfdSealWrite != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_write(state, Small, Larger).result,
                if bits & (MemfdSealGrow | MemfdSealWrite) != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_resize(state, Small, Smaller).result,
                if bits & MemfdSealShrink != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(
                sealed_resize(state, Small, Larger).result,
                if bits & MemfdSealGrow != 0 {
                    OperationNotPermitted
                } else {
                    Success
                }
            );
            assert_eq!(sealed_resize(state, Small, Small).result, Success);
        }
        let mapped = MemfdSealState {
            bits: 0,
            mappings: 1,
        };
        assert_eq!(sealed_resize(mapped, Small, Smaller).result, ResourceBusy);
    }

    #[test]
    fn mapping_updates_count_and_maximum_only_on_success() {
        let sealed = MemfdSealState {
            bits: MemfdSealWrite,
            mappings: 0,
        };
        let refused = admit_mapping(sealed, true, MemfdWritableProtection, ReadWriteMask);
        assert_eq!(
            refused,
            MemfdMappingOutcome {
                state: sealed,
                maximum: ReadWriteMask,
                result: OperationNotPermitted
            }
        );
        let admitted = admit_mapping(sealed, true, 1, ReadWriteMask);
        assert_eq!(admitted.state.mappings, 1);
        assert_eq!(admitted.maximum, ReadWriteMask & !MemfdWritableProtection);
        assert_eq!(admitted.result, Success);
        assert_eq!(
            admit_mapping(sealed, false, MemfdWritableProtection, ReadWriteMask).maximum,
            ReadWriteMask
        );
        let exhausted = MemfdSealState {
            bits: 0,
            mappings: u64::MAX,
        };
        assert_eq!(
            admit_mapping(exhausted, false, 1, ReadWriteMask),
            MemfdMappingOutcome {
                state: exhausted,
                maximum: ReadWriteMask,
                result: MappingCountOverflow
            }
        );
    }

    #[test]
    fn unknown_state_bits_are_refused_without_changing_state() {
        let state = MemfdSealState {
            bits: AllSeals + 1,
            mappings: 1,
        };
        let expected = MemfdSealOutcome {
            state,
            result: MemfdInvalidArgument,
        };
        assert_eq!(add_seals(state, 0, true), expected);
        assert_eq!(sealed_write(state, Small, Small), expected);
        assert_eq!(sealed_resize(state, Small, Small), expected);
        assert_eq!(
            admit_mapping(state, false, 1, ReadWriteMask),
            MemfdMappingOutcome {
                state,
                maximum: ReadWriteMask,
                result: MemfdInvalidArgument
            }
        );
    }
}
