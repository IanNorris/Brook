#pragma once
// TPM 2.0 seal/unseal client for BRKVOL1 TPM slots (design 5.4). Freestanding
// C++17: the kernel supplies the Transport (locality-zero CRB/FIFO, gated by
// SealCommandAllowed); host tests supply swtpm or a recorded transcript.
//
// Reworked from the 9 Dec draft (claude/tpm-support cf3d13150): the RSA-salted
// HMAC sessions, AES-128 parameter encryption, PolicyAuthValue PIN and the
// NV/persistent-SRK paths are gone. What remains is exactly section 5.4:
//   - transient SRK from a fixed ECC template (P-384, else P-256), created only
//     when TPM_PT_PERMANENT.ownerAuthSet is clear (never a failed owner auth);
//   - binding id = first 16 bytes of SHA-384(SRK Name);
//   - sealed keyedhash object: fixedTPM|fixedParent|adminWithPolicy|noDA,
//     userWithAuth clear, authPolicy = PolicyPCR over the SHA-256 bank;
//   - unseal through an unsalted policy session; PolicyGetDigest is compared
//     with the stored policy first, so a PCR mismatch never reaches Unseal;
//   - no NV access, no persistent handles; every transient object and session
//     is flushed on every path.
// PINs never go to the TPM: a TPM+PIN slot mixes Argon2id(PIN) outside the TPM
// (BRKVOL1 AND-composition), so nothing here can touch the DA counter.
#include <stddef.h>
#include <stdint.h>

#include "tpm2_wire.h"

namespace brook::tpm2 {

constexpr uint32_t MaxPublicBytes = 256, MaxPrivateBytes = 512;
constexpr uint32_t SealedBlobVersion = 1;
constexpr uint32_t SealedBlobMax = 2 + 2 + MaxPublicBytes + 2 + MaxPrivateBytes;

enum class Status : uint8_t { Ok, Transport, Malformed, Tpm, Refused, Unsupported, PolicyMismatch, Argument, Entropy };
struct Result {
    Status status = Status::Ok;
    uint32_t rc = 0;      // TPM response code when status == Tpm
    uint32_t command = 0; // command code involved
    bool Ok() const { return status == Status::Ok; }
};
const char* StatusName(Status status);
// Short TPM command name for diagnostics ("CreatePrimary"), or nullptr.
const char* CommandName(uint32_t command);
// TPM warnings that mean "not executed, send it again" (RETRY, YIELDED, TESTING).
inline bool RetryableRc(uint32_t rc) { return rc == 0x922 || rc == 0x908 || rc == 0x90a; }
constexpr unsigned MaxRetries = 8;

class Transport {
public:
    // One command in, one complete response out. False: no reliable response.
    virtual bool Transact(const uint8_t* command, uint32_t commandBytes, uint8_t* response, uint32_t capacity,
                          uint32_t& responseBytes) = 0;
    // Back-off before resending a command the TPM answered with a retryable
    // warning (RetryableRc). Default: no delay.
    virtual void Pause(uint32_t microseconds) { (void)microseconds; }

protected:
    ~Transport() = default;
};

using RandomFn = bool (*)(void* context, uint8_t* out, uint32_t count);

// TPM2_GetRandom (1..MaxGetRandomBytes, no session) straight through a
// transport with its own buffers, so it may run while a Client command is
// being built (entropy for that command's nonce). Retryable warnings are
// resent up to 3 times. Read-only: nothing in the TPM changes.
Result GetRandom(Transport& transport, uint8_t* out, uint16_t bytes);

struct Srk {
    uint32_t handle = 0;
    uint8_t templateId = 0;
    uint16_t nameBytes = 0;
    uint8_t name[2 + 48]{};
    uint8_t binding[16]{}; // first 16 bytes of SHA-384(name)
};

// Serialized sealed object (BRKVOL1 slot "sealed blob" field):
//   u8 version (1) | u8 SRK template id | TPM2B_PUBLIC | TPM2B_PRIVATE
struct SealedObject {
    uint8_t templateId = 0;
    uint16_t publicBytes = 0, privateBytes = 0;
    uint8_t publicArea[MaxPublicBytes]{};
    uint8_t privateArea[MaxPrivateBytes]{};
};
uint32_t EncodeSealed(const SealedObject& object, uint8_t* out, uint32_t capacity);
bool DecodeSealed(const uint8_t* in, uint32_t count, SealedObject& object);

// Software PolicyPCR digest (SHA-256 bank), values in ascending PCR order.
void PolicyPcrDigest(uint32_t mask, const uint8_t (*values)[DigestBytes], uint8_t (&digest)[DigestBytes]);
uint32_t PopCount(uint32_t v);

class Client {
public:
    Client(Transport& transport, RandomFn random, void* randomContext)
        : transport_(transport), random_(random), randomContext_(randomContext) {}

    // Host tests only (firmware starts the TPM on real platforms; the kernel
    // allowlist refuses Startup).
    Result Startup(bool clear);
    Result Shutdown(bool state);
    Result GetProperty(uint32_t property, uint32_t& value);
    Result HasEccCurve(uint16_t curve, bool& present);
    // SHA-256 bank, ascending; values must hold PopCount(mask) digests.
    Result PcrRead(uint32_t mask, uint8_t (*values)[DigestBytes]);
    // PCR_Event on PCR 12 (the TPM hashes data into every active bank).
    Result PcrEvent(const uint8_t* data, uint16_t bytes);

    // Owner-hierarchy transient SRK. Refuses (Status::Refused) when ownerAuth
    // is set, so a wrong owner authorization is never presented.
    Result OpenSrk(Srk& srk);
    Result Seal(const Srk& srk, uint32_t pcrMask, const uint8_t (&policy)[DigestBytes], const uint8_t* secret,
                uint16_t secretBytes, SealedObject& out);
    // Load + policy session + PolicyPCR + PolicyGetDigest check + Unseal + flush.
    Result Unseal(const Srk& srk, const SealedObject& object, uint32_t pcrMask,
                  const uint8_t (&policy)[DigestBytes], uint8_t* secret, uint16_t capacity, uint16_t& secretBytes);
    Result FlushContext(uint32_t handle);

    uint32_t CommandsSent() const { return commands_; }
    // Diagnostics for the last OpenSrk: whether P-384 was listed and the
    // result of the P-384 CreatePrimary (Ok when it was not attempted).
    bool SrkP384Listed() const { return p384Listed_; }
    const Result& SrkP384Attempt() const { return p384Attempt_; }
    uint32_t Retries() const { return retries_; }

private:
    Result Execute(uint32_t code, const uint32_t* handles, uint32_t handleCount, uint32_t authSession,
                   const uint8_t* parameters, uint32_t parameterBytes, uint32_t responseHandles,
                   uint32_t* outHandles, Reader& out);
    Result CreateSrk(uint8_t templateId, Srk& srk);
    Result StartPolicySession(uint32_t& session);

    Transport& transport_;
    RandomFn random_;
    void* randomContext_;
    uint8_t command_[MaxCommandBytes]{};
    uint8_t response_[MaxCommandBytes]{};
    uint8_t parameters_[MaxCommandBytes]{};
    uint32_t commands_ = 0;
    uint32_t retries_ = 0;
    bool p384Listed_ = false;
    Result p384Attempt_{};
};

} // namespace brook::tpm2
