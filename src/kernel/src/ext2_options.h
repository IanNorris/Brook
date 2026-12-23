#pragma once
// Parsing of ext2 tuning options (QEMU fw_cfg opt/... or the initrd's /etc markers).
// Pure; host-tested in test_ext2_options. Implemented in Rust (task #43, cut over in #60): the C++
// body is gone and this header only names the facade's original signature.
#include <stdint.h>

#include "rust_facade/Ext2Options.h"

namespace brook {
// Decimal in [low, high]; anything else (empty, > 5 digits, junk, out of range) -> fallback.
// One trailing newline (a file written with echo) is ignored.
using rust_facade::Ext2ParseBounded;
} // namespace brook
