#pragma once
// C++ facade for the static _S5 reader, implemented in Rust
// (rust/kernel/src/firmware/acpi_machine_language/AcpiS5Aml.rs, export in
// rust/kernel/src/exports/AcpiS5AmlExports.rs). Until the cutover (M2, with acpi.cpp) the C++ original
// in acpi_s5_aml.h stays, so the facade lives in brook::rust_facade; the cutover deletes the original
// and adds `using rust_facade::AcpiReadStaticS5;` to namespace brook.
//
// Contract (the export's # Safety): `aml` is readable for `size` bytes and nobody writes them during
// the call; the caller owns the table and is blocked here. Null `aml`, or a size over the 1 MiB
// limit, is lent as nothing, which Rust answers as unsupported, as the original did without reading.
// `usedRegionReferences` non-null turns on the region-reference pass, as in the original; every
// out-parameter is written exactly when the original wrote it (typeA and typeB only for Found).
#include <stddef.h>
#include <stdint.h>

#include "acpi_s5_aml.h"
#include "brook_rust.h"

namespace brook::rust_facade {

// The Rust outcome enum carries the C++ AcpiS5Result numbers; a renumbering on either side fails the build.
static_assert(static_cast<int32_t>(BrookRustAcpiS5Result_Absent) == static_cast<int32_t>(brook::AcpiS5Result::Absent),
              "AcpiS5Result::Absent must stay 0");
static_assert(static_cast<int32_t>(BrookRustAcpiS5Result_Found) == static_cast<int32_t>(brook::AcpiS5Result::Found),
              "AcpiS5Result::Found must stay 1");
static_assert(static_cast<int32_t>(BrookRustAcpiS5Result_Unsupported) == static_cast<int32_t>(brook::AcpiS5Result::Unsupported),
              "AcpiS5Result::Unsupported must stay 2");

namespace acpi_s5_detail {
// The original refused larger tables before reading any byte.
constexpr uint32_t MaximumTableBytes = 1024 * 1024;
}  // namespace acpi_s5_detail

inline AcpiS5Result AcpiReadStaticS5(const uint8_t* aml, uint32_t size, uint8_t& typeA, uint8_t& typeB,
                                     uint32_t* failureOffset = nullptr, bool* usedRegionReferences = nullptr) {
    const bool reads = aml != nullptr && size <= acpi_s5_detail::MaximumTableBytes;
    const BrookRustForeignBytes bytes{reads ? aml : nullptr, reads ? size_t{size} : 0};
    const BrookRustAcpiStaticS5Outcome outcome =
        brook_rust_firmware_acpi_s5_aml_read_static_s5(bytes, usedRegionReferences != nullptr ? 1 : 0);
    if (failureOffset) *failureOffset = outcome.failure_offset;
    if (usedRegionReferences) *usedRegionReferences = outcome.used_region_references;
    const AcpiS5Result result = static_cast<AcpiS5Result>(outcome.result);
    if (result == AcpiS5Result::Found) {
        typeA = outcome.type_a;
        typeB = outcome.type_b;
    }
    return result;
}

}  // namespace brook::rust_facade
