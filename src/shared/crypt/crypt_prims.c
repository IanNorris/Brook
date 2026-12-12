/* Brook symmetric primitives for BRKVOL1. See crypt_prims.h. */
#include "crypt_prims.h"

#include "../../third_party/bearssl/inner.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

typedef char brook_sha_ctx_layout_check[
    (sizeof(brook_sha512_ctx) == sizeof(crypto_sha512_ctx)) ? 1 : -1];

static void copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

void brook_crypt_wipe(void *p, size_t len)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (len--) *v++ = 0;
}

int brook_crypt_equal(const void *a, const void *b, size_t len)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= (uint8_t)(x[i] ^ y[i]);
    return ((uint32_t)diff - 1u) >> 31; /* 1 when diff == 0 */
}

/* ---- SHA-512 / SHA-384 ---- */
void brook_sha512_init(brook_sha512_ctx *ctx)
{
    crypto_sha512_init((crypto_sha512_ctx *)ctx);
}

void brook_sha384_init(brook_sha512_ctx *ctx)
{
    static const uint64_t iv[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
        0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
    };
    crypto_sha512_init((crypto_sha512_ctx *)ctx);
    for (int i = 0; i < 8; ++i) ctx->hash[i] = iv[i];
}

void brook_sha512_update(brook_sha512_ctx *ctx, const void *data, size_t len)
{
    crypto_sha512_update((crypto_sha512_ctx *)ctx, (const uint8_t *)data, len);
}

void brook_sha512_final(brook_sha512_ctx *ctx, uint8_t out[64])
{
    crypto_sha512_final((crypto_sha512_ctx *)ctx, out);
}

void brook_sha384_final(brook_sha512_ctx *ctx, uint8_t out[48])
{
    uint8_t full[64];
    crypto_sha512_final((crypto_sha512_ctx *)ctx, full);
    copy(out, full, 48);
    brook_crypt_wipe(full, sizeof full);
}

void brook_sha512(uint8_t out[64], const void *data, size_t len)
{
    brook_sha512_ctx c;
    brook_sha512_init(&c);
    brook_sha512_update(&c, data, len);
    brook_sha512_final(&c, out);
}

void brook_sha384(uint8_t out[48], const void *data, size_t len)
{
    brook_sha512_ctx c;
    brook_sha384_init(&c);
    brook_sha512_update(&c, data, len);
    brook_sha384_final(&c, out);
}

void brook_hmac_sha512(uint8_t out[64], const uint8_t *key, size_t key_len, const void *data, size_t len)
{
    crypto_sha512_hmac(out, key, key_len, (const uint8_t *)data, len);
}

void brook_hkdf_sha512(uint8_t *out, size_t out_len, const uint8_t *ikm, size_t ikm_len,
                       const uint8_t *salt, size_t salt_len, const uint8_t *info, size_t info_len)
{
    crypto_sha512_hkdf(out, out_len, ikm, ikm_len, salt, salt_len, info, info_len);
}

/* ---- AES-256 (BearSSL aes_ct64) ---- */
#define AES256_ROUNDS 14

void brook_aes256_init(brook_aes256 *ctx, const uint8_t key[32])
{
    uint64_t comp[30];
    unsigned rounds = br_aes_ct64_keysched(comp, key, 32);
    (void)rounds; /* 14 for a 32-byte key */
    br_aes_ct64_skey_expand(ctx->skey, AES256_ROUNDS, comp);
    brook_crypt_wipe(comp, sizeof comp);
}

static void aes_run(const brook_aes256 *ctx, uint8_t *blocks, size_t n, int decrypt)
{
    while (n) {
        const size_t take = n < 4 ? n : 4;
        uint32_t w[16] = {0};
        uint64_t q[8];
        for (size_t i = 0; i < take * 4; ++i) w[i] = br_dec32le(blocks + 4 * i);
        for (int i = 0; i < 4; ++i) br_aes_ct64_interleave_in(&q[i], &q[i + 4], w + (i << 2));
        br_aes_ct64_ortho(q);
        if (decrypt)
            br_aes_ct64_bitslice_decrypt(AES256_ROUNDS, ctx->skey, q);
        else
            br_aes_ct64_bitslice_encrypt(AES256_ROUNDS, ctx->skey, q);
        br_aes_ct64_ortho(q);
        for (int i = 0; i < 4; ++i) br_aes_ct64_interleave_out(w + (i << 2), q[i], q[i + 4]);
        for (size_t i = 0; i < take * 4; ++i) br_enc32le(blocks + 4 * i, w[i]);
        brook_crypt_wipe(w, sizeof w);
        brook_crypt_wipe(q, sizeof q);
        blocks += take * 16;
        n -= take;
    }
}

void brook_aes256_encrypt_blocks(const brook_aes256 *ctx, uint8_t *blocks, size_t n)
{
    aes_run(ctx, blocks, n, 0);
}

void brook_aes256_decrypt_blocks(const brook_aes256 *ctx, uint8_t *blocks, size_t n)
{
    aes_run(ctx, blocks, n, 1);
}

/* ---- GCM (96-bit IV) ---- */
static void put_be64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; --i) { p[i] = (uint8_t)v; v >>= 8; }
}

