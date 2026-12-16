#pragma once
// C++ facade for the TPM wire format, implemented in Rust
// (rust/kernel/src/security/trusted_platform_module/TpmWire.rs, exports in
// rust/kernel/src/exports/TpmWireExports.rs). The readers are task #55, the four writers (PutBe,
// Header, MakeGet, MakeShutdown) task #109.
//
// Until the cutover (M2, with tpm_crb.h and tpm_fifo.h) the C++ original in tpm_wire.h stays, so the
// facade lives in brook::rust_facade::tpm; the cutover deletes the original bodies and re-exports these.
//
// Contract of every function (each export's # Safety): each buffer is readable for exactly the length
// lent here and nobody writes it during the call; the caller owns it and is blocked here. Lengths are
// always passed explicitly. The writers lend the caller's buffer as an output-only buffer (it may be
// uninitialized) of exactly the length the original wrote, and are written only after Rust has checked
// the size, so a refused call leaves the buffer untouched. Where the original read only part of a buffer, or none of it for some
// sizes, the facade lends only what the original read, and lends nothing when it read nothing.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "tpm_wire.h"

namespace brook::rust_facade::tpm {

namespace detail {
// A response's tag and advertised size: the first six bytes, which ResponseSize reads.
constexpr size_t SizePrefixBytes = 6;
// The ACPI TPM2 table prefix ParseTpm2Prefix reads.
constexpr uint32_t Tpm2PrefixBytes = 52;

inline BrookRustForeignBytes Lend(const uint8_t* bytes, size_t length) { return BrookRustForeignBytes{bytes, length}; }
inline BrookRustForeignBytes Nothing() { return BrookRustForeignBytes{nullptr, 0}; }
}  // namespace detail

// The Rust outcome enum carries the C++ TpmResult numbers; a renumbering on either side fails the build.
static_assert(static_cast<int32_t>(BrookRustTpmResult_Success) == static_cast<int32_t>(brook::TpmResult::Success),
              "TpmResult::Success must stay 0");
static_assert(static_cast<int32_t>(BrookRustTpmResult_InvalidResponse) == static_cast<int32_t>(brook::TpmResult::InvalidResponse),
              "TpmResult::InvalidResponse must stay 9");
static_assert(static_cast<int32_t>(BrookRustTpmResult_DeviceError) == static_cast<int32_t>(brook::TpmResult::DeviceError),
              "TpmResult::DeviceError must stay 10");
static_assert(static_cast<int32_t>(brook::TpmResult::Success) == 0 &&
              static_cast<int32_t>(brook::TpmResult::InvalidResponse) == 9 &&
              static_cast<int32_t>(brook::TpmResult::DeviceError) == 10, "the C++ numbers the Rust enum mirrors");

inline uint32_t GetBe(const uint8_t* bytes, uint32_t count) {
    return brook_rust_security_tpm_wire_get_be(detail::Lend(bytes, count));
}

inline uint64_t GetLe(const uint8_t* bytes, uint32_t count) {
    return brook_rust_security_tpm_wire_get_le(detail::Lend(bytes, count));
}

inline bool AllowedProperty(uint32_t value) { return brook_rust_security_tpm_wire_allowed_property(value); }

// The original read the buffer only for the two command sizes, so any other size lends nothing.
inline bool AllowedCommand(const uint8_t* bytes, uint32_t size) {
    const bool reads = size == brook::tpm::GetBytes || size == brook::tpm::ShutdownBytes;
    return brook_rust_security_tpm_wire_allowed_command(reads ? detail::Lend(bytes, size) : detail::Nothing());
}

// The original always read the first six bytes and always wrote `size`.
inline bool ResponseSize(const uint8_t* bytes, uint32_t& size) {
    const BrookRustTpmResponseSizeOutcome outcome =
        brook_rust_security_tpm_wire_response_size(detail::Lend(bytes, detail::SizePrefixBytes));
    size = outcome.size;
    return outcome.acceptable;
}

// `response` is `size` bytes (the original read none of it below a header's ten bytes). `command` is
// the whole command, `commandSize` bytes (12 or 22): the original took no length, and the cutover adds
// this argument at its one call site. `tpmRc` and `value` are written exactly when the original wrote
// them.
inline TpmResult ParseResponse(const uint8_t* bytes, uint32_t size, const uint8_t* command,
                               uint32_t commandSize, uint32_t& tpmRc, uint32_t& value) {
    const bool reads = size >= brook::tpm::HeaderBytes;
    const BrookRustTpmParseOutcome outcome = brook_rust_security_tpm_wire_parse_response(
        reads ? detail::Lend(bytes, size) : detail::Nothing(), detail::Lend(command, commandSize));
    if (outcome.tpm_rc_written) tpmRc = outcome.tpm_rc;
    if (outcome.value_written) value = outcome.value;
    return static_cast<TpmResult>(outcome.result);
}

// The four writers returned void; the Rust port can refuse a buffer the original would have crashed
// on (a null pointer with a length), so they return [[nodiscard]] bool, true for every valid call
// (Fable ruling N788, #104). The callers' change to check it is a cut-task commit.

// Writes `value` big-endian over exactly `count` bytes at `bytes`, zero above the fourth byte.
[[nodiscard]] inline bool PutBe(uint8_t* bytes, uint32_t count, uint32_t value) {
    return brook_rust_security_tpm_wire_put_be(BrookRustForeignBytesMut{bytes, size_t{count}}, value).succeeded;
}

// Writes the ten header bytes of a command at `bytes`.
[[nodiscard]] inline bool Header(uint8_t* bytes, uint32_t size, uint32_t code) {
    return brook_rust_security_tpm_wire_header(BrookRustForeignBytesMut{bytes, size_t{brook::tpm::HeaderBytes}}, size, code)
        .succeeded;
}

[[nodiscard]] inline bool MakeGet(uint8_t (&bytes)[brook::tpm::GetBytes], brook::tpm::Property property) {
    return brook_rust_security_tpm_wire_make_get(BrookRustForeignBytesMut{bytes, size_t{brook::tpm::GetBytes}},
                                                 static_cast<uint32_t>(property))
        .succeeded;
}

[[nodiscard]] inline bool MakeShutdown(uint8_t (&bytes)[brook::tpm::ShutdownBytes]) {
    return brook_rust_security_tpm_wire_make_shutdown(BrookRustForeignBytesMut{bytes, size_t{brook::tpm::ShutdownBytes}})
        .succeeded;
}

inline bool FixedLocalityZero(const brook::tpm::Table& table) {
    return brook_rust_security_tpm_wire_fixed_locality_zero(table.method, table.control);
}

// The original read the prefix only when `length` is exactly 52, and wrote `table` only on success.
inline bool ParseTpm2Prefix(const uint8_t* bytes, uint32_t length, brook::tpm::Table& table) {
    const BrookRustTpmTablePrefixOutcome outcome = brook_rust_security_tpm_wire_parse_tpm2_prefix(
        length == detail::Tpm2PrefixBytes ? detail::Lend(bytes, length) : detail::Nothing());
    if (!outcome.parsed) return false;
    table = brook::tpm::Table{outcome.method, outcome.control};
    return true;
}

}  // namespace brook::rust_facade::tpm
