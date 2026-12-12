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
    if (!random || !random(randomContext, out.secret, sizeof out.secret)) {
        brook_crypt_wipe(out.secret, sizeof out.secret);
        return Result{Status::Entropy, 0, cc::Create};
    }
    PolicyPcrDigest(mask, pcrValues, out.policy);
    SealedObject object;
    Result r = client.Seal(srk, mask, out.policy, out.secret, sizeof out.secret, object);
    if (r.Ok()) {
        const uint32_t n = EncodeSealed(object, out.blob, sizeof out.blob);
        if (!n || n > BRKVOL_TPM_BLOB_MAX) r = Result{Status::Malformed, 0, cc::Create};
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

RecoveryUnlock UnlockWithCredential(const uint8_t* copyA, const uint8_t* copyB, brkvol_header& header,
                                    RecoveryCredential kind, const uint8_t* input, size_t inputBytes,
                                    const brkvol_factors& memory, uint8_t (&vmk)[DigestBytes]) {
    brook_crypt_wipe(vmk, sizeof vmk);
    if (!input || !inputBytes) return {BRKVOL_E_ARG};

    uint8_t recovery[DigestBytes]{};
    brkvol_factors factors{};
    switch (kind) {
    case RecoveryCredential::RecoveryKey: {
        for (size_t i = 0; i < inputBytes; ++i)
            if (!input[i]) return {BRKVOL_E_FORMAT};
        const int decoded = brkvol_recovery_decode(reinterpret_cast<const char*>(input), inputBytes, recovery);
        if (decoded != BRKVOL_OK) return {decoded};
        factors.recovery = recovery;
        factors.exact_factors = BRKVOL_F_RECOVERY;
        break;
    }
    case RecoveryCredential::Passphrase:
        factors.passphrase = input;
        factors.passphrase_len = inputBytes;
        factors.argon_alloc = memory.argon_alloc;
        factors.argon_free = memory.argon_free;
        factors.argon_ctx = memory.argon_ctx;
        factors.argon_max_kib = memory.argon_max_kib;
        factors.exact_factors = BRKVOL_F_PASSPHRASE;
        break;
    default:
        return {BRKVOL_E_ARG};
    }

    RecoveryUnlock out{BRKVOL_OK};
    out.error = brkvol_select(copyA, copyB, &header, &out.copy);
    if (out.error == BRKVOL_OK) out.error = brkvol_unlock(&header, &factors, vmk, &out.slot);
    brook_crypt_wipe(recovery, sizeof recovery);
    if (out.error != BRKVOL_OK) {
        out.copy = -1;
        brook_crypt_wipe(vmk, sizeof vmk);
    }
    return out;
}

namespace {
bool IsCurrentTpmOnly(const brkvol_header& header, unsigned slot) {
    return brkvol_slot_active(&header, slot) && brkvol_slot_epoch(&header, slot) == header.epoch &&
           brkvol_slot_factors(&header, slot) == BRKVOL_F_TPM;
}

struct SlotRandom {
    RandomFn read;
    void* context;
};

int ReadSlotRandom(void* context, uint8_t* out, size_t count) {
    const auto& random = *static_cast<const SlotRandom*>(context);
    return count <= ~uint32_t{0} && random.read(random.context, out, static_cast<uint32_t>(count));
}
} // namespace

ResealResult ResealTpmOnly(Client& client, brkvol_header& header, const RecoveryUnlock& unlock,
                           const uint8_t (&vmk)[DigestBytes], RandomFn random, void* randomContext,
                           const HeaderWrites& writes, bool enrollFree) {
    if (unlock.error != BRKVOL_OK || unlock.copy < 0 || unlock.copy > 1 || unlock.slot < 0 ||
        !brkvol_slot_active(&header, unsigned(unlock.slot)) ||
        brkvol_slot_epoch(&header, unsigned(unlock.slot)) != header.epoch || !random || !writes.writeCopy ||
        !writes.flush)
        return {ResealStep::Preconditions, BRKVOL_E_ARG};
    const uint16_t human = brkvol_slot_factors(&header, unsigned(unlock.slot));
    if (human != BRKVOL_F_PASSPHRASE && human != BRKVOL_F_RECOVERY)
        return {ResealStep::Preconditions, BRKVOL_E_ARG};
    if (!brkvol_mac_ok(&header, vmk)) return {ResealStep::Preconditions, BRKVOL_E_TAMPER};
    if (!brkvol_writable(&header) || header.version_minor != BRKVOL_VERSION_MINOR ||
        (header.flags & BRKVOL_FLAG_REENCRYPT) || header.seqno == ~uint64_t{0})
        return {ResealStep::Preconditions, BRKVOL_E_READONLY};

    unsigned slot = 0;
    while (slot < BRKVOL_SLOT_COUNT && !IsCurrentTpmOnly(header, slot)) ++slot;
    const int freeSlot = enrollFree ? brkvol_free_slot(&header) : BRKVOL_E_FULL;
    if (slot == BRKVOL_SLOT_COUNT && freeSlot < 0) return {ResealStep::NoLocalSlot};

    Srk srk;
    Result result = client.OpenSrk(srk);
    if (!result.Ok()) return {ResealStep::Tpm, BRKVOL_E_TPM, result};

    for (; slot < BRKVOL_SLOT_COUNT; ++slot) {
        if (IsCurrentTpmOnly(header, slot) &&
            brook_crypt_equal(brkvol_slot(&header, slot) + BRKVOL_S_TPM_BIND, srk.binding, sizeof srk.binding))
            break;
    }
    bool enrolling = false;
    if (slot == BRKVOL_SLOT_COUNT && freeSlot >= 0 && unsigned(freeSlot) < BRKVOL_SLOT_COUNT) {
        slot = unsigned(freeSlot);
        enrolling = true;
    }
    Enrolment enrolment{};
    if (slot != BRKVOL_SLOT_COUNT) {
        uint8_t pcrs[3][DigestBytes];
        result = client.PcrRead(DefaultPcrMask, pcrs);
        if (result.Ok())
            result = EnrollSecret(client, srk, DefaultPcrMask, pcrs, random, randomContext, enrolment);
    }
    const Result flushed = client.FlushContext(srk.handle);
    if (result.Ok()) result = flushed;

    ResealResult resealed{ResealStep::NoLocalSlot};
    if (!result.Ok()) {
        resealed = {ResealStep::Tpm, BRKVOL_E_TPM, result};
    } else if (slot != BRKVOL_SLOT_COUNT) {
        char label[33]{};
        if (enrolling) {
            constexpr char fresh[] = "tpm-local";
            for (unsigned i = 0; i < sizeof fresh; ++i) label[i] = fresh[i];
        } else {
            const auto* saved = brkvol_slot(&header, slot);
            for (unsigned i = 0; i < sizeof label - 1; ++i) label[i] = char(saved[BRKVOL_S_LABEL + i]);
        }
        brkvol_slot_spec spec{};
        spec.factors = BRKVOL_F_TPM;
        spec.label = label;
        FillSlotSpec(srk, enrolment, spec);
        SlotRandom slotRandom{random, randomContext};
        const int built = brkvol_build_slot_checked(&header, slot, vmk, &spec, ReadSlotRandom, &slotRandom, nullptr);
        resealed = built == BRKVOL_OK ? ResealResult{ResealStep::Complete}
                                     : ResealResult{ResealStep::BuildSlot, built};
    }
    brook_crypt_wipe(&enrolment, sizeof enrolment);
    if (resealed.step != ResealStep::Complete) return resealed;

    ++header.seqno;
    brkvol_seal_copy(&header, vmk);
    // Preserve the selected, authenticated copy until the other copy is durable.
    const unsigned selected = unsigned(unlock.copy);
    if (!writes.writeCopy(writes.context, 1 - selected, header.raw)) return {ResealStep::OtherCopyWrite};
    if (!writes.flush(writes.context)) return {ResealStep::OtherCopyFlush};
    if (!writes.writeCopy(writes.context, selected, header.raw)) return {ResealStep::SelectedCopyWrite};
    if (!writes.flush(writes.context)) return {ResealStep::SelectedCopyFlush};
    ResealResult done{ResealStep::Complete};
    done.enrolled = enrolling;
    done.slot = int(slot);
    return done;
}

} // namespace brook::tpm2
