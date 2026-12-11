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

} // namespace brook::tpm2
