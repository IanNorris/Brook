#pragma once
#include "tpm_wire.h"

namespace brook::tpm::crb {

constexpr uint32_t Request = CrbControlOffset, Status = 0x44, Cancel = 0x48;
constexpr uint32_t CmdReady = 1, GoIdle = 2, Fatal = 1, IdleStatus = 2;
constexpr uint32_t InvalidRead = ~uint32_t{0};

constexpr uint32_t LocalState = 0, LocalControl = 8, LocalStatus = 0xc, Start = 0x4c;
constexpr uint32_t LocalValid = 1u << 7, LocalAssigned = 1u << 1, ActiveLocality = 7u << 2;
constexpr uint32_t RequestAccess = 1, Relinquish = 2, Granted = 1, Seized = 2;

template<class Read>
bool LocalityZeroGranted(Read read) {
    const uint32_t state = read(LocalState);
    const uint32_t status = read(LocalStatus);
    return (state & (LocalValid | LocalAssigned | ActiveLocality)) == (LocalValid | LocalAssigned) &&
           status != InvalidRead && (status & (Granted | Seized)) == Granted;
}

template<class Read, class Write, class Before, class Wait>
TpmResult ClaimLocalityZero(Read read, Write write, Before before, Wait wait, bool& requested) {
    requested = false;
    const uint32_t state = read(LocalState);
    if (state == InvalidRead || !(state & LocalValid)) return TpmResult::InterfaceError;
    if (state & LocalAssigned) {
        if (!LocalityZeroGranted(read)) return TpmResult::Busy;
        // EFI may leave its completed boot exchange idle with locality 0
        // still granted. Renew that grant only on a quiescent control area.
        const uint32_t status = read(Status);
        if (status == InvalidRead || (status & (Fatal | IdleStatus)) != IdleStatus ||
            read(Start) != 0 || read(Request) != 0) return TpmResult::Busy;
    }
    if (!before()) return TpmResult::Timeout;
    write(LocalControl, RequestAccess);
    requested = true;
    return wait([&] { return LocalityZeroGranted(read); }) ? TpmResult::Success : TpmResult::Timeout;
}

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
