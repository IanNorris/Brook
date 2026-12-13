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

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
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
    // GetRandom: no handles, no sessions, 1..32 bytes.
    CHECK(allowed(Cmd(TagNoSessions, cc::GetRandom, {}, false, {0, 32})));
    CHECK(allowed(Cmd(TagNoSessions, cc::GetRandom, {}, false, {0, 1})));
    CHECK(!allowed(Cmd(TagNoSessions, cc::GetRandom, {}, false, {0, 0})));
    CHECK(!allowed(Cmd(TagNoSessions, cc::GetRandom, {}, false, {0, 33})));
    CHECK(!allowed(Cmd(TagNoSessions, cc::GetRandom, {}, false, {0, 8, 0})));
    CHECK(!allowed(Cmd(TagSessions, cc::GetRandom, {}, true, {0, 8})));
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
    uint32_t laterError = 0x101; // TPM_RC_FAILURE
    uint32_t finalError = 0;     // non-zero: the P-256 attempt's error
    std::vector<uint32_t> pauses;
    void Pause(uint32_t microseconds) override { pauses.push_back(microseconds); }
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
            w.U32(templates.size() == 1 ? firstError
                  : (finalError && templates.back() == SrkP256) ? finalError : laterError);
        }
        w.PatchU32(2, w.size + (malformed && Code(cmd) == cc::CreatePrimary ? 1 : 0));
        got = w.size;
        return w.ok;
    }
};

// TPM2_GetRandom through a bare transport (loader entropy mixing).
struct RandomProbe : Transport {
    std::vector<uint32_t> rcs;   // per call; 0 = success
    int shortBy = 0;             // return fewer bytes than asked
    unsigned calls = 0;
    bool Transact(const uint8_t* cmd, uint32_t n, uint8_t* rsp, uint32_t cap, uint32_t& got) override {
        CHECK(SealCommandAllowed(cmd, n) && Code(cmd) == cc::GetRandom && n == 12);
        const uint16_t asked = uint16_t(cmd[10] << 8 | cmd[11]);
        const uint32_t rc = calls < rcs.size() ? rcs[calls] : 0;
        ++calls;
        Writer w{rsp, cap};
        w.U16(TagNoSessions);
        w.U32(0);
        w.U32(rc);
        if (!rc) {
            const uint16_t give = uint16_t(asked - shortBy);
            w.U16(give);
            for (uint16_t i = 0; i < give; ++i) w.U8(uint8_t(0xa0 + i));
        }
        w.PatchU32(2, w.size);
        got = w.size;
        return w.ok;
    }
};

void TestGetRandom() {
    uint8_t out[32]{};
    {
        RandomProbe t;
        CHECK(GetRandom(t, out, 32).Ok() && out[0] == 0xa0 && out[31] == 0xa0 + 31 && t.calls == 1);
    }
    {
        RandomProbe t;
        t.rcs = {0x922, 0x908};
        CHECK(GetRandom(t, out, 8).Ok() && t.calls == 3);
    }
    {
        RandomProbe t;
        t.rcs = {0x922, 0x922, 0x922, 0};
        const auto r = GetRandom(t, out, 8);
        CHECK(r.status == Status::Tpm && r.rc == 0x922 && r.command == cc::GetRandom && t.calls == 3);
    }
    {
        RandomProbe t;
        t.rcs = {0x101};
        CHECK(GetRandom(t, out, 8).rc == 0x101 && t.calls == 1);
    }
    {
        RandomProbe t;
        t.shortBy = 1;
        CHECK(GetRandom(t, out, 8).status == Status::Malformed);
    }
    {
        RandomProbe t;
        CHECK(GetRandom(t, out, 33).status == Status::Argument && GetRandom(t, out, 0).status == Status::Argument);
        CHECK(t.calls == 0);
    }
}

