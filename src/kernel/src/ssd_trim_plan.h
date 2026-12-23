#pragma once

#include "ahci_read_plan.h"
#include "ata_identify.h"

namespace brook {

struct TrimRange {
    uint64_t lba;
    uint64_t sectors;
};

constexpr uint64_t TrimLbaLimit = 1ull << 48;
constexpr uint32_t TrimPayloadBlockBytes = 512;
constexpr uint32_t TrimEntryBytes = 8;
constexpr uint32_t TrimEntryMaxSectors = 65535;

struct SsdTrimRequest {
    bool run = false;
    uint32_t minimumMiB = 1;
    uint32_t maximumMiB = 0;
};

} // namespace brook

// The planner is implemented in Rust (task #48, cut over in #60) and reached through the facade. The C++
// original is kept as a test-only reference in src/tests/rust_parity/reference/ssd_trim_plan.h.
#include "rust_facade/SsdTrimPlan.h"
