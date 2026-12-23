#pragma once
// C++ facade for the debug bridge's structured job request, implemented in Rust
// (rust/kernel/src/diagnostics/debug_bridge/DebugJobWire.rs, export in
// exports/DebugJobWireExports.rs). The C++ original was deleted at the cutover (#61):
// debug_job_wire.h keeps the request type and includes this facade last, and the `using`
// declaration at the end of this file brings DebugJobDecode into namespace brook.
//
// Same signature and pointer contract as the original: on success argv[0..argc), env[0..envc)
// and cwd point into `bytes`, at NUL-terminated strings that end inside `size`, and stay valid
// while the caller's buffer does. Rust returns offsets and never sees the pointers (#113, N903).
//
// One declared difference: a refused request leaves *out untouched. The original wrote the
// header fields and the leading argv pointers before it failed; every caller in debug_jobs.cpp
// stops on false.
//
// DebugJobDecode is noinline (N942): its BrookRustDebugJobDecoded result is 280 bytes, and inlined
// it would grow each caller's frame. Frames after the cut, Release kernels (sub rsp, objdump):
// generic-dell Worker (debug_jobs.cpp:189) 0x268, DebugJobHandleCommand 0x948; rtx Worker 0x268,
// DebugJobPairedStickStatusGrant (441) 0x418, DebugJobPairedReceiver (460) 0x448, DebugJobHandleCommand
// 0x948. generic-dell's C++ build had the same Worker and DebugJobHandleCommand frames.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "debug_job_wire.h"

namespace brook::rust_facade {

// The bounds exist on both sides; they must agree.
static_assert(BrookRustDebugJobMaximumRequestBytes == DebugJobMaxRequest, "request maximum differs between C++ and Rust");
static_assert(BrookRustDebugJobMaximumTaskLimit == DebugJobMaxTaskLimit, "task limit maximum differs between C++ and Rust");
static_assert(BrookRustDebugJobTableSlots == sizeof(DebugJobRequest::argv) / sizeof(DebugJobRequest::argv[0]),
              "argv table size differs between C++ and Rust");
static_assert(BrookRustDebugJobTableSlots == sizeof(DebugJobRequest::env) / sizeof(DebugJobRequest::env[0]),
              "env table size differs between C++ and Rust");

// Writes the pointers of a decoded request into *out, refusing (and leaving *out untouched)
// unless the result succeeded, both counts fit their tables and every offset it uses is below
// `size`. A correct export never fails these checks; they keep a Rust bug from becoming a write
// past out->argv or out->env, or a pointer outside the caller's buffer. Slots past the counts are
// left as they were, as in the original. Tested directly with forged results
// (src/tests/test_rust_facade_debug_job_wire).
inline bool DebugJobRebuildRequest(const uint8_t* bytes, uint32_t size, const BrookRustDebugJobDecoded& decoded,
                                   DebugJobRequest* out) {
    const BrookRustDebugJobRequestLayout& layout = decoded.layout;
    if (!decoded.succeeded || !bytes || !out || layout.argument_count > BrookRustDebugJobTableSlots ||
        layout.environment_count > BrookRustDebugJobTableSlots)
        return false;
    if (layout.cwd_offset >= size) return false;
    for (uint32_t index = 0; index < layout.argument_count; ++index)
        if (layout.argument_offsets[index] >= size) return false;
    for (uint32_t index = 0; index < layout.environment_count; ++index)
        if (layout.environment_offsets[index] >= size) return false;
    const auto at = [bytes](BrookRustDebugJobStringOffset offset) {
        return reinterpret_cast<const char*>(bytes + offset);
    };
    out->uid = layout.uid;
    out->argc = layout.argument_count;
    out->envc = layout.environment_count;
    out->taskLimit = layout.task_limit;
    for (uint32_t index = 0; index < layout.argument_count; ++index) out->argv[index] = at(layout.argument_offsets[index]);
    for (uint32_t index = 0; index < layout.environment_count; ++index) out->env[index] = at(layout.environment_offsets[index]);
    out->cwd = at(layout.cwd_offset);
    return true;
}

// Contract (the export's # Safety): `bytes` is null or readable for `size` bytes nobody writes
// during the call, the original's contract. The request has an explicit length, so it is lent
// as is: no NUL is measured here, and Rust reads no byte at or past `size`. A null buffer is
// refused (with a length by the boundary, without one as too short).
[[gnu::noinline]] inline bool DebugJobDecode(const uint8_t* bytes, uint32_t size, DebugJobRequest* out) {
    const BrookRustForeignBytes lent{bytes, size_t{size}};
    return DebugJobRebuildRequest(bytes, size, brook_rust_diagnostics_debug_job_wire_decode(lent), out);
}

}  // namespace brook::rust_facade

// Declared here, at the end, so both include orders work (see rust_facade/LastLogFormat.h).
namespace brook {
using rust_facade::DebugJobDecode;
}  // namespace brook