static void gcm_ctr(const brook_aes256 *aes, const uint8_t j0[16], const uint8_t *in, uint8_t *out, size_t len)
{
    uint32_t counter = br_dec32be(j0 + 12);
    uint8_t ks[64];
    while (len) {
        const size_t blocks = len >= 64 ? 4 : (len + 15) / 16;
        for (size_t b = 0; b < blocks; ++b) {
            copy(ks + 16 * b, j0, 12);
            br_enc32be(ks + 16 * b + 12, ++counter);
        }
        brook_aes256_encrypt_blocks(aes, ks, blocks);
        const size_t take = len < 64 ? len : 64;
        for (size_t i = 0; i < take; ++i) out[i] = (uint8_t)(in[i] ^ ks[i]);
        in += take;
        out += take;
        len -= take;
    }
    brook_crypt_wipe(ks, sizeof ks);
}

static void gcm_tag(const brook_aes256 *aes, const uint8_t j0[16], const uint8_t *aad, size_t aad_len,
                    const uint8_t *ct, size_t ct_len, uint8_t tag[16])
{
    uint8_t h[16] = {0}, y[16] = {0}, lens[16], ej0[16];
    brook_aes256_encrypt_blocks(aes, h, 1);
    br_ghash_ctmul64(y, h, aad, aad_len);
    br_ghash_ctmul64(y, h, ct, ct_len);
    put_be64(lens, (uint64_t)aad_len << 3);
    put_be64(lens + 8, (uint64_t)ct_len << 3);
    br_ghash_ctmul64(y, h, lens, 16);
    copy(ej0, j0, 16);
    brook_aes256_encrypt_blocks(aes, ej0, 1);
    for (int i = 0; i < 16; ++i) tag[i] = (uint8_t)(y[i] ^ ej0[i]);
    brook_crypt_wipe(h, sizeof h);
    brook_crypt_wipe(ej0, sizeof ej0);
}

void brook_gcm_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *pt, size_t len,
                    const uint8_t *aad, size_t aad_len, uint8_t *ct_and_tag)
{
    brook_aes256 aes;
    uint8_t j0[16];
    brook_aes256_init(&aes, key);
    copy(j0, nonce, 12);
    br_enc32be(j0 + 12, 1);
    gcm_ctr(&aes, j0, pt, ct_and_tag, len);
    gcm_tag(&aes, j0, aad, aad_len, ct_and_tag, len, ct_and_tag + len);
    brook_crypt_wipe(&aes, sizeof aes);
}

int brook_gcm_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ct_and_tag, size_t ct_len,
                   const uint8_t *aad, size_t aad_len, uint8_t *pt)
{
    brook_aes256 aes;
    uint8_t j0[16], tag[16];
    brook_aes256_init(&aes, key);
    copy(j0, nonce, 12);
    br_enc32be(j0 + 12, 1);
    gcm_tag(&aes, j0, aad, aad_len, ct_and_tag, ct_len, tag);
    const int ok = brook_crypt_equal(tag, ct_and_tag + ct_len, 16);
    if (ok)
        gcm_ctr(&aes, j0, ct_and_tag, pt, ct_len);
    else
        brook_crypt_wipe(pt, ct_len);
    brook_crypt_wipe(&aes, sizeof aes);
    brook_crypt_wipe(tag, sizeof tag);
    return ok;
}

/* ---- XTS ---- */
int brook_xts_init(brook_xts *ctx, const uint8_t key64[64])
{
    if (brook_crypt_equal(key64, key64 + 32, 32)) return 0;
    brook_aes256_init(&ctx->k1, key64);
    brook_aes256_init(&ctx->k2, key64 + 32);
    return 1;
}

/* Multiply the tweak by alpha in GF(2^128), little-endian byte order. */
static void xts_mul_alpha(uint8_t t[16])
{
    uint8_t carry = 0;
    for (int i = 0; i < 16; ++i) {
        const uint8_t next = (uint8_t)(t[i] >> 7);
        t[i] = (uint8_t)((t[i] << 1) | carry);
        carry = next;
    }
    t[0] ^= (uint8_t)(0x87 & (0u - carry));
}

static void xts_run(const brook_xts *ctx, uint64_t unit, uint8_t *data, size_t len, int decrypt)
{
    uint8_t t[16] = {0}, tweaks[64];
    for (int i = 0; i < 8; ++i) t[i] = (uint8_t)(unit >> (8 * i));
    brook_aes256_encrypt_blocks(&ctx->k2, t, 1);
    size_t blocks = len / 16;
    while (blocks) {
        const size_t take = blocks < 4 ? blocks : 4;
        for (size_t b = 0; b < take; ++b) {
            copy(tweaks + 16 * b, t, 16);
            xts_mul_alpha(t);
        }
        for (size_t i = 0; i < take * 16; ++i) data[i] ^= tweaks[i];
        if (decrypt)
            brook_aes256_decrypt_blocks(&ctx->k1, data, take);
        else
            brook_aes256_encrypt_blocks(&ctx->k1, data, take);
        for (size_t i = 0; i < take * 16; ++i) data[i] ^= tweaks[i];
        data += take * 16;
        blocks -= take;
    }
    brook_crypt_wipe(t, sizeof t);
    brook_crypt_wipe(tweaks, sizeof tweaks);
}

void brook_xts_encrypt(const brook_xts *ctx, uint64_t unit, uint8_t *data, size_t len)
{
    xts_run(ctx, unit, data, len, 0);
}

void brook_xts_decrypt(const brook_xts *ctx, uint64_t unit, uint8_t *data, size_t len)
{
    xts_run(ctx, unit, data, len, 1);
}
