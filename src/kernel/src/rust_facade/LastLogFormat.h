#pragma once
// C++ facade for the last-log record format, implemented in Rust
// (rust/kernel/src/diagnostics/login_records/LastLogFormat.rs, exports in
// exports/LastLogFormatExports.rs). The C++ original was deleted at the cutover (#61):
// lastlog_format.h keeps the types and constants, includes this facade last, and the
// `using` declarations at the end of this file bring the functions into namespace brook.
//
// One signature differs from the original (Fable ruling N788, #104): LastLogEncode returns
// [[nodiscard]] bool instead of void. The Rust encoder refuses inputs the void original could not
// report (a null file, overlapping buffers) and then writes nothing; the caller must not write a
// stale file to disk. The original never fails, so for every valid input this returns true.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "rust_facade/ForeignText.h"
#include "lastlog_format.h"

namespace brook::rust_facade {

// The layout constants exist on both sides; they must agree.
static_assert(BrookRustLastLogFileBytes == LastLogFileBytes, "file size differs between C++ and Rust");
static_assert(BrookRustLastLogHeaderBytes == LastLogHeaderBytes, "header size differs between C++ and Rust");
static_assert(BrookRustLastLogPayloadMaximum == LastLogPayloadMax, "payload maximum differs between C++ and Rust");
static_assert(BrookRustLastLogBootIdBytes == LastLogBootIdBytes, "boot id size differs between C++ and Rust");

// Contract (the export's # Safety): `file` is one live buffer of LastLogFileBytes the caller owns
// and nobody else touches during the call; it may be uninitialized. `bootId` is null or a C
// string, `payload` is readable for the bytes lent below, and neither overlaps `file` (Rust also
// checks the ranges). The lengths are exactly what the original read: the boot id up to its NUL
// or LastLogBootIdBytes (LendNulTerminatedTextTruncated: the original truncated, it did not
// refuse), and the payload clamped to LastLogPayloadMax, so no byte the original never touched is
// lent. Rust never scans for the NUL.
[[nodiscard]] inline bool LastLogEncode(uint8_t* file, uint64_t sequence, const char* bootId,
                                        const uint8_t* payload, uint32_t payloadBytes) {
    const uint32_t lentPayload = payloadBytes < LastLogPayloadMax ? payloadBytes : LastLogPayloadMax;
    const BrookRustForeignBytesMut output{file, size_t{LastLogFileBytes}};
    const BrookRustForeignBytes boot = LendNulTerminatedTextTruncated(bootId, LastLogBootIdBytes);
    const BrookRustForeignBytes body{payload, size_t{lentPayload}};
    return brook_rust_diagnostics_last_log_format_encode(output, sequence, boot, body).succeeded;
}

// Contract: `file` is null or readable for `bytes` bytes nobody writes during the call. A null
// file, or null with a non-zero length, decodes as invalid, as in the original.
inline LastLogRecord LastLogDecode(const uint8_t* file, uint32_t bytes) {
    const BrookRustForeignBytes lent{file, size_t{bytes}};
    const BrookRustLastLogDecoded decoded = brook_rust_diagnostics_last_log_format_decode(lent);
    LastLogRecord record{};
    if (!decoded.succeeded) return record;
    record.valid = true;
    record.sequence = decoded.sequence;
    record.payloadBytes = decoded.payload_bytes;
    record.payloadCrc = decoded.payload_crc;
    static_assert(sizeof decoded.boot_id == LastLogBootIdBytes, "boot id width differs from lastlog_format.h");
    for (uint32_t index = 0; index < LastLogBootIdBytes; ++index) record.bootId[index] = static_cast<char>(decoded.boot_id[index]);
    record.bootId[LastLogBootIdBytes] = '\0';
    return record;
}

inline int LastLogNewest(const LastLogRecord& a, const LastLogRecord& b) {
    return brook_rust_diagnostics_last_log_format_newest(a.valid ? 1 : 0, a.sequence, b.valid ? 1 : 0, b.sequence);
}

inline uint64_t LastLogNextSequence(const LastLogRecord& a, const LastLogRecord& b) {
    return brook_rust_diagnostics_last_log_format_next_sequence(a.valid ? 1 : 0, a.sequence, b.valid ? 1 : 0,
                                                                b.sequence);
}

inline uint32_t LastLogSlotFor(uint64_t sequence) { return brook_rust_diagnostics_last_log_format_slot_for(sequence); }

}  // namespace brook::rust_facade

// Declared here, at the end, so both include orders work: included first, this file pulls in
// lastlog_format.h (its types are then complete), and that file's include of this one is skipped.
namespace brook {
using rust_facade::LastLogEncode;
using rust_facade::LastLogDecode;
using rust_facade::LastLogNewest;
using rust_facade::LastLogNextSequence;
using rust_facade::LastLogSlotFor;
}  // namespace brook
