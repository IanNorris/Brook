/*
 * Brook: minimal replacement for BearSSL 0.6 src/inner.h, covering only what
 * the vendored constant-time files (aes_ct64*.c, ghash_ctmul64.c) need.
 * The vendored .c files are unmodified copies of BearSSL 0.6 (MIT, see
 * LICENSE.txt). Helpers below are portable byte-order codecs with the same
 * semantics as BearSSL's generic (non-unaligned) paths.
 */
#ifndef BROOK_BEARSSL_INNER_H
#define BROOK_BEARSSL_INNER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The kernel is freestanding; it and the host both provide these. */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);

static inline uint32_t br_dec32le(const void *src)
{
	const unsigned char *buf = (const unsigned char *)src;
	return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8)
		| ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

static inline void br_enc32le(void *dst, uint32_t x)
{
	unsigned char *buf = (unsigned char *)dst;
	buf[0] = (unsigned char)x;
	buf[1] = (unsigned char)(x >> 8);
	buf[2] = (unsigned char)(x >> 16);
	buf[3] = (unsigned char)(x >> 24);
}

static inline uint32_t br_dec32be(const void *src)
{
	const unsigned char *buf = (const unsigned char *)src;
	return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16)
		| ((uint32_t)buf[2] << 8) | (uint32_t)buf[3];
}

static inline void br_enc32be(void *dst, uint32_t x)
{
	unsigned char *buf = (unsigned char *)dst;
	buf[0] = (unsigned char)(x >> 24);
	buf[1] = (unsigned char)(x >> 16);
	buf[2] = (unsigned char)(x >> 8);
	buf[3] = (unsigned char)x;
}

static inline uint64_t br_dec64be(const void *src)
{
	const unsigned char *buf = (const unsigned char *)src;
	return ((uint64_t)br_dec32be(buf) << 32) | (uint64_t)br_dec32be(buf + 4);
}

static inline void br_enc64be(void *dst, uint64_t x)
{
	unsigned char *buf = (unsigned char *)dst;
	br_enc32be(buf, (uint32_t)(x >> 32));
	br_enc32be(buf + 4, (uint32_t)x);
}

static inline void br_range_dec32le(uint32_t *v, size_t num, const void *src)
{
	const unsigned char *buf = (const unsigned char *)src;
	while (num-- > 0) {
		*v++ = br_dec32le(buf);
		buf += 4;
	}
}

void br_aes_ct64_bitslice_Sbox(uint64_t *q);
void br_aes_ct64_bitslice_invSbox(uint64_t *q);
void br_aes_ct64_ortho(uint64_t *q);
void br_aes_ct64_interleave_in(uint64_t *q0, uint64_t *q1, const uint32_t *w);
void br_aes_ct64_interleave_out(uint32_t *w, uint64_t q0, uint64_t q1);
void br_aes_ct64_bitslice_encrypt(unsigned num_rounds, const uint64_t *skey, uint64_t *q);
void br_aes_ct64_bitslice_decrypt(unsigned num_rounds, const uint64_t *skey, uint64_t *q);
unsigned br_aes_ct64_keysched(uint64_t *comp_skey, const void *key, size_t key_len);
void br_aes_ct64_skey_expand(uint64_t *skey, unsigned num_rounds, const uint64_t *comp_skey);
void br_ghash_ctmul64(void *y, const void *h, const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
