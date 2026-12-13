// BRKVOL1 C reference implementation: known answers and behaviour.
//
// - kat.txt: NIST CAVP (XTSVS AES-256 data-unit seqno, GCMVS AES-256, SHA-384/512
//   short messages) and pyca/OpenSSL differential cases (tools/brookvol/gen_c_kats.py).
// - vector.img / tools/brookvol/vectors.json: the Python prototype's deterministic
//   volume. The C parser must reproduce every derived value and unlock every slot
//   it has the factors for (the hybrid-KEM slot is Python-only).
// - Behaviour mirrors tools/brookvol/test_brookvol.py: downgrade and tamper
//   detection, newest-copy selection, last-slot refusal, rekey, recovery typos,
//   and zero TPM unseal attempts on a foreign binding id.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/brkvol_recovery_v2.h"
#include "../../shared/crypt/crypt_prims.h"

#ifndef BROOK_ROOT_DIR
#error "BROOK_ROOT_DIR must name the source tree"
#endif

namespace {

using Bytes = std::vector<uint8_t>;
int g_failures = 0;
#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

Bytes Hex(const std::string& s) {
    if (s == "-") return {};
    Bytes out(s.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) out[i] = uint8_t(std::stoul(s.substr(2 * i, 2), nullptr, 16));
    return out;
}

std::string ToHex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

std::string Read(const std::string& rel) {
    std::ifstream f(std::string(BROOK_ROOT_DIR) + "/" + rel, std::ios::binary);
    if (!f) { std::fprintf(stderr, "missing %s\n", rel.c_str()); std::exit(2); }
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Flat "key": "string" extraction from vectors.json (no nesting needed except slot_kek).
std::map<std::string, std::string> Json(const std::string& text) {
    std::map<std::string, std::string> out;
    size_t i = 0;
    while ((i = text.find('"', i)) != std::string::npos) {
        const size_t k = text.find('"', i + 1);
        const std::string key = text.substr(i + 1, k - i - 1);
        size_t j = k + 1;
        while (j < text.size() && (text[j] == ' ' || text[j] == ':')) ++j;
        if (j < text.size() && text[j] == '"' && text[k + 1] == ':') {
            const size_t e = text.find('"', j + 1);
            out[key] = text.substr(j + 1, e - j - 1);
            i = e + 1;
        } else {
            i = k + 1;
        }
    }
    return out;
}

void* ArgonAlloc(void*, size_t bytes) { return std::malloc(bytes); }
void ArgonFree(void*, void* p, size_t) { std::free(p); }

void TestRng(void* ctx, uint8_t* out, size_t n) {
    auto* counter = static_cast<uint64_t*>(ctx);
    for (size_t i = 0; i < n; ++i) {
        uint8_t h[64];
        uint8_t in[8];
        for (int b = 0; b < 8; ++b) in[b] = uint8_t(*counter >> (8 * b));
        brook_sha512(h, in, 8);
        out[i] = h[0];
        ++*counter;
    }
}

brkvol_factors Mem() {
    brkvol_factors f{};
    f.argon_alloc = ArgonAlloc;
    f.argon_free = ArgonFree;
    f.argon_max_kib = 1u << 20;
    return f;
}

// ---- KATs ----
void TestKats() {
    std::istringstream in(Read("src/tests/test_brkvol/kat.txt"));
    std::string line;
    std::map<std::string, int> counts;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string kind;
        ls >> kind;
        ++counts[kind];
        if (kind == "xts") {
            std::string key, unit, pt, ct;
            ls >> key >> unit >> pt >> ct;
            Bytes k = Hex(key), p = Hex(pt), c = Hex(ct);
            brook_xts x;
            CHECK(brook_xts_init(&x, k.data()) == 1);
            Bytes buf = p;
            const uint64_t u = std::stoull(unit);
            brook_xts_encrypt(&x, u, buf.data(), buf.size());
            CHECK(buf == c);
            brook_xts_decrypt(&x, u, buf.data(), buf.size());
            CHECK(buf == p);
        } else if (kind == "gcm") {
            std::string key, iv, pt, aad, ct, tag;
            ls >> key >> iv >> pt >> aad >> ct >> tag;
            Bytes k = Hex(key), n = Hex(iv), p = Hex(pt), a = Hex(aad), c = Hex(ct), t = Hex(tag);
            Bytes out(p.size() + 16);
            brook_gcm_seal(k.data(), n.data(), p.data(), p.size(), a.data(), a.size(), out.data());
            Bytes want = c;
            want.insert(want.end(), t.begin(), t.end());
            CHECK(out == want);
            Bytes back(p.size() + 1);
            CHECK(brook_gcm_open(k.data(), n.data(), out.data(), p.size(), a.data(), a.size(), back.data()) == 1);
            CHECK(std::memcmp(back.data(), p.data(), p.size()) == 0);
            out[out.size() - 1] ^= 1;
            CHECK(brook_gcm_open(k.data(), n.data(), out.data(), p.size(), a.data(), a.size(), back.data()) == 0);
        } else if (kind == "sha384" || kind == "sha512") {
            std::string msg, md;
            ls >> msg >> md;
            Bytes m = Hex(msg);
            uint8_t out[64];
            if (kind == "sha384") {
                brook_sha384(out, m.data(), m.size());
                CHECK(ToHex(out, 48) == md);
            } else {
                brook_sha512(out, m.data(), m.size());
                CHECK(ToHex(out, 64) == md);
            }
        } else if (kind == "hkdf") {
            std::string ikm, salt, info, len, okm;
            ls >> ikm >> salt >> info >> len >> okm;
            Bytes i = Hex(ikm), s = Hex(salt), f = Hex(info);
            Bytes out(std::stoul(len));
            brook_hkdf_sha512(out.data(), out.size(), i.data(), i.size(), s.data(), s.size(), f.data(), f.size());
            CHECK(ToHex(out.data(), out.size()) == okm);
        } else if (kind == "hmac") {
            std::string key, msg, mac;
            ls >> key >> msg >> mac;
            Bytes k = Hex(key), m = Hex(msg);
            uint8_t out[64];
            brook_hmac_sha512(out, k.data(), k.size(), m.data(), m.size());
            CHECK(ToHex(out, 64) == mac);
        }
    }
    CHECK(counts["xts"] >= 100 && counts["gcm"] >= 100 && counts["sha384"] >= 64 && counts["hkdf"] == 8);
    // XTS key with K1 == K2 must be refused.
    uint8_t same[64];
    std::memset(same, 0x42, sizeof same);
    brook_xts x;
    CHECK(brook_xts_init(&x, same) == 0);
    std::printf("kats: xts=%d gcm=%d sha384=%d sha512=%d hkdf=%d hmac=%d\n", counts["xts"], counts["gcm"],
                counts["sha384"], counts["sha512"], counts["hkdf"], counts["hmac"]);
}

// ---- prototype vector image ----
struct SoftTpm {
    Bytes seed, binding;
    int calls = 0;
};

// Mirrors brookvol.SoftTpm.unseal: AES-GCM under HKDF(seed, "SoftTpm storage",
// "sealed-object") with the stored policy as AAD (simulation, test only).
int SoftUnseal(void* ctx, const brkvol_tpm_slot* slot, uint8_t secret[32]) {
    auto* t = static_cast<SoftTpm*>(ctx);
    ++t->calls;
    uint8_t key[32];
    static const char salt[] = "SoftTpm storage", info[] = "sealed-object";
    brook_hkdf_sha512(key, 32, t->seed.data(), t->seed.size(), (const uint8_t*)salt, sizeof salt - 1,
                      (const uint8_t*)info, sizeof info - 1);
    if (slot->blob_len != 12 + 32 + 16) return -1;
    return brook_gcm_open(key, slot->blob, slot->blob + 12, 32, slot->policy, 48, secret) ? 0 : -1;
}

void TestPrototypeVectors() {
    const std::string img = Read("src/tests/test_brkvol/vector.img");
    auto v = Json(Read("tools/brookvol/vectors.json"));
    auto soft = Json(Read("src/tests/test_brkvol/vector.softtpm.json"));
    const auto* raw = reinterpret_cast<const uint8_t*>(img.data());
    uint8_t sum[64];
    brook_sha512(sum, raw, BRKVOL_COPY_BYTES);
    CHECK(ToHex(sum, 64) == v["header_copy_sha512"]);

    auto* h = new brkvol_header;
    int which = -1;
    CHECK(brkvol_select(raw, raw + BRKVOL_COPY_BYTES, h, &which) == BRKVOL_OK);
    CHECK(ToHex(h->uuid, 16) == v["volume_uuid"]);
    CHECK(h->epoch == 1 && h->data_offset == 2 * BRKVOL_COPY_BYTES && h->data_bytes == 16 * BRKVOL_UNIT);

    const Bytes vmk_want = Hex(v["vmk"]);
    uint8_t key64[64];
    CHECK(brkvol_xts_key(vmk_want.data(), h, 1, key64) == BRKVOL_OK);
    CHECK(ToHex(key64, 64) == v["xts_key_epoch1"]);
    brkvol_header_mac_key(vmk_want.data(), h, key64);
    CHECK(ToHex(key64, 64) == v["header_mac_key"]);
    CHECK(brkvol_mac_ok(h, vmk_want.data()));

    // slot 0: passphrase
    brkvol_factors f = Mem();
    const std::string pass = v["passphrase"];
    f.passphrase = (const uint8_t*)pass.data();
    f.passphrase_len = pass.size();
    uint8_t vmk[32];
    int slot = -1;
    CHECK(brkvol_unlock(h, &f, vmk, &slot) == BRKVOL_OK && slot == 0);
    CHECK(Bytes(vmk, vmk + 32) == vmk_want);
    const std::string wrong = "correct horse battery stapler";
    f.passphrase = (const uint8_t*)wrong.data();
    f.passphrase_len = wrong.size();
    CHECK(brkvol_unwrap_slot(h, 0, &f, vmk) == BRKVOL_E_AUTH);

    // slot 1: recovery key text from the vectors
    uint8_t rec[32];
    const std::string rtext = v["recovery_key"];
    CHECK(brkvol_recovery_decode(rtext.data(), rtext.size(), rec) == BRKVOL_OK);
    CHECK(ToHex(rec, 32) == soft["recovery_secret"]);
    char enc[BRKVOL_RECOVERY_V1_TEXT];
    brkvol_recovery_encode_v1(rec, enc);
    CHECK(rtext == enc);   // the vectors hold the v1 presentation
    brkvol_factors fr = Mem();
    fr.recovery = rec;
    CHECK(brkvol_unlock(h, &fr, vmk, &slot) == BRKVOL_OK && slot == 1);
    CHECK(Bytes(vmk, vmk + 32) == vmk_want);

    // slot 2: TPM(SoftTpm simulation) + PIN
    SoftTpm tpm{Hex(soft["machine_seed"]), Hex(soft["binding_id"])};
    brkvol_factors ft = Mem();
    const std::string pin = v["pin"];
    ft.passphrase = (const uint8_t*)pin.data();
    ft.passphrase_len = pin.size();
    ft.tpm_binding = tpm.binding.data();
    ft.tpm_unseal = SoftUnseal;
    ft.tpm_ctx = &tpm;
    CHECK(brkvol_unwrap_slot(h, 2, &ft, vmk) == BRKVOL_OK);
    CHECK(Bytes(vmk, vmk + 32) == vmk_want && tpm.calls == 1);
    // The PIN is a separate factor: right TPM, wrong PIN fails.
    const std::string badpin = "2469";
    ft.passphrase = (const uint8_t*)badpin.data();
    CHECK(brkvol_unwrap_slot(h, 2, &ft, vmk) == BRKVOL_E_AUTH);
    // Foreign TPM: binding mismatch means no unseal call at all.
    Bytes foreign = tpm.binding;
    foreign[0] ^= 0xff;
    tpm.calls = 0;
    ft.passphrase = (const uint8_t*)pin.data();
    ft.tpm_binding = foreign.data();
    CHECK(brkvol_unlock(h, &ft, vmk, &slot) == BRKVOL_E_AUTH); // slot 0 tried with the PIN as passphrase
    CHECK(tpm.calls == 0);
    ft.passphrase = nullptr;
    CHECK(brkvol_unlock(h, &ft, vmk, &slot) == BRKVOL_E_NOMATCH && tpm.calls == 0);

    // slot 3: hybrid KEM is Python-only here; with no KEM key it never matches.
    CHECK(brkvol_slot_factors(h, 3) == BRKVOL_F_KEM);
    CHECK(brkvol_unwrap_slot(h, 3, &fr, vmk) == BRKVOL_E_NOMATCH);

    // Data units
    CHECK(brkvol_xts_key(vmk_want.data(), h, 1, key64) == BRKVOL_OK);
    brook_xts x;
    CHECK(brook_xts_init(&x, key64));
    const uint8_t* data = raw + h->data_offset;
    CHECK(ToHex(data, 32) == v["ciphertext_unit0_first32"]);
    CHECK(ToHex(data + 5 * BRKVOL_UNIT, 32) == v["ciphertext_unit5_first32"]);
    uint8_t unit[BRKVOL_UNIT];
    for (unsigned u : {0u, 5u}) {
        std::memcpy(unit, data + u * BRKVOL_UNIT, BRKVOL_UNIT);
        brook_xts_decrypt(&x, u, unit, BRKVOL_UNIT);
        bool ok = true;
        for (unsigned i = 0; i < BRKVOL_UNIT; ++i) ok &= unit[i] == uint8_t((i * 7 + 3) & 0xff);
        CHECK(ok);
    }
    delete h;
    std::printf("prototype vector image: all slots reproduce\n");
}

// ---- behaviour ----
struct Vol {
    Bytes a = Bytes(BRKVOL_COPY_BYTES), b = Bytes(BRKVOL_COPY_BYTES);
    uint8_t vmk[32];
    uint64_t rng = 1;
    // Commit like the prototype: seqno+1, newer copy alternates.
    void Commit(brkvol_header* h) {
        h->seqno += 1;
        brkvol_seal_copy(h, vmk);
        Bytes& first = (h->seqno % 2) ? b : a;
        std::memcpy(first.data(), h->raw, BRKVOL_COPY_BYTES);
        Bytes& second = (h->seqno % 2) ? a : b;
        std::memcpy(second.data(), h->raw, BRKVOL_COPY_BYTES);
    }
};

void TestBehaviour() {
    Vol vol;
    auto* h = new brkvol_header;
    uint8_t uuid[16];
    TestRng(&vol.rng, uuid, 16);
    TestRng(&vol.rng, vol.vmk, 32);
    CHECK(brkvol_init_header(h, uuid, 2 * BRKVOL_COPY_BYTES, 64 * BRKVOL_UNIT) == BRKVOL_OK);
    CHECK(brkvol_init_header(h, uuid, 4096, 4096) == BRKVOL_E_ARG); // inside the header area
    CHECK(brkvol_init_header(h, uuid, 2 * BRKVOL_COPY_BYTES, 64 * BRKVOL_UNIT) == BRKVOL_OK);
    brkvol_factors mem = Mem();
    const std::string pw = "hunter2 is long now";
    uint8_t rec[32], tpm_secret[32], binding[16], policy[48] = {1, 2, 3};
    TestRng(&vol.rng, rec, 32);
    TestRng(&vol.rng, tpm_secret, 32);
    TestRng(&vol.rng, binding, 16);
    const uint8_t blob[] = {0xb1, 0x0b};

    brkvol_slot_spec sp{};
    sp.factors = BRKVOL_F_PASSPHRASE;
    sp.label = "passphrase";
    sp.passphrase = (const uint8_t*)pw.data();
    sp.passphrase_len = pw.size();
    sp.argon_m_kib = 8192; sp.argon_t = 2; sp.argon_p = 1;
    CHECK(brkvol_build_slot(h, 0, vol.vmk, &sp, TestRng, &vol.rng, &mem) == BRKVOL_OK);
    brkvol_slot_spec sr{};
    sr.factors = BRKVOL_F_RECOVERY;
    sr.label = "recovery";
    sr.recovery = rec;
    CHECK(brkvol_build_slot(h, 1, vol.vmk, &sr, TestRng, &vol.rng, &mem) == BRKVOL_OK);
    // TPM-only slot (dev machines, Ian 11 Dec): the KEK comes from the sealed secret alone.
    brkvol_slot_spec st{};
    st.factors = BRKVOL_F_TPM;
    st.label = "dev tpm-only";
    st.tpm_binding = binding;
    st.tpm_pcr_bank = 0x000b;
    st.tpm_pcr_mask = (1u << 4) | (1u << 7) | (1u << 12);
    st.tpm_policy = policy;
    st.tpm_policy_len = 32;
    st.tpm_blob = blob;
    st.tpm_blob_len = sizeof blob;
    st.tpm_secret = tpm_secret;
    CHECK(brkvol_build_slot(h, 2, vol.vmk, &st, TestRng, &vol.rng, &mem) == BRKVOL_OK);
    vol.Commit(h);

    // TPM-only unlock through a fake TPM that releases the secret.
    struct Fake { const uint8_t* secret; const uint8_t* blob; int calls; } fake{tpm_secret, blob, 0};
    auto unseal = [](void* ctx, const brkvol_tpm_slot* s, uint8_t out[32]) -> int {
        auto* fk = static_cast<Fake*>(ctx);
        ++fk->calls;
        if (s->blob_len != 2 || s->blob[0] != 0xb1 || s->pcr_bank != 0x000b ||
            s->pcr_mask != ((1u << 4) | (1u << 7) | (1u << 12)) || s->policy[0] != 1)
            return -1;
        std::memcpy(out, fk->secret, 32);
        return 0;
    };
    brkvol_factors ft = Mem();
    ft.tpm_binding = binding;
    ft.tpm_unseal = unseal;
    ft.tpm_ctx = &fake;
    auto* h2 = new brkvol_header;
    int which = -1, slot = -1;
    uint8_t vmk[32];
    CHECK(brkvol_select(vol.a.data(), vol.b.data(), h2, &which) == BRKVOL_OK);
    CHECK(brkvol_unlock(h2, &ft, vmk, &slot) == BRKVOL_OK && slot == 2 && fake.calls == 1);
    CHECK(std::memcmp(vmk, vol.vmk, 32) == 0);
    // Policy refusal (the TPM says no): the slot fails as TPM, no other effect.
    uint8_t other[32];
    std::memset(other, 7, 32);
    fake.secret = other;
    CHECK(brkvol_unlock(h2, &ft, vmk, &slot) == BRKVOL_E_AUTH);
    auto refuse = [](void*, const brkvol_tpm_slot*, uint8_t*) -> int { return -1; };
    ft.tpm_unseal = refuse;
    CHECK(brkvol_unlock(h2, &ft, vmk, &slot) == BRKVOL_E_TPM);
    fake.secret = tpm_secret;
    ft.tpm_unseal = unseal;
    // exact_factors: a TPM+PIN request (0x5) skips the TPM-only slot and never
    // tries the PIN against the passphrase-only slot 0 (no Argon2id, no unseal).
    brkvol_factors fx = ft;
    fx.passphrase = (const uint8_t*)pw.data();
    fx.passphrase_len = pw.size();
    fx.exact_factors = BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE;
    fx.argon_alloc = nullptr; // an Argon2id attempt would return E_RESOURCE
    fake.calls = 0;
    CHECK(brkvol_unlock(h2, &fx, vmk, &slot) == BRKVOL_E_NOMATCH && fake.calls == 0);
    fx.exact_factors = BRKVOL_F_TPM;
    CHECK(brkvol_unlock(h2, &fx, vmk, &slot) == BRKVOL_OK && slot == 2 && fake.calls == 1);

    // Argon2id cost above the caller's cap is skipped, not attempted.
    brkvol_factors fp = Mem();
    fp.passphrase = (const uint8_t*)pw.data();
    fp.passphrase_len = pw.size();
    fp.argon_max_kib = 4096;
    CHECK(brkvol_unlock(h2, &fp, vmk, &slot) == BRKVOL_E_RESOURCE);
    fp.argon_max_kib = 0;
    CHECK(brkvol_unlock(h2, &fp, vmk, &slot) == BRKVOL_OK && slot == 0);

    // KDF downgrade: lowering the stored Argon2id cost breaks the wrap (AAD).
    {
        Bytes copy(h2->raw, h2->raw + BRKVOL_COPY_BYTES);
        uint8_t* s0 = copy.data() + BRKVOL_SLOT_REGION + BRKVOL_S_ARGON;
        s0[1] = 0x10; // 8192 -> 4096 KiB
        // fix the checksum so only the AAD catches it
        auto* t = new brkvol_header;
        std::memcpy(t->raw, copy.data(), BRKVOL_COPY_BYTES);
        uint8_t sum[64];
        std::memset(t->raw + BRKVOL_H_CHECKSUM, 0, 128);
        brook_sha512(sum, t->raw, BRKVOL_COPY_BYTES);
        std::memcpy(copy.data() + BRKVOL_H_CHECKSUM, sum, 64);
        CHECK(brkvol_parse(copy.data(), t) == BRKVOL_OK);
        CHECK(brkvol_unlock(t, &fp, vmk, &slot) == BRKVOL_E_AUTH);
        delete t;
    }
    // Mutable header field edit with a repaired checksum: caught by the MAC.
    {
        auto* t = new brkvol_header;
        Bytes copy(h2->raw, h2->raw + BRKVOL_COPY_BYTES);
        copy[BRKVOL_H_REENCRYPT_PTR] ^= 1;
        Bytes z = copy;
        std::memset(z.data() + BRKVOL_H_CHECKSUM, 0, 128);
        brook_sha512(copy.data() + BRKVOL_H_CHECKSUM, z.data(), z.size());
        CHECK(brkvol_parse(copy.data(), t) == BRKVOL_OK);
        brkvol_factors none = Mem();
        CHECK(brkvol_unlock(t, &none, vmk, &slot) == BRKVOL_E_NOMATCH);
        brkvol_factors frc = Mem();
        frc.recovery = rec;
        CHECK(brkvol_unlock(t, &frc, vmk, &slot) == BRKVOL_E_TAMPER);
        // Plain corruption fails the checksum.
        copy[100] ^= 1;
        CHECK(brkvol_parse(copy.data(), t) == BRKVOL_E_FORMAT);
        delete t;
    }

    // Add machine-B TPM+PIN slot, then remove the passphrase slot; newest wins.
    brkvol_header* cur = h2;
    const std::string pin = "1234";
    brkvol_slot_spec stp = st;
    stp.factors = BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE;
    stp.label = "B tpm+pin";
    stp.passphrase = (const uint8_t*)pin.data();
    stp.passphrase_len = pin.size();
    stp.argon_m_kib = 8192; stp.argon_t = 2; stp.argon_p = 1;
    const int free_slot = brkvol_free_slot(cur);
    CHECK(free_slot == 3);
    CHECK(brkvol_build_slot(cur, 3, vol.vmk, &stp, TestRng, &vol.rng, &mem) == BRKVOL_OK);
    const Bytes stale_a = vol.a, stale_b = vol.b;
    CHECK(brkvol_remove_slot(cur, 0) == BRKVOL_OK);
    vol.Commit(cur);
    auto* h3 = new brkvol_header;
    CHECK(brkvol_select(vol.a.data(), vol.b.data(), h3, &which) == BRKVOL_OK && h3->seqno == 2);
    CHECK(brkvol_unlock(h3, &fp, vmk, &slot) == BRKVOL_E_NOMATCH); // passphrase slot gone
    // A torn newest copy falls back to the older valid copy.
    Bytes torn = (which == 0) ? vol.a : vol.b;
    torn[200] ^= 0x55;
    CHECK(brkvol_select(which == 0 ? torn.data() : vol.a.data(), which == 0 ? vol.b.data() : torn.data(), h3,
                        &which) == BRKVOL_OK);
    // Both copies now hold seq 2 (commit writes both), so the fallback is seq 2.
    CHECK(h3->seqno == 2);
    // Rollback weakness (A4): the stale header still opens with the old passphrase,
    // which is why removal is not revocation until rekey.
    CHECK(brkvol_select(stale_a.data(), stale_b.data(), h3, &which) == BRKVOL_OK);
    CHECK(brkvol_unlock(h3, &fp, vmk, &slot) == BRKVOL_OK);

    // Last slot cannot be removed.
    CHECK(brkvol_select(vol.a.data(), vol.b.data(), h3, &which) == BRKVOL_OK);
    CHECK(brkvol_remove_slot(h3, 1) == BRKVOL_OK);
    CHECK(brkvol_remove_slot(h3, 2) == BRKVOL_OK);
    CHECK(brkvol_remove_slot(h3, 3) == BRKVOL_E_LAST);

    // Rekey: new VMK, previous VMK recoverable during re-encryption, old slots dropped.
    {
        auto* r = new brkvol_header;
        CHECK(brkvol_select(vol.a.data(), vol.b.data(), r, &which) == BRKVOL_OK);
        uint8_t new_vmk[32], prev[32];
        TestRng(&vol.rng, new_vmk, 32);
        CHECK(brkvol_rekey_begin(r, vol.vmk, new_vmk, TestRng, &vol.rng) == BRKVOL_OK);
        CHECK(r->epoch == 2 && (r->flags & BRKVOL_FLAG_REENCRYPT));
        CHECK(brkvol_build_slot(r, 1, new_vmk, &sr, TestRng, &vol.rng, &mem) == BRKVOL_OK);
        std::memcpy(vol.vmk, new_vmk, 32);
        vol.Commit(r);
        auto* r2 = new brkvol_header;
        CHECK(brkvol_select(vol.a.data(), vol.b.data(), r2, &which) == BRKVOL_OK);
        brkvol_factors frc = Mem();
        frc.recovery = rec;
        CHECK(brkvol_unlock(r2, &frc, vmk, &slot) == BRKVOL_OK && std::memcmp(vmk, new_vmk, 32) == 0);
        CHECK(brkvol_prev_vmk(r2, vmk, prev) == BRKVOL_OK);
        CHECK(brkvol_unlock(r2, &ft, vmk, &slot) == BRKVOL_E_NOMATCH); // TPM slot dropped
        uint8_t k1[64], k2[64];
        CHECK(brkvol_xts_key(prev, r2, 1, k1) == BRKVOL_OK && brkvol_xts_key(vmk, r2, 2, k2) == BRKVOL_OK);
        CHECK(std::memcmp(k1, k2, 64) != 0);
        brkvol_rekey_finish(r2);
        vol.Commit(r2);
        CHECK(brkvol_select(vol.a.data(), vol.b.data(), r, &which) == BRKVOL_OK);
        CHECK(!(r->flags & BRKVOL_FLAG_REENCRYPT) && brkvol_unlock(r, &frc, vmk, &slot) == BRKVOL_OK);
        CHECK(brkvol_prev_vmk(r, vmk, prev) == BRKVOL_E_ARG);
        delete r;
        delete r2;
    }

    // Unknown flags parse (read-only) but are not writable.
    {
        auto* t = new brkvol_header;
        CHECK(brkvol_select(vol.a.data(), vol.b.data(), t, &which) == BRKVOL_OK);
        t->flags |= 0x80;
        brkvol_seal_copy(t, vol.vmk);
        auto* u = new brkvol_header;
        CHECK(brkvol_parse(t->raw, u) == BRKVOL_OK && !brkvol_writable(u));
        uint8_t x[32];
        CHECK(brkvol_rekey_begin(u, vol.vmk, x, TestRng, &vol.rng) == BRKVOL_E_READONLY);
        delete t;
        delete u;
    }
    // Unknown suite or major version is refused.
    {
        auto* t = new brkvol_header;
        Bytes copy = vol.a;
        copy[BRKVOL_H_SUITE] = 2;
        Bytes z = copy;
        std::memset(z.data() + BRKVOL_H_CHECKSUM, 0, 128);
        brook_sha512(copy.data() + BRKVOL_H_CHECKSUM, z.data(), z.size());
        CHECK(brkvol_parse(copy.data(), t) == BRKVOL_E_UNSUPPORTED);
        delete t;
    }
    delete h;
    delete h2;
    delete h3;
    std::printf("behaviour: ok\n");
}

void TestRecoveryCodec() {
    const std::string text = "055X-VY8G-5DA7-7KFE-YVRE-2PS1-JG2D-Q526-BT7K-488N-BH22-B018-8YMQ-SYTG";
    uint8_t a[32], b[32];
    CHECK(brkvol_recovery_decode(text.data(), text.size(), a) == BRKVOL_OK);
    std::string loose = "o55x vy8g 5da7 7kfe yvre 2ps1 jg2d q526 bt7k 488n bh22 bo18 8ymq sytg";
    CHECK(brkvol_recovery_decode(loose.data(), loose.size(), b) == BRKVOL_OK && std::memcmp(a, b, 32) == 0);
    int caught = 0, tried = 0;
    static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '-') continue;
        for (int j = 0; j < 32; j += 7) {
            std::string t = text;
            if (t[i] == alphabet[j]) continue;
            t[i] = alphabet[j];
            ++tried;
            caught += brkvol_recovery_decode(t.data(), t.size(), b) != BRKVOL_OK;
        }
    }
    CHECK(caught == tried);
    CHECK(brkvol_recovery_decode(text.data(), text.size() - 1, b) != BRKVOL_OK);
    std::printf("recovery codec: %d/%d single-character typos caught\n", caught, tried);
}