void TestSrkFallback() {
    uint64_t random = 1;
    for (const uint32_t refusal : {0x9a2, 0x98e, 0x0a2, 0x08e, 0x921, 0x128, 0x1c7, 0x101}) {
        SrkProbe t;
        t.firstError = refusal;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == refusal);
        CHECK(t.templates == std::vector<uint8_t>{SrkP384});
    }
    // Any format-one error on inPublic (parameter 2) falls back to P-256:
    // KEY_SIZE, SYMMETRIC, CURVE, VALUE, SCHEME, ATTRIBUTES.
    for (const uint32_t templateError : {0x2c7, 0x2d6, 0x2e6, 0x2c4, 0x2d2, 0x2c2}) {
        SrkProbe t;
        t.firstError = templateError;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == 0x101);
        const std::vector<uint8_t> expected{SrkP384, SrkP256};
        CHECK(t.templates == expected);
        CHECK(c.SrkP384Listed());
        CHECK(c.SrkP384Attempt().status == Status::Tpm && c.SrkP384Attempt().rc == templateError);
    }
    // Retryable warnings (RETRY, YIELDED, TESTING) resend the same template a
    // bounded number of times with a back-off, never falling back.
    for (const uint32_t warning : {0x922, 0x908, 0x90a}) {
        SrkProbe t;
        t.firstError = warning;
        t.laterError = warning;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == warning);
        CHECK(t.templates == std::vector<uint8_t>(MaxRetries, SrkP384));
        CHECK(t.pauses.size() == MaxRetries - 1);
        CHECK(c.Retries() == MaxRetries - 1);
    }
    {
        // RETRY once, then a template error: the resend is the same P-384
        // template, then P-256.
        SrkProbe t;
        t.firstError = 0x922;
        t.laterError = 0x2c7;
        t.finalError = 0x101;
        Client c(t, DetRandom, &random);
        Srk srk{};
        const auto result = c.OpenSrk(srk);
        CHECK(result.status == Status::Tpm && result.rc == 0x101);
        const std::vector<uint8_t> expected{SrkP384, SrkP384, SrkP256};
        CHECK(t.templates == expected);
        CHECK(t.pauses == std::vector<uint32_t>{20000});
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

// Use proven swtpm responses for one reseal. The seal command itself must
// match byte for byte, including the policy derived from the current PCRs.
void SelectResealCommands(Replay& t) {
    const std::pair<uint32_t, uint32_t> wanted[] = {
        {cc::GetCapability, CapTpmProperties}, {cc::GetCapability, CapEccCurves},
        {cc::CreatePrimary, 0}, {cc::PcrRead, 0}, {cc::Create, 0}, {cc::FlushContext, 0x80000000}
    };
    std::vector<std::string> chosen;
    for (const auto& [code, argument] : wanted) {
        for (size_t i = 0; i + 1 < t.script.size(); ++i) {
            if (t.script[i].compare(0, 2, "C ") != 0) continue;
            const auto bytes = Hex(t.script[i].substr(2));
            if (Code(bytes.data()) != code) continue;
            if (argument && GetBe32(bytes.data() + 10) != argument) continue;
            if (argument == CapTpmProperties && GetBe32(bytes.data() + 14) != PtPermanent) continue;
            chosen.push_back(t.script[i]);
            chosen.push_back(t.script[i + 1]);
            break;
        }
    }
    CHECK(chosen.size() == 2 * std::size(wanted));
    t.script = std::move(chosen);
}

using Copy = std::vector<uint8_t>;
Copy HeaderBytes(const brkvol_header& h) { return Copy(h.raw, h.raw + BRKVOL_COPY_BYTES); }

struct InterruptedHeaders {
    std::array<Copy, 2> durable;
    Copy pending;
    unsigned pendingCopy = 0;
    unsigned failOperation = 0;
    unsigned operation = 0;
    std::vector<unsigned> writeOrder;

    static bool Write(void* context, unsigned copy, const uint8_t* data) {
        auto& disk = *static_cast<InterruptedHeaders*>(context);
        disk.writeOrder.push_back(copy);
        if (++disk.operation == disk.failOperation) {
            // The header prefix can reach media while the changed slot does not.
            std::memcpy(disk.durable[copy].data(), data, BRKVOL_UNIT);
            return false;
        }
        disk.pending.assign(data, data + BRKVOL_COPY_BYTES);
        disk.pendingCopy = copy;
        return true;
    }
    static bool Flush(void* context) {
        auto& disk = *static_cast<InterruptedHeaders*>(context);
        if (++disk.operation == disk.failOperation) return false; // cache is lost on this power cut
        disk.durable[disk.pendingCopy] = disk.pending;
        return true;
    }
    HeaderWrites Writer() { return {this, Write, Flush}; }
};

struct FailingRandom {
    uint64_t seed = 1;
    unsigned calls = 0;
    static bool Read(void* context, uint8_t* out, uint32_t size) {
        auto& self = *static_cast<FailingRandom*>(context);
        DetRandom(&self.seed, out, size);
        return ++self.calls != 4; // fail after partially supplying the slot nonce
    }
};

void TestRecoveryReseal() {
    constexpr uint64_t OldSequence = 7;
    constexpr uint8_t Uuid[16] = {2};
    constexpr uint8_t HumanKey[32] = {3};
    constexpr uint8_t OtherHumanKey[32] = {4};
    constexpr uint8_t OldPolicy[32] = {5};
    constexpr uint8_t OldBlob[] = {6};
    constexpr uint8_t OldSecret[32] = {7};
    constexpr uint8_t Passphrase[] = "a test passphrase";
    Volume v;
    uint64_t random = 1;
    DetRandom(&random, v.vmk, sizeof v.vmk);
    CHECK(brkvol_init_header(v.h, Uuid, 2 * BRKVOL_COPY_BYTES, 4 * BRKVOL_UNIT) == BRKVOL_OK);

    // Get the binding from the same proven SRK response the reseal will use.
    Replay primary(BROOK_TPM2_TRANSCRIPT);
    SelectResealCommands(primary);
    Client srkClient(primary, DetRandom, &random);
    Srk srk{};
    CHECK(srkClient.OpenSrk(srk).Ok());

    brkvol_factors memory{};
    memory.argon_alloc = AAlloc;
    memory.argon_free = AFree;
    memory.argon_max_kib = 8192;
    brkvol_slot_spec spec{};
    spec.factors = BRKVOL_F_PASSPHRASE;
    spec.passphrase = Passphrase;
    spec.passphrase_len = sizeof Passphrase - 1;
    spec.argon_m_kib = 8192;
    spec.argon_t = 1;
    spec.argon_p = 1;
    CHECK(brkvol_build_slot(v.h, 0, v.vmk, &spec, RngAdapter, &random, &memory) == BRKVOL_OK);
    spec = {};
    spec.factors = BRKVOL_F_RECOVERY;
    spec.recovery = HumanKey;
    CHECK(brkvol_build_slot(v.h, 1, v.vmk, &spec, RngAdapter, &random, nullptr) == BRKVOL_OK);
    spec = {};
    spec.factors = BRKVOL_F_TPM;
    spec.label = "this TPM";
    spec.tpm_binding = srk.binding;
    spec.tpm_pcr_bank = AlgSha256;
    spec.tpm_pcr_mask = DefaultPcrMask;
    spec.tpm_policy = OldPolicy;
    spec.tpm_policy_len = sizeof OldPolicy;
    spec.tpm_blob = OldBlob;
    spec.tpm_blob_len = sizeof OldBlob;
    spec.tpm_secret = OldSecret;
    CHECK(brkvol_build_slot(v.h, 2, v.vmk, &spec, RngAdapter, &random, nullptr) == BRKVOL_OK);
    // A neighboring knowledge-factor slot must not be changed.
    spec.factors = BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE;
    spec.passphrase = Passphrase;
    spec.passphrase_len = sizeof Passphrase - 1;
    spec.argon_m_kib = 8192;
    spec.argon_t = 1;
    spec.argon_p = 1;
    CHECK(brkvol_build_slot(v.h, 3, v.vmk, &spec, RngAdapter, &random, &memory) == BRKVOL_OK);

    v.h->seqno = OldSequence - 1;
    brkvol_seal_copy(v.h, v.vmk);
    const Copy older = HeaderBytes(*v.h);
    v.h->seqno = OldSequence;
    brkvol_seal_copy(v.h, v.vmk);
    const Copy selected = HeaderBytes(*v.h);

    char recovery[BRKVOL_RECOVERY_TEXT], wrong[BRKVOL_RECOVERY_TEXT], typo[BRKVOL_RECOVERY_TEXT];
    brkvol_recovery_encode(HumanKey, recovery);
    brkvol_recovery_encode(OtherHumanKey, wrong);
    std::memcpy(typo, recovery, sizeof typo);
    const size_t last = std::strlen(typo) - 1;   // the last character, any presentation
    typo[last] = typo[last] == '0' ? '1' : '0';
    Volume started;
    auto unlock = [&](const Copy& a, const Copy& b, const char* credential) {
        return UnlockWithCredential(a.data(), b.data(), *started.h, RecoveryCredential::RecoveryKey,
                                    reinterpret_cast<const uint8_t*>(credential), std::strlen(credential),
                                    memory, started.vmk);
    };
    CHECK(unlock(older, selected, typo).error == BRKVOL_E_CHECKSUM);
    CHECK(unlock(older, selected, wrong).error == BRKVOL_E_AUTH);
    const uint8_t zero[DigestBytes]{};
    CHECK(std::memcmp(started.vmk, zero, sizeof zero) == 0);
    CHECK(UnlockWithCredential(selected.data(), older.data(), *started.h, RecoveryCredential::Passphrase,
                               Passphrase, sizeof Passphrase - 1, memory, started.vmk).slot == 0);
    std::memcpy(started.h->raw, older.data(), BRKVOL_COPY_BYTES);
    CHECK(UnlockWithCredential(started.h->raw, selected.data(), *started.h, RecoveryCredential::RecoveryKey,
                               reinterpret_cast<const uint8_t*>(recovery), std::strlen(recovery),
                               memory, started.vmk).copy == 1);

    Copy badMac = selected;
    badMac[BRKVOL_H_MAC] ^= 1;
    CHECK(unlock(badMac, older, recovery).error == BRKVOL_E_TAMPER);
    CHECK(unlock(older, badMac, recovery).error == BRKVOL_E_TAMPER);
    Copy unsupported = selected;
    unsupported[BRKVOL_H_SUITE] ^= 1;
    std::memset(unsupported.data() + BRKVOL_H_CHECKSUM, 0, 128);
    uint8_t checksum[64];
    brook_sha512(checksum, unsupported.data(), unsupported.size());
    std::memcpy(unsupported.data() + BRKVOL_H_CHECKSUM, checksum, sizeof checksum);
    CHECK(unlock(unsupported, older, recovery).error == BRKVOL_E_UNSUPPORTED);
    CHECK(unlock(older, unsupported, recovery).error == BRKVOL_E_UNSUPPORTED);
    Copy torn = selected;
    torn[200] ^= 1;
    CHECK(unlock(torn, older, recovery).copy == 1 && started.h->seqno == OldSequence - 1);

    CHECK(brkvol_parse(selected.data(), started.h) == BRKVOL_OK);
    brkvol_slot_spec newRecovery{};
    newRecovery.factors = BRKVOL_F_RECOVERY;
    newRecovery.recovery = OtherHumanKey;
    CHECK(brkvol_build_slot(started.h, 1, v.vmk, &newRecovery, RngAdapter, &random, nullptr) == BRKVOL_OK);
    brkvol_seal_copy(started.h, v.vmk);
    const Copy newCredential = HeaderBytes(*started.h);
    CHECK(unlock(older, newCredential, recovery).error == BRKVOL_E_AUTH);
    CHECK(unlock(newCredential, older, recovery).error == BRKVOL_E_AUTH);

    // Exercise power loss at each write/flush boundary, for both copy orders.
    const ResealStep outcome[] = {ResealStep::Complete, ResealStep::OtherCopyWrite, ResealStep::OtherCopyFlush,
                                  ResealStep::SelectedCopyWrite, ResealStep::SelectedCopyFlush};
    for (unsigned newest : {0u, 1u}) {
        for (unsigned cut = 0; cut < std::size(outcome); ++cut) {
            InterruptedHeaders disk;
            disk.durable[newest] = selected;
            disk.durable[1 - newest] = older;
            disk.failOperation = cut;
            const auto opened = unlock(disk.durable[0], disk.durable[1], recovery);
            CHECK(opened.error == BRKVOL_OK && opened.copy == int(newest) && opened.slot == 1);
            Replay t(BROOK_TPM2_TRANSCRIPT);
            SelectResealCommands(t);
            uint64_t rng = 1;
            Client c(t, DetRandom, &rng);
            const auto result = ResealTpmOnly(c, *started.h, opened, started.vmk, DetRandom, &rng, disk.Writer());
            CHECK(result.step == outcome[cut]);
            CHECK(t.at == t.script.size() && t.allowlistOk);
            CHECK(disk.operation == (cut ? cut : 4));
            CHECK(disk.writeOrder.front() == 1 - newest);
            if (disk.writeOrder.size() == 2) CHECK(disk.writeOrder.back() == newest);
            CHECK(std::memcmp(started.vmk, v.vmk, sizeof v.vmk) == 0);

            // Reopen from durable bytes only, with all unflushed writes lost.
            const bool otherDurable = cut == 0 || cut >= 3;
            const auto cold = unlock(disk.durable[0], disk.durable[1], recovery);
            CHECK(cold.error == BRKVOL_OK && cold.slot == 1);
            const auto& reopened = *started.h;
            CHECK(reopened.seqno == OldSequence + unsigned(otherDurable));
            if (cut >= 3) CHECK(cold.copy == int(1 - newest));
            CHECK(std::memcmp(started.vmk, v.vmk, sizeof v.vmk) == 0);
            for (const unsigned preserved : {0u, 1u, 3u})
                CHECK(std::memcmp(brkvol_slot(&reopened, preserved), brkvol_slot(v.h, preserved),
                                  BRKVOL_SLOT_BYTES) == 0);
            const auto* tpm = brkvol_slot(&reopened, 2);
            CHECK((std::memcmp(tpm + BRKVOL_S_TPM_POLICY, OldPolicy, sizeof OldPolicy) != 0) == otherDurable);
        }
    }

    // Recovery stays usable and no disk writes occur on entropy or TPM failure.
    for (const bool entropyFailure : {false, true}) {
        InterruptedHeaders disk;
        disk.durable = {older, selected};
        const auto opened = unlock(older, selected, recovery);
        Replay t(BROOK_TPM2_TRANSCRIPT);
        SelectResealCommands(t);
        if (!entropyFailure) t.script[9] = "R 80010000000a00000101"; // TPM_RC_FAILURE on Create
        FailingRandom rng;
        Client c(t, FailingRandom::Read, &rng);
        const auto result = ResealTpmOnly(c, *started.h, opened, started.vmk, FailingRandom::Read, &rng, disk.Writer());
        CHECK(result.step == (entropyFailure ? ResealStep::BuildSlot : ResealStep::Tpm));
        if (!entropyFailure)
            CHECK(result.tpm.status == Status::Tpm && result.tpm.rc == 0x101 && result.tpm.command == cc::Create);
        CHECK(t.at == t.script.size() && t.allowlistOk);
        CHECK(disk.operation == 0 && HeaderBytes(*started.h) == selected);
        CHECK(std::memcmp(started.vmk, v.vmk, sizeof v.vmk) == 0);
    }

    // Do not add a passwordless TPM slot to a header with only TPM+PIN.
    CHECK(brkvol_parse(selected.data(), started.h) == BRKVOL_OK);
    CHECK(brkvol_remove_slot(started.h, 2) == BRKVOL_OK);
    brkvol_seal_copy(started.h, v.vmk);
    InterruptedHeaders disk;
    disk.durable = {older, HeaderBytes(*started.h)};
    const auto opened = unlock(disk.durable[0], disk.durable[1], recovery);
    Replay t(BROOK_TPM2_TRANSCRIPT);
    SelectResealCommands(t);
    Client c(t, DetRandom, &random);
    CHECK(ResealTpmOnly(c, *started.h, opened, started.vmk, DetRandom, &random, disk.Writer()).step ==
          ResealStep::NoLocalSlot);
    CHECK(t.at == 0 && disk.operation == 0);

    // 12 Dec: the loader's first recovery-key boot enrolls a fresh TPM-only
    // slot in the first free slot. Human slots are untouched and both copies
    // are written with a flush after each. The second pass answers the first
    // CreatePrimary and the first Create with TPM_RC_RETRY (Intel PTT may):
    // each is resent byte-for-byte and the enrollment completes.
    for (const bool retry : {false, true}) {
        CHECK(brkvol_parse(disk.durable[1].data(), started.h) == BRKVOL_OK);
        InterruptedHeaders fresh;
        fresh.durable = disk.durable;
        const auto human = unlock(fresh.durable[0], fresh.durable[1], recovery);
        Replay replay(BROOK_TPM2_TRANSCRIPT);
        SelectResealCommands(replay);
        if (retry) {
            for (const size_t at : {size_t(8), size_t(4)}) {
                const std::string command = replay.script[at];
                replay.script.insert(replay.script.begin() + at, {command, "R 80010000000a00000922"});
            }
        }
        uint64_t rng = 1;
        Client client(replay, DetRandom, &rng);
        const auto result = ResealTpmOnly(client, *started.h, human, started.vmk, DetRandom, &rng, fresh.Writer(), true);
        CHECK(result.step == ResealStep::Complete && result.enrolled && result.slot == 2);
        CHECK(replay.at == replay.script.size() && replay.allowlistOk);
        CHECK(client.Retries() == (retry ? 2u : 0u));
        CHECK(fresh.operation == 4 && fresh.writeOrder.size() == 2);
        const auto cold = unlock(fresh.durable[0], fresh.durable[1], recovery);
        CHECK(cold.error == BRKVOL_OK && cold.slot == 1);
        CHECK(brkvol_slot_factors(started.h, 2) == BRKVOL_F_TPM);
        CHECK(std::memcmp(brkvol_slot(started.h, 2) + BRKVOL_S_LABEL, "tpm-local", 10) == 0);
        for (const unsigned preserved : {0u, 1u, 3u})
            CHECK(std::memcmp(brkvol_slot(started.h, preserved), brkvol_slot(v.h, preserved), BRKVOL_SLOT_BYTES) == 0);
        CHECK(std::memcmp(started.vmk, v.vmk, sizeof v.vmk) == 0);
    }
}

} // namespace

int main(int argc, char** argv) {
    TestAllowlist();
    TestSrkFallback();
    TestGetRandom();
    TestRecoveryReseal();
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
