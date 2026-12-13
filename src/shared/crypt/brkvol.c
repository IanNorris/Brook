/* BRKVOL1 v1.0 reference implementation. See brkvol.h and docs/brkvol1-format.md. */
#include "brkvol.h"
#include "brkvol_recovery_v2.h"

#include "crypt_prims.h"
#include "../../third_party/monocypher/monocypher.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

/* ---- small helpers (no libc) ---- */
static void bcopy_(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void bzero_(void *dst, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = 0;
}

static int bsame(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    while (n--)
        if (*x++ != *y++) return 0;
    return 1;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static const char kMagic[8] = {'B', 'R', 'K', 'V', 'O', 'L', '1', 0};
static const char kLblKek[] = "BRKVOL1 kek";
static const char kLblXts[] = "BRKVOL1 xts AES-256-XTS-4096";
static const char kLblMac[] = "BRKVOL1 header-mac";
static const char kLblPrev[] = "BRKVOL1 prev-vmk";
static const char kLblPass[] = "BRKVOL1 passphrase";
static const char kLblRcheck[] = "BRKVOL1 recovery-check";
#define LBL(x) (const uint8_t *)(x), (sizeof(x) - 1)

const char *brkvol_error_name(int err)
{
    switch (err) {
    case BRKVOL_OK: return "ok";
    case BRKVOL_E_FORMAT: return "format";
    case BRKVOL_E_UNSUPPORTED: return "unsupported";
    case BRKVOL_E_NOMATCH: return "no-matching-slot";
    case BRKVOL_E_AUTH: return "auth-failed";
    case BRKVOL_E_TAMPER: return "header-tampered";
    case BRKVOL_E_ARG: return "argument";
    case BRKVOL_E_FULL: return "no-free-slot";
    case BRKVOL_E_LAST: return "last-slot";
    case BRKVOL_E_RESOURCE: return "resource";
    case BRKVOL_E_TPM: return "tpm";
    case BRKVOL_E_READONLY: return "read-only";
    case BRKVOL_E_CHECKSUM: return "checksum";
    }
    return "unknown";
}

/* ---- header ---- */
static void checksum_of(const uint8_t *copy, uint8_t out[64])
{
    /* SHA-512 over the copy with [448, 576) (checksum + MAC) zeroed. */
    static const uint8_t zeros[128] = {0};
    brook_sha512_ctx c;
    brook_sha512_init(&c);
    brook_sha512_update(&c, copy, BRKVOL_H_CHECKSUM);
    brook_sha512_update(&c, zeros, 128);
    brook_sha512_update(&c, copy + BRKVOL_H_MAC + 64, BRKVOL_COPY_BYTES - (BRKVOL_H_MAC + 64));
    brook_sha512_final(&c, out);
}

void brkvol_header_mac_key(const uint8_t vmk[32], const brkvol_header *h, uint8_t out[64])
{
    brook_hkdf_sha512(out, 64, vmk, 32, h->uuid, 16, LBL(kLblMac));
}

static void mac_of(const uint8_t *copy, const uint8_t key[64], uint8_t out[64])
{
    /* HMAC-SHA-512 over the copy with [512, 576) (MAC) zeroed. Streamed with
     * Monocypher's HMAC context (equivalent to the one-shot form). */
    static const uint8_t zeros[64] = {0};
    crypto_sha512_hmac_ctx c;
    crypto_sha512_hmac_init(&c, key, 64);
    crypto_sha512_hmac_update(&c, copy, BRKVOL_H_MAC);
    crypto_sha512_hmac_update(&c, zeros, 64);
    crypto_sha512_hmac_update(&c, copy + BRKVOL_H_MAC + 64, BRKVOL_COPY_BYTES - (BRKVOL_H_MAC + 64));
    crypto_sha512_hmac_final(&c, out);
}

static int geometry_ok(uint64_t doff, uint64_t dbytes)
{
    return (doff % BRKVOL_UNIT) == 0 && (dbytes % BRKVOL_UNIT) == 0 && doff >= 2ull * BRKVOL_COPY_BYTES &&
           doff + dbytes >= doff;
}

static int copy_checksum_ok(const uint8_t *copy)
{
    if (!copy || !bsame(copy, kMagic, 8)) return 0;
    uint8_t sum[64];
    checksum_of(copy, sum);
    return brook_crypt_equal(sum, copy + BRKVOL_H_CHECKSUM, sizeof sum);
}

static int parse_checked(const uint8_t *copy, brkvol_header *h)
{
    if (le16(copy + BRKVOL_H_VERSION_MAJOR) != BRKVOL_VERSION_MAJOR ||
        le32(copy + BRKVOL_H_COPY_BYTES) != BRKVOL_COPY_BYTES || le16(copy + BRKVOL_H_SUITE) != BRKVOL_SUITE_1 ||
        copy[BRKVOL_H_UNIT_SHIFT] != BRKVOL_UNIT_SHIFT || copy[BRKVOL_H_INTEGRITY] != BRKVOL_INTEGRITY_NONE ||
        le16(copy + BRKVOL_H_SLOT_COUNT) != BRKVOL_SLOT_COUNT || le16(copy + BRKVOL_H_SLOT_SIZE) != BRKVOL_SLOT_BYTES)
        return BRKVOL_E_UNSUPPORTED; /* refuse rather than guess */
    const uint64_t doff = le64(copy + BRKVOL_H_DATA_OFFSET), dbytes = le64(copy + BRKVOL_H_DATA_BYTES);
    if (!geometry_ok(doff, dbytes)) return BRKVOL_E_FORMAT;
    bcopy_(h->raw, copy, BRKVOL_COPY_BYTES);
    h->version_minor = le16(copy + BRKVOL_H_VERSION_MINOR);
    h->seqno = le64(copy + BRKVOL_H_SEQNO);
    bcopy_(h->uuid, copy + BRKVOL_H_UUID, 16);
    h->flags = le32(copy + BRKVOL_H_FLAGS);
    h->data_offset = doff;
    h->data_bytes = dbytes;
    h->epoch = le32(copy + BRKVOL_H_EPOCH);
    h->reencrypt_ptr = le64(copy + BRKVOL_H_REENCRYPT_PTR);
    return BRKVOL_OK;
}

int brkvol_parse(const uint8_t *copy, brkvol_header *h)
{
    if (!copy || !h) return BRKVOL_E_ARG;
    return copy_checksum_ok(copy) ? parse_checked(copy, h) : BRKVOL_E_FORMAT;
}

int brkvol_select(const uint8_t *copy_a, const uint8_t *copy_b, brkvol_header *h, int *which)
{
    if (!h) return BRKVOL_E_ARG;
    const int a_valid = copy_checksum_ok(copy_a);
    const int b_valid = copy_checksum_ok(copy_b);
    if (!a_valid && !b_valid) return BRKVOL_E_FORMAT;
    const int picked_b = b_valid && (!a_valid || le64(copy_b + BRKVOL_H_SEQNO) > le64(copy_a + BRKVOL_H_SEQNO));
    /* Only a checksum-invalid copy is treated as torn. Refuse unsupported or
     * unauthentic newer headers instead of retrying superseded credentials. */
    const int result = parse_checked(picked_b ? copy_b : copy_a, h);
    if (result == BRKVOL_OK && which) *which = picked_b;
    return result;
}

int brkvol_mac_ok(const brkvol_header *h, const uint8_t vmk[32])
{
    uint8_t key[64], mac[64];
    brkvol_header_mac_key(vmk, h, key);
    mac_of(h->raw, key, mac);
    const int ok = brook_crypt_equal(mac, h->raw + BRKVOL_H_MAC, 64);
    brook_crypt_wipe(key, sizeof key);
    return ok;
}

static void write_fields(brkvol_header *h)
{
    uint8_t *b = h->raw;
    bcopy_(b, kMagic, 8);
    put16(b + BRKVOL_H_VERSION_MAJOR, BRKVOL_VERSION_MAJOR);
    put16(b + BRKVOL_H_VERSION_MINOR, h->version_minor);
    put32(b + BRKVOL_H_COPY_BYTES, BRKVOL_COPY_BYTES);
    put64(b + BRKVOL_H_SEQNO, h->seqno);
    bcopy_(b + BRKVOL_H_UUID, h->uuid, 16);
    put16(b + BRKVOL_H_SUITE, BRKVOL_SUITE_1);
    b[BRKVOL_H_UNIT_SHIFT] = BRKVOL_UNIT_SHIFT;
    b[BRKVOL_H_INTEGRITY] = BRKVOL_INTEGRITY_NONE;
    put32(b + BRKVOL_H_FLAGS, h->flags);
    put64(b + BRKVOL_H_DATA_OFFSET, h->data_offset);
    put64(b + BRKVOL_H_DATA_BYTES, h->data_bytes);
    put16(b + BRKVOL_H_SLOT_COUNT, BRKVOL_SLOT_COUNT);
    put16(b + BRKVOL_H_SLOT_SIZE, BRKVOL_SLOT_BYTES);
    put32(b + BRKVOL_H_EPOCH, h->epoch);
    put64(b + BRKVOL_H_REENCRYPT_PTR, h->reencrypt_ptr);
}

void brkvol_seal_copy(brkvol_header *h, const uint8_t vmk[32])
{
    uint8_t key[64];
    write_fields(h);
    bzero_(h->raw + BRKVOL_H_CHECKSUM, 128);
    checksum_of(h->raw, h->raw + BRKVOL_H_CHECKSUM);
    brkvol_header_mac_key(vmk, h, key);
    mac_of(h->raw, key, h->raw + BRKVOL_H_MAC);
    brook_crypt_wipe(key, sizeof key);
}

int brkvol_writable(const brkvol_header *h) { return (h->flags & ~BRKVOL_KNOWN_FLAGS) == 0; }

int brkvol_init_header(brkvol_header *h, const uint8_t uuid[16], uint64_t data_offset, uint64_t data_bytes)
{
    if (!h || !uuid || !geometry_ok(data_offset, data_bytes)) return BRKVOL_E_ARG;
    bzero_(h, sizeof *h);
    h->version_minor = BRKVOL_VERSION_MINOR;
    bcopy_(h->uuid, uuid, 16);
    h->data_offset = data_offset;
    h->data_bytes = data_bytes;
    h->epoch = 1;
    write_fields(h);
    return BRKVOL_OK;
}

const uint8_t *brkvol_slot(const brkvol_header *h, unsigned index)
{
    return h->raw + BRKVOL_SLOT_REGION + (size_t)index * BRKVOL_SLOT_BYTES;
}

uint8_t *brkvol_slot_mut(brkvol_header *h, unsigned index)
{
    return h->raw + BRKVOL_SLOT_REGION + (size_t)index * BRKVOL_SLOT_BYTES;
}

int brkvol_slot_active(const brkvol_header *h, unsigned index)
{
    return index < BRKVOL_SLOT_COUNT && brkvol_slot(h, index)[BRKVOL_S_STATE] == 1;
}

uint16_t brkvol_slot_factors(const brkvol_header *h, unsigned index)
{
    return le16(brkvol_slot(h, index) + BRKVOL_S_FACTORS);
}

uint32_t brkvol_slot_epoch(const brkvol_header *h, unsigned index)
{
    return le32(brkvol_slot(h, index) + BRKVOL_S_EPOCH);
}

int brkvol_xts_key(const uint8_t vmk[32], const brkvol_header *h, uint32_t epoch, uint8_t out[64])
{
    uint8_t info[sizeof(kLblXts) - 1 + 4];
    bcopy_(info, kLblXts, sizeof(kLblXts) - 1);
    put32(info + sizeof(kLblXts) - 1, epoch);
    brook_hkdf_sha512(out, 64, vmk, 32, h->uuid, 16, info, sizeof info);
    if (brook_crypt_equal(out, out + 32, 32)) { /* FIPS IG: K1 != K2 (2^-256) */
        brook_crypt_wipe(out, 64);
        return BRKVOL_E_FORMAT;
    }
    return BRKVOL_OK;
}

/* Immutable geometry/identity AAD: magic, version, copy size, UUID, suite,
 * unit shift, integrity, data offset/length, slot geometry. 56 bytes. */
#define AAD_BYTES 56
static void header_aad(const brkvol_header *h, uint8_t out[AAD_BYTES])
{
    bcopy_(out, kMagic, 8);
    put16(out + 8, BRKVOL_VERSION_MAJOR);
    put16(out + 10, h->version_minor);
    put32(out + 12, BRKVOL_COPY_BYTES);
    bcopy_(out + 16, h->uuid, 16);
    put16(out + 32, BRKVOL_SUITE_1);
    out[34] = BRKVOL_UNIT_SHIFT;
    out[35] = BRKVOL_INTEGRITY_NONE;
    put64(out + 36, h->data_offset);
    put64(out + 44, h->data_bytes);
    put16(out + 52, BRKVOL_SLOT_COUNT);
    put16(out + 54, BRKVOL_SLOT_BYTES);
}

#define SLOT_AAD_BYTES (AAD_BYTES + 1 + BRKVOL_S_AAD_END)

/* ---- factor material ---- */
typedef struct {
    uint8_t buf[4 * (4 + 64)];
    size_t len;
} ikm_t;

static void ikm_add(ikm_t *k, uint16_t id, const uint8_t *secret, uint16_t n)
{
    put16(k->buf + k->len, id);
    put16(k->buf + k->len + 2, n);
    bcopy_(k->buf + k->len + 4, secret, n);
    k->len += 4u + n;
}

static int argon_pass(const brkvol_header *h, const uint8_t *slot, const uint8_t *pw, size_t pw_len,
                      const brkvol_factors *mem, uint32_t m, uint32_t t, uint32_t p, uint8_t out[32])
{
    if (m < 8 || t < 1 || p < 1 || m < 8 * p) return BRKVOL_E_FORMAT;
    if (!mem || !mem->argon_alloc || (mem->argon_max_kib && m > mem->argon_max_kib)) return BRKVOL_E_RESOURCE;
    if (pw_len > 0xffffffffu) return BRKVOL_E_ARG;
    const size_t bytes = (size_t)m * 1024u;
    void *work = mem->argon_alloc(mem->argon_ctx, bytes);
    if (!work) return BRKVOL_E_RESOURCE;
    uint8_t ad[sizeof(kLblPass) - 1 + 16];
    bcopy_(ad, kLblPass, sizeof(kLblPass) - 1);
    bcopy_(ad + sizeof(kLblPass) - 1, h->uuid, 16);
    crypto_argon2_config config = {CRYPTO_ARGON2_ID, m, t, p};
    crypto_argon2_inputs inputs = {pw, slot + BRKVOL_S_ARGON_SALT, (uint32_t)pw_len, 32};
    crypto_argon2_extras extras = {0, ad, 0, (uint32_t)sizeof ad};
    crypto_argon2(out, 32, work, config, inputs, extras);
    brook_crypt_wipe(work, bytes);
    if (mem->argon_free) mem->argon_free(mem->argon_ctx, work, bytes);
    return BRKVOL_OK;
}

static int slot_present(const uint8_t *slot, uint16_t need, const brkvol_factors *f)
{
    if ((need & BRKVOL_F_PASSPHRASE) && !f->passphrase) return 0;
    if ((need & BRKVOL_F_RECOVERY) && !f->recovery) return 0;
    if ((need & BRKVOL_F_TPM) &&
        (!f->tpm_binding || !f->tpm_unseal || !bsame(f->tpm_binding, slot + BRKVOL_S_TPM_BIND, 16)))
        return 0; /* foreign TPM: never call unseal */
    if ((need & BRKVOL_F_KEM) &&
        (!f->kem_fingerprint || !f->kem_decaps || !bsame(f->kem_fingerprint, slot + BRKVOL_S_KEM_FPR, 48)))
        return 0;
    return 1;
}

static int derive_kek(const brkvol_header *h, const uint8_t *slot, uint16_t need, const ikm_t *ikm,
                      uint8_t kek[32])
{
    uint8_t info[sizeof(kLblKek) - 1 + 16 + 2 + 16];
    size_t o = 0;
    bcopy_(info, kLblKek, sizeof(kLblKek) - 1);
    o += sizeof(kLblKek) - 1;
    bcopy_(info + o, h->uuid, 16);
    o += 16;
    put16(info + o, need);
    o += 2;
    bcopy_(info + o, slot + BRKVOL_S_UUID, 16);
    o += 16;
    brook_hkdf_sha512(kek, 32, ikm->buf, ikm->len, slot + BRKVOL_S_KDF_SALT, 32, info, o);
    return BRKVOL_OK;
}

static void slot_aad(const brkvol_header *h, unsigned index, const uint8_t *slot, uint8_t *out)
{
    header_aad(h, out);
    out[AAD_BYTES] = (uint8_t)index;
    bcopy_(out + AAD_BYTES + 1, slot, BRKVOL_S_AAD_END);
}

/* Gather the slot's factor secrets (ascending bit order) into ikm. */
static int gather(const brkvol_header *h, const uint8_t *slot, unsigned index, uint16_t need,
                  const brkvol_factors *f, ikm_t *ikm)
{
    uint8_t secret[64];
    int r = BRKVOL_OK;
    ikm->len = 0;
    if (f->on_attempt) f->on_attempt(f->attempt_ctx, index, need);
    if (need & BRKVOL_F_PASSPHRASE) {
        r = argon_pass(h, slot, f->passphrase, f->passphrase_len, f, le32(slot + BRKVOL_S_ARGON),
                       le32(slot + BRKVOL_S_ARGON + 4), le32(slot + BRKVOL_S_ARGON + 8), secret);
        if (r) goto out;
        ikm_add(ikm, BRKVOL_F_PASSPHRASE, secret, 32);
    }
    if (need & BRKVOL_F_RECOVERY) ikm_add(ikm, BRKVOL_F_RECOVERY, f->recovery, 32);
    if (need & BRKVOL_F_TPM) {
        const uint16_t n = le16(slot + BRKVOL_S_TPM_LEN);
        if (n > BRKVOL_TPM_BLOB_MAX) { r = BRKVOL_E_FORMAT; goto out; }
        brkvol_tpm_slot ts = {le16(slot + BRKVOL_S_TPM_BANK), le32(slot + BRKVOL_S_TPM_MASK),
                              slot + BRKVOL_S_TPM_POLICY, slot + BRKVOL_S_TPM_BLOB, n};
        if (f->tpm_unseal(f->tpm_ctx, &ts, secret) != 0) { r = BRKVOL_E_TPM; goto out; }
        ikm_add(ikm, BRKVOL_F_TPM, secret, 32);
    }
    if (need & BRKVOL_F_KEM) {
        if (f->kem_decaps(f->kem_ctx, slot + BRKVOL_S_KEM_ECDH, slot + BRKVOL_S_KEM_CT, secret) != 0) {
            r = BRKVOL_E_AUTH;
            goto out;
        }
        ikm_add(ikm, BRKVOL_F_KEM, secret, 64);
    }
out:
    brook_crypt_wipe(secret, sizeof secret);
    return r;
}

int brkvol_unwrap_slot(const brkvol_header *h, unsigned index, const brkvol_factors *f, uint8_t vmk[32])
{
    if (!h || !f || index >= BRKVOL_SLOT_COUNT) return BRKVOL_E_ARG;
    const uint8_t *slot = brkvol_slot(h, index);
    if (slot[BRKVOL_S_STATE] != 1 || le32(slot + BRKVOL_S_EPOCH) != h->epoch) return BRKVOL_E_NOMATCH;
    const uint16_t need = le16(slot + BRKVOL_S_FACTORS);
    if (need == 0 || (need & ~BRKVOL_F_ALL)) return BRKVOL_E_NOMATCH;
    if (f->exact_factors && need != f->exact_factors) return BRKVOL_E_NOMATCH;
    if (!slot_present(slot, need, f)) return BRKVOL_E_NOMATCH;
    ikm_t ikm;
    uint8_t kek[32];
    int r = gather(h, slot, index, need, f, &ikm);
    if (r == BRKVOL_OK) {
        uint8_t aad[SLOT_AAD_BYTES];
        derive_kek(h, slot, need, &ikm, kek);
        slot_aad(h, index, slot, aad);
        r = brook_gcm_open(kek, slot + BRKVOL_S_WRAP_NONCE, slot + BRKVOL_S_WRAP_CT, 32, aad, sizeof aad, vmk)
                ? BRKVOL_OK
                : BRKVOL_E_AUTH;
    }
    brook_crypt_wipe(&ikm, sizeof ikm);
    brook_crypt_wipe(kek, sizeof kek);
    return r;
}

int brkvol_unlock(const brkvol_header *h, const brkvol_factors *f, uint8_t vmk[32], int *slot_out)
{
    int result = BRKVOL_E_NOMATCH;
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        const int r = brkvol_unwrap_slot(h, i, f, vmk);
        if (r == BRKVOL_OK) {
            /* Only the selected (newest) copy is eligible: no fallback. */
            if (!brkvol_mac_ok(h, vmk)) {
                brook_crypt_wipe(vmk, 32);
                return BRKVOL_E_TAMPER;
            }
            if (slot_out) *slot_out = (int)i;
            return BRKVOL_OK;
        }
        if (r != BRKVOL_E_NOMATCH && result == BRKVOL_E_NOMATCH) result = r;
    }
    return result;
}

/* ---- enrolment ---- */
int brkvol_free_slot(const brkvol_header *h)
{
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i)
        if (!brkvol_slot_active(h, i)) return (int)i;
    return BRKVOL_E_FULL;
}

