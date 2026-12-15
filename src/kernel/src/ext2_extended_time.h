#pragma once
#include <stdint.h>

namespace brook {
// Linux extended inode timestamps use a signed 32-bit base plus two epoch
// bits, and retain nanoseconds in the remaining 30 bits of the extra field.
// These pure helpers do not establish that an inode has an extra field, nor
// perform any filesystem I/O or alter current ext2 timestamp behavior.
struct Ext2ExtendedTime { int64_t seconds = 0; uint32_t nanoseconds = 0; };
}

// Ext2ExtendedTimeDecode and Ext2ExtendedTimeEncode are implemented in Rust (task #33).
#include "rust_facade/Ext2ExtendedTime.h"
