#include "debug_pairing_session.h"

#include <cstring>
#include <openssl/mem.h>
#include <openssl/rand.h>

namespace brook::debug_pairing {
using namespace wire;

PairingSession::~PairingSession() { Fail(); }

void PairingSession::Fail()
{
    if (attempt_) window_.FinishAttempt(attempt_, AttemptOutcome::Failed, clock_(context_));
    attempt_ = {};
    closed_ = true;
}

bool PairingSession::Begin(const uint8_t (&client)[C1Bytes], const uint8_t (&code)[CodeBytes],
                           const uint8_t (&seed)[32], const PairingEndpoint& endpoint,
                           uint8_t (&server)[S1Bytes])
{
    if (closed_ || attempt_ || !clock_ || !ValidC1(client, sizeof(client))) return false;
    std::memset(server, 0, sizeof(server));
    if (!ValidEndpoint(endpoint.kind, endpoint.address, endpoint.bridgePort) ||
        !Nonzero(endpoint.boot, sizeof(endpoint.boot)) || !Nonzero(seed, sizeof(seed))) return false;
    attempt_ = window_.Begin(clock_(context_));
    if (!attempt_) return false;

    std::memcpy(client_, client, sizeof(client_));
    std::memcpy(server + BootOffset, endpoint.boot, sizeof(endpoint.boot));
    server[S1Kind] = endpoint.kind;
    std::memcpy(server + S1Address, endpoint.address, sizeof(endpoint.address));
    std::memcpy(server + S1Port, endpoint.bridgePort, sizeof(endpoint.bridgePort));

    uint8_t shared[64]{};
    PakeExchange pake;
    const bool ready = RAND_bytes(server + NonceOffset, 32) &&
        pake.Begin(PakeRole::Device, code, server + SpakeOffset) &&
        pake.Finish(client_ + SpakeOffset, shared) &&
        ProvePairingDevice(client_, server, seed, shared, secrets_);
    OPENSSL_cleanse(shared, sizeof(shared));
    window_.Tick(clock_(context_));
    if (!ready || window_.Generation() != attempt_.generation || window_.State() != CodeState::InProgress) {
        std::memset(server, 0, sizeof(server));
        Fail();
        return false;
    }
    return true;
}

bool PairingSession::Complete(const uint8_t (&confirm)[C2Bytes], uint8_t (&result)[S2Bytes],
                              Commit commit, void* store)
{
    std::memset(result, 0, sizeof(result));
    if (closed_ || !attempt_) return false;
    if (!commit || !VerifyPairingOperator(client_, confirm, secrets_) ||
        !window_.FinishAttempt(attempt_, AttemptOutcome::ProofVerified, clock_(context_))) {
        Fail();
        return false;
    }

    // Separate the authenticated proof from publication. A storage refusal
    // consumes the code and produces no frame, including no partial S2.
    uint8_t pending[S2Bytes]{};
    const bool committed = EncodePairingCommitted(confirm, pending, secrets_) &&
        commit(client_ + PublicOffset, client_ + C1Origin, client_[C1OriginLength], store);
    const bool finished = window_.FinishEnrollment(attempt_);
    attempt_ = {};
    closed_ = true;
    if (!committed || !finished) return false;
    std::memcpy(result, pending, sizeof(result));
    return true;
}

} // namespace brook::debug_pairing