int brkvol_build_slot_checked(brkvol_header *h, unsigned index, const uint8_t vmk[32], const brkvol_slot_spec *spec,
                              brkvol_checked_rng rng, void *rng_ctx, const brkvol_factors *mem)
{
    if (!h || !vmk || !spec || !rng || index >= BRKVOL_SLOT_COUNT) return BRKVOL_E_ARG;
    const uint16_t need = spec->factors;
    if (need == 0 || (need & ~BRKVOL_F_ALL)) return BRKVOL_E_ARG;
    if ((need & BRKVOL_F_PASSPHRASE) && (!spec->passphrase || !spec->passphrase_len)) return BRKVOL_E_ARG;
    if ((need & BRKVOL_F_RECOVERY) && !spec->recovery) return BRKVOL_E_ARG;
    if ((need & BRKVOL_F_TPM) && (!spec->tpm_binding || !spec->tpm_policy || spec->tpm_policy_len > 48 ||
                                  !spec->tpm_blob || spec->tpm_blob_len > BRKVOL_TPM_BLOB_MAX || !spec->tpm_secret))
        return BRKVOL_E_ARG;
    if ((need & BRKVOL_F_KEM) && (!spec->kem_fingerprint || !spec->kem_ecdh || !spec->kem_ct || !spec->kem_ss))
        return BRKVOL_E_ARG;

    uint8_t s[BRKVOL_SLOT_BYTES];
    bzero_(s, sizeof s);
    s[BRKVOL_S_STATE] = 1;
    put16(s + BRKVOL_S_FACTORS, need);
    int r = BRKVOL_E_RESOURCE;
    if (!rng(rng_ctx, s + BRKVOL_S_UUID, 16)) goto out_slot;
    if (spec->label) {
        size_t n = 0;
        while (spec->label[n] && n < 32) ++n;
        bcopy_(s + BRKVOL_S_LABEL, spec->label, n);
    }
    put32(s + BRKVOL_S_EPOCH, h->epoch);
    if (!rng(rng_ctx, s + BRKVOL_S_KDF_SALT, 32)) goto out_slot;
    if (need & BRKVOL_F_PASSPHRASE) {
        put32(s + BRKVOL_S_ARGON, spec->argon_m_kib);
        put32(s + BRKVOL_S_ARGON + 4, spec->argon_t);
        put32(s + BRKVOL_S_ARGON + 8, spec->argon_p);
        if (!rng(rng_ctx, s + BRKVOL_S_ARGON_SALT, 32)) goto out_slot;
    }
    if (need & BRKVOL_F_TPM) {
        bcopy_(s + BRKVOL_S_TPM_BIND, spec->tpm_binding, 16);
        put16(s + BRKVOL_S_TPM_BANK, spec->tpm_pcr_bank);
        put32(s + BRKVOL_S_TPM_MASK, spec->tpm_pcr_mask);
        bcopy_(s + BRKVOL_S_TPM_POLICY, spec->tpm_policy, spec->tpm_policy_len);
        put16(s + BRKVOL_S_TPM_LEN, spec->tpm_blob_len);
        bcopy_(s + BRKVOL_S_TPM_BLOB, spec->tpm_blob, spec->tpm_blob_len);
    }
    if (need & BRKVOL_F_KEM) {
        bcopy_(s + BRKVOL_S_KEM_FPR, spec->kem_fingerprint, 48);
        bcopy_(s + BRKVOL_S_KEM_ECDH, spec->kem_ecdh, 97);
        bcopy_(s + BRKVOL_S_KEM_CT, spec->kem_ct, BRKVOL_KEM_CT_BYTES);
    }

    /* Factor material, same order and encoding as unlock. */
    ikm_t ikm;
    uint8_t secret[32], kek[32];
    r = BRKVOL_OK;
    ikm.len = 0;
    if (need & BRKVOL_F_PASSPHRASE) {
        r = argon_pass(h, s, spec->passphrase, spec->passphrase_len, mem, spec->argon_m_kib, spec->argon_t,
                       spec->argon_p, secret);
        if (r) goto out;
        ikm_add(&ikm, BRKVOL_F_PASSPHRASE, secret, 32);
    }
    if (need & BRKVOL_F_RECOVERY) ikm_add(&ikm, BRKVOL_F_RECOVERY, spec->recovery, 32);
    if (need & BRKVOL_F_TPM) ikm_add(&ikm, BRKVOL_F_TPM, spec->tpm_secret, 32);
    if (need & BRKVOL_F_KEM) ikm_add(&ikm, BRKVOL_F_KEM, spec->kem_ss, 64);
    derive_kek(h, s, need, &ikm, kek);
    if (!rng(rng_ctx, s + BRKVOL_S_WRAP_NONCE, 12)) { r = BRKVOL_E_RESOURCE; goto out; }
    {
        uint8_t aad[SLOT_AAD_BYTES];
        slot_aad(h, index, s, aad);
        brook_gcm_seal(kek, s + BRKVOL_S_WRAP_NONCE, vmk, 32, aad, sizeof aad, s + BRKVOL_S_WRAP_CT);
    }
    bcopy_(brkvol_slot_mut(h, index), s, BRKVOL_SLOT_BYTES);
out:
    brook_crypt_wipe(&ikm, sizeof ikm);
    brook_crypt_wipe(secret, sizeof secret);
    brook_crypt_wipe(kek, sizeof kek);
out_slot:
    brook_crypt_wipe(s, sizeof s);
    return r;
}

