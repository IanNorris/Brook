//! Export of the static `_S5` reader, for the C++ facade src/kernel/src/rust_facade/AcpiS5Aml.h. The
//! AML body is lent by C++ as `ForeignBytes`, read only, with its exact length; the results the C++
//! wrote through out-parameters come back by value in one struct.
//!
//! A buffer the boundary refuses (null with a length, an impossible length) is answered like a
//! missing table: unsupported.
#![deny(unsafe_code)]

use crate::firmware::acpi_machine_language::AcpiS5Aml::{AcpiS5Result, StaticS5, read_static_s5};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes};

/// The search result. `type_a` and `type_b` are meaningful only when `result` is `Found`;
/// `failure_offset` and `used_region_references` are always set (zero and false when not
/// applicable), as the C++ wrote them on every call that asked for them.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AcpiStaticS5Outcome {
    pub failure_offset: u32,
    pub used_region_references: bool,
    pub type_a: u8,
    pub type_b: u8,
    pub result: AcpiS5Result,
}

/// Finds the static `_S5` sleep types in the AML body `aml`. `use_region_references` non-zero
/// lets region operands name fields (the C++ passed a `usedRegionReferences` pointer).
///
/// # Safety
/// `aml` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it points
/// into one live allocation readable for `aml.length` initialized bytes, and nothing writes those
/// bytes until this function returns. A null pointer is a missing table.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the AML body its caller validated, with the caller's size.
// FACADE: src/kernel/src/rust_facade/AcpiS5Aml.h#AcpiReadStaticS5
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_firmware_acpi_s5_aml_read_static_s5(
    aml: ForeignBytes,
    use_region_references: u8,
) -> AcpiStaticS5Outcome {
    let absent = aml.is_absent();
    // SAFETY: readable_bytes is sound here because:
    // - validity for aml.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below, which lends the
    //   table its own caller owns and is blocked on;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `aml`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/AcpiS5Aml.h#AcpiReadStaticS5
    let Ok(table) = (unsafe { ForeignBoundary::readable_bytes(&aml) }) else {
        return outcome(read_static_s5(None, use_region_references != 0));
    };
    outcome(read_static_s5(
        (!absent).then_some(table),
        use_region_references != 0,
    ))
}

fn outcome(found: StaticS5) -> AcpiStaticS5Outcome {
    AcpiStaticS5Outcome {
        failure_offset: found.failure_offset,
        used_region_references: found.used_region_references,
        type_a: found.type_a,
        type_b: found.type_b,
        result: found.result,
    }
}
