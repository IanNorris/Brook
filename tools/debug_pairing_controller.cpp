#include "debug_pairing_controller.h"

#include <cstring>
#include <new>
#include <openssl/mem.h>
#include <openssl/sha.h>

namespace brook::debug_pairing {

PairingController::PairingController(const Backend& backend, bool checkedMount, PolicyRead read,
                                     bool existingLegacy, const StoreState& record)
    : backend_(backend), policy_(SelectInstallPolicy(read, existingLegacy))
{
    available_ = checkedMount && backend.clock && backend.random && backend.persist && backend.revoke;
    if (read == PolicyRead::Invalid || (read == PolicyRead::Valid && !ValidStoreState(record))) {
        blocked_ = true;
        policy_ = InstallPolicy::Fresh;
    } else if (available_ && read == PolicyRead::Valid) {
        record_ = record;
        enabled_ = record.enabled;
    }
}

PairingController::~PairingController()
{
    DropAttempt();
    ClearCode();
    OPENSSL_cleanse(&record_, sizeof(record_));
}

void PairingController::ClearCode() { OPENSSL_cleanse(code_, sizeof(code_)); }

void PairingController::DropAttempt()
{
    if (!session_) return;
    session_->~PairingSession();
    session_ = nullptr;
    sessionOwner_ = nullptr;
    OPENSSL_cleanse(active_, sizeof(active_));
}

bool PairingController::HasAttempt(const void* owner) const
{
    return session_ && sessionOwner_ == owner && window_.State() == CodeState::InProgress;
}

void PairingController::Abandon(const void* owner)
{
    if (sessionOwner_ == owner) DropAttempt();
}

bool PairingController::CloseCode()
{
    DropAttempt();
    if (!window_.Close()) return false;
    ClearCode();
    return true;
}

bool PairingController::SetEndpoint(const PairingEndpoint& endpoint)
{
    if (!available_) return false;
    const bool valid = wire::ValidEndpoint(endpoint.kind, endpoint.address, endpoint.bridgePort) &&
        wire::Nonzero(endpoint.boot, sizeof(endpoint.boot));
    const bool same = endpointReady_ && valid &&
        endpoint.kind == endpoint_.kind &&
        !std::memcmp(endpoint.address, endpoint_.address, sizeof(endpoint_.address)) &&
        !std::memcmp(endpoint.bridgePort, endpoint_.bridgePort, sizeof(endpoint_.bridgePort)) &&
        !std::memcmp(endpoint.boot, endpoint_.boot, sizeof(endpoint_.boot));
    if (!same && !CloseCode()) return false;
    endpoint_ = endpoint;
    endpointReady_ = valid;
    return valid;
}

void PairingController::Tick()
{
    if (!available_) return;
    window_.Tick(Now());
    if (window_.State() != CodeState::InProgress) DropAttempt();
    if (window_.State() == CodeState::Absent) ClearCode();
}

bool PairingController::Revoke()
{
    // The worker and ordinary bridge adapter must fence and close before a
    // replacement is persisted or any new listener can claim a generation.
    enabled_ = false;
    if (backend_.revoke(backend_.context)) return true;
    blocked_ = true;
    return false;
}

bool PairingController::Store(const StoreState& next)
{
    if (!backend_.persist(next, backend_.context)) {
        (void)Revoke();
        blocked_ = true;
        return false;
    }
    OPENSSL_cleanse(&record_, sizeof(record_));
    record_ = next;
    enabled_ = next.enabled;
    blocked_ = false;
    policy_ = InstallPolicy::Local;
    return true;
}

bool PairingController::OpenCode()
{
    if (blocked_ || !endpointReady_ || record_.count == StoreOperators || !CloseCode()) return false;
    uint8_t fresh[wire::CodeBytes]{};
    bool ok = backend_.random(fresh, sizeof(fresh), backend_.context);
    if (ok && !record_.enabled) {
        StoreState next{};
        next.enabled = true;
        ok = backend_.random(next.deviceSeed, sizeof(next.deviceSeed), backend_.context) && ValidStoreState(next);
        if (ok && (policy_ == InstallPolicy::Legacy || backend_.candidateGate)) {
            // The checked candidate gate persists the first key and device
            // identity together. An abandoned code leaves enrollment alone.
            record_ = next;
            enabled_ = true;
        } else if (ok) {
            ok = Store(next);
        }
        OPENSSL_cleanse(&next, sizeof(next));
    }
    if (ok && window_.Open(Now())) {
        fresh[0] &= 3;
        std::memcpy(code_, fresh, sizeof(code_));
    } else {
        ok = false;
    }
    OPENSSL_cleanse(fresh, sizeof(fresh));
    return ok;
}

bool PairingController::Remove(unsigned index)
{
    if (blocked_ || !enabled_ || index >= record_.count || !CloseCode()) return false;
    StoreState next = record_;
    for (unsigned i = index; i + 1 < next.count; ++i)
        std::memcpy(next.operatorKey[i], next.operatorKey[i + 1], 32);
    std::memset(next.operatorKey[--next.count], 0, 32);
    if (!next.count) {
        next.originBytes = 0;
        std::memset(next.origin, 0, sizeof(next.origin));
    }
    const bool ok = Revoke() && Store(next);
    OPENSSL_cleanse(&next, sizeof(next));
    return ok;
}

bool PairingController::ApplyLocal(Action action, uint64_t generation, unsigned index)
{
    if (!available_ || generation != generation_ || generation_ == MaxMonotonicValue) return false;
    Tick();
    ++generation_;
    switch (action) {
        case Action::ShowCode:
            return OpenCode();
        case Action::NewCode:
            return window_.PairingListenerAllowed(Now()) && OpenCode();
        case Action::Dismiss:
            return CloseCode();
        case Action::Remove:
            return Remove(index);
        case Action::Disable:
            if (!CloseCode()) return false;
            return Revoke() && Store({});
    }
    return false;
}

bool PairingController::Fingerprints(uint8_t (&device)[32],
                                     uint8_t (&operators)[StoreOperators][32]) const
{
    std::memset(device, 0, sizeof(device));
    std::memset(operators, 0, sizeof(operators));
    if (!enabled_) return false;
    uint8_t secret[64], publicKey[32];
    ED25519_keypair_from_seed(publicKey, secret, record_.deviceSeed);
    OPENSSL_cleanse(secret, sizeof(secret));
    SHA256(publicKey, sizeof(publicKey), device);
    for (unsigned i = 0; i < record_.count; ++i) SHA256(record_.operatorKey[i], 32, operators[i]);
    return true;
}

bool PairingController::ReadLocalCode(uint8_t (&code)[wire::CodeBytes], uint64_t& expires)
{
    Tick();
    OPENSSL_cleanse(code, sizeof(code));
    expires = 0;
    if (!available_ || !enabled_) return false;
    const uint64_t now = Now();
    const uint64_t remaining = window_.RemainingMs(now);
    if (!remaining) return false;
    expires = now + remaining;
    std::memcpy(code, code_, sizeof(code));
    return true;
}

bool PairingController::Begin(const uint8_t (&client)[wire::C1Bytes], uint8_t (&server)[wire::S1Bytes],
                              const void* owner)
{
    Tick();
    std::memset(server, 0, sizeof(server));
    if (!available_ || !enabled_ || record_.count == StoreOperators || session_ ||
        !window_.PairingListenerAllowed(Now()) ||
        (backend_.candidateGate && !backend_.candidateGate(CandidateGate::Dispatch,
                                                          window_.Generation(),backend_.context))) return false;
    session_ = new (active_) PairingSession(window_, backend_.clock, backend_.context);
    sessionOwner_ = owner;
    if (session_->Begin(client, code_, record_.deviceSeed, endpoint_, server)) return true;
    DropAttempt();
    return false;
}

bool PairingController::Enroll(const uint8_t* key, const uint8_t* origin, size_t length, void* self)
{
    auto& worker = *static_cast<PairingController*>(self);
    worker.ClearCode();
    StoreState next = worker.record_;
    if (next.count >= StoreOperators) {
        OPENSSL_cleanse(&next, sizeof(next));
        return false;
    }
    std::memcpy(next.operatorKey[next.count++], key, 32);
    next.originBytes = static_cast<uint8_t>(length);
    std::memset(next.origin, 0, sizeof(next.origin));
    std::memcpy(next.origin, origin, length);
    const bool replacement = worker.policy_ == InstallPolicy::Legacy || worker.record_.count;
    const bool admitted=ValidStoreState(next) &&
        (!worker.backend_.candidateGate || worker.backend_.candidateGate(CandidateGate::Enroll,
            worker.window_.Generation(),worker.backend_.context));
    const bool revoked=admitted && (!replacement || worker.Revoke());
    const bool ok=revoked && worker.Store(next);
    if(admitted && !revoked && worker.backend_.candidateGate)
        (void)worker.backend_.candidateGate(CandidateGate::Cancel,worker.window_.Generation(),
                                           worker.backend_.context);
    OPENSSL_cleanse(&next, sizeof(next));
    return ok;
}

bool PairingController::Complete(const uint8_t (&confirm)[wire::C2Bytes], uint8_t (&result)[wire::S2Bytes],
                                 const void* owner)
{
    std::memset(result, 0, sizeof(result));
    Tick();
    if (!session_ || sessionOwner_ != owner || generation_ == MaxMonotonicValue) return false;
    if (backend_.candidateGate && !backend_.candidateGate(CandidateGate::Dispatch,
                                                         window_.Generation(),backend_.context)) {
        (void)CloseCode();
        return false;
    }
    const bool ok = session_->Complete(confirm, result, Enroll, this);
    if (window_.State() == CodeState::Absent) {
        ClearCode();
        ++generation_;
    }
    DropAttempt();
    return ok;
}

} // namespace brook::debug_pairing
