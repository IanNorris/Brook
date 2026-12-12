#include "tpm2_client.h"

#include "../../../shared/crypt/crypt_prims.h"
#include "../../../shared/update/payload.h"

namespace brook::tpm2 {
namespace {

void Copy(uint8_t* out, const uint8_t* in, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) out[i] = in[i];
}

Result Fail(Status status, uint32_t command, uint32_t rc = 0) {
    Result r;
    r.status = status;
    r.rc = rc;
    r.command = command;
    return r;
}

void Wipe(void* p, uint32_t n) { brook_crypt_wipe(p, n); }

} // namespace

const char* StatusName(Status status) {
    switch (status) {
    case Status::Ok: return "ok";
    case Status::Transport: return "transport";
    case Status::Malformed: return "malformed-response";
    case Status::Tpm: return "tpm-error";
    case Status::Refused: return "refused";
    case Status::Unsupported: return "unsupported";
    case Status::PolicyMismatch: return "pcr-policy-mismatch";
    case Status::Argument: return "argument";
    case Status::Entropy: return "no-entropy";
    }
    return "unknown";
}

const char* CommandName(uint32_t command) {
    switch (command) {
    case cc::Startup: return "Startup";
    case cc::Shutdown: return "Shutdown";
    case cc::GetCapability: return "GetCapability";
    case cc::PcrRead: return "PCR_Read";
    case cc::PcrEvent: return "PCR_Event";
    case cc::CreatePrimary: return "CreatePrimary";
    case cc::Create: return "Create";
    case cc::Load: return "Load";
    case cc::Unseal: return "Unseal";
    case cc::FlushContext: return "FlushContext";
    case cc::StartAuthSession: return "StartAuthSession";
    case cc::PolicyPcr: return "PolicyPCR";
    case cc::PolicyGetDigest: return "PolicyGetDigest";
    case cc::GetRandom: return "GetRandom";
    }
    return nullptr;
}

Result GetRandom(Transport& transport, uint8_t* out, uint16_t bytes) {
    if (!out || !bytes || bytes > MaxGetRandomBytes) return Fail(Status::Argument, cc::GetRandom);
    uint8_t command[12], response[16 + MaxGetRandomBytes];
    Writer w{command, sizeof command};
    w.U16(TagNoSessions);
    w.U32(sizeof command);
    w.U32(cc::GetRandom);
    w.U16(bytes);
    Result result = Fail(Status::Transport, cc::GetRandom);
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint32_t got = 0;
        if (!transport.Transact(command, w.size, response, sizeof response, got) || got > sizeof response) {
            result = Fail(Status::Transport, cc::GetRandom);
            break;
        }
        Reader r{response, got};
        const uint16_t tag = r.U16();
        const uint32_t size = r.U32(), rc = r.U32();
        if (!r.ok || size != got) { result = Fail(Status::Malformed, cc::GetRandom); break; }
        if (rc) {
            result = Fail(Status::Tpm, cc::GetRandom, rc);
            if (RetryableRc(rc)) continue;
            break;
        }
        uint16_t n = 0;
        const uint8_t* random = r.Sized(n);
        if (tag != TagNoSessions || !random || n != bytes || !r.Done()) {
            result = Fail(Status::Malformed, cc::GetRandom);
            break;
        }
        Copy(out, random, n);
        result = {};
        break;
    }
    Wipe(response, sizeof response);
    return result;
}

uint32_t PopCount(uint32_t v) {
    uint32_t n = 0;
    while (v) { n += v & 1; v >>= 1; }
    return n;
}

