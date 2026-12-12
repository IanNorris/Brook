/*
 * Brook symmetric primitives for BRKVOL1 (freestanding C99; kernel + host).
 *
 * Nothing here is a new cipher or hash design:
 *   - SHA-512 / HMAC-SHA-512 / HKDF-SHA-512: Monocypher 4.0.3 (vendored).
 *   - SHA-384: Monocypher's SHA-512 compression with the FIPS 180-4 SHA-384
 *     initial value, output truncated to 48 bytes (that is the definition).
 *   - AES-256 block function and GHASH: BearSSL 0.6 constant-time aes_ct64 and
 *     ghash_ctmul64 (vendored, unmodified).
 *   - GCM (SP 800-38D, 96-bit IV only) and XTS (IEEE 1619 / SP 800-38E,
 *     whole 16-byte blocks only, no ciphertext stealing) are mode glue on top,
 *     checked against NIST CAVP vectors and the pyca/OpenSSL prototype.
 *
 * Constant time: all paths are table-free; tag comparison is constant time.
 * No allocation. The caller wipes key contexts with brook_crypt_wipe().
 */
#ifndef BROOK_CRYPT_PRIMS_H
#define BROOK_CRYPT_PRIMS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BROOK_SHA384_BYTES 48
#define BROOK_SHA512_BYTES 64

typedef struct {
    uint64_t hash[8];
    uint64_t input[16];
    uint64_t input_size[2];
    size_t input_idx;
} brook_sha512_ctx; /* layout-identical to crypto_sha512_ctx (checked in .c) */

void brook_sha512_init(brook_sha512_ctx *ctx);
void brook_sha384_init(brook_sha512_ctx *ctx);
void brook_sha512_update(brook_sha512_ctx *ctx, const void *data, size_t len);
void brook_sha512_final(brook_sha512_ctx *ctx, uint8_t out[64]);
void brook_sha384_final(brook_sha512_ctx *ctx, uint8_t out[48]);
void brook_sha512(uint8_t out[64], const void *data, size_t len);
void brook_sha384(uint8_t out[48], const void *data, size_t len);

void brook_hmac_sha512(uint8_t out[64], const uint8_t *key, size_t key_len,
                       const void *data, size_t len);
/* RFC 5869 HKDF with SHA-512. out_len <= 255 * 64. */
void brook_hkdf_sha512(uint8_t *out, size_t out_len, const uint8_t *ikm, size_t ikm_len,
                       const uint8_t *salt, size_t salt_len, const uint8_t *info, size_t info_len);

/* AES-256 (encrypt and decrypt schedules, bitsliced). */
typedef struct {
    uint64_t skey[120];
} brook_aes256;

void brook_aes256_init(brook_aes256 *ctx, const uint8_t key[32]);
/* n blocks of 16 bytes, in place, any n. */
void brook_aes256_encrypt_blocks(const brook_aes256 *ctx, uint8_t *blocks, size_t n);
void brook_aes256_decrypt_blocks(const brook_aes256 *ctx, uint8_t *blocks, size_t n);

/* AES-256-GCM with a 12-byte nonce and a 16-byte tag appended to ct. */
void brook_gcm_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *pt, size_t len,
                    const uint8_t *aad, size_t aad_len, uint8_t *ct_and_tag /* len + 16 */);
/* Returns 1 and writes pt on success; 0 (pt zeroed) when the tag fails. */
int brook_gcm_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ct_and_tag,
                   size_t ct_len /* without tag */, const uint8_t *aad, size_t aad_len, uint8_t *pt);

/* AES-256-XTS. key64 = K1 || K2. Data units are whole blocks (len % 16 == 0).
 * The tweak is the 128-bit little-endian data-unit number (dm-crypt plain64
 * with --iv-large-sectors). Returns 0 when K1 == K2 (FIPS IG A.9) or len is bad. */
typedef struct {
    brook_aes256 k1, k2;
} brook_xts;

int brook_xts_init(brook_xts *ctx, const uint8_t key64[64]);
void brook_xts_encrypt(const brook_xts *ctx, uint64_t unit, uint8_t *data, size_t len);
void brook_xts_decrypt(const brook_xts *ctx, uint64_t unit, uint8_t *data, size_t len);

int brook_crypt_equal(const void *a, const void *b, size_t len); /* constant time; 1 if equal */
void brook_crypt_wipe(void *p, size_t len);

#ifdef __cplusplus
}
#endif

#endif