struct fixed_rng {
    brkvol_rng call;
    void *context;
};

static int fixed_rng_fill(void *context, uint8_t *out, size_t len)
{
    struct fixed_rng *rng = context;
    rng->call(rng->context, out, len);
    return 1;
}

int brkvol_build_slot(brkvol_header *h, unsigned index, const uint8_t vmk[32], const brkvol_slot_spec *spec,
                      brkvol_rng rng, void *rng_ctx, const brkvol_factors *mem)
{
    if (!rng) return BRKVOL_E_ARG;
    struct fixed_rng legacy = {rng, rng_ctx};
    return brkvol_build_slot_checked(h, index, vmk, spec, fixed_rng_fill, &legacy, mem);
}

int brkvol_remove_slot(brkvol_header *h, unsigned index)
{
    if (!brkvol_slot_active(h, index)) return BRKVOL_E_ARG;
    unsigned active = 0;
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) active += (unsigned)brkvol_slot_active(h, i);
    if (active <= 1) return BRKVOL_E_LAST;
    bzero_(brkvol_slot_mut(h, index), BRKVOL_SLOT_BYTES);
    return BRKVOL_OK;
}

/* ---- rekey ---- */
static void prev_key(const uint8_t vmk[32], const brkvol_header *h, uint32_t epoch, uint8_t out[32])
{
    uint8_t info[sizeof(kLblPrev) - 1 + 4];
    bcopy_(info, kLblPrev, sizeof(kLblPrev) - 1);
    put32(info + sizeof(kLblPrev) - 1, epoch);
    brook_hkdf_sha512(out, 32, vmk, 32, h->uuid, 16, info, sizeof info);
}

