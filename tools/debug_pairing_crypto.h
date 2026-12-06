#pragma once

#include "update/debug_pairing_wire.h"
#include <openssl/curve25519.h>

namespace brook::debug_pairing {

enum class PakeRole : uint8_t { Client, Device };

class PakeExchange {
public:
    PakeExchange() = default;
    PakeExchange(const PakeExchange&) = delete;
    PakeExchange& operator=(const PakeExchange&) = delete;
    ~PakeExchange();

    bool Begin(PakeRole role, const uint8_t (&code)[wire::CodeBytes], uint8_t* message);
    bool Finish(const uint8_t* peer, uint8_t (&shared)[64]);

private:
    SPAKE2_CTX* context_ = nullptr;
    bool used_ = false;
};

struct PairingSecrets {
    uint8_t transcript[32]{};
    uint8_t keys[96]{};
    bool ready = false;

    PairingSecrets() = default;
    PairingSecrets(const PairingSecrets&) = delete;
    PairingSecrets& operator=(const PairingSecrets&) = delete;
    ~PairingSecrets();
};

bool ProvePairingDevice(const uint8_t (&client)[wire::C1Bytes], uint8_t (&server)[wire::S1Bytes],
                        const uint8_t (&seed)[32], const uint8_t (&spake)[64], PairingSecrets&);
bool VerifyPairingDevice(const uint8_t (&client)[wire::C1Bytes], const uint8_t (&server)[wire::S1Bytes],
                         const uint8_t (&spake)[64], PairingSecrets&);
bool ProvePairingOperator(const uint8_t (&client)[wire::C1Bytes], uint8_t (&confirm)[wire::C2Bytes],
                          const uint8_t (&seed)[32], const PairingSecrets&);
bool VerifyPairingOperator(const uint8_t (&client)[wire::C1Bytes], const uint8_t (&confirm)[wire::C2Bytes],
                           const PairingSecrets&);
// The caller emits a committed frame only after durable operator enrollment.
bool EncodePairingCommitted(const uint8_t (&confirm)[wire::C2Bytes], uint8_t (&result)[wire::S2Bytes],
                            const PairingSecrets&);
bool VerifyPairingCommitted(const uint8_t (&confirm)[wire::C2Bytes], const uint8_t (&result)[wire::S2Bytes],
                            const PairingSecrets&);

} // namespace brook::debug_pairing