// v2 presentation (brkvol_recovery_v2.h): the same material with chained
// leading checks and a trailing check.
void TestRecoveryV2() {
    const std::string v1 = "055X-VY8G-5DA7-7KFE-YVRE-2PS1-JG2D-Q526-BT7K-488N-BH22-B018-8YMQ-SYTG";
    uint8_t a[32], b[32];
    CHECK(brkvol_recovery_decode(v1.data(), v1.size(), a) == BRKVOL_OK);
    char v2[BRKVOL_RECOVERY_TEXT], again[BRKVOL_RECOVERY_TEXT];
    CHECK(brkvol_recovery_present_v2(v1.data(), v1.size(), v2) == BRKVOL_OK);
    CHECK(std::strlen(v2) == BRKVOL_RECOVERY_TEXT - 1 && v2[0] == BRKVOL_RV2_LEAD0);
    char fresh[BRKVOL_RECOVERY_TEXT];
    brkvol_recovery_encode(a, fresh);                                   // v3
    CHECK(brkvol_recovery_present_v2(fresh, std::strlen(fresh), again) == BRKVOL_OK);
    CHECK(std::string(v2) == again);                                    // deterministic, same from v3
    CHECK(brkvol_recovery_present_v2(v2, std::strlen(v2), again) == BRKVOL_OK && std::string(v2) == again);
    CHECK(brkvol_recovery_decode(v2, std::strlen(v2), b) == BRKVOL_OK && std::memcmp(a, b, 32) == 0);
    // Stripping the checks gives back the v1 material exactly.
    std::string stripped;
    unsigned at = 0;
    for (const char* p = v2; *p; ++p) {
        if (*p == '-') continue;
        if (!brkvol_rv2_is_check(at++)) stripped += *p;
    }
    std::string plain = v1;
    plain.erase(std::remove(plain.begin(), plain.end(), '-'), plain.end());
    CHECK(stripped == plain);
    // Layout: 14 groups of 5 plus the trailing check, hyphenated.
    for (unsigned g = 1; g <= BRKVOL_RV_GROUPS; ++g) CHECK(v2[6 * g - 1] == '-');
    // Loose typing: any case, spaces, line breaks, O/I/L.
    std::string loose;
    for (const char* p = v2; *p; ++p) {
        char c = *p;
        if (c == '-') { loose += (p - v2) % 30 == 29 ? '\n' : ' '; continue; }
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (c == '0') c = 'o';
        if (c == '1') c = 'l';
        loose += c;
    }
    CHECK(brkvol_recovery_decode(loose.data(), loose.size(), b) == BRKVOL_OK && std::memcmp(a, b, 32) == 0);

    // Every single substitution and adjacent transposition of the v2
    // characters is refused (CHECKSUM), over many keys.
    static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    const auto next = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    unsigned substitutions = 0, transpositions = 0, drops = 0, swaps = 0;
    for (int key = 0; key < 64; ++key) {
        uint8_t secret[32];
        for (auto& x : secret) x = uint8_t(next());
        char text[BRKVOL_RECOVERY_TEXT], v1text[BRKVOL_RECOVERY_V1_TEXT], fromv1[BRKVOL_RECOVERY_TEXT];
        char v3text[BRKVOL_RECOVERY_TEXT];
        brkvol_recovery_encode(secret, v3text);
        CHECK(brkvol_recovery_present_v2(v3text, std::strlen(v3text), text) == BRKVOL_OK);
        brkvol_recovery_encode_v1(secret, v1text);
        CHECK(v1text[0] == '0');
        CHECK(brkvol_recovery_present_v2(v1text, std::strlen(v1text), fromv1) == BRKVOL_OK &&
              std::string(fromv1) == text);
        std::string c;
        for (const char* p = text; *p; ++p) if (*p != '-') c += *p;
        CHECK(c.size() == BRKVOL_RV2_CHARS);
        for (unsigned i = 0; i < c.size(); ++i)
            for (int j = 0; j < 32; ++j) {
                if (alphabet[j] == c[i]) continue;
                std::string t = c;
                t[i] = alphabet[j];
                CHECK(brkvol_recovery_decode(t.data(), t.size(), b) != BRKVOL_OK);
                ++substitutions;
            }
        for (unsigned i = 0; i + 1 < c.size(); ++i) {
            if (c[i] == c[i + 1]) continue;
            std::string t = c;
            std::swap(t[i], t[i + 1]);
            // Swapping the format lead away is a format error; the rest are checksum errors.
            CHECK(brkvol_recovery_decode(t.data(), t.size(), b) == (i ? BRKVOL_E_CHECKSUM : BRKVOL_E_FORMAT));
            ++transpositions;
        }
        // A dropped group (with its lead) is short: FORMAT. Swapped groups
        // (with their leads) fail a check.
        for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g) {
            std::string t = c;
            t.erase(5 * g, 5);
            CHECK(brkvol_recovery_decode(t.data(), t.size(), b) == BRKVOL_E_FORMAT);
            ++drops;
            for (unsigned h = g + 1; h < BRKVOL_RV_GROUPS; ++h) {
                std::string u = c;
                if (u.compare(5 * g, 5, u, 5 * h, 5) == 0) continue;
                for (unsigned k = 0; k < 5; ++k) std::swap(u[5 * g + k], u[5 * h + k]);
                CHECK(brkvol_recovery_decode(u.data(), u.size(), b) != BRKVOL_OK);
                ++swaps;
            }
        }
        // Display lines: 5 + 5 + 4 groups; the trailing check on line 3.
        char line[BRKVOL_RECOVERY_LINE];
        std::string joined;
        for (unsigned l = 0; l < 3; ++l) {
            const int n = brkvol_recovery_line(text, std::strlen(text), l, line);
            CHECK(n == int(std::strlen(line)) && n < int(BRKVOL_RECOVERY_LINE));
            CHECK(n == (l < 2 ? 29 : 25));
            joined += (l ? "-" : "") + std::string(line);
        }
        CHECK(joined == text);
        joined.clear();
        for (unsigned l = 0; l < 3; ++l) {
            const int n = brkvol_recovery_line(v1text, std::strlen(v1text), l, line);
            CHECK(n == (l < 2 ? 24 : 19));
            joined += (l ? "-" : "") + std::string(line);
        }
        CHECK(joined == v1text);
    }
    CHECK(brkvol_recovery_line(v2, 10, 0, again) == BRKVOL_E_FORMAT);
    // Wrong lead for group 0 (a v2-length text that is not v2) and v1 with a
    // leading '4' are both format errors.
    std::string bad = v2;
    bad[0] = '0';
    CHECK(brkvol_recovery_decode(bad.data(), bad.size(), b) == BRKVOL_E_FORMAT);
    CHECK(brkvol_recovery_present_v2(bad.data(), bad.size(), again) == BRKVOL_E_FORMAT && !again[0]);
    std::printf("recovery v2: %u substitutions, %u transpositions, %u drops, %u swaps refused\n",
                substitutions, transpositions, drops, swaps);
}

