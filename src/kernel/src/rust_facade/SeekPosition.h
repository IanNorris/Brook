#pragma once
#include "brook_rust.h"

namespace brook::rust_facade {
inline bool SeekPosition(uint64_t base, int64_t delta, uint64_t& result) {
    const auto outcome = brook_rust_file_systems_seek_position(base, delta);
    if (outcome.succeeded) result = outcome.position;
    return outcome.succeeded;
}
} // namespace brook::rust_facade
