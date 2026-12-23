#pragma once
// lastlog_format.h -- fixed-size "last log" records that survive a hang.
//
// Each slot file is exactly LastLogFileBytes: a 64-byte header followed by
// text, zero padded. Files are created once at full size and afterwards only
// overwritten in place, so a running boot never allocates blocks or changes
// the file size. Writers alternate between two slots by sequence parity; a
// torn write fails its CRC and leaves the other slot readable. Sequence
// numbers continue across boots, so the newest valid slot found before the
// first write of a boot is the previous boot's last record. Pure and
// host-testable; the CRC is the panic journal's CRC-32.
//
// The record code is Rust (rust/kernel/src/diagnostics/login_records/LastLogFormat.rs). This header keeps
// the types and constants; the functions are the facade's, brought into brook:: at the end of
// rust_facade/LastLogFormat.h (cut over in #61, so the C++ bodies are gone).
#include <stdint.h>
#include "panic_journal.h"

namespace brook {

constexpr uint32_t LastLogFileBytes = 65536;
constexpr uint32_t LastLogHeaderBytes = 64;
constexpr uint32_t LastLogPayloadMax = LastLogFileBytes - LastLogHeaderBytes;
constexpr uint32_t LastLogBootIdBytes = 32;

struct LastLogRecord {
    bool valid = false;
    uint64_t sequence = 0;
    uint32_t payloadBytes = 0;
    uint32_t payloadCrc = 0;
    char bootId[LastLogBootIdBytes + 1] = {};
};

}  // namespace brook

#include "rust_facade/LastLogFormat.h"
