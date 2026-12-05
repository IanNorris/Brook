#pragma once

#include <stdint.h>
#include "debug_local_policy.h"

namespace brook {

inline constexpr uint32_t DebugBridgeV3CommandBytes = 256; // includes the LF

inline bool DebugBridgeV3CommandAllowed(const char* command, uint32_t length, uint8_t operation)
{
    if (!command || length < 5 || length > DebugBridgeV3CommandBytes ||
        command[0] != '@' || command[length - 1] != '\n' || operation > 1) return false;
    for (uint32_t i = 0; i + 1 < length; ++i)
        if (static_cast<unsigned char>(command[i]) < ' ' ||
            static_cast<unsigned char>(command[i]) > '~') return false;

    uint32_t tokenEnd = 1;
    while (tokenEnd < length && command[tokenEnd] >= '0' && command[tokenEnd] <= '9') ++tokenEnd;
    if (tokenEnd == 1 || tokenEnd > 24 || tokenEnd + 2 >= length || command[tokenEnd] != ' ' ||
        command[tokenEnd + 1] == ' ' || command[tokenEnd + 1] == '@') return false;
    return operation == 1 || DebugLocalRequestPolicy(command, length - 1).allowed;
}

enum class RecoveryLogOp : uint8_t { Deny, Caps, Snapshot };
struct RecoveryLogRequest {
    RecoveryLogOp op = RecoveryLogOp::Deny;
    uint32_t tokenBytes = 0, cursor = 0, limit = 0;
};

inline bool RecoveryLogConsume(const char*& p, const char* end, const char* text)
{
    while (*text) {
        if (p == end || *p++ != *text++) return false;
    }
    return true;
}

inline bool RecoveryLogDecimal(const char*& p, const char* end, uint32_t& out)
{
    const char* start = p;
    while (p != end && *p >= '0' && *p <= '9') {
        const auto digit = static_cast<uint32_t>(*p++ - '0');
        if (out > (uint32_t{0xffffffff} - digit) / 10) return false;
        out = out * 10 + digit;
    }
    return p != start;
}

// The caller has completed authenticated v3 admission and supplies its epoch.
inline RecoveryLogRequest DebugBridgeV3RecoveryLogRequest(const char* command, uint32_t length,
                                                           uint8_t operation, const char* bootId)
{
    RecoveryLogRequest request{};
    if (!DebugBridgeV3CommandAllowed(command, length, operation)) return request;
    const char* end = command + length - 1; // already-validated LF
    const char* body = command + 1;
    while (*body != ' ') ++body;
    request.tokenBytes = static_cast<uint32_t>(body - command - 1);
    ++body;
    if (!operation) {
        request.op = RecoveryLogOp::Caps; // v3 unbound discovery allows exact caps only
        return request;
    }
    if (!RecoveryLogConsume(body, end, "bridge guard ") ||
        !RecoveryLogConsume(body, end, bootId) || !RecoveryLogConsume(body, end, " bridge hardware "))
        return request;
    const char* args = body;
    if (RecoveryLogConsume(args, end, "caps") && args == end) {
        request.op = RecoveryLogOp::Caps;
    } else if (RecoveryLogConsume(body, end, "logs ") &&
               RecoveryLogDecimal(body, end, request.cursor) &&
               RecoveryLogConsume(body, end, " ") && RecoveryLogDecimal(body, end, request.limit) &&
               body == end && request.limit >= 1 && request.limit <= 64) {
        request.op = RecoveryLogOp::Snapshot;
    }
    return request;
}

}