void PolicyPcrDigest(uint32_t mask, const uint8_t (*values)[DigestBytes], uint8_t (&digest)[DigestBytes]) {
    // TPM 2.0 Part 3, PolicyPCR: policyDigest' = H(policyDigest || TPM_CC_PolicyPCR || pcrs || H(values)),
    // starting from the all-zero digest of a fresh session.
    uint8_t pcrDigest[DigestBytes];
    BrookSha256 s;
    BrookShaInit(&s);
    for (uint32_t i = 0, n = PopCount(mask); i < n; ++i) BrookShaAdd(&s, values[i], DigestBytes);
    BrookShaFinish(&s, pcrDigest);
    uint8_t selection[16];
    Writer w{selection, sizeof selection};
    PutPcrSelection(w, mask);
    const uint8_t zeros[DigestBytes]{};
    const uint8_t code[4] = {0, 0, uint8_t(cc::PolicyPcr >> 8), uint8_t(cc::PolicyPcr)};
    BrookShaInit(&s);
    BrookShaAdd(&s, zeros, DigestBytes);
    BrookShaAdd(&s, code, 4);
    BrookShaAdd(&s, selection, w.size);
    BrookShaAdd(&s, pcrDigest, DigestBytes);
    BrookShaFinish(&s, digest);
}

uint32_t EncodeSealed(const SealedObject& o, uint8_t* out, uint32_t capacity) {
    Writer w{out, capacity};
    w.U8(SealedBlobVersion);
    w.U8(o.templateId);
    w.Sized(o.publicArea, o.publicBytes);
    w.Sized(o.privateArea, o.privateBytes);
    return w.ok ? w.size : 0;
}

bool DecodeSealed(const uint8_t* in, uint32_t count, SealedObject& o) {
    Reader r{in, count};
    if (r.U8() != SealedBlobVersion) return false;
    o.templateId = r.U8();
    uint16_t pub = 0, priv = 0;
    const uint8_t* p = r.Sized(pub);
    if (!p || pub > MaxPublicBytes) return false;
    Copy(o.publicArea, p, pub);
    const uint8_t* q = r.Sized(priv);
    if (!q || priv > MaxPrivateBytes) return false;
    Copy(o.privateArea, q, priv);
    o.publicBytes = pub;
    o.privateBytes = priv;
    return r.Done() && (o.templateId == SrkP384 || o.templateId == SrkP256);
}

Result Client::Execute(uint32_t code, const uint32_t* handles, uint32_t handleCount, uint32_t authSession,
                       const uint8_t* parameters, uint32_t parameterBytes, uint32_t responseHandles,
                       uint32_t* outHandles, Reader& out) {
    Writer w{command_, sizeof command_};
    w.U16(authSession ? TagSessions : TagNoSessions);
    w.U32(0);
    w.U32(code);
    for (uint32_t i = 0; i < handleCount; ++i) w.U32(handles[i]);
    if (authSession) {
        uint8_t nonce[DigestBytes]{};
        const bool policy = authSession != RsPassword;
        if (policy && !random_(randomContext_, nonce, sizeof nonce)) return Fail(Status::Entropy, code);
        const uint32_t at = w.size;
        w.U32(0);
        w.U32(authSession);
        w.Sized(nonce, policy ? DigestBytes : 0);
        w.U8(0);  // continueSession clear: a policy session ends with this command
        w.U16(0); // empty HMAC/password
        w.PatchU32(at, w.size - at - 4);
    }
    w.Bytes(parameters, parameterBytes);
    w.PatchU32(2, w.size);
    if (!w.ok) return Fail(Status::Argument, code);
    uint32_t got = 0;
    uint32_t rc = 0;
    uint16_t tag = 0;
    Reader r{response_, 0};
    // A retryable warning means the TPM did not execute the command (no
    // authorization was checked), so resending the same bytes is safe.
    for (unsigned attempt = 0;; ++attempt) {
        got = 0;
        ++commands_;
        if (!transport_.Transact(command_, w.size, response_, sizeof response_, got))
            return Fail(Status::Transport, code);
        if (got > sizeof response_) return Fail(Status::Malformed, code);
        r = Reader{response_, got};
        tag = r.U16();
        const uint32_t size = r.U32();
        rc = r.U32();
        if (!r.ok || size != got) return Fail(Status::Malformed, code);
        if (!RetryableRc(rc) || attempt + 1 >= MaxRetries) break;
        ++retries_;
        transport_.Pause(20000u << (attempt < 5 ? attempt : 5)); // 20 ms doubling, capped at 640 ms
    }
    if (rc) return Fail(Status::Tpm, code, rc);
    if (tag != (authSession ? TagSessions : TagNoSessions)) return Fail(Status::Malformed, code);
    Reader handlesReader = r;
    if (!r.Bytes(4 * responseHandles)) return Fail(Status::Malformed, code);
    uint32_t paramSize = got - r.at;
    if (authSession) {
        paramSize = r.U32();
        if (!r.ok || paramSize > got - r.at) return Fail(Status::Malformed, code);
        // The response auth area (nonceTPM, attributes, empty HMAC) carries no
        // integrity for unsalted, unbound sessions; it is skipped, not trusted.
    }
    if (!r.ok) return Fail(Status::Malformed, code);
    for (uint32_t i = 0; i < responseHandles; ++i) outHandles[i] = handlesReader.U32();
    out = Reader{response_ + r.at, paramSize};
    return {};
}

