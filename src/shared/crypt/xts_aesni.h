/* AES-256-XTS with AES-NI (io-perf, 12 Dec). Same layout and tweak as
 * brook_xts in crypt_prims.h (128-bit little-endian unit number, K1 || K2);
 * use only after brook_aesni_available() returns 1. The bitsliced software
 * path runs at ~75-90 MB/s on one core and capped /mnt/crypt throughput.
 * AES-NI is constant time like the software path. Compile with -maes. */
#ifndef BROOK_XTS_AESNI_H
#define BROOK_XTS_AESNI_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t enc1[15 * 16] __attribute__((aligned(16))); /* K1 encryption round keys */
    uint8_t dec1[15 * 16] __attribute__((aligned(16))); /* K1 equivalent-inverse round keys */
    uint8_t enc2[15 * 16] __attribute__((aligned(16))); /* K2 (tweak) encryption round keys */
} brook_xts_aesni;

int brook_aesni_available(void);
/* Returns 0 when K1 == K2 (as brook_xts_init) or AES-NI is unavailable. */
int brook_xts_aesni_init(brook_xts_aesni *ctx, const uint8_t key64[64]);
/* len % 16 == 0 (a whole data unit). */
void brook_xts_aesni_encrypt(const brook_xts_aesni *ctx, uint64_t unit, uint8_t *data, size_t len);
void brook_xts_aesni_decrypt(const brook_xts_aesni *ctx, uint64_t unit, uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif
