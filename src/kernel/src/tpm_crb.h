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

constexpr uint32_t CommandSize = 0x58, CommandAddress = 0x5c;
constexpr uint32_t ResponseSizeRegister = 0x64, ResponseAddress = 0x68, Data = 0x80;
constexpr uint32_t Invoke = 1;
constexpr uint64_t ApertureBytes = 4096;

// A command or response buffer inside the admitted locality-zero page.
template<class Read>
bool BufferWindow(Read read, uint32_t lengthReg, uint32_t addressReg, uint32_t needed, uint32_t& offset) {
    const uint32_t length = read(lengthReg);
    const uint64_t address = uint64_t(read(addressReg)) | (uint64_t(read(addressReg + 4)) << 32);
    if (address < LocalityZeroBase + Data || address >= LocalityZeroBase + ApertureBytes ||
        length < needed || length > LocalityZeroBase + ApertureBytes - address) return false;
    offset = uint32_t(address - LocalityZeroBase);
    return true;
}

// One complete locality-zero CRB transaction. Io supplies register access
// (Read32/Write32/Read8/Write8), the bounded waits (Before, Wait, WaitAcquire,
// BeforeAcquire, Transition for the 200 ms handshake phase), and keeps the
// sticky "uncertain" flag. phase names the step a failure happened in.
//
// PTP 6.5.3: the buffer address/size registers are only meaningful once the
// TPM is in Ready (after cmdReady). Intel PTT reads them as zero while it is
// in the low-power Idle state that every Brook transaction ends in, so they
// are validated only after PrepareCommand (as Linux tpm_crb does).
template<class Io>
TpmResult Transact(Io& io, const uint8_t* command, uint32_t count, uint8_t* response,
                   uint32_t responseCapacity, uint32_t& responseBytes, const char*& phase) {
    const auto read = [&](uint32_t offset) { return io.Read32(offset); };
    const auto write = [&](uint32_t offset, uint32_t value) { io.Write32(offset, value); };
    bool requested = false;
    phase = "locality";
    const auto claim = ClaimLocalityZero(read, write, [&] { return io.BeforeAcquire(); },
        [&](auto predicate) { return io.WaitAcquire(predicate); }, requested);
    if (claim != TpmResult::Success) {
        if (requested) io.uncertain = true; // A late grant must not be mistaken for a new owner.
        return claim;
    }
    TpmResult result = TpmResult::InterfaceError;
    phase = "prepare";
    bool prepared = false;
    const auto transition = [&](uint32_t request) {
        phase = request == GoIdle ? "normalize" : "cmd-ready";
        return io.BeforePhase() && Transition(read, write,
            [&](auto predicate) { return io.WaitPhase(predicate); }, request);
    };
    uint32_t in = 0, out = 0;
    const uint32_t status = read(Status);
    if (!LocalityZeroGranted(read) || !QuiescentControl(read, status)) {
        io.uncertain = true;
        result = TpmResult::Busy;
    } else if (!io.Before()) {
        result = TpmResult::Timeout;
    } else if ((result = PrepareCommand(read, transition)) != TpmResult::Success) {
        io.uncertain = true;
    } else {
        prepared = true;
        phase = "buffer";
        if (!BufferWindow(read, CommandSize, CommandAddress, count, in) ||
            !BufferWindow(read, ResponseSizeRegister, ResponseAddress, HeaderBytes, out)) {
            result = TpmResult::Unadmitted; // Cleanup below still returns the TPM to Idle.
        } else {
            result = TpmResult::InterfaceError;
            phase = "pre-command";
            if (!LocalityZeroGranted(read) || read(Status) != 0 || read(Start) != 0 || read(Request) != 0 ||
                !ClearStaleCancel(read, write)) {
                io.uncertain = true;
            } else if (io.Before()) {
                for (uint32_t i = 0; i < count; ++i) io.Write8(in + i, command[i]);
                write(Start, Invoke);
                phase = "command";
                if (!io.Wait([&] { return read(Start) == 0; })) {
                    result = TpmResult::Timeout;
                    io.uncertain = true;
                } else if (read(Status) & Fatal) {
                    phase = "fatal";
                    io.uncertain = true;
                } else {
                    phase = "response";
                    for (uint32_t i = 0; i < HeaderBytes; ++i) response[i] = io.Read8(out + i);
                    const uint32_t size = GetBe(response + 2, 4);
                    const uint32_t window = read(ResponseSizeRegister);
                    if (size < HeaderBytes || size > responseCapacity || size > window) {
                        result = TpmResult::InvalidResponse;
                    } else {
                        for (uint32_t i = HeaderBytes; i < size; ++i) response[i] = io.Read8(out + i);
                        responseBytes = size;
                        result = TpmResult::Success;
                    }
                }
            } else {
                result = TpmResult::Timeout;
                io.uncertain = true;
            }
        }
    }
    if (!io.uncertain) {
        if (prepared && (!io.Before() || !transition(GoIdle))) {
            io.uncertain = true;
            if (result == TpmResult::Success) result = TpmResult::Timeout;
            phase = "cleanup";
        }
        if (!io.uncertain && LocalityZeroGranted(read)) write(LocalControl, Relinquish);
    }
    return result;
}

} // namespace brook::tpm::crb
