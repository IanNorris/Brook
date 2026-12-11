// TPM 2.0 seal library + BRKVOL1 TPM slots, against swtpm (libtpms).
//
//   test_tpm2_seal                          replay transcript.txt (ctest; no TPM needed)
//   test_tpm2_seal --record SOCK CTRL OUT   run against a live swtpm (unixio server and
//                                           control sockets) and write the transcript;
//                                           see record.sh next to this file.
//
// The scenario is deterministic on the client side (seeded nonces and secrets),
// so replay checks every command byte-for-byte. It covers:
//   - SRK from the fixed P-384 template; binding id stable across reboots;
//   - TPM-only and TPM+PIN BRKVOL1 slots unlock; wrong PIN fails;
//   - a foreign binding id: zero Load/StartAuthSession/Unseal commands;
//   - post-unlock PCR 12 cap: no further unseal in that boot (PolicyGetDigest
//     mismatch, Unseal never sent);
//   - a different PCR 12 authority after reboot refuses the unseal;
//   - lockoutCounter unchanged throughout;
//   - every command except Startup/Shutdown passes the kernel allowlist, and a
//     list of forbidden commands is refused by it.
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/crypt_prims.h"
#include "tpm2/tpm2_brkvol.h"

using namespace brook::tpm2;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

std::string ToHex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
std::vector<uint8_t> Hex(const std::string& s) {
    std::vector<uint8_t> out(s.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) out[i] = uint8_t(std::stoul(s.substr(2 * i, 2), nullptr, 16));
    return out;
}

uint32_t Code(const uint8_t* cmd) { return GetBe32(cmd + 6); }

// ---- transports ----
struct Recording : Transport {
    std::map<uint32_t, int> codes;
    std::vector<std::string> lines;
    bool allowlistOk = true;
    void Note(const uint8_t* cmd, uint32_t n) {
        const uint32_t code = Code(cmd);
        ++codes[code];
        if (code != cc::Startup && code != cc::Shutdown && !SealCommandAllowed(cmd, n)) {
            std::fprintf(stderr, "command 0x%x refused by the kernel allowlist\n", code);
            allowlistOk = false;
        }
    }
    virtual void PowerCycle() = 0;
};

struct Live : Recording {
    int fd = -1;
    std::string ctrl;
    Live(const char* sock, const char* ctl) : ctrl(ctl) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", sock);
        if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a)) {
            std::perror("connect swtpm");
            std::exit(2);
        }
    }
    bool Transact(const uint8_t* cmd, uint32_t n, uint8_t* rsp, uint32_t cap, uint32_t& got) override {
        Note(cmd, n);
        if (write(fd, cmd, n) != ssize_t(n)) return false;
        got = 0;
        while (got < 10 || got < GetBe32(rsp + 2)) {
            const ssize_t r = read(fd, rsp + got, cap - got);
            if (r <= 0) return false;
            got += uint32_t(r);
        }
        lines.push_back("C " + ToHex(cmd, n));
        lines.push_back("R " + ToHex(rsp, got));
        return true;
    }
    void PowerCycle() override {
        // _TPM_Init through the swtpm control channel (a platform reset).
        const std::string cmd = "swtpm_ioctl --unix '" + ctrl + "' -i >/dev/null";
        if (std::system(cmd.c_str())) { std::fprintf(stderr, "swtpm_ioctl -i failed\n"); std::exit(2); }
        lines.push_back("I");
    }
};

struct Replay : Recording {
    std::vector<std::string> script;
    size_t at = 0;
    explicit Replay(const std::string& path) {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line))
            if (!line.empty() && line[0] != '#') script.push_back(line);
        if (script.empty()) { std::fprintf(stderr, "missing transcript %s\n", path.c_str()); std::exit(2); }
    }
    bool Transact(const uint8_t* cmd, uint32_t n, uint8_t* rsp, uint32_t cap, uint32_t& got) override {
        Note(cmd, n);
        if (at + 1 >= script.size() || script[at] != "C " + ToHex(cmd, n)) {
            std::fprintf(stderr, "transcript mismatch at line %zu (command 0x%x)\n", at, Code(cmd));
            ++g_failures;
            return false;
        }
        const auto r = Hex(script[at + 1].substr(2));
        at += 2;
        if (r.size() > cap) return false;
        std::memcpy(rsp, r.data(), r.size());
        got = uint32_t(r.size());
        return true;
    }
    void PowerCycle() override {
        if (at >= script.size() || script[at] != "I") { ++g_failures; return; }
        ++at;
    }
};