int brkvol_rekey_begin(brkvol_header *h, const uint8_t old_vmk[32], const uint8_t new_vmk[32], brkvol_rng rng,
                       void *rng_ctx)
{
    if (!h || !rng) return BRKVOL_E_ARG;
    if (h->flags & BRKVOL_FLAG_REENCRYPT) return BRKVOL_E_ARG;
    if (!brkvol_writable(h)) return BRKVOL_E_READONLY;
    uint8_t k[32], aad[AAD_BYTES];
    h->epoch += 1;
    h->flags |= BRKVOL_FLAG_REENCRYPT;
    h->reencrypt_ptr = 0;
    prev_key(new_vmk, h, h->epoch, k);
    rng(rng_ctx, h->raw + BRKVOL_H_PREV_NONCE, 12);
    header_aad(h, aad);
    brook_gcm_seal(k, h->raw + BRKVOL_H_PREV_NONCE, old_vmk, 32, aad, sizeof aad, h->raw + BRKVOL_H_PREV_CT);
    bzero_(h->raw + BRKVOL_SLOT_REGION, (size_t)BRKVOL_SLOT_COUNT * BRKVOL_SLOT_BYTES);
    brook_crypt_wipe(k, sizeof k);
    return BRKVOL_OK;
}

int brkvol_prev_vmk(const brkvol_header *h, const uint8_t vmk[32], uint8_t prev[32])
{
    if (!(h->flags & BRKVOL_FLAG_REENCRYPT)) return BRKVOL_E_ARG;
    uint8_t k[32], aad[AAD_BYTES];
    prev_key(vmk, h, h->epoch, k);
    header_aad(h, aad);
    const int ok = brook_gcm_open(k, h->raw + BRKVOL_H_PREV_NONCE, h->raw + BRKVOL_H_PREV_CT, 32, aad, sizeof aad,
                                  prev);
    brook_crypt_wipe(k, sizeof k);
    return ok ? BRKVOL_OK : BRKVOL_E_AUTH;
}

