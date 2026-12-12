#pragma once
// Glue between the TPM 2.0 client and BRKVOL1 TPM slots (design 5.4).
#include "../../../shared/crypt/brkvol.h"
#include "tpm2_client.h"

namespace brook::tpm2 {

// Context for brkvol_factors.tpm_unseal. The SRK is opened once by the caller
// (its binding goes into brkvol_factors.tpm_binding); brkvol only calls the
// callback for a slot whose binding id matches, so a foreign TPM sees no
// Load/StartAuthSession/Unseal at all.
struct UnsealContext {
    UnsealContext(Client* c = nullptr, const Srk* s = nullptr) : client(c), srk(s) {}
    Client* client = nullptr;
    const Srk* srk = nullptr;
    unsigned attempts = 0; // callback invocations (each is one Load..Unseal sequence)
    Result last;
};
extern "C" int BrkvolTpmUnseal(void* ctx, const brkvol_tpm_slot* slot, uint8_t secret[32]);

// Enrolment material for a TPM slot: a fresh 32-byte secret sealed under
// PolicyPCR(mask) with the expected PCR values (ascending order). The caller
// passes these into brkvol_slot_spec and wipes `secret` afterwards.
struct Enrolment {
    uint8_t secret[32]{};
    uint8_t policy[DigestBytes]{};
    uint8_t blob[SealedBlobMax]{};
    uint16_t blobBytes = 0;
    uint32_t mask = 0;
};
Result EnrollSecret(Client& client, const Srk& srk, uint32_t mask, const uint8_t (*pcrValues)[DigestBytes],
                    RandomFn random, void* randomContext, Enrolment& out);
// Fill the TPM fields of a slot spec from an enrolment (factors set by caller).
void FillSlotSpec(const Srk& srk, const Enrolment& e, brkvol_slot_spec& spec);

enum class RecoveryCredential { Passphrase, RecoveryKey };
struct RecoveryUnlock {
    int error;
    int copy = -1;
    int slot = -1;
};

// input is NFC UTF-8 for a passphrase or the printed recovery key (length
// excludes NUL). The caller owns and wipes the input and, on success, vmk.
// Either copy may alias header.raw. Only Argon settings in memory are used.
RecoveryUnlock UnlockWithCredential(const uint8_t* copyA, const uint8_t* copyB, brkvol_header& header,
                                    RecoveryCredential kind, const uint8_t* input, size_t inputBytes,
                                    const brkvol_factors& memory, uint8_t (&vmk)[DigestBytes]);

struct HeaderWrites {
    void* context;
    // Write all BRKVOL_COPY_BYTES of copy 0 or 1. flush must make prior writes durable.
    bool (*writeCopy)(void*, unsigned copy, const uint8_t* bytes);
    bool (*flush)(void*);
};

enum class ResealStep {
    Complete, NoLocalSlot, Preconditions, Tpm, BuildSlot,
    OtherCopyWrite, OtherCopyFlush, SelectedCopyWrite, SelectedCopyFlush
};
struct ResealResult {
    ResealStep step;
    int volumeError = BRKVOL_OK;
    Result tpm{};
    bool enrolled = false; // Complete created a new slot rather than replacing one
    int slot = -1;
};

// The trusted loader must have verified and measured its selected authority
// before calling and hold exclusive header access and PCR12 ownership until
// capping. This replaces only an existing local TPM-only slot, unless
// enrollFree is set: then, when no current TPM-only slot is bound to this TPM,
// the first free slot receives a new TPM-only slot (first enrollment after a
// human unlock). Other slots keep their exact bytes either way.
// A successful human unlock remains valid for every result. After any copy
// write is attempted, header holds the candidate. Reread on any write/flush
// failure before retrying, since even a failed I/O may have reached storage.
ResealResult ResealTpmOnly(Client& client, brkvol_header& header, const RecoveryUnlock& unlock,
                           const uint8_t (&vmk)[DigestBytes], RandomFn random, void* randomContext,
                           const HeaderWrites& writes, bool enrollFree = false);

} // namespace brook::tpm2