bool DetRandom(void* ctx, uint8_t* out, uint32_t n) {
    auto* counter = static_cast<uint64_t*>(ctx);
    while (n) {
        uint8_t block[64], in[16] = "tpm2-seal-test";
        for (int i = 0; i < 8; ++i) in[8 + i] = uint8_t(*counter >> (8 * i));
        ++*counter;
        brook_sha512(block, in, sizeof in);
        const uint32_t take = n < 64 ? n : 64;
        std::memcpy(out, block, take);
        out += take;
        n -= take;
    }
    return true;
}

void RngAdapter(void* ctx, uint8_t* out, size_t n) { DetRandom(ctx, out, uint32_t(n)); }
void* AAlloc(void*, size_t bytes) { return std::malloc(bytes); }
void AFree(void*, void* p, size_t) { std::free(p); }

const char kAuthorityA[] = "BRKPCR12 authority v1 role=test signer=A floor=1";
const char kAuthorityB[] = "BRKPCR12 authority v1 role=test signer=B floor=1";
const char kCap[] = "brook: volume unlocked";

void Boot(Client& c, Recording& t, const char* authority, bool first) {
    if (!first) {
        CHECK(c.Shutdown(false).Ok()); // orderly Shutdown(CLEAR), as Brook's power path does
        t.PowerCycle();
    }
    CHECK(c.Startup(true).Ok());
    CHECK(c.PcrEvent(reinterpret_cast<const uint8_t*>(authority), uint16_t(std::strlen(authority))).Ok());
}

struct Volume {
    brkvol_header* h = new brkvol_header;
    uint8_t vmk[32];
    ~Volume() { delete h; }
};

brkvol_factors TpmFactors(UnsealContext& ctx, const uint8_t* binding) {
    brkvol_factors f{};
    f.argon_alloc = AAlloc;
    f.argon_free = AFree;
    f.tpm_binding = binding;
    f.tpm_unseal = BrkvolTpmUnseal;
    f.tpm_ctx = &ctx;
    return f;
}

