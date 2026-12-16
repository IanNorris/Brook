#pragma once
// C++ facade for ext2 option parsing, implemented in Rust
// (rust/kernel/src/file_systems/ext2/Ext2Options.rs, export in exports/Ext2OptionsExports.rs).
// Until the cutover (m1-cut-ext2) the C++ original in ext2_options.h stays, so the facade lives
// in brook::rust_facade; the cutover deletes the original body and adds
// `using rust_facade::Ext2ParseBounded;` to namespace brook.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"

namespace brook::rust_facade {

// Contract (the export's # Safety): `value` is readable for `length` bytes and nobody writes
// them during the call; the caller owns the buffer and is blocked here. The bytes are exactly
// the option text: no terminating NUL is expected or read, and a length is always passed, so
// Rust never measures. Null with length 0 is the empty text; null with a non-zero length is
// passed through for Rust to refuse (it returns `fallback`). The original indexed it instead.
inline uint32_t Ext2ParseBounded(const char* value, uint32_t length, uint32_t low, uint32_t high,
                                 uint32_t fallback) {
    const BrookRustForeignBytes bytes{reinterpret_cast<const uint8_t*>(value), size_t{length}};
    return brook_rust_file_systems_ext2_options_parse_bounded(bytes, low, high, fallback);
}

}  // namespace brook::rust_facade
