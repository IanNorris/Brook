#include "tpm2_brkvol.h"

#include "../../../shared/crypt/crypt_prims.h"

namespace brook::tpm2 {

extern "C" int BrkvolTpmUnseal(void* ctx, const brkvol_tpm_slot* slot, uint8_t secret[32]) {
    auto* c = static_cast<UnsealContext*>(ctx);
    if (!c || !c->client || !c->srk || !slot) return -1;
    ++c->attempts;
    if (slot->pcr_bank != AlgSha256 || slot->pcr_mask != DefaultPcrMask) {
        c->last = Result{Status::Unsupported, 0, 0};
        return -1;
    }
    for (unsigned i = DigestBytes; i < 48; ++i)
        if (slot->policy[i]) { c->last = Result{Status::Unsupported, 0, 0}; return -1; }
    SealedObject object;
    if (!DecodeSealed(slot->blob, slot->blob_len, object)) {
        c->last = Result{Status::Malformed, 0, 0};
        return -1;
    }
    uint8_t policy[DigestBytes];
    for (unsigned i = 0; i < DigestBytes; ++i) policy[i] = slot->policy[i];
    uint8_t out[64];
    uint16_t n = 0;
    c->last = c->client->Unseal(*c->srk, object, slot->pcr_mask, policy, out, sizeof out, n);
    const bool ok = c->last.Ok() && n == 32;
    if (ok)
        for (unsigned i = 0; i < 32; ++i) secret[i] = out[i];
    brook_crypt_wipe(out, sizeof out);
    brook_crypt_wipe(&object, sizeof object);
    return ok ? 0 : -1;
}

Result EnrollSecret(Client& client, const Srk& srk, uint32_t mask, const uint8_t (*pcrValues)[DigestBytes],
                    RandomFn random, void* randomContext, Enrolment& out) {
    out = Enrolment{};
    if (mask != DefaultPcrMask) return Result{Status::Unsupported, 0, cc::Create};
    if (!random(randomContext, out.secret, sizeof out.secret)) return Result{Status::Transport, 0, 0};
    PolicyPcrDigest(mask, pcrValues, out.policy);
    SealedObject object;
    Result r = client.Seal(srk, mask, out.policy, out.secret, sizeof out.secret, object);
    if (r.Ok()) {
        const uint32_t n = EncodeSealed(object, out.blob, sizeof out.blob);
        if (!n || n > BRKVOL_TPM_BLOB_MAX) r = Result{Status::Malformed, cc::Create, 0};
        out.blobBytes = uint16_t(n);
        out.mask = mask;
    }
    brook_crypt_wipe(&object, sizeof object);
    if (!r.Ok()) brook_crypt_wipe(out.secret, sizeof out.secret);
    return r;
}

void FillSlotSpec(const Srk& srk, const Enrolment& e, brkvol_slot_spec& spec) {
    spec.tpm_binding = srk.binding;
    spec.tpm_pcr_bank = AlgSha256;
    spec.tpm_pcr_mask = e.mask;
    spec.tpm_policy = e.policy;
    spec.tpm_policy_len = DigestBytes;
    spec.tpm_blob = e.blob;
    spec.tpm_blob_len = e.blobBytes;
    spec.tpm_secret = e.secret;
}

} // namespace brook::tpm2