void Scenario(Recording& t) {
    uint64_t rng = 1;
    Client c(t, DetRandom, &rng);
    Boot(c, t, kAuthorityA, true);
    uint32_t lockout0 = 99, maxAuthFail = 0;
    CHECK(c.GetProperty(PtLockoutCounter, lockout0).Ok());
    CHECK(c.GetProperty(PtMaxAuthFail, maxAuthFail).Ok());

    uint8_t pcrs[3][DigestBytes];
    CHECK(c.PcrRead(DefaultPcrMask, pcrs).Ok());
    Srk srk;
    Result r = c.OpenSrk(srk);
    CHECK(r.Ok());
    CHECK(srk.templateId == SrkP384);
    const std::string binding = ToHex(srk.binding, 16);
    std::printf("srk template %u binding %s pcr12 %s\n", srk.templateId, binding.c_str(),
                ToHex(pcrs[2], 8).c_str());

    // Enrol: TPM-only slot (dev default) and TPM+PIN slot on one volume.
    Enrolment e1, e2;
    CHECK(EnrollSecret(c, srk, DefaultPcrMask, pcrs, DetRandom, &rng, e1).Ok());
    CHECK(EnrollSecret(c, srk, DefaultPcrMask, pcrs, DetRandom, &rng, e2).Ok());
    CHECK(e1.blobBytes > 0 && e1.blobBytes <= BRKVOL_TPM_BLOB_MAX);
    Volume v;
    uint8_t uuid[16];
    RngAdapter(&rng, uuid, 16);
    RngAdapter(&rng, v.vmk, 32);
    CHECK(brkvol_init_header(v.h, uuid, 2 * BRKVOL_COPY_BYTES, 16 * BRKVOL_UNIT) == BRKVOL_OK);
    brkvol_factors mem{};
    mem.argon_alloc = AAlloc;
    mem.argon_free = AFree;
    const char pass[] = "passphrase for a new PC";
    brkvol_slot_spec sp{};
    sp.factors = BRKVOL_F_PASSPHRASE;
    sp.label = "passphrase";
    sp.passphrase = reinterpret_cast<const uint8_t*>(pass);
    sp.passphrase_len = sizeof pass - 1;
    sp.argon_m_kib = 8192; sp.argon_t = 1; sp.argon_p = 1;
    CHECK(brkvol_build_slot(v.h, 0, v.vmk, &sp, RngAdapter, &rng, &mem) == BRKVOL_OK);
    brkvol_slot_spec st{};
    st.factors = BRKVOL_F_TPM;
    st.label = "this PC tpm-only";
    FillSlotSpec(srk, e1, st);
    CHECK(brkvol_build_slot(v.h, 1, v.vmk, &st, RngAdapter, &rng, &mem) == BRKVOL_OK);
    const char pin[] = "2468";
    brkvol_slot_spec stp{};
    stp.factors = BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE;
    stp.label = "this PC tpm+pin";
    FillSlotSpec(srk, e2, stp);
    stp.passphrase = reinterpret_cast<const uint8_t*>(pin);
    stp.passphrase_len = 4;
    stp.argon_m_kib = 8192; stp.argon_t = 1; stp.argon_p = 1;
    CHECK(brkvol_build_slot(v.h, 2, v.vmk, &stp, RngAdapter, &rng, &mem) == BRKVOL_OK);
    v.h->seqno = 1;
    brkvol_seal_copy(v.h, v.vmk);

    // Reject disk-supplied masks and malformed public areas before sending Load.
    UnsealContext strict{&c, &srk};
    uint8_t secret[DigestBytes];
    uint8_t diskPolicy[48]{};
    std::memcpy(diskPolicy, st.tpm_policy, DigestBytes);
    brkvol_tpm_slot diskSlot{AlgSha256, DefaultPcrMask & ~(1u << BrookPcr), diskPolicy,
                            st.tpm_blob, st.tpm_blob_len};
    const unsigned beforeInvalid = c.CommandsSent();
    CHECK(BrkvolTpmUnseal(&strict, &diskSlot, secret) != 0 && strict.last.status == Status::Unsupported);

    uint8_t encoded[SealedBlobMax];
    diskSlot.pcr_mask = DefaultPcrMask;
    uint8_t wrongPolicy[48]{};
    std::memcpy(wrongPolicy, diskPolicy, DigestBytes);
    wrongPolicy[0] ^= 1;
    diskSlot.policy = wrongPolicy;
    CHECK(BrkvolTpmUnseal(&strict, &diskSlot, secret) != 0 && strict.last.status == Status::Malformed);
    diskSlot.policy = diskPolicy;
    diskSlot.blob = encoded;

    SealedObject object{};
    CHECK(DecodeSealed(st.tpm_blob, st.tpm_blob_len, object));
    object.publicArea[6] ^= 4; // clear TPMA_OBJECT.noDA
    diskSlot.blob_len = static_cast<uint16_t>(EncodeSealed(object, encoded, sizeof encoded));
    CHECK(BrkvolTpmUnseal(&strict, &diskSlot, secret) != 0 && strict.last.status == Status::Malformed);
    object.publicArea[6] ^= 4;
    --object.publicBytes;
    diskSlot.blob_len = static_cast<uint16_t>(EncodeSealed(object, encoded, sizeof encoded));
    CHECK(BrkvolTpmUnseal(&strict, &diskSlot, secret) != 0 && strict.last.status == Status::Malformed);
    CHECK(c.CommandsSent() == beforeInvalid);

    // TPM-only unlock.
    UnsealContext ctx{&c, &srk};
    brkvol_factors f = TpmFactors(ctx, srk.binding);
    uint8_t vmk[32];
    int slot = -1;
    CHECK(brkvol_unlock(v.h, &f, vmk, &slot) == BRKVOL_OK && slot == 1 && ctx.attempts == 1);
    CHECK(std::memcmp(vmk, v.vmk, 32) == 0);
    // TPM+PIN, and a wrong PIN (the PIN never reaches the TPM).
    f.passphrase = reinterpret_cast<const uint8_t*>(pin);
    f.passphrase_len = 4;
    CHECK(brkvol_unwrap_slot(v.h, 2, &f, vmk) == BRKVOL_OK && std::memcmp(vmk, v.vmk, 32) == 0);
    f.passphrase = reinterpret_cast<const uint8_t*>("2469");
    CHECK(brkvol_unwrap_slot(v.h, 2, &f, vmk) == BRKVOL_E_AUTH);

    // Foreign TPM: no slot matches the binding; not one TPM command is sent.
    const auto before = t.codes;
    uint8_t foreign[16];
    std::memcpy(foreign, srk.binding, 16);
    foreign[15] ^= 1;
    UnsealContext fctx{&c, &srk};
    brkvol_factors ff = TpmFactors(fctx, foreign);
    CHECK(brkvol_unlock(v.h, &ff, vmk, &slot) == BRKVOL_E_NOMATCH);
    CHECK(fctx.attempts == 0 && t.codes == before);

    // Post-unlock cap: PCR 12 moves, nothing later in this boot can unseal.
    CHECK(c.PcrEvent(reinterpret_cast<const uint8_t*>(kCap), sizeof kCap - 1).Ok());
    const int unsealsBefore = t.codes[cc::Unseal];
    UnsealContext cctx{&c, &srk};
    brkvol_factors fc = TpmFactors(cctx, srk.binding);
    CHECK(brkvol_unlock(v.h, &fc, vmk, &slot) == BRKVOL_E_TPM);
    CHECK(cctx.last.status == Status::PolicyMismatch && t.codes[cc::Unseal] == unsealsBefore);

    uint32_t lockout1 = 99;
    CHECK(c.GetProperty(PtLockoutCounter, lockout1).Ok() && lockout1 == lockout0);
    CHECK(c.FlushContext(srk.handle).Ok());

    // Reboot, same authority: the SRK (and binding) is recreated identically.
    for (int boot = 0; boot < 3; ++boot) {
        Boot(c, t, kAuthorityA, false);
        Srk again;
        CHECK(c.OpenSrk(again).Ok() && ToHex(again.binding, 16) == binding);
        UnsealContext rctx{&c, &again};
        brkvol_factors fr = TpmFactors(rctx, again.binding);
        CHECK(brkvol_unlock(v.h, &fr, vmk, &slot) == BRKVOL_OK && slot == 1);
        CHECK(c.PcrEvent(reinterpret_cast<const uint8_t*>(kCap), sizeof kCap - 1).Ok());
        CHECK(c.FlushContext(again.handle).Ok());
    }
    // Reboot under a different update authority: PCR 12 differs, unseal refused.
    Boot(c, t, kAuthorityB, false);
    Srk b;
    CHECK(c.OpenSrk(b).Ok() && ToHex(b.binding, 16) == binding);
    UnsealContext bctx{&c, &b};
    brkvol_factors fb = TpmFactors(bctx, b.binding);
    CHECK(brkvol_unlock(v.h, &fb, vmk, &slot) == BRKVOL_E_TPM);
    CHECK(bctx.last.status == Status::PolicyMismatch);
    // The passphrase still works anywhere.
    brkvol_factors fp = mem;
    fp.passphrase = reinterpret_cast<const uint8_t*>(pass);
    fp.passphrase_len = sizeof pass - 1;
    CHECK(brkvol_unlock(v.h, &fp, vmk, &slot) == BRKVOL_OK && slot == 0);
    CHECK(c.FlushContext(b.handle).Ok());

    uint32_t lockout2 = 99;
    CHECK(c.GetProperty(PtLockoutCounter, lockout2).Ok() && lockout2 == lockout0);
    CHECK(c.Shutdown(false).Ok());
    CHECK(t.allowlistOk);
    std::printf("lockoutCounter %u -> %u -> %u (maxAuthFail %u); commands sent %u; unseal %d\n", lockout0, lockout1,
                lockout2, maxAuthFail, c.CommandsSent(), t.codes[cc::Unseal]);
    for (auto& kv : t.codes) std::printf("  cc 0x%03x x%d\n", kv.first, kv.second);
}

