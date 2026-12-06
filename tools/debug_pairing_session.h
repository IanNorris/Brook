#pragma once

#include "debug_pairing_crypto.h"
#include "update/debug_pairing_lifecycle.h"

namespace brook::debug_pairing {

struct PairingEndpoint {
    uint8_t kind;
    uint8_t address[4];
    uint8_t bridgePort[2];
    uint8_t boot[16];
};

// All methods run on the controller's serialized owner. Network code can
// supply frames only. The controller owns the code, identity, clock, and
// persistence callback. Destroying the object burns a begun attempt.
class PairingSession {
public:
    using Clock = uint64_t (*)(void*);
    using Commit = bool (*)(const uint8_t* key, const uint8_t* origin, size_t length, void*);

    PairingSession(Window& window, Clock clock, void* context)
        : window_(window), clock_(clock), context_(context) {}
    PairingSession(const PairingSession&) = delete;
    PairingSession& operator=(const PairingSession&) = delete;
    ~PairingSession();

    bool Begin(const uint8_t (&client)[wire::C1Bytes], const uint8_t (&code)[wire::CodeBytes],
               const uint8_t (&seed)[32], const PairingEndpoint& endpoint,
               uint8_t (&server)[wire::S1Bytes]);
    bool Complete(const uint8_t (&confirm)[wire::C2Bytes], uint8_t (&result)[wire::S2Bytes],
                  Commit commit, void* store);

private:
    void Fail();

    Window& window_;
    Clock clock_;
    void* context_;
    Attempt attempt_{};
    bool closed_ = false;
    uint8_t client_[wire::C1Bytes]{};
    PairingSecrets secrets_;
};

} // namespace brook::debug_pairing
