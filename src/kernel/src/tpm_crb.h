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
           status == Granted;
}

template<class Read>
bool QuiescentControl(Read read, uint32_t status) {
    return (status == 0 || status == IdleStatus) && read(Start) == 0 && read(Request) == 0;
}

template<class Read, class Write, class Before, class Wait>
TpmResult ClaimLocalityZero(Read read, Write write, Before before, Wait wait, bool& requested) {
    requested = false;
    uint32_t state = read(LocalState);
    if (state == InvalidRead) return TpmResult::InterfaceError;
    if (!(state & LocalValid)) {
        // PTP 6.5.3.2: the other LocalState bits are meaningful only while
        // tpmRegValidSts is set. Intel PTT clears it briefly while it
        // processes the previous transaction's relinquish, so a command that
        // follows another one closely sees it clear. Wait (bounded) for it.
        if (!wait([&] {
                const uint32_t current = read(LocalState);
                return current != InvalidRead && (current & LocalValid);
            })) return TpmResult::Timeout;
        state = read(LocalState);
        if (state == InvalidRead || !(state & LocalValid)) return TpmResult::InterfaceError;
    }
    if (state & LocalAssigned) {
        if (!LocalityZeroGranted(read)) return TpmResult::Busy;
        // Firmware can retain locality zero in Idle, Ready/Reception, or
        // Completion. Renew only with no executing command or pending request.
        if (!QuiescentControl(read, read(Status))) return TpmResult::Busy;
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
    const uint32_t status = read(Status);
    if (!LocalityZeroGranted(read) || !QuiescentControl(read, status)) return false;
    if (request == GoIdle && status == IdleStatus) return true;
    if (status != (request == GoIdle ? 0u : IdleStatus)) return false;
    write(Request, request);
    return wait([&] {
        const uint32_t after = request == GoIdle ? IdleStatus : 0;
        return LocalityZeroGranted(read) && read(Status) == after &&
               read(Start) == 0 && read(Request) == 0;
    });
}

// Idle clear with START clear does not distinguish Reception from
// Completion. PTP permits goIdle from both. Require the Idle acknowledgement
// before issuing cmdReady so that no command is sent into inherited state.
template<class Read, class TransitionRequest>
TpmResult PrepareCommand(Read read, TransitionRequest transition) {
    const uint32_t status = read(Status);
    if (!LocalityZeroGranted(read) || !QuiescentControl(read, status))
        return TpmResult::Busy;
    if (status == 0 && !transition(GoIdle)) return TpmResult::Timeout;
    return transition(CmdReady) ? TpmResult::Success : TpmResult::Timeout;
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