// ---- kernel allowlist negatives ----
std::vector<uint8_t> Cmd(uint16_t tag, uint32_t code, std::vector<uint32_t> handles, bool pwAuth,
                         std::vector<uint8_t> params, uint32_t authHandle = RsPassword) {
    std::vector<uint8_t> b(2048);
    Writer w{b.data(), uint32_t(b.size())};
    w.U16(tag);
    w.U32(0);
    w.U32(code);
    for (uint32_t h : handles) w.U32(h);
    if (pwAuth) {
        const bool policy = authHandle != RsPassword;
        const uint8_t nonce[DigestBytes]{};
        w.U32(9 + (policy ? DigestBytes : 0));
        w.U32(authHandle);
        w.Sized(nonce, policy ? DigestBytes : 0);
        w.U8(0);
        w.U16(0);
    }
    w.Bytes(params.data(), uint32_t(params.size()));
    w.PatchU32(2, w.size);
    b.resize(w.size);
    return b;
}

void TestAllowlist() {
    auto allowed = [](const std::vector<uint8_t>& c) { return SealCommandAllowed(c.data(), uint32_t(c.size())); };
    std::vector<uint8_t> srkParams(96);
    srkParams.resize(SrkCreatePrimaryParameters(SrkP384, srkParams.data(), 96));
    CHECK(allowed(Cmd(TagSessions, cc::CreatePrimary, {RhOwner}, true, srkParams)));
    // Forbidden command codes outright.
    const uint32_t forbidden[] = {0x137 /*NV_Write*/, 0x12a /*NV_DefineSpace*/, 0x122 /*NV_UndefineSpace*/,
                                  0x120 /*EvictControl*/, 0x126 /*Clear*/, 0x127 /*ClearControl*/,
                                  0x121 /*HierarchyControl*/, 0x129 /*HierarchyChangeAuth*/,
                                  0x124 /*ChangeEPS*/, 0x125 /*ChangePPS*/, 0x139 /*DictionaryAttackLockReset*/,
                                  0x13a /*DictionaryAttackParameters*/, 0x12e /*SetPrimaryPolicy*/,
                                  0x182 /*PCR_Extend*/, 0x13d /*PCR_Reset*/, 0x12b /*PCR_Allocate*/,
                                  cc::Startup, 0x14e /*NV_Read*/, 0x16b /*PolicyAuthValue*/, 0x153 + 0x100};
    for (uint32_t code : forbidden) {
        CHECK(!allowed(Cmd(TagNoSessions, code, {}, false, {0, 0})));
        CHECK(!allowed(Cmd(TagSessions, code, {RhOwner}, true, {0, 0})));
    }
    // PCR_Event outside PCR 12.
    CHECK(allowed(Cmd(TagSessions, cc::PcrEvent, {12}, true, {0, 1, 'x'})));
    CHECK(!allowed(Cmd(TagSessions, cc::PcrEvent, {0}, true, {0, 1, 'x'})));
    CHECK(!allowed(Cmd(TagSessions, cc::PcrEvent, {7}, true, {0, 1, 'x'})));
    // A non-empty password (an auth value) is never presented.
    {
        std::vector<uint8_t> b(64);
        Writer x{b.data(), 64};
        x.U16(TagSessions); x.U32(0); x.U32(cc::PcrEvent); x.U32(12);
        x.U32(10); x.U32(RsPassword); x.U16(0); x.U8(0); x.U16(1); x.U8('p');
        x.U16(1); x.U8('x');
        x.PatchU32(2, x.size);
        b.resize(x.size);
        CHECK(!allowed(b));
    }
    // CreatePrimary: other hierarchies or templates.
    CHECK(!allowed(Cmd(TagSessions, cc::CreatePrimary, {0x4000000b /*endorsement*/}, true, srkParams)));
    CHECK(!allowed(Cmd(TagSessions, cc::CreatePrimary, {0x4000000c /*platform*/}, true, srkParams)));
    auto other = srkParams;
    other[other.size() - 9] ^= 1;
    CHECK(!allowed(Cmd(TagSessions, cc::CreatePrimary, {RhOwner}, true, other)));
    // Persistent handles anywhere.
    CHECK(!allowed(Cmd(TagSessions, cc::Load, {0x81000001}, true, {0, 0, 0, 0})));
    CHECK(!allowed(Cmd(TagSessions, cc::Unseal, {0x81000002}, true, {}, 0x03000000)));
    CHECK(!allowed(Cmd(TagNoSessions, cc::FlushContext, {}, false, {0x81, 0, 0, 1})));
    // Unseal only through a policy session.
    CHECK(!allowed(Cmd(TagSessions, cc::Unseal, {0x80000001}, true, {})));
    CHECK(allowed(Cmd(TagSessions, cc::Unseal, {0x80000001}, true, {}, 0x03000000)));
    CHECK(!allowed(Cmd(TagSessions, cc::Unseal, {0x80000001}, true, {0}, 0x03000000)));
    auto eventWithAuthBits = Cmd(TagSessions, cc::PcrEvent, {BrookPcr}, true, {0, 1, 'x'});
    eventWithAuthBits[24] = 1; // continueSession
    CHECK(!allowed(eventWithAuthBits));
    auto unsealWithAuthBits = Cmd(TagSessions, cc::Unseal, {0x80000001}, true, {}, 0x03000000);
    unsealWithAuthBits[24 + DigestBytes] = 0x20; // decrypt
    CHECK(!allowed(unsealWithAuthBits));
    CHECK(!allowed(Cmd(TagNoSessions, cc::FlushContext, {}, false, {2, 0, 0, 1})));
    std::vector<uint8_t> selection(12);
    Writer selectionWriter{selection.data(), uint32_t(selection.size())};
    selectionWriter.U16(0); // digest comes from the TPM's current PCR values
    PutPcrSelection(selectionWriter, DefaultPcrMask);
    CHECK(allowed(Cmd(TagNoSessions, cc::PolicyPcr, {0x03000000}, false, selection)));
    selection[10] &= ~0x10; // omit PCR12
    CHECK(!allowed(Cmd(TagNoSessions, cc::PolicyPcr, {0x03000000}, false, selection)));
    // StartAuthSession salted / bound / HMAC type / with symmetric.
    auto sas = [](uint16_t salt, uint8_t type, uint16_t sym) {
        std::vector<uint8_t> p = {0, DigestBytes};
        p.insert(p.end(), DigestBytes, 0x11);
        p.push_back(uint8_t(salt >> 8)); p.push_back(uint8_t(salt));
        p.insert(p.end(), salt, 0x22);
        p.push_back(type);
        p.push_back(uint8_t(sym >> 8)); p.push_back(uint8_t(sym));
        if (sym != AlgNull) { p.push_back(0); p.push_back(128); p.push_back(0); p.push_back(0x43); }
        p.push_back(0); p.push_back(0x0b);
        return p;
    };
    CHECK(allowed(Cmd(TagNoSessions, cc::StartAuthSession, {RhNull, RhNull}, false, sas(0, 1, AlgNull))));
    CHECK(!allowed(Cmd(TagNoSessions, cc::StartAuthSession, {0x80000001, RhNull}, false, sas(0, 1, AlgNull))));
    CHECK(!allowed(Cmd(TagNoSessions, cc::StartAuthSession, {RhNull, 0x80000001}, false, sas(0, 1, AlgNull))));
    CHECK(!allowed(Cmd(TagNoSessions, cc::StartAuthSession, {RhNull, RhNull}, false, sas(0, 0, AlgNull))));
    CHECK(!allowed(Cmd(TagNoSessions, cc::StartAuthSession, {RhNull, RhNull}, false, sas(4, 1, AlgNull))));
    // Create: sealed object attributes are fixed (userWithAuth or no noDA refused).
    auto create = [](uint32_t attrs) {
        std::vector<uint8_t> b(256);
        Writer w{b.data(), 256};
        uint32_t s = w.Open(); w.U16(0); std::vector<uint8_t> sec(32, 5); w.Sized(sec.data(), 32); w.Close(s);
        uint32_t p = w.Open(); w.U16(AlgKeyedHash); w.U16(AlgSha256); w.U32(attrs);
        std::vector<uint8_t> pol(32, 9); w.Sized(pol.data(), 32); w.U16(AlgNull); w.U16(0); w.Close(p);
        w.U16(0); w.U32(0);
        b.resize(w.size);
        return b;
    };
    CHECK(allowed(Cmd(TagSessions, cc::Create, {0x80000000}, true, create(SealedAttributes))));
    CHECK(!allowed(Cmd(TagSessions, cc::Create, {0x80000000}, true, create(SealedAttributes | ObjUserWithAuth))));
    CHECK(!allowed(Cmd(TagSessions, cc::Create, {0x80000000}, true, create(SealedAttributes & ~ObjNoDa))));
    CHECK(!allowed(Cmd(TagSessions, cc::Create, {RhOwner}, true, create(SealedAttributes))));
    auto falseSensitiveSize = create(SealedAttributes);
    ++falseSensitiveSize[1];
    CHECK(!allowed(Cmd(TagSessions, cc::Create, {0x80000000}, true, falseSensitiveSize)));
    // GetCapability of anything but the read-only capability sets used.
    CHECK(allowed(Cmd(TagNoSessions, cc::GetCapability, {}, false, {0, 0, 0, 6, 0, 0, 2, 0, 0, 0, 0, 1})));
    CHECK(!allowed(Cmd(TagNoSessions, cc::GetCapability, {}, false, {0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 1})));
    // Size field lies.
    auto bad = Cmd(TagNoSessions, cc::PcrRead, {}, false, {0, 0, 0, 0});
    bad[5] ^= 1;
    CHECK(!allowed(bad));
    std::printf("allowlist: forbidden shapes refused\n");
}

