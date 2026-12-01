#pragma once
#include <stdint.h>

namespace brook {
constexpr unsigned BootFeatureCopies = 2;
constexpr unsigned BootFeatureRecordMax = 4240;
constexpr unsigned BootFeatureJournalBytes = 112;

template<unsigned Capacity> struct BootFeatureFile {
    uint32_t size;
    uint8_t bytes[Capacity];
};

// Opaque ESP data. The kernel checks the lifecycle journal, target and
// signatures before reading values. A zero size means absent or unreadable.
struct BootFeatureFiles {
    uint32_t safe;
    uint32_t reserved;
    BootFeatureFile<BootFeatureRecordMax> local[BootFeatureCopies];
    BootFeatureFile<BootFeatureRecordMax> remote[BootFeatureCopies];
    BootFeatureFile<BootFeatureJournalBytes> journal[BootFeatureCopies];
};
} // namespace brook
