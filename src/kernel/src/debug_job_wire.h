#pragma once
// Structured debug job request (BJ01 and BJ02). The decoder is Rust
// (rust/kernel/src/diagnostics/debug_bridge/DebugJobWire.rs); its C++ boundary is
// rust_facade/DebugJobWire.h, included last, which also brings DebugJobDecode into brook::.
#include <stdint.h>

namespace brook {
inline constexpr uint32_t DebugJobMaxRequest=32768;
inline constexpr uint32_t DebugJobMaxTaskLimit=1023;
struct DebugJobRequest {
    uint32_t uid,argc,envc,taskLimit;
    const char* argv[64];
    const char* env[64];
    const char* cwd;
};
// BJ01: uid/argc/envc; BJ02 adds an opt-in task limit, all little-endian.
// Both are followed by NUL-terminated argv, cwd, env.
// No implicit truncation, shell parsing, or pointers into an unbounded buffer.
}  // namespace brook

#include "rust_facade/DebugJobWire.h"
