#pragma once
#include "tpm_wire.h"

namespace brook::tpm::crb {

constexpr uint32_t Request = CrbControlOffset, Status = 0x44, Cancel = 0x48;
constexpr uint32_t CmdReady = 1, GoIdle = 2, Fatal = 1, IdleStatus = 2;
constexpr uint32_t InvalidRead = ~uint32_t{0};

// PTP §6.5.3.3: the idle bypass applies at Command Completion. Each
// Brook transaction explicitly starts at Idle and returns to Idle.
template<class Read, class Write, class Wait>
bool Transition(Read read, Write write, Wait wait, uint32_t request) {
    write(Request, request);
    return wait([&] {
        const uint32_t current = read(Status);
        const uint32_t idle = request == GoIdle ? IdleStatus : 0;
        return current != InvalidRead && (current & (Fatal | IdleStatus)) == idle && read(Request) == 0;
    });
}

template<class Read, class Write>
bool ClearStaleCancel(Read read, Write write) {
    const uint32_t cancel = read(Cancel);
    if (!cancel) return true;
    if (cancel != 1) return false;
    // Clear a prior cancel after proving Idle->Ready. Never issue a cancel.
    write(Cancel, 0);
    return read(Cancel) == 0;
}

} // namespace brook::tpm::crb