void brkvol_rekey_finish(brkvol_header *h)
{
    h->flags &= ~BRKVOL_FLAG_REENCRYPT;
    h->reencrypt_ptr = 0;
    bzero_(h->raw + BRKVOL_H_PREV_NONCE, 12 + 48);
}

uint64_t brkvol_units(const brkvol_header *h) { return h->data_bytes / BRKVOL_UNIT; }

/* ---- recovery key ---- */
static const char kCrockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static void recovery_check(const uint8_t secret[32], uint8_t out[2])
{
    uint8_t d[64];
    brook_sha512_ctx c;
    const uint8_t version = 1;
    brook_sha512_init(&c);
    brook_sha512_update(&c, kLblRcheck, sizeof(kLblRcheck) - 1);
    brook_sha512_update(&c, &version, 1);
    brook_sha512_update(&c, secret, 32);
    brook_sha512_final(&c, d);
    out[0] = d[0];
    out[1] = d[1];
    brook_crypt_wipe(d, sizeof d);
}

/* Normalised characters of a key text (layout skipped), at most cap. Returns
 * the count, or -1 for a character outside the alphabet or too many. */
static int recovery_chars(const char *text, size_t len, char *out, unsigned cap)
{
    unsigned n = 0;
    for (size_t i = 0; i < len && text[i]; ++i) {
        const int c = brkvol_rv_normalize((unsigned char)text[i]);
        if (c == 0) continue;
        if (c < 0 || n >= cap) return -1;
        out[n++] = (char)c;
    }
    return (int)n;
}