Result Client::Startup(bool clear) {
    uint8_t p[2] = {0, uint8_t(clear ? 0 : 1)};
    Reader out{nullptr, 0};
    Result r = Execute(cc::Startup, nullptr, 0, 0, p, 2, 0, nullptr, out);
    if (r.status == Status::Tpm && r.rc == 0x100) return {}; // TPM_RC_INITIALIZE: already started
    return r;
}

Result Client::Shutdown(bool state) {
    uint8_t p[2] = {0, uint8_t(state ? 1 : 0)};
    Reader out{nullptr, 0};
    return Execute(cc::Shutdown, nullptr, 0, 0, p, 2, 0, nullptr, out);
}

Result Client::GetProperty(uint32_t property, uint32_t& value) {
    Writer w{parameters_, sizeof parameters_};
    w.U32(CapTpmProperties);
    w.U32(property);
    w.U32(1);
    Reader out{nullptr, 0};
    Result r = Execute(cc::GetCapability, nullptr, 0, 0, parameters_, w.size, 0, nullptr, out);
    if (!r.Ok()) return r;
    out.U8();
    if (out.U32() != CapTpmProperties || out.U32() != 1 || out.U32() != property) return Fail(Status::Malformed, cc::GetCapability);
    value = out.U32();
    return out.Done() ? Result{} : Fail(Status::Malformed, cc::GetCapability);
}

Result Client::HasEccCurve(uint16_t curve, bool& present) {
    Writer w{parameters_, sizeof parameters_};
    w.U32(CapEccCurves);
    w.U32(curve);
    w.U32(1);
    Reader out{nullptr, 0};
    Result r = Execute(cc::GetCapability, nullptr, 0, 0, parameters_, w.size, 0, nullptr, out);
    present = false;
    if (!r.Ok()) return r;
    out.U8();
    if (out.U32() != CapEccCurves) return Fail(Status::Malformed, cc::GetCapability);
    const uint32_t n = out.U32();
    for (uint32_t i = 0; i < n && out.ok; ++i) present |= out.U16() == curve;
    return out.Done() ? Result{} : Fail(Status::Malformed, cc::GetCapability);
}

