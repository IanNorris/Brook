/* AES-256-XTS with AES-NI. See xts_aesni.h. */
#include "xts_aesni.h"
#include "crypt_prims.h"

#include <wmmintrin.h>
#include <emmintrin.h>

int brook_aesni_available(void)
{
    unsigned eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return (ecx >> 25) & 1; /* CPUID.1:ECX.AESNI */
}

static __m128i expand_a(__m128i key, __m128i assist)
{
    assist = _mm_shuffle_epi32(assist, 0xff);
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, assist);
}

static __m128i expand_b(__m128i key, __m128i assist)
{
    assist = _mm_shuffle_epi32(assist, 0xaa);
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, assist);
}

/* FIPS-197 AES-256 key schedule: 15 round keys. */
static void expand256(const uint8_t key[32], __m128i rk[15])
{
    __m128i a = _mm_loadu_si128((const __m128i *)key);
    __m128i b = _mm_loadu_si128((const __m128i *)(key + 16));
    rk[0] = a;
    rk[1] = b;
#define ROUND(i, rcon)                                                   \
    a = expand_a(a, _mm_aeskeygenassist_si128(b, rcon)); rk[i] = a;     \
    if (i + 1 < 15) { b = expand_b(b, _mm_aeskeygenassist_si128(a, 0)); rk[i + 1] = b; }
    ROUND(2, 0x01)
    ROUND(4, 0x02)
    ROUND(6, 0x04)
    ROUND(8, 0x08)
    ROUND(10, 0x10)
    ROUND(12, 0x20)
    a = expand_a(a, _mm_aeskeygenassist_si128(b, 0x40));
    rk[14] = a;
#undef ROUND
}

int brook_xts_aesni_init(brook_xts_aesni *ctx, const uint8_t key64[64])
{
    if (!brook_aesni_available() || brook_crypt_equal(key64, key64 + 32, 32)) return 0;
    __m128i k1[15], k2[15];
    expand256(key64, k1);
    expand256(key64 + 32, k2);
    __m128i *enc1 = (__m128i *)ctx->enc1, *dec1 = (__m128i *)ctx->dec1, *enc2 = (__m128i *)ctx->enc2;
    for (int i = 0; i < 15; ++i) {
        enc1[i] = k1[i];
        enc2[i] = k2[i];
    }
    /* Equivalent inverse cipher: reversed order, InvMixColumns on 1..13. */
    dec1[0] = k1[14];
    for (int i = 1; i < 14; ++i) dec1[i] = _mm_aesimc_si128(k1[14 - i]);
    dec1[14] = k1[0];
    brook_crypt_wipe(k1, sizeof k1);
    brook_crypt_wipe(k2, sizeof k2);
    return 1;
}

static inline __m128i encrypt1(const __m128i *rk, __m128i x)
{
    x = _mm_xor_si128(x, rk[0]);
    for (int r = 1; r < 14; ++r) x = _mm_aesenc_si128(x, rk[r]);
    return _mm_aesenclast_si128(x, rk[14]);
}

/* Next tweak: multiply by alpha in GF(2^128), little-endian (as crypt_prims). */
static inline void next_tweak(uint64_t *lo, uint64_t *hi)
{
    const uint64_t carry = *hi >> 63;
    *hi = (*hi << 1) | (*lo >> 63);
    *lo = (*lo << 1) ^ (0x87 & (0 - carry));
}

static void xts(const brook_xts_aesni *ctx, uint64_t unit, uint8_t *data, size_t len, int decrypt)
{
    const __m128i *k1 = (const __m128i *)(decrypt ? ctx->dec1 : ctx->enc1);
    __m128i t = encrypt1((const __m128i *)ctx->enc2, _mm_set_epi64x(0, (long long)unit));
    uint64_t tw[2];
    _mm_storeu_si128((__m128i *)tw, t);
    uint64_t lo = tw[0], hi = tw[1];
    size_t blocks = len / 16;
    while (blocks) {
        /* Four independent blocks per pass keep the AES units busy. */
        const size_t take = blocks < 4 ? blocks : 4;
        __m128i x[4], tweak[4];
        for (size_t b = 0; b < take; ++b) {
            tweak[b] = _mm_set_epi64x((long long)hi, (long long)lo);
            next_tweak(&lo, &hi);
            x[b] = _mm_xor_si128(_mm_loadu_si128((const __m128i *)(data + 16 * b)), tweak[b]);
            x[b] = _mm_xor_si128(x[b], k1[0]);
        }
        for (int r = 1; r < 14; ++r)
            for (size_t b = 0; b < take; ++b)
                x[b] = decrypt ? _mm_aesdec_si128(x[b], k1[r]) : _mm_aesenc_si128(x[b], k1[r]);
        for (size_t b = 0; b < take; ++b) {
            x[b] = decrypt ? _mm_aesdeclast_si128(x[b], k1[14]) : _mm_aesenclast_si128(x[b], k1[14]);
            _mm_storeu_si128((__m128i *)(data + 16 * b), _mm_xor_si128(x[b], tweak[b]));
        }
        data += 16 * take;
        blocks -= take;
    }
    lo = hi = 0;
    brook_crypt_wipe(tw, sizeof tw);
}

void brook_xts_aesni_encrypt(const brook_xts_aesni *ctx, uint64_t unit, uint8_t *data, size_t len)
{
    xts(ctx, unit, data, len, 0);
}

void brook_xts_aesni_decrypt(const brook_xts_aesni *ctx, uint64_t unit, uint8_t *data, size_t len)
{
    xts(ctx, unit, data, len, 1);
}
