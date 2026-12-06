#pragma once

#include "debug_pairing_controller.h"

namespace brook::debug_pairing {

// Transport of a single accepted socket, driven by one worker owner. A caller
// provides only nonblocking reads/writes and feeds local control events before
// each step. The controller opens a live attempt only on a complete C1.
class PairingTransport {
public:
    using Receive = int (*)(uint8_t*, size_t, void*);
    using Send = int (*)(const uint8_t*, size_t, void*);
    // Read/write callbacks return positive transferred bytes, zero for retry,
    // and a negative result on EOF/error. They must not block.
    PairingTransport(PairingController& controller, PairingSession::Clock clock, void* time,
                     Receive receive, Send send, void* io);
    PairingTransport(const PairingTransport&) = delete;
    PairingTransport& operator=(const PairingTransport&) = delete;
    ~PairingTransport();

    enum class Status { Waiting, Close, Committed };
    Status Step();
    bool WantsWrite() const { return flight_ == Flight::S1 || flight_ == Flight::S2; }
    void Cancel();

private:
    enum class Flight { C1, S1, C2, S2, Closed };
    void Next(Flight step);
    Status Transfer(uint8_t* bytes, size_t size, bool write);
    Status Close(Status status);

    PairingController& controller_;
    PairingSession::Clock clock_;
    void* time_;
    Receive receive_;
    Send send_;
    void* io_;
    Flight flight_ = Flight::C1;
    size_t offset_ = 0;
    uint64_t generation_, deadline_;
    bool ownsAttempt_ = false;
    uint8_t c1_[wire::C1Bytes]{}, s1_[wire::S1Bytes]{}, c2_[wire::C2Bytes]{}, s2_[wire::S2Bytes]{};
};

} // namespace brook::debug_pairing