Result Client::PcrRead(uint32_t mask, uint8_t (*values)[DigestBytes]) {
    // The TPM may return a subset per call (at most 8 digests); repeat for the rest.
    if (mask != DefaultPcrMask) return Fail(Status::Argument, cc::PcrRead);
    uint32_t remaining = mask;
    uint32_t done = 0;
    const uint32_t total = PopCount(remaining);
    uint8_t (*scratch)[DigestBytes] = values;
    while (remaining) {
        Writer w{parameters_, sizeof parameters_};
        PutPcrSelection(w, remaining);
        Reader out{nullptr, 0};
        Result r = Execute(cc::PcrRead, nullptr, 0, 0, parameters_, w.size, 0, nullptr, out);
        if (!r.Ok()) return r;
        out.U32(); // update counter
        if (out.U32() != 1 || out.U16() != AlgSha256) return Fail(Status::Malformed, cc::PcrRead);
        const uint8_t sizeOfSelect = out.U8();
        if (sizeOfSelect == 0 || sizeOfSelect > 3) return Fail(Status::Malformed, cc::PcrRead);
        uint32_t got = 0;
        for (uint8_t i = 0; i < sizeOfSelect && out.ok; ++i) got |= uint32_t(out.U8()) << (8 * i);
        got &= 0xffffff;
        const uint32_t count = out.U32();
        if (!out.ok || (got & ~remaining) || count != PopCount(got) || !got) return Fail(Status::Malformed, cc::PcrRead);
        for (uint32_t pcr = 0; pcr < 24; ++pcr) {
            if (!(got & (1u << pcr))) continue;
            uint16_t n = 0;
            const uint8_t* d = out.Sized(n);
            if (!d || n != DigestBytes) return Fail(Status::Malformed, cc::PcrRead);
            // Index in ascending order of the full mask.
            const uint32_t index = PopCount(mask & ((1u << pcr) - 1));
            Copy(scratch[index], d, DigestBytes);
        }
        if (!out.Done()) return Fail(Status::Malformed, cc::PcrRead);
        remaining &= ~got;
        done += PopCount(got);
    }
    return done == total ? Result{} : Fail(Status::Malformed, cc::PcrRead);
}

Result Client::PcrEvent(const uint8_t* data, uint16_t bytes) {
    if (bytes > 1024) return Fail(Status::Argument, cc::PcrEvent);
    Writer w{parameters_, sizeof parameters_};
    w.Sized(data, bytes);
    const uint32_t handle = BrookPcr;
    Reader out{nullptr, 0};
    return Execute(cc::PcrEvent, &handle, 1, RsPassword, parameters_, w.size, 0, nullptr, out);
}

Result Client::FlushContext(uint32_t handle) {
    if (!TransientHandle(handle) && !PolicySessionHandle(handle)) return Fail(Status::Argument, cc::FlushContext);
    uint8_t p[4] = {uint8_t(handle >> 24), uint8_t(handle >> 16), uint8_t(handle >> 8), uint8_t(handle)};
    Reader out{nullptr, 0};
    return Execute(cc::FlushContext, nullptr, 0, 0, p, 4, 0, nullptr, out);
}

Result Client::CreateSrk(uint8_t templateId, Srk& srk) {
    const uint32_t n = SrkCreatePrimaryParameters(templateId, parameters_, sizeof parameters_);
    if (!n) return Fail(Status::Argument, cc::CreatePrimary);
    const uint32_t owner = RhOwner;
    uint32_t handle = 0;
    Reader out{nullptr, 0};
    Result r = Execute(cc::CreatePrimary, &owner, 1, RsPassword, parameters_, n, 1, &handle, out);
    if (!r.Ok()) return r;
    if (!TransientHandle(handle)) return Fail(Status::Malformed, cc::CreatePrimary);
    uint16_t len = 0;
    out.Sized(len);   // outPublic
    out.Sized(len);   // creationData
    out.Sized(len);   // creationHash
    out.U16(); out.U32(); out.Sized(len); // creationTicket
    uint16_t nameBytes = 0;
    const uint8_t* name = out.Sized(nameBytes);
    if (!name || nameBytes != 2 + DigestBytes || !out.Done()) {
        FlushContext(handle);
        return Fail(Status::Malformed, cc::CreatePrimary);
    }
    srk.handle = handle;
    srk.templateId = templateId;
    srk.nameBytes = nameBytes;
    Copy(srk.name, name, nameBytes);
    uint8_t digest[48];
    brook_sha384(digest, srk.name, srk.nameBytes);
    Copy(srk.binding, digest, 16);
    return {};
}