// Exercise the fallback with TPM status responses while recording the requested template.
struct SrkProbe : Transport {
    uint32_t firstError = 0;
    uint32_t permanent = 0;
    bool malformed = false;
    bool timeout = false;
    std::vector<uint8_t> templates;

    bool Transact(const uint8_t* cmd, uint32_t n, uint8_t* rsp, uint32_t cap, uint32_t& got) override {
        CHECK(SealCommandAllowed(cmd, n));
        Writer w{rsp, cap};
        w.U16(TagNoSessions);
        w.U32(0);
        if (Code(cmd) == cc::GetCapability) {
            const uint32_t capability = GetBe32(cmd + 10);
            w.U32(0);
            w.U8(0);
            w.U32(capability);
            w.U32(1);
            if (capability == CapTpmProperties) {
                w.U32(PtPermanent);
                w.U32(permanent);
            } else {
                CHECK(capability == CapEccCurves);
                w.U16(CurveP384);
            }
        } else {
            CHECK(Code(cmd) == cc::CreatePrimary);
            const uint8_t* params = cmd + 18 + GetBe32(cmd + 14);
            uint8_t p384[96];
            const uint32_t expected = SrkCreatePrimaryParameters(SrkP384, p384, sizeof p384);
            templates.push_back(n - (params - cmd) == expected && std::memcmp(params, p384, expected) == 0
                                    ? SrkP384 : SrkP256);
            if (timeout) return false;
            w.U32(templates.size() == 1 ? firstError : 0x922 /* TPM_RC_RETRY */);
        }
        w.PatchU32(2, w.size + (malformed && Code(cmd) == cc::CreatePrimary ? 1 : 0));
        got = w.size;
        return w.ok;
    }
};

