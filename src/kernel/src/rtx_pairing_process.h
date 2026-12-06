#pragma once

#include <stdint.h>

namespace brook {

struct PipeBuffer;
struct Process;

struct RtxPairingProcessIdentity {
    uint16_t pid = 0;
    uint64_t incarnation = 0;
    uint64_t addressSpace = 0;
};

struct RtxPairingProcess {
    Process* task = nullptr;
    PipeBuffer* actions = nullptr;
    RtxPairingProcessIdentity identity{};
};

// Builds an unpublished, non-dumpable worker. On success the caller owns the
// task and the action-pipe writer and must publish both or discard both.
int RtxPairingPrepareProcess(RtxPairingProcess& result);
bool RtxPairingProcessMatches(const RtxPairingProcessIdentity& identity, const Process* task);

} // namespace brook
