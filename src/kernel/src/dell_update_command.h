#pragma once

#include "debug_bridge_v3_policy.h"
#include "dell_receiver_scope.h"
#include "boot_protocol/boot_protocol.h"

namespace brook {

enum class DellUpdateCommand : uint8_t { Other, Refuse, Status, Start, Confirm };
struct DellUpdateRequest {
    DellUpdateCommand command = DellUpdateCommand::Other;
    DellReceiverOperation operation = DellReceiverOperation::Update;
    uint32_t tokenBytes = 0;
    char job[33]{};
    uint8_t transaction[16]{}, bulkId[16]{};
    BootGuardSlot confirm{};
};

inline bool DellUpdateHex(const char*& p, const char* end, uint8_t* bytes, size_t count)
{
    if (static_cast<size_t>(end - p) < 2 * count) return false;
    const auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    for (size_t i = 0; i < count; ++i) {
        const int high = digit(*p++), low = digit(*p++);
        if (high < 0 || low < 0) return false;
        bytes[i] = uint8_t(high * 16 + low);
    }
    return DellReceiverLease::Present(bytes, count);
}

inline bool DellUpdateDecimal(const char*& p, const char* end, uint64_t& value)
{
    if (p == end || *p < '1' || *p > '9') return false;
    do {
        const unsigned digit = unsigned(*p++ - '0');
        if (value > (~uint64_t{0} - digit) / 10) return false;
        value = 10 * value + digit;
    } while (p != end && *p >= '0' && *p <= '9');
    return true;
}

// Called only from the authenticated v3 dispatcher, before removing the LF.
inline DellUpdateRequest ParseDellUpdateCommand(const char* command, uint32_t length, uint8_t operation,
                                                const char* expectedBoot)
{
    DellUpdateRequest out;
    if (!DebugBridgeV3CommandAllowed(command, length, operation) || operation != 1) return out;
    const char* end = command + length - 1;
    const char* body = command + 1;
    while (*body != ' ') ++body;
    out.tokenBytes = static_cast<uint32_t>(body - command - 1);
    ++body;
    if (!RecoveryLogConsume(body, end, "bridge guard ") || end - body < 33) return out;
    const char* epoch = body;
    body += 32;
    if (!RecoveryLogConsume(body, end, " bridge hardware ")) return out;
    const char* args = body;
    const bool update = RecoveryLogConsume(args, end, "dell-update ");
    if (!update) {
        args = body;
        if (!RecoveryLogConsume(args, end, "dell-bulk ")) return out;
    }
    out.command = DellUpdateCommand::Refuse;
    if (!BrookUpdateEqual(reinterpret_cast<const uint8_t*>(epoch),
                          reinterpret_cast<const uint8_t*>(expectedBoot), 32)) return out;

    const char* operationArg = args;
    if (update && RecoveryLogConsume(operationArg, end, "status") && operationArg == end) {
        out.command = DellUpdateCommand::Status;
        return out;
    }
    operationArg = args;
    if (update && RecoveryLogConsume(operationArg, end, "confirm ")) {
        if (end - operationArg < 2 || (*operationArg != 'A' && *operationArg != 'B')) return out;
        out.confirm.slot = uint32_t(*operationArg++ - 'A');
        if (!RecoveryLogConsume(operationArg, end, " ") ||
            !DellUpdateDecimal(operationArg, end, out.confirm.generation) ||
            !RecoveryLogConsume(operationArg, end, " ") ||
            !DellUpdateHex(operationArg, end, out.confirm.selectorDigest, sizeof(out.confirm.selectorDigest)) ||
            operationArg != end) return out;
        out.command = DellUpdateCommand::Confirm;
        return out;
    }

    if (update) {
        if (!RecoveryLogConsume(args, end, "start ")) return out;
    } else {
        operationArg = args;
        if (RecoveryLogConsume(args, end, "get ")) {
            out.operation = DellReceiverOperation::BulkGet;
        } else {
            args = operationArg;
            if (!RecoveryLogConsume(args, end, "frame ")) return out;
            out.operation = DellReceiverOperation::BulkFrame;
        }
    }
    const char* job = args;
    uint8_t jobBytes[16];
    if (!DellUpdateHex(args, end, jobBytes, sizeof(jobBytes)) ||
        !RecoveryLogConsume(args, end, " ") ||
        !DellUpdateHex(args, end, out.transaction, sizeof(out.transaction))) return out;
    if (out.operation == DellReceiverOperation::BulkGet &&
        (!RecoveryLogConsume(args, end, " ") ||
         !DellUpdateHex(args, end, out.bulkId, sizeof(out.bulkId)))) return out;
    if (args != end) return out;
    __builtin_memcpy(out.job, job, sizeof(out.job) - 1);
    out.command = DellUpdateCommand::Start;
    return out;
}

} // namespace brook
