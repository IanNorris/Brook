#pragma once
// C++ facade for ext2 extended timestamps, implemented in Rust
// (rust/kernel/src/file_systems/ext2/Ext2ExtendedTime.rs, exports in
// exports/Ext2ExtendedTimeExports.rs). The signatures are the original C++ ones; as before, the
// out-parameters are written only when the call succeeds.
#include <stdint.h>

#include "brook_rust.h"
#include "ext2_extended_time.h"

namespace brook {

inline bool Ext2ExtendedTimeDecode(uint32_t base, uint32_t extra, Ext2ExtendedTime& out) {
    const BrookRustExt2DecodedTimestamp decoded = brook_rust_file_systems_ext2_extended_time_decode(base, extra);
    if (!decoded.succeeded) return false;
    // Decoded nanoseconds are always below one second, so they fit the 32-bit field.
    out = {decoded.seconds, static_cast<uint32_t>(decoded.nanoseconds)};
    return true;
}

inline bool Ext2ExtendedTimeEncode(const Ext2ExtendedTime& value, uint32_t& base, uint32_t& extra) {
    const BrookRustExt2EncodedTimestamp encoded =
        brook_rust_file_systems_ext2_extended_time_encode(value.seconds, value.nanoseconds);
    if (!encoded.succeeded) return false;
    base = encoded.base;
    extra = encoded.extra;
    return true;
}

}  // namespace brook