Result Client::OpenSrk(Srk& srk) {
    p384Listed_ = false;
    p384Attempt_ = {};
    uint32_t permanent = 0;
    Result r = GetProperty(PtPermanent, permanent);
    if (!r.Ok()) return r;
    if (permanent & PermanentOwnerAuthSet) return Fail(Status::Refused, cc::CreatePrimary);
    bool p384 = false;
    r = HasEccCurve(CurveP384, p384);
    if (!r.Ok()) return r;
    p384Listed_ = p384;
    if (p384) {
        r = CreateSrk(SrkP384, srk);
        p384Attempt_ = r;
        // Fall back only on a format-one error attributed to inPublic
        // (parameter 2: TPM_RC_P | TPM_RC_2), e.g. KEY_SIZE, SYMMETRIC, CURVE,
        // VALUE or SCHEME. Those reject the template before any authorization
        // is evaluated, so the retry cannot count against dictionary-attack
        // protection; session- or handle-attributed errors are returned.
        if (r.status != Status::Tpm || (r.rc & 0xfc0) != 0x2c0) return r;
    }
    return CreateSrk(SrkP256, srk);
}

Result Client::Seal(const Srk& srk, uint32_t pcrMask, const uint8_t (&policy)[DigestBytes], const uint8_t* secret,
                    uint16_t secretBytes, SealedObject& out) {
    if (!secretBytes || secretBytes > 64 || pcrMask != DefaultPcrMask || !TransientHandle(srk.handle))
        return Fail(Status::Argument, cc::Create);
    Writer w{parameters_, sizeof parameters_};
    const uint32_t sens = w.Open();
    w.U16(0);                    // userAuth: empty (policy-only object)
    w.Sized(secret, secretBytes); // sensitive data
    w.Close(sens);
    const uint32_t pub = w.Open();
    w.U16(AlgKeyedHash);
    w.U16(AlgSha256);
    w.U32(SealedAttributes);
    w.Sized(policy, DigestBytes);
    w.U16(AlgNull); // keyedHash scheme
    w.U16(0);       // unique
    w.Close(pub);
    w.U16(0); // outsideInfo
    w.U32(0); // creationPCR
    const uint32_t handle = srk.handle;
    Reader resp{nullptr, 0};
    Result r = Execute(cc::Create, &handle, 1, RsPassword, parameters_, w.size, 0, nullptr, resp);
    Wipe(parameters_, w.size);
    Wipe(command_, sizeof command_);
    if (!r.Ok()) return r;
    uint16_t privBytes = 0, pubBytes = 0, len = 0;
    const uint8_t* priv = resp.Sized(privBytes);
    const uint8_t* pubArea = resp.Sized(pubBytes);
    resp.Sized(len); resp.Sized(len); resp.U16(); resp.U32(); resp.Sized(len);
    if (!priv || !privBytes || privBytes > MaxPrivateBytes || pubBytes > MaxPublicBytes || !resp.Done() ||
        !IsBrkvolSealedPublic(pubArea, pubBytes, DigestBytes, policy))
        return Fail(Status::Malformed, cc::Create);
    out.templateId = srk.templateId;
    out.publicBytes = pubBytes;
    out.privateBytes = privBytes;
    Copy(out.publicArea, pubArea, pubBytes);
    Copy(out.privateArea, priv, privBytes);
    return {};
}