/* 56 v1 material characters -> 35 raw bytes and the checked secret. */
static int recovery_material(const char *chars, uint8_t secret[32])
{
    uint8_t raw[35];
    bzero_(raw, sizeof raw);
    for (unsigned count = 0; count < BRKVOL_RECOVERY_CHARS; ++count) {
        const int v = brkvol_rv_value(chars[count]);
        if (v < 0) { brook_crypt_wipe(raw, sizeof raw); return BRKVOL_E_FORMAT; }
        for (unsigned b = 0; b < 5; ++b) {
            const unsigned bit = count * 5 + b;
            if ((v >> (4 - b)) & 1) raw[bit / 8] |= (uint8_t)(1u << (7 - bit % 8));
        }
    }
    if (raw[0] != 1) {
        brook_crypt_wipe(raw, sizeof raw);
        return BRKVOL_E_FORMAT;
    }
    uint8_t check[2];
    recovery_check(raw + 1, check);
    const int ok = brook_crypt_equal(check, raw + 33, 2);
    if (ok && secret) bcopy_(secret, raw + 1, 32);
    brook_crypt_wipe(raw, sizeof raw);
    return ok ? BRKVOL_OK : BRKVOL_E_CHECKSUM;
}

/* v1, v2 or v3 characters -> the 56 material characters (v2/v3 checks
 * verified). */