// v3 presentation (brkvol_recovery_v2.h): '3', then 14 groups of 5 that each
// check themselves (position + own data); the material's leading '0' is
// implied by the format character.
void TestRecoveryV3() {
    const std::string v1 = "055X-VY8G-5DA7-7KFE-YVRE-2PS1-JG2D-Q526-BT7K-488N-BH22-B018-8YMQ-SYTG";
    uint8_t a[32], b[32];
    CHECK(brkvol_recovery_decode(v1.data(), v1.size(), a) == BRKVOL_OK);
    char v3[BRKVOL_RECOVERY_TEXT], v2[BRKVOL_RECOVERY_TEXT], again[BRKVOL_RECOVERY_TEXT];
    CHECK(brkvol_recovery_present_v3(v1.data(), v1.size(), v3) == BRKVOL_OK);
    CHECK(std::strlen(v3) == BRKVOL_RV3_CHARS + 13 && v3[0] == BRKVOL_RV3_LEAD0);
    brkvol_recovery_encode(a, again);
    CHECK(std::string(v3) == again);                                    // a fresh encode is v3
    CHECK(brkvol_recovery_present_v3(v3, std::strlen(v3), again) == BRKVOL_OK && std::string(v3) == again);
    CHECK(brkvol_recovery_present_v2(v3, std::strlen(v3), v2) == BRKVOL_OK);
    CHECK(brkvol_recovery_present_v3(v2, std::strlen(v2), again) == BRKVOL_OK && std::string(v3) == again);
    CHECK(brkvol_recovery_decode(v3, std::strlen(v3), b) == BRKVOL_OK && std::memcmp(a, b, 32) == 0);
    // Stripping the format character and the checks gives back the v1
    // material without its leading '0'.
    std::string stripped;
    unsigned at = 0;
    for (const char* p = v3; *p; ++p) {
        if (*p == '-') continue;
        const unsigned i = at++;
        if (i && !brkvol_rv3_is_check(i)) stripped += *p;
    }
    std::string plain = v1;
    plain.erase(std::remove(plain.begin(), plain.end(), '-'), plain.end());
    CHECK("0" + stripped == plain);
    for (unsigned g = 1; g < BRKVOL_RV_GROUPS; ++g) CHECK(v3[6 * g - 1] == '-');
    // Each group's check is its own: every group's Damm run is 0.
    std::string compact;
    for (const char* p = v3; *p; ++p) if (*p != '-') compact += *p;
    for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g) CHECK(brkvol_rv3_run(g, compact.data() + 5 * g) == 0);
    std::string loose;
    for (const char* p = v3; *p; ++p) {
        char c = *p;
        if (c == '-') { loose += (p - v3) % 30 == 29 ? '\n' : ' '; continue; }
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (c == '0') c = 'o';
        if (c == '1') c = 'l';
        loose += c;
    }
    CHECK(brkvol_recovery_decode(loose.data(), loose.size(), b) == BRKVOL_OK && std::memcmp(a, b, 32) == 0);

    static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint64_t seed = 0x7f4a7c159e3779b9ull;
    const auto next = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    unsigned substitutions = 0, transpositions = 0, drops = 0, swaps = 0;
    for (int key = 0; key < 64; ++key) {
        uint8_t secret[32];
        for (auto& x : secret) x = uint8_t(next());
        char text[BRKVOL_RECOVERY_TEXT], v1text[BRKVOL_RECOVERY_V1_TEXT], conv[BRKVOL_RECOVERY_TEXT];
        brkvol_recovery_encode(secret, text);
        brkvol_recovery_encode_v1(secret, v1text);
        // Round trips: v1 -> v3, v2 -> v3.
        CHECK(brkvol_recovery_present_v3(v1text, std::strlen(v1text), conv) == BRKVOL_OK && std::string(conv) == text);
        char v2text[BRKVOL_RECOVERY_TEXT];
        CHECK(brkvol_recovery_present_v2(v1text, std::strlen(v1text), v2text) == BRKVOL_OK);
        CHECK(brkvol_recovery_present_v3(v2text, std::strlen(v2text), conv) == BRKVOL_OK && std::string(conv) == text);
        std::string c;
        for (const char* p = text; *p; ++p) if (*p != '-') c += *p;
        CHECK(c.size() == BRKVOL_RV3_CHARS && c[0] == '3');
        for (unsigned i = 0; i < c.size(); ++i)
            for (int j = 0; j < 32; ++j) {
                if (alphabet[j] == c[i]) continue;
                std::string t = c;
                t[i] = alphabet[j];
                // The format character changed: not v3 (wrong length for v1/v2).
                CHECK(brkvol_recovery_decode(t.data(), t.size(), b) == (i ? BRKVOL_E_CHECKSUM : BRKVOL_E_FORMAT));
                ++substitutions;
            }
        for (unsigned i = 0; i + 1 < c.size(); ++i) {
            if (c[i] == c[i + 1]) continue;
            std::string t = c;
            std::swap(t[i], t[i + 1]);
            CHECK(brkvol_recovery_decode(t.data(), t.size(), b) == (i ? BRKVOL_E_CHECKSUM : BRKVOL_E_FORMAT));
            ++transpositions;
        }
        for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g) {
            std::string t = c;
            t.erase(5 * g, 5);
            CHECK(brkvol_recovery_decode(t.data(), t.size(), b) == BRKVOL_E_FORMAT);
            ++drops;
            for (unsigned h = g + 1; h < BRKVOL_RV_GROUPS; ++h) {
                std::string u = c;
                for (unsigned k = 0; k < 5; ++k) std::swap(u[5 * g + k], u[5 * h + k]);
                // Group 0 moved: no format character (or, 1 in 32, a '3'
                // check in front that then fails).
                const int r = brkvol_recovery_decode(u.data(), u.size(), b);
                CHECK(g ? r == BRKVOL_E_CHECKSUM : r != BRKVOL_OK);
                ++swaps;
            }
        }
        // Display lines: 5 + 5 + 4 groups.
        char line[BRKVOL_RECOVERY_LINE];
        std::string joined;
        for (unsigned l = 0; l < 3; ++l) {
            const int n = brkvol_recovery_line(text, std::strlen(text), l, line);
            CHECK(n == int(std::strlen(line)) && n == (l < 2 ? 29 : 23));
            joined += (l ? "-" : "") + std::string(line);
        }
        CHECK(joined == text);
    }
    // A v3-length text with another lead is a format error.
    std::string bad = v3;
    bad[0] = '4';
    CHECK(brkvol_recovery_decode(bad.data(), bad.size(), b) == BRKVOL_E_FORMAT);
    CHECK(brkvol_recovery_present_v3(bad.data(), bad.size(), again) == BRKVOL_E_FORMAT && !again[0]);
    std::printf("recovery v3: %u substitutions, %u transpositions, %u drops, %u swaps refused\n",
                substitutions, transpositions, drops, swaps);
}

} // namespace

int main() {
    TestKats();
    TestPrototypeVectors();
    TestBehaviour();
    TestRecoveryCodec();
    TestRecoveryV2();
    TestRecoveryV3();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("test_brkvol: PASS\n");
    return 0;
}