void TestSrkFallback() {
    uint64_t random = 1;
    for (const uint32_t refusal : {0x9a2, 0x98e, 0x0a2, 0x08e, 0x921, 0x922, 0x128, 0x1c7}) {
        SrkProbe t;
        t.firstError = refusal;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == refusal);
        CHECK(t.templates == std::vector<uint8_t>{SrkP384});
    }
    for (const uint32_t templateError : {0x2c7, 0x2d6, 0x2e6}) {
        SrkProbe t;
        t.firstError = templateError;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == 0x922);
        const std::vector<uint8_t> expected{SrkP384, SrkP256};
        CHECK(t.templates == expected);
    }
    {
        SrkProbe t;
        t.permanent = PermanentOwnerAuthSet;
        Client c(t, DetRandom, &random);
        Srk srk{};
        CHECK(c.OpenSrk(srk).status == Status::Refused);
        CHECK(t.templates.empty());
    }
    for (const bool timeout : {false, true}) {
        SrkProbe t;
        t.firstError = 0x2c7;
        t.malformed = !timeout;
        t.timeout = timeout;
        Client c(t, DetRandom, &random);
        Srk srk{};
        CHECK(c.OpenSrk(srk).status == (timeout ? Status::Transport : Status::Malformed));
        CHECK(t.templates == std::vector<uint8_t>{SrkP384});
    }
}

} // namespace

int main(int argc, char** argv) {
    TestAllowlist();
    TestSrkFallback();
    if (argc == 5 && std::string(argv[1]) == "--record") {
        Live live(argv[2], argv[3]);
        Scenario(live);
        std::ofstream out(argv[4]);
        out << "# swtpm transcript for test_tpm2_seal (C = command, R = response, I = _TPM_Init)\n";
        for (auto& l : live.lines) out << l << "\n";
    } else {
        Replay replay(argc > 1 ? argv[1] : BROOK_TPM2_TRANSCRIPT);
        Scenario(replay);
        CHECK(replay.at == replay.script.size());
    }
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("test_tpm2_seal: PASS\n");
    return 0;
}