static int recovery_strip(const char *chars, int n, char material[BRKVOL_RECOVERY_CHARS])
{
    if (n == (int)BRKVOL_RECOVERY_CHARS) {
        bcopy_(material, chars, BRKVOL_RECOVERY_CHARS);
        return BRKVOL_OK;
    }
    int result = BRKVOL_OK;
    unsigned m = 0;
    if (n == (int)BRKVOL_RV3_CHARS && chars[0] == BRKVOL_RV3_LEAD0) {
        for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g)
            if (brkvol_rv3_run(g, chars + BRKVOL_RV2_GROUP * g) != 0) result = BRKVOL_E_CHECKSUM;
        material[m++] = '0';   /* implied by the format character */
        for (unsigned i = 1; i < BRKVOL_RV3_CHARS; ++i)
            if (!brkvol_rv3_is_check(i)) material[m++] = chars[i];
        return result;
    }
    if (n != (int)BRKVOL_RV2_CHARS || chars[0] != BRKVOL_RV2_LEAD0) return BRKVOL_E_FORMAT;
    for (unsigned g = 1; g <= BRKVOL_RV_GROUPS; ++g)
        if (brkvol_rv2_check(g, chars + BRKVOL_RV2_GROUP * g - 4) !=
            (unsigned)brkvol_rv_value(chars[BRKVOL_RV2_GROUP * g]))
            result = BRKVOL_E_CHECKSUM;
    for (unsigned i = 0; i < BRKVOL_RV2_CHARS; ++i)
        if (!brkvol_rv2_is_check(i)) material[m++] = chars[i];
    return result;
}

static void recovery_material_chars(const uint8_t secret[32], char chars[BRKVOL_RECOVERY_CHARS])
{
    uint8_t raw[35];
    raw[0] = 1;
    bcopy_(raw + 1, secret, 32);
    recovery_check(secret, raw + 33);
    for (unsigned k = 0; k < BRKVOL_RECOVERY_CHARS; ++k) {
        unsigned v = 0;
        for (unsigned b = 0; b < 5; ++b) {
            const unsigned bit = k * 5 + b; /* from the most significant bit */
            v = (v << 1) | ((raw[bit / 8] >> (7 - bit % 8)) & 1u);
        }
        chars[k] = kCrockford[v];
    }
    brook_crypt_wipe(raw, sizeof raw);
}

/* 56 material characters -> hyphenated v2 text. */
static void recovery_v2_text(const char material[BRKVOL_RECOVERY_CHARS], char out[BRKVOL_RECOVERY_TEXT])
{
    size_t o = 0;
    for (unsigned g = 0; g <= BRKVOL_RV_GROUPS; ++g) {
        if (g) out[o++] = '-';
        const unsigned check = brkvol_rv2_check(g, g ? material + 4 * (g - 1) : material);
        out[o++] = kCrockford[check & 31u];
        if (g == BRKVOL_RV_GROUPS) break;
        for (unsigned k = 0; k < 4; ++k) out[o++] = material[4 * g + k];
    }
    out[o] = 0;
}

