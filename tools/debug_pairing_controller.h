#pragma once

#include "debug_pairing_session.h"
#include "update/debug_pairing_state.h"

namespace brook::debug_pairing {

// Single-owner worker state. Only a freshly confirmed local action may call
// ApplyLocal. Pairing network handling receives only Read and Complete frames.
class PairingController {
public:
    enum class Action { ShowCode, NewCode, Dismiss, Remove, Disable };
    enum class CandidateGate { Dispatch, Enroll, Cancel };
    struct Backend {
        PairingSession::Clock clock;
        bool (*random)(uint8_t*, size_t, void*);
        bool (*persist)(const StoreState&, void*);
        bool (*revoke)(void*);
        void* context;
        bool (*candidateGate)(CandidateGate,uint64_t,void*) = nullptr;
    };

    PairingController(const Backend& backend, bool checkedMount, PolicyRead read,
                      bool existingLegacy, const StoreState& record);
    PairingController(const PairingController&) = delete;
    PairingController& operator=(const PairingController&) = delete;
    ~PairingController();

    uint64_t Generation() const { return generation_; }
    InstallPolicy Policy() const { return policy_; }
    bool Available() const { return available_; }
    bool Enabled() const { return enabled_; }
    unsigned OperatorCount() const { return enabled_ ? record_.count : 0; }
    uint64_t CodeGeneration() const { return window_.Generation(); }
    bool Fingerprints(uint8_t (&device)[32], uint8_t (&operators)[StoreOperators][32]) const;

    // A network monitor may withdraw or replace the endpoint. Either change
    // cancels the code; only local confirmation opens a replacement.
    bool SetEndpoint(const PairingEndpoint& endpoint);
    void Tick();
    bool ApplyLocal(Action action, uint64_t generation, unsigned index = 0);
    bool ReadLocalCode(uint8_t (&code)[wire::CodeBytes], uint64_t& expires);
    bool Begin(const uint8_t (&client)[wire::C1Bytes],
               uint8_t (&server)[wire::S1Bytes], const void* owner = nullptr);
    bool Complete(const uint8_t (&confirm)[wire::C2Bytes], uint8_t (&result)[wire::S2Bytes],
                  const void* owner = nullptr);
    bool HasAttempt(const void* owner) const;
    void Abandon(const void* owner);

private:
    static bool Enroll(const uint8_t* key, const uint8_t* origin, size_t length, void* self);
    bool OpenCode();
    bool CloseCode();
    bool Store(const StoreState& next);
    bool Remove(unsigned index);
    void ClearCode();
    void DropAttempt();
    bool Revoke();
    uint64_t Now() const { return backend_.clock(backend_.context); }

    Backend backend_;
    Window window_;
    PairingEndpoint endpoint_{};
    StoreState record_{};
    InstallPolicy policy_;
    bool available_ = false, blocked_ = false, enabled_ = false, endpointReady_ = false;
    uint64_t generation_ = 1;
    uint8_t code_[wire::CodeBytes]{};
    alignas(PairingSession) unsigned char active_[sizeof(PairingSession)]{};
    PairingSession* session_ = nullptr;
    const void* sessionOwner_ = nullptr;
};

} // namespace brook::debug_pairing
