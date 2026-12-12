#pragma once
// TPM 2.0 wire helpers and the seal-path command allowlist (freestanding,
// header-only; kernel and host tests share it).
//
// SealCommandAllowed() is the ONLY gate for the BROOK_TPM_SEAL kernel path. It
// admits exactly the command shapes the BRKVOL1 TPM slot needs (design 5.4):
//   GetCapability (read-only), GetRandom (at most 32 bytes, no sessions; mixed
//   into loader entropy), PCR_Read, PCR_Event on PCR 12 only,
//   CreatePrimary under the owner hierarchy with one of Brook's two fixed SRK
//   templates (byte-exact), Create/Load/Unseal against transient objects,
//   StartAuthSession (policy, unsalted, unbound), PolicyPCR, PolicyGetDigest,
//   FlushContext of transient objects and sessions.
// Everything else is refused, in particular: Clear, ClearControl,
// HierarchyControl, HierarchyChangeAuth, ChangeEPS/PPS, DictionaryAttack*,
// SetPrimaryPolicy, EvictControl, every NV_* command, PCR_Extend/Reset/
// Allocate, Startup, and any command naming a persistent (0x81...) handle.
#include <stddef.h>
#include <stdint.h>

namespace brook::tpm2 {

namespace cc {
constexpr uint32_t Startup = 0x144, Shutdown = 0x145, GetCapability = 0x17a, PcrRead = 0x17e,
                   PcrEvent = 0x13c, CreatePrimary = 0x131, Create = 0x153, Load = 0x157, Unseal = 0x15e,
                   FlushContext = 0x165, StartAuthSession = 0x176, PolicyPcr = 0x17f, PolicyGetDigest = 0x189,
                   GetRandom = 0x17b;
}

constexpr uint16_t TagNoSessions = 0x8001, TagSessions = 0x8002;
constexpr uint16_t AlgSha256 = 0x000b, AlgAes = 0x0006, AlgCfb = 0x0043, AlgNull = 0x0010,
                   AlgKeyedHash = 0x0008, AlgEcc = 0x0023, CurveP256 = 0x0003, CurveP384 = 0x0004;
constexpr uint32_t RhOwner = 0x40000001, RhNull = 0x40000007, RsPassword = 0x40000009;
constexpr uint32_t CapAlgs = 0, CapPcrs = 5, CapTpmProperties = 6, CapEccCurves = 8;
constexpr uint32_t PtPermanent = 0x200, PtLockoutCounter = 0x20e, PtMaxAuthFail = 0x20f;
constexpr uint32_t PermanentOwnerAuthSet = 0x1;
constexpr uint8_t SessionPolicy = 0x01;
constexpr uint32_t ObjFixedTpm = 0x2, ObjFixedParent = 0x10, ObjSensitiveDataOrigin = 0x20,
                   ObjUserWithAuth = 0x40, ObjAdminWithPolicy = 0x80, ObjNoDa = 0x400,
                   ObjRestricted = 0x10000, ObjDecrypt = 0x20000;
constexpr uint32_t SrkAttributes = ObjFixedTpm | ObjFixedParent | ObjSensitiveDataOrigin | ObjUserWithAuth |
                                   ObjNoDa | ObjRestricted | ObjDecrypt;
// Sealed data object: policy-only (userWithAuth clear), admin by policy, noDA.
constexpr uint32_t SealedAttributes = ObjFixedTpm | ObjFixedParent | ObjAdminWithPolicy | ObjNoDa;
constexpr uint32_t BrookPcr = 12;
constexpr uint32_t DefaultPcrMask = (1u << 4) | (1u << 7) | (1u << BrookPcr);
constexpr uint32_t DigestBytes = 32;
constexpr uint32_t MaxCommandBytes = 2048;
constexpr uint16_t MaxGetRandomBytes = 32;

// SRK templates (design 5.4). Id 1: ECC P-384 + AES-256-CFB; id 2: ECC P-256 +
// AES-128-CFB (TCG default SRK shape). Both nameAlg SHA-256, empty auth, noDA.
constexpr uint8_t SrkP384 = 1, SrkP256 = 2;

struct Writer {
    uint8_t* p;
    uint32_t capacity, size = 0;
    bool ok = true;
    void U8(uint8_t v) {
        if (size + 1 > capacity) { ok = false; return; }
        p[size++] = v;
    }
    void U16(uint16_t v) { U8(uint8_t(v >> 8)); U8(uint8_t(v)); }
    void U32(uint32_t v) { U16(uint16_t(v >> 16)); U16(uint16_t(v)); }
    void Bytes(const uint8_t* b, uint32_t n) {
        if (n > capacity || size > capacity - n) { ok = false; return; }
        for (uint32_t i = 0; i < n; ++i) p[size + i] = b[i];
        size += n;
    }
    void Sized(const uint8_t* b, uint32_t n) {
        if (n > 0xffff) { ok = false; return; }
        U16(uint16_t(n));
        Bytes(b, n);
    }
    uint32_t Open() { const uint32_t at = size; U16(0); return at; }
    void Close(uint32_t at) {
        if (!ok) return;
        const uint32_t n = size - at - 2;
        if (n > 0xffff) { ok = false; return; }
        p[at] = uint8_t(n >> 8);
        p[at + 1] = uint8_t(n);
    }
    void PatchU32(uint32_t at, uint32_t v) {
        if (!ok || at + 4 > size) { ok = false; return; }
        p[at] = uint8_t(v >> 24); p[at + 1] = uint8_t(v >> 16); p[at + 2] = uint8_t(v >> 8); p[at + 3] = uint8_t(v);
    }
};

struct Reader {
    const uint8_t* p;
    uint32_t size, at = 0;
    bool ok = true;
    bool Need(uint32_t n) {
        if (!ok || at > size || size - at < n) { ok = false; return false; }
        return true;
    }
    uint8_t U8() { if (!Need(1)) return 0; return p[at++]; }
    uint16_t U16() { if (!Need(2)) return 0; const uint16_t v = uint16_t(p[at] << 8 | p[at + 1]); at += 2; return v; }
    uint32_t U32() { const uint32_t hi = U16(); return hi << 16 | U16(); }
    const uint8_t* Bytes(uint32_t n) { if (!Need(n)) return nullptr; const uint8_t* b = p + at; at += n; return b; }
    const uint8_t* Sized(uint16_t& n) { n = U16(); return Bytes(n); }
    bool Done() const { return ok && at == size; }
};

inline void PutPcrSelection(Writer& w, uint32_t mask) {
    w.U32(1);
    w.U16(AlgSha256);
    w.U8(3);
    w.U8(uint8_t(mask));
    w.U8(uint8_t(mask >> 8));
    w.U8(uint8_t(mask >> 16));
}

inline bool IsBrkvolPcrSelection(Reader& p, bool exact) {
    const uint32_t count = p.U32();
    const uint16_t bank = p.U16();
    const uint8_t width = p.U8();
    const uint8_t* mask = p.Bytes(3);
    if (!p.Done() || count != 1 || bank != AlgSha256 || width != 3) return false;
    const uint32_t selected = uint32_t(mask[0]) | (uint32_t(mask[1]) << 8) | (uint32_t(mask[2]) << 16);
    // PCR_Read may request a subset when the TPM returns a partial response.
    return exact ? selected == DefaultPcrMask : selected != 0 && (selected & ~DefaultPcrMask) == 0;
}

// Create takes an empty unique field. Load takes the SHA-256 unique returned by Create.
inline bool IsBrkvolSealedPublic(const uint8_t* bytes, uint16_t size, uint16_t uniqueBytes,
                                const uint8_t* expectedPolicy = nullptr) {
    if (!bytes) return false;
    Reader p{bytes, size};
    const uint16_t type = p.U16(), nameAlg = p.U16();
    const uint32_t attributes = p.U32();
    uint16_t policySize = 0, uniqueSize = 0;
    const uint8_t* policy = p.Sized(policySize);
    const uint16_t scheme = p.U16();
    p.Sized(uniqueSize);
    if (!p.Done() || type != AlgKeyedHash || nameAlg != AlgSha256 || attributes != SealedAttributes ||
        scheme != AlgNull || policySize != DigestBytes || uniqueSize != uniqueBytes) return false;
    if (expectedPolicy) {
        uint8_t difference = 0;
        for (uint16_t i = 0; i < DigestBytes; ++i) difference |= policy[i] ^ expectedPolicy[i];
        if (difference) return false;
    }
    return true;
}

// TPM2B_PUBLIC for an SRK template (byte-exact; also used by the allowlist).
inline void PutSrkTemplate(Writer& w, uint8_t id) {
    const uint32_t at = w.Open();
    w.U16(AlgEcc);
    w.U16(AlgSha256);
    w.U32(SrkAttributes);
    w.U16(0); // authPolicy
    w.U16(AlgAes);
    w.U16(id == SrkP384 ? 256 : 128);
    w.U16(AlgCfb);
    w.U16(AlgNull); // scheme
    w.U16(id == SrkP384 ? CurveP384 : CurveP256);
    w.U16(AlgNull); // kdf
    w.U16(0);       // unique.x
    w.U16(0);       // unique.y
    w.Close(at);
}

// Parameter area of CreatePrimary for template id (after the auth area).
inline uint32_t SrkCreatePrimaryParameters(uint8_t id, uint8_t* out, uint32_t capacity) {
    Writer w{out, capacity};
    w.U16(4); w.U16(0); w.U16(0); // inSensitive: empty userAuth, empty data
    PutSrkTemplate(w, id);
    w.U16(0);                     // outsideInfo
    w.U32(0);                     // creationPCR: none
    return w.ok ? w.size : 0;
}

inline uint32_t GetBe32(const uint8_t* b) {
    return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}

inline bool TransientHandle(uint32_t h) { return (h >> 24) == 0x80; }
inline bool PolicySessionHandle(uint32_t h) { return (h >> 24) == 0x03; }

// Number of handles in the handle area of each admitted command.
inline int SealHandleCount(uint32_t code) {
    switch (code) {
    case cc::GetCapability: case cc::PcrRead: case cc::GetRandom: return 0;
    case cc::PcrEvent: case cc::CreatePrimary: case cc::Create: case cc::Load: case cc::Unseal:
    case cc::PolicyPcr: case cc::PolicyGetDigest: return 1;
    case cc::StartAuthSession: return 2;
    case cc::FlushContext: return 0;
    }
    return -1;
}

// See the header comment. bytes/size: one complete command.
inline bool SealCommandAllowed(const uint8_t* bytes, uint32_t size) {
    if (!bytes || size < 10 || size > MaxCommandBytes || GetBe32(bytes + 2) != size) return false;
    const uint16_t tag = uint16_t(bytes[0] << 8 | bytes[1]);
    if (tag != TagNoSessions && tag != TagSessions) return false;
    const uint32_t code = GetBe32(bytes + 6);
    const int handles = SealHandleCount(code);
    if (handles < 0) return false;
    Reader r{bytes, size, 10};
    uint32_t h[2]{};
    for (int i = 0; i < handles; ++i) h[i] = r.U32();
    if (!r.ok) return false;
    // Authorization area: only the empty password session or a policy session.
    const bool needsAuth = code == cc::PcrEvent || code == cc::CreatePrimary || code == cc::Create ||
                           code == cc::Load || code == cc::Unseal;
    if (needsAuth != (tag == TagSessions)) return false;
    if (tag == TagSessions) {
        const uint32_t authSize = r.U32();
        if (!r.ok || authSize > size - r.at) return false;
        Reader a{bytes + r.at, authSize};
        const uint32_t session = a.U32();
        uint16_t nonce = 0, hmac = 0;
        a.Sized(nonce);
        const uint8_t attributes = a.U8();
        a.Sized(hmac);
        if (!a.Done() || attributes || hmac) return false;
        if (code == cc::Unseal) {
            if (!PolicySessionHandle(session) || nonce != DigestBytes) return false;
        } else if (session != RsPassword || nonce) {
            return false; // empty password session
        }
        r.at += authSize;
    }
    const uint8_t* params = bytes + r.at;
    const uint32_t paramBytes = size - r.at;
    switch (code) {
    case cc::GetCapability: {
        Reader p{params, paramBytes};
        const uint32_t cap = p.U32();
        p.U32();
        p.U32();
        return p.Done() && (cap == CapAlgs || cap == CapPcrs || cap == CapTpmProperties || cap == CapEccCurves);
    }
    case cc::PcrRead: {
        Reader p{params, paramBytes};
        return IsBrkvolPcrSelection(p, false);
    }
    case cc::GetRandom: {
        Reader p{params, paramBytes};
        const uint16_t asked = p.U16();
        return p.Done() && asked && asked <= MaxGetRandomBytes;
    }
    case cc::PcrEvent: {
        Reader p{params, paramBytes};
        uint16_t eventBytes = 0;
        p.Sized(eventBytes);
        return h[0] == BrookPcr && p.Done() && eventBytes <= 1024;
    }
    case cc::CreatePrimary: {
        if (h[0] != RhOwner) return false;
        uint8_t want[96];
        const uint8_t ids[2] = {SrkP384, SrkP256};
        for (uint8_t id : ids) {
            const uint32_t n = SrkCreatePrimaryParameters(id, want, sizeof want);
            if (n && n == paramBytes) {
                bool same = true;
                for (uint32_t i = 0; i < n; ++i) same &= want[i] == params[i];
                if (same) return true;
            }
        }
        return false;
    }
    case cc::Create: {
        if (!TransientHandle(h[0])) return false;
        // inSensitive (empty userAuth), then a keyedhash sealed object with
        // exactly SealedAttributes and a non-empty authPolicy.
        Reader p{params, paramBytes};
        uint16_t sensitiveBytes = 0, userAuth = 0, data = 0, publicBytes = 0;
        const uint8_t* sensitive = p.Sized(sensitiveBytes);
        if (!sensitive) return false;
        Reader s{sensitive, sensitiveBytes};
        s.Sized(userAuth);
        s.Sized(data);
        if (!s.Done() || userAuth != 0 || data == 0 || data > 64) return false;
        const uint8_t* publicArea = p.Sized(publicBytes);
        const uint16_t outsideInfo = p.U16();
        const uint32_t creationPcrCount = p.U32();
        return p.Done() && outsideInfo == 0 && creationPcrCount == 0 &&
               IsBrkvolSealedPublic(publicArea, publicBytes, 0);
    }
    case cc::Load: {
        Reader p{params, paramBytes};
        uint16_t privateBytes = 0, publicBytes = 0;
        p.Sized(privateBytes);
        const uint8_t* publicArea = p.Sized(publicBytes);
        return TransientHandle(h[0]) && p.Done() && privateBytes != 0 &&
               IsBrkvolSealedPublic(publicArea, publicBytes, DigestBytes);
    }
    case cc::Unseal:
        return TransientHandle(h[0]) && paramBytes == 0;
    case cc::StartAuthSession: {
        if (h[0] != RhNull || h[1] != RhNull) return false; // unsalted, unbound
        Reader p{params, paramBytes};
        uint16_t nonce = 0, salt = 0;
        p.Sized(nonce);
        p.Sized(salt);
        const uint8_t type = p.U8();
        const uint16_t sym = p.U16(), hash = p.U16();
        return p.Done() && nonce == DigestBytes && salt == 0 && type == SessionPolicy &&
               sym == AlgNull && hash == AlgSha256;
    }
    case cc::PolicyPcr: {
        Reader p{params, paramBytes};
        const uint16_t digestBytes = p.U16();
        return PolicySessionHandle(h[0]) && digestBytes == 0 && IsBrkvolPcrSelection(p, true);
    }
    case cc::PolicyGetDigest:
        return PolicySessionHandle(h[0]) && paramBytes == 0;
    case cc::FlushContext: {
        Reader p{params, paramBytes};
        const uint32_t handle = p.U32();
        return p.Done() && (TransientHandle(handle) || PolicySessionHandle(handle));
    }
    }
    return false;
}

} // namespace brook::tpm2
