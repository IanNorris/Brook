#pragma once
// C++ facade for strict GPT validation, implemented in Rust
// (rust/shared/src/storage/partitions/StrictGptInventory.rs, exports in
// rust/kernel/src/exports/StrictGptInventoryExports.rs).
//
// This is a twin, not a cutover: the bootloader includes strict_gpt_inventory.h, so the C++ bodies
// stay until the M3 loader promotion and this facade lives in brook::rust_facade beside them. Only
// the parity test (src/tests/rust_parity/strict_gpt_inventory) includes it; the C++ header does
// not, so the loader's include closure is unchanged.
//
// Contract of every function (each export's # Safety): each buffer is readable for exactly the
// length lent here and nobody writes it during the call; the caller owns it and is blocked here.
// Lengths are always passed explicitly (no NUL, no pointer-difference), and Rust refuses any other
// length than the one the format needs. A null buffer is lent as null with length 0.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "strict_gpt_inventory.h"

namespace brook::rust_facade {

namespace strict_gpt_detail {
// A protective MBR and a GPT header are one 512-byte sector (the only size Brook supports).
constexpr size_t SectorBytes = 512;

inline BrookRustStrictGptHeader ToRust(const StrictGptHeader& header) {
    BrookRustStrictGptHeader rust{};
    rust.current = header.current;
    rust.alternate = header.alternate;
    rust.first_usable = header.firstUsable;
    rust.last_usable = header.lastUsable;
    rust.entries_lba = header.entriesLba;
    rust.count = header.count;
    rust.entry_size = header.entrySize;
    rust.entries_crc = header.entriesCrc;
    for (unsigned i = 0; i < 16; ++i) rust.disk_guid[i] = header.diskGuid[i];
    return rust;
}

inline StrictGptHeader FromRust(const BrookRustStrictGptHeader& rust) {
    StrictGptHeader header{};
    header.current = rust.current;
    header.alternate = rust.alternate;
    header.firstUsable = rust.first_usable;
    header.lastUsable = rust.last_usable;
    header.entriesLba = rust.entries_lba;
    header.count = rust.count;
    header.entrySize = rust.entry_size;
    header.entriesCrc = rust.entries_crc;
    for (unsigned i = 0; i < 16; ++i) header.diskGuid[i] = rust.disk_guid[i];
    return header;
}
}  // namespace strict_gpt_detail

// A refused buffer (null with a length, or an impossible length) cannot come from this facade; it
// would be reported as a failed checksum of 0, never read.
inline uint32_t StrictCrc32(const uint8_t* data, uint32_t length, bool header = false) {
    const BrookRustForeignBytes bytes{data, size_t{length}};
    return brook_rust_storage_strict_gpt_crc32(bytes, header ? 1 : 0).value;
}

inline StrictMbrResult StrictGptProtectiveMbr(const uint8_t* mbr, uint64_t sectors) {
    const BrookRustForeignBytes bytes{mbr, mbr ? strict_gpt_detail::SectorBytes : 0};
    return static_cast<StrictMbrResult>(brook_rust_storage_strict_gpt_protective_mbr(bytes, sectors));
}

// The header sector is lent with the length the caller read it at; Rust accepts only 512. `out`
// is written exactly when the C++ original wrote it: once the header checksum passed, which is
// also the case for InvalidLayout.
inline StrictGptResult StrictGptCheckHeader(const uint8_t* header, uint32_t sectorSize, uint64_t sectors,
                                            bool backup, StrictGptHeader& out) {
    const BrookRustForeignBytes bytes{header, header ? size_t{sectorSize} : 0};
    const BrookRustStrictGptHeaderOutcome outcome =
        brook_rust_storage_strict_gpt_check_header(bytes, sectorSize, sectors, backup ? 1 : 0);
    if (outcome.header_decoded) out = strict_gpt_detail::FromRust(outcome.header);
    return static_cast<StrictGptResult>(outcome.result);
}

// Both entry arrays hold `bytes` bytes (the original's documented precondition; it never read
// more than `count * entrySize` of them). A null array is lent as null with length 0.
inline StrictGptResult StrictGptCheckCopies(const StrictGptHeader& a, const uint8_t* ae,
                                            const StrictGptHeader& b, const uint8_t* be, uint32_t bytes) {
    const BrookRustForeignBytes first{ae, ae ? size_t{bytes} : 0};
    const BrookRustForeignBytes second{be, be ? size_t{bytes} : 0};
    return static_cast<StrictGptResult>(brook_rust_storage_strict_gpt_check_copies(
        strict_gpt_detail::ToRust(a), first, strict_gpt_detail::ToRust(b), second));
}

}  // namespace brook::rust_facade
