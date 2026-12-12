#pragma once

#include <stddef.h>

namespace brook {

inline constexpr char GenericFsckStallFwCfg[] = "opt/brook/generic-fsck-stall-seconds";
inline constexpr unsigned GenericFsckStallLimitSeconds = 120;

// Accept an exact decimal string, optionally NUL-terminated by fw_cfg.
// Callers use a five-byte buffer so a longer input cannot match a prefix.
constexpr unsigned GenericFsckStallSeconds(const char* bytes, size_t length) {
    if (!bytes || !length || length > 4) return 0;
    if (bytes[length - 1] == '\0') --length;
    if (!length || length > 3 || bytes[0] == '0') return 0;
    unsigned seconds = 0;
    for (size_t i = 0; i < length; ++i) {
        if (bytes[i] < '0' || bytes[i] > '9') return 0;
        seconds = seconds * 10 + unsigned(bytes[i] - '0');
    }
    return seconds <= GenericFsckStallLimitSeconds ? seconds : 0;
}

} // namespace brook