void brkvol_recovery_encode_v1(const uint8_t secret[32], char out[BRKVOL_RECOVERY_V1_TEXT])
{
    char chars[BRKVOL_RECOVERY_CHARS];
    recovery_material_chars(secret, chars);
    size_t o = 0;
    for (unsigned k = 0; k < BRKVOL_RECOVERY_CHARS; ++k) {
        if (k && k % 4 == 0) out[o++] = '-';
        out[o++] = chars[k];
    }
    out[o] = 0;
    brook_crypt_wipe(chars, sizeof chars);
}

/* 56 material characters (the first is always '0') -> hyphenated v3 text. */
static void recovery_v3_text(const char material[BRKVOL_RECOVERY_CHARS], char out[BRKVOL_RECOVERY_TEXT])
{
    size_t o = 0;
    for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g) {
        char group[BRKVOL_RV2_GROUP];
        if (g == 0) {
            group[0] = BRKVOL_RV3_LEAD0;
            for (unsigned k = 1; k < 4; ++k) group[k + 1] = material[k];
        } else {
            for (unsigned k = 0; k < 4; ++k) group[k + 1] = material[4 * g + k];
        }
        const unsigned slot = brkvol_rv3_check_slot(g);
        group[slot] = '0';
        group[slot] = kCrockford[brkvol_rv3_check(g, group) & 31u];
        if (g) out[o++] = '-';
        for (unsigned k = 0; k < BRKVOL_RV2_GROUP; ++k) out[o++] = group[k];
        brook_crypt_wipe(group, sizeof group);
    }
    out[o] = 0;
}

void brkvol_recovery_encode(const uint8_t secret[32], char out[BRKVOL_RECOVERY_TEXT])
{
    char chars[BRKVOL_RECOVERY_CHARS];
    recovery_material_chars(secret, chars);
    recovery_v3_text(chars, out);
    brook_crypt_wipe(chars, sizeof chars);
}

int brkvol_recovery_decode(const char *text, size_t len, uint8_t secret[32])
{
    char chars[BRKVOL_RV2_CHARS], material[BRKVOL_RECOVERY_CHARS];
    const int n = text ? recovery_chars(text, len, chars, BRKVOL_RV2_CHARS) : -1;
    int r = n < 0 ? BRKVOL_E_FORMAT : recovery_strip(chars, n, material);
    if (r == BRKVOL_OK) r = recovery_material(material, secret);
    brook_crypt_wipe(chars, sizeof chars);
    brook_crypt_wipe(material, sizeof material);
    return r;
}

static int recovery_present(const char *text, size_t len, char out[BRKVOL_RECOVERY_TEXT], int v3)
{
    char chars[BRKVOL_RV2_CHARS], material[BRKVOL_RECOVERY_CHARS];
    out[0] = 0;
    const int n = text ? recovery_chars(text, len, chars, BRKVOL_RV2_CHARS) : -1;
    int r = n < 0 ? BRKVOL_E_FORMAT : recovery_strip(chars, n, material);
    if (r == BRKVOL_OK) r = recovery_material(material, 0);
    if (r == BRKVOL_OK) {
        if (v3) recovery_v3_text(material, out);
        else recovery_v2_text(material, out);
    }
    brook_crypt_wipe(chars, sizeof chars);
    brook_crypt_wipe(material, sizeof material);
    return r;
}

int brkvol_recovery_present_v2(const char *text, size_t len, char out[BRKVOL_RECOVERY_TEXT])
{
    return recovery_present(text, len, out, 0);
}

int brkvol_recovery_present_v3(const char *text, size_t len, char out[BRKVOL_RECOVERY_TEXT])
{
    return recovery_present(text, len, out, 1);
}

int brkvol_recovery_line(const char *text, size_t len, unsigned line, char out[BRKVOL_RECOVERY_LINE])
{
    char chars[BRKVOL_RV2_CHARS];
    out[0] = 0;
    const int n = text ? recovery_chars(text, len, chars, BRKVOL_RV2_CHARS) : -1;
    if (line >= BRKVOL_RV_LINES ||
        (n != (int)BRKVOL_RECOVERY_CHARS && n != (int)BRKVOL_RV2_CHARS && n != (int)BRKVOL_RV3_CHARS)) {
        brook_crypt_wipe(chars, sizeof chars);
        return BRKVOL_E_FORMAT;
    }
    const int v2 = n != (int)BRKVOL_RECOVERY_CHARS;   /* v2 or v3: groups of 5 */
    unsigned o = 0;
    int previous = -1;
    for (int i = 0; i < n; ++i) {
        const unsigned g = brkvol_rv_group(v2, (unsigned)i);
        if (brkvol_rv_line(g, BRKVOL_RV_GROUPS) != line) continue;
        if (previous >= 0 && (unsigned)previous != g) out[o++] = '-';
        previous = (int)g;
        out[o++] = chars[i];
    }
    out[o] = 0;
    brook_crypt_wipe(chars, sizeof chars);
    return (int)o;
}
