#include "debug_pairing_crypto.h"

#include <cstring>
#include <openssl/hkdf.h>
#include <openssl/hmac.h>
#include <openssl/mem.h>
#include <openssl/sha.h>

namespace brook::debug_pairing {
namespace {

using namespace wire;
constexpr size_t KeyBytes = 32;

struct SecretKey {
    uint8_t bytes[64]{};
    ~SecretKey() { OPENSSL_cleanse(bytes, sizeof(bytes)); }
};

struct Part { const uint8_t* bytes; size_t length; };

template <size_t LabelBytes, typename... Parts>
void Hash(uint8_t (&out)[32], const char (&label)[LabelBytes], Parts... values)
{
    SHA256_CTX hash;
    SHA256_Init(&hash);
    SHA256_Update(&hash, label, LabelBytes - 1);
    (SHA256_Update(&hash, values.bytes, values.length), ...);
    SHA256_Final(out, &hash);
}

template <size_t LabelBytes>
bool Tag(uint8_t (&out)[32], const uint8_t* key, const char (&label)[LabelBytes],
         const PairingSecrets& secrets, const uint8_t* suffix = nullptr, size_t length = 0)
{
    uint8_t input[LabelBytes - 1 + KeyBytes + wire::C2Bytes + 1];
    std::memcpy(input, label, LabelBytes - 1);
    std::memcpy(input + LabelBytes - 1, secrets.transcript, KeyBytes);
    if (length) std::memcpy(input + LabelBytes - 1 + KeyBytes, suffix, length);
    return HMAC(EVP_sha256(), key, KeyBytes, input, LabelBytes - 1 + KeyBytes + length, out, nullptr) == out;
}

bool MatchPin(const uint8_t* client, const uint8_t* server)
{
    uint8_t actual[32];
    SHA256(server + PublicOffset, sizeof(actual), actual);
    return (!Nonzero(client + C1Pin, 32) || !CRYPTO_memcmp(actual, client + C1Pin, 32)) &&
        (!Nonzero(client + BootOffset, 16) || !CRYPTO_memcmp(server + BootOffset, client + BootOffset, 16));
}

bool Derive(const uint8_t (&spake)[64], const uint8_t (&client)[C1Bytes], const uint8_t (&server)[S1Bytes],
            PairingSecrets& secrets)
{
    Hash(secrets.transcript, Transcript, Part{client, sizeof(client)}, Part{server, S1Confirm});
    return HKDF(secrets.keys, sizeof(secrets.keys), EVP_sha256(), spake, sizeof(spake),
                secrets.transcript, sizeof(secrets.transcript),
                reinterpret_cast<const uint8_t*>(Keys), sizeof(Keys) - 1) == 1;
}

bool CommittedTag(uint8_t (&tag)[32], const uint8_t (&confirm)[C2Bytes], const PairingSecrets& secrets)
{
    uint8_t suffix[C2Bytes + 1];
    std::memcpy(suffix, confirm, C2Bytes);
    suffix[C2Bytes] = 1;
    return Tag(tag, secrets.keys + 2 * KeyBytes, Committed, secrets, suffix, sizeof(suffix));
}

} // namespace

PakeExchange::~PakeExchange() { SPAKE2_CTX_free(context_); }

bool PakeExchange::Begin(PakeRole role, const uint8_t (&code)[wire::CodeBytes], uint8_t* message)
{
    if (used_ || !message || !wire::ValidCode(code)) return false;
    used_ = true;
    const bool client = role == PakeRole::Client;
    const auto* alice = reinterpret_cast<const uint8_t*>(wire::Alice);
    const auto* bob = reinterpret_cast<const uint8_t*>(wire::Bob);
    context_ = SPAKE2_CTX_new(client ? spake2_role_alice : spake2_role_bob,
                            client ? alice : bob, client ? sizeof(wire::Alice) - 1 : sizeof(wire::Bob) - 1,
                            client ? bob : alice, client ? sizeof(wire::Bob) - 1 : sizeof(wire::Alice) - 1);
    size_t size = 0;
    const bool ready = context_ && SPAKE2_generate_msg(context_, message, &size, 32, code, sizeof(code)) &&
        size == 32;
    if (!ready) { SPAKE2_CTX_free(context_); context_ = nullptr; }
    return ready;
}

bool PakeExchange::Finish(const uint8_t* peer, uint8_t (&shared)[64])
{
    size_t size = 0;
    const bool ready = context_ && peer && SPAKE2_process_msg(context_, shared, &size, sizeof(shared), peer, 32) &&
        size == sizeof(shared);
    SPAKE2_CTX_free(context_);
    context_ = nullptr;
    if (!ready) OPENSSL_cleanse(shared, sizeof(shared));
    return ready;
}

PairingSecrets::~PairingSecrets()
{
    OPENSSL_cleanse(transcript, sizeof(transcript));
    OPENSSL_cleanse(keys, sizeof(keys));
}

bool ProvePairingDevice(const uint8_t (&client)[C1Bytes], uint8_t (&server)[S1Bytes],
                        const uint8_t (&seed)[32], const uint8_t (&spake)[64], PairingSecrets& secrets)
{
    secrets.ready = false;
    std::memcpy(server, S1Magic, 8);
    SecretKey key;
    ED25519_keypair_from_seed(server + PublicOffset, key.bytes, seed);
    if (!ValidC1(client, sizeof(client)) || !ValidS1(server, sizeof(server)) || !MatchPin(client, server))
        return false;
    uint8_t digest[32], tag[32];
    Hash(digest, DeviceProof, Part{client, sizeof(client)}, Part{server, S1Proof});
    if (!ED25519_sign(server + S1Proof, digest, sizeof(digest), key.bytes) ||
        !Derive(spake, client, server, secrets)) return false;
    if (!Tag(tag, secrets.keys, ServerConfirm, secrets)) return false;
    std::memcpy(server + S1Confirm, tag, sizeof(tag));
    secrets.ready = true;
    return true;
}

bool VerifyPairingDevice(const uint8_t (&client)[C1Bytes], const uint8_t (&server)[S1Bytes],
                         const uint8_t (&spake)[64], PairingSecrets& secrets)
{
    secrets.ready = false;
    if (!ValidC1(client, sizeof(client)) || !ValidS1(server, sizeof(server)) || !MatchPin(client, server))
        return false;
    uint8_t digest[32], tag[32];
    Hash(digest, DeviceProof, Part{client, sizeof(client)}, Part{server, S1Proof});
    if (!ED25519_verify(digest, sizeof(digest), server + S1Proof, server + PublicOffset) ||
        !Derive(spake, client, server, secrets)) return false;
    secrets.ready = Tag(tag, secrets.keys, ServerConfirm, secrets) &&
        !CRYPTO_memcmp(tag, server + S1Confirm, sizeof(tag));
    return secrets.ready;
}

bool ProvePairingOperator(const uint8_t (&client)[C1Bytes], uint8_t (&confirm)[C2Bytes],
                          const uint8_t (&seed)[32], const PairingSecrets& secrets)
{
    if (!secrets.ready) return false;
    uint8_t publicKey[32], digest[32], tag[32];
    SecretKey key;
    ED25519_keypair_from_seed(publicKey, key.bytes, seed);
    if (CRYPTO_memcmp(publicKey, client + PublicOffset, sizeof(publicKey))) return false;
    std::memcpy(confirm, C2Magic, 8);
    Hash(digest, OperatorProof, Part{secrets.transcript, sizeof(secrets.transcript)});
    if (!ED25519_sign(confirm + C2Proof, digest, sizeof(digest), key.bytes)) return false;
    if (!Tag(tag, secrets.keys + KeyBytes, ClientConfirm, secrets, confirm + C2Proof, 64)) return false;
    std::memcpy(confirm + C2Confirm, tag, sizeof(tag));
    return true;
}

bool VerifyPairingOperator(const uint8_t (&client)[C1Bytes], const uint8_t (&confirm)[C2Bytes],
                           const PairingSecrets& secrets)
{
    if (!secrets.ready || !ValidC2(confirm, sizeof(confirm))) return false;
    uint8_t digest[32], tag[32];
    if (!Tag(tag, secrets.keys + KeyBytes, ClientConfirm, secrets, confirm + C2Proof, 64) ||
        CRYPTO_memcmp(tag, confirm + C2Confirm, sizeof(tag))) return false;
    Hash(digest, OperatorProof, Part{secrets.transcript, sizeof(secrets.transcript)});
    return ED25519_verify(digest, sizeof(digest), confirm + C2Proof, client + PublicOffset) == 1;
}

bool EncodePairingCommitted(const uint8_t (&confirm)[C2Bytes], uint8_t (&result)[S2Bytes],
                            const PairingSecrets& secrets)
{
    uint8_t tag[32];
    if (!secrets.ready || !CommittedTag(tag, confirm, secrets)) return false;
    std::memcpy(result, S2Magic, 8);
    result[S2Status] = 1;
    std::memcpy(result + S2Confirm, tag, sizeof(tag));
    return true;
}

bool VerifyPairingCommitted(const uint8_t (&confirm)[C2Bytes], const uint8_t (&result)[S2Bytes],
                            const PairingSecrets& secrets)
{
    if (!secrets.ready || !ValidS2(result, sizeof(result))) return false;
    uint8_t tag[32];
    return CommittedTag(tag, confirm, secrets) && !CRYPTO_memcmp(tag, result + S2Confirm, sizeof(tag));
}

} // namespace brook::debug_pairing