Result Client::StartPolicySession(uint32_t& session) {
    uint8_t nonce[DigestBytes];
    if (!random_(randomContext_, nonce, sizeof nonce)) return Fail(Status::Entropy, cc::StartAuthSession);
    Writer w{parameters_, sizeof parameters_};
    w.Sized(nonce, DigestBytes);
    w.U16(0);           // encryptedSalt: none (unsalted)
    w.U8(SessionPolicy);
    w.U16(AlgNull);     // symmetric: none
    w.U16(AlgSha256);   // authHash
    const uint32_t handles[2] = {RhNull, RhNull};
    Reader out{nullptr, 0};
    Result r = Execute(cc::StartAuthSession, handles, 2, 0, parameters_, w.size, 1, &session, out);
    if (!r.Ok()) return r;
    if (!PolicySessionHandle(session)) {
        session = 0;
        return Fail(Status::Malformed, cc::StartAuthSession);
    }
    uint16_t n = 0;
    out.Sized(n);
    return out.Done() && n == DigestBytes ? Result{} : Fail(Status::Malformed, cc::StartAuthSession);
}

Result Client::Unseal(const Srk& srk, const SealedObject& object, uint32_t pcrMask,
                      const uint8_t (&policy)[DigestBytes], uint8_t* secret, uint16_t capacity,
                      uint16_t& secretBytes) {
    secretBytes = 0;
    if (object.templateId != srk.templateId || pcrMask != DefaultPcrMask || !TransientHandle(srk.handle))
        return Fail(Status::Argument, cc::Load);
    if (!object.privateBytes || object.privateBytes > MaxPrivateBytes || object.publicBytes > MaxPublicBytes ||
        !IsBrkvolSealedPublic(object.publicArea, object.publicBytes, DigestBytes, policy))
        return Fail(Status::Malformed, cc::Load);
    // Load the sealed object under the transient SRK.
    Writer w{parameters_, sizeof parameters_};
    w.Sized(object.privateArea, object.privateBytes);
    w.Sized(object.publicArea, object.publicBytes);
    uint32_t item = 0;
    const uint32_t parent = srk.handle;
    Reader out{nullptr, 0};
    Result r = Execute(cc::Load, &parent, 1, RsPassword, parameters_, w.size, 1, &item, out);
    if (!r.Ok()) return r;
    if (!TransientHandle(item) || item == parent) return Fail(Status::Malformed, cc::Load);
    uint32_t session = 0;
    r = StartPolicySession(session);
    if (r.Ok()) {
        Writer p{parameters_, sizeof parameters_};
        p.U16(0); // pcrDigest: empty, the TPM uses the current values
        PutPcrSelection(p, pcrMask);
        r = Execute(cc::PolicyPcr, &session, 1, 0, parameters_, p.size, 0, nullptr, out);
    }
    if (r.Ok()) {
        r = Execute(cc::PolicyGetDigest, &session, 1, 0, nullptr, 0, 0, nullptr, out);
        uint16_t n = 0;
        const uint8_t* d = r.Ok() ? out.Sized(n) : nullptr;
        if (r.Ok() && (!d || n != DigestBytes || !out.Done())) r = Fail(Status::Malformed, cc::PolicyGetDigest);
        else if (r.Ok() && !brook_crypt_equal(d, policy, DigestBytes))
            r = Fail(Status::PolicyMismatch, cc::PolicyGetDigest); // PCRs moved: never send Unseal
    }
    bool sessionLive = session != 0;
    if (r.Ok()) {
        r = Execute(cc::Unseal, &item, 1, session, nullptr, 0, 0, nullptr, out);
        if (r.Ok()) sessionLive = false; // continueSession clear: flushed by the TPM on success
        uint16_t n = 0;
        const uint8_t* d = r.Ok() ? out.Sized(n) : nullptr;
        if (r.Ok() && (!d || n > capacity || !out.Done())) {
            r = Fail(Status::Malformed, cc::Unseal);
        } else if (r.Ok()) {
            Copy(secret, d, n);
            secretBytes = n;
        }
        Wipe(response_, sizeof response_);
    }
    if (sessionLive) FlushContext(session);
    FlushContext(item);
    return r;
}

} // namespace brook::tpm2
