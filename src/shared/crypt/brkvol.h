/*
 * BRKVOL1 v1.0 reference parser, unwrapper and slot builder (suite 1).
 * Spec: docs/brkvol1-format.md (frozen v1). Freestanding C99: kernel + host.
 *
 * The library never does I/O and never talks to a TPM. TPM factors arrive
 * through a callback that is only invoked for a slot whose stored binding id
 * equals the caller's binding id (zero unseal attempts on a foreign TPM).
 * Secrets the library derives are wiped before return; the caller wipes its
 * own buffers (VMK, factor inputs).
 */
#ifndef BROOK_BRKVOL_H
#define BROOK_BRKVOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Format constants (frozen for v1.0) ---- */
#define BRKVOL_MAGIC "BRKVOL1"           /* 8 bytes including the NUL */
#define BRKVOL_VERSION_MAJOR 1
#define BRKVOL_VERSION_MINOR 0
#define BRKVOL_COPY_BYTES 65536u
#define BRKVOL_SLOT_REGION 4096u
#define BRKVOL_SLOT_BYTES 4096u
#define BRKVOL_SLOT_COUNT 8u
#define BRKVOL_DEFAULT_DATA_OFFSET (16ull * 1024u * 1024u)
#define BRKVOL_SUITE_1 1u
#define BRKVOL_UNIT_SHIFT 12u
#define BRKVOL_UNIT 4096u
#define BRKVOL_INTEGRITY_NONE 0u
#define BRKVOL_FLAG_REENCRYPT 0x1u
#define BRKVOL_KNOWN_FLAGS BRKVOL_FLAG_REENCRYPT

/* Header field offsets inside one 64 KiB copy (little-endian). */
#define BRKVOL_H_VERSION_MAJOR 8
#define BRKVOL_H_VERSION_MINOR 10
#define BRKVOL_H_COPY_BYTES 12
#define BRKVOL_H_SEQNO 16
#define BRKVOL_H_UUID 24
#define BRKVOL_H_SUITE 40
#define BRKVOL_H_UNIT_SHIFT 42
#define BRKVOL_H_INTEGRITY 43
#define BRKVOL_H_FLAGS 44
#define BRKVOL_H_DATA_OFFSET 48
#define BRKVOL_H_DATA_BYTES 56
#define BRKVOL_H_SLOT_COUNT 64
#define BRKVOL_H_SLOT_SIZE 66
#define BRKVOL_H_EPOCH 68
#define BRKVOL_H_REENCRYPT_PTR 72
#define BRKVOL_H_PREV_NONCE 80
#define BRKVOL_H_PREV_CT 92
#define BRKVOL_H_CHECKSUM 448
#define BRKVOL_H_MAC 512

/* Factor bits: a slot needs ALL of its factors (AND composition). */
#define BRKVOL_F_PASSPHRASE 0x1u
#define BRKVOL_F_RECOVERY 0x2u
#define BRKVOL_F_TPM 0x4u
#define BRKVOL_F_KEM 0x8u
#define BRKVOL_F_ALL 0xFu

/* Keyslot field offsets inside one 4 KiB slot. */
#define BRKVOL_S_STATE 0
#define BRKVOL_S_FACTORS 2
#define BRKVOL_S_UUID 4
#define BRKVOL_S_LABEL 20
#define BRKVOL_S_EPOCH 52
#define BRKVOL_S_KDF_SALT 56
#define BRKVOL_S_ARGON 88        /* m_kib u32, t u32, p u32 */
#define BRKVOL_S_ARGON_SALT 100
#define BRKVOL_S_TPM_BIND 132    /* 16 */
#define BRKVOL_S_TPM_BANK 148    /* u16 TPM_ALG_ID of the PCR bank */
#define BRKVOL_S_TPM_MASK 150    /* u32 PCR selection, bit i = PCR i */
#define BRKVOL_S_TPM_POLICY 156  /* 48: policy digest, zero-padded */
#define BRKVOL_S_TPM_LEN 204     /* u16 */
#define BRKVOL_S_TPM_BLOB 206
#define BRKVOL_TPM_BLOB_MAX 1008u
#define BRKVOL_S_KEM_FPR 1216
#define BRKVOL_S_KEM_ECDH 1264
#define BRKVOL_S_KEM_CT 1368
#define BRKVOL_KEM_CT_BYTES 1568u
#define BRKVOL_S_WRAP_NONCE 2944
#define BRKVOL_S_WRAP_CT 2956    /* 32-byte VMK + 16-byte tag */
#define BRKVOL_S_AAD_END 2944

#define BRKVOL_RECOVERY_CHARS 56u     /* key material (v1 characters) */
#define BRKVOL_RECOVERY_V1_TEXT 70u   /* v1: 14 groups of 4 + 13 hyphens + NUL */
#define BRKVOL_RECOVERY_TEXT 86u      /* v2 (largest): 14 groups of 5 + trailing check + 14 hyphens
                                         + NUL; v3 uses 70 + 13 hyphens + NUL */
#define BRKVOL_RECOVERY_LINE 32u      /* one of three display lines + NUL */

/* Results. */
enum {
    BRKVOL_OK = 0,
    BRKVOL_E_FORMAT = -1,      /* not BRKVOL1, bad checksum or geometry */
    BRKVOL_E_UNSUPPORTED = -2, /* unknown major version, suite or mode */
    BRKVOL_E_NOMATCH = -3,     /* no slot whose factors were all supplied */
    BRKVOL_E_AUTH = -4,        /* a candidate slot failed to unwrap */
    BRKVOL_E_TAMPER = -5,      /* VMK unwrapped but the header MAC failed */
    BRKVOL_E_ARG = -6,
    BRKVOL_E_FULL = -7,        /* no free slot */
    BRKVOL_E_LAST = -8,        /* refusing to remove the last slot */
    BRKVOL_E_RESOURCE = -9,    /* Argon2id memory unavailable or over cap */
    BRKVOL_E_TPM = -10,        /* TPM callback failed (policy mismatch etc.) */
    BRKVOL_E_READONLY = -11,   /* unknown flags: refuse to write */
    BRKVOL_E_CHECKSUM = -12,   /* recovery key checksum (typo) */
};
const char *brkvol_error_name(int err);

/* One parsed header copy. raw is authoritative; the fields are a decoded view
 * that brkvol_seal_copy() writes back before checksumming. ~66 KiB: allocate. */
typedef struct {
    uint8_t raw[BRKVOL_COPY_BYTES];
    uint16_t version_minor;
    uint64_t seqno;
    uint8_t uuid[16];
    uint32_t flags;
    uint64_t data_offset, data_bytes;
    uint32_t epoch;
    uint64_t reencrypt_ptr;
} brkvol_header;

/* Structural parse of one copy plus the SHA-512 corruption checksum.
 * Authenticity needs the VMK (brkvol_mac_ok). */
int brkvol_parse(const uint8_t *copy, brkvol_header *h);
/* Pick the newest checksum-valid copy. A checksum-invalid copy may be torn.
 * An unsupported newest copy is an error. Authenticate the selected copy
 * without falling back if the credential or header MAC subsequently fails.
 * Returns BRKVOL_OK with *which = 0 or 1. Either copy may alias h->raw. */
int brkvol_select(const uint8_t *copy_a, const uint8_t *copy_b, brkvol_header *h, int *which);
int brkvol_mac_ok(const brkvol_header *h, const uint8_t vmk[32]);
/* Write fields into raw, recompute checksum and MAC under vmk. */
void brkvol_seal_copy(brkvol_header *h, const uint8_t vmk[32]);
int brkvol_writable(const brkvol_header *h); /* no unknown flags */

/* Initialise an empty header (no slots). data_offset multiple of 4096 and
 * >= 128 KiB; data_bytes multiple of 4096. */
int brkvol_init_header(brkvol_header *h, const uint8_t uuid[16], uint64_t data_offset, uint64_t data_bytes);

const uint8_t *brkvol_slot(const brkvol_header *h, unsigned index);
uint8_t *brkvol_slot_mut(brkvol_header *h, unsigned index);
int brkvol_slot_active(const brkvol_header *h, unsigned index);
uint16_t brkvol_slot_factors(const brkvol_header *h, unsigned index);
uint32_t brkvol_slot_epoch(const brkvol_header *h, unsigned index);

/* Key derivations (HKDF-SHA-512, salt = volume UUID). */
int brkvol_xts_key(const uint8_t vmk[32], const brkvol_header *h, uint32_t epoch, uint8_t out[64]);
void brkvol_header_mac_key(const uint8_t vmk[32], const brkvol_header *h, uint8_t out[64]);

/* ---- Factors supplied for an unlock attempt ---- */
typedef struct {
    /* TPM-sealed slot fields handed to the TPM callback. */
    uint16_t pcr_bank;
    uint32_t pcr_mask;
    const uint8_t *policy;  /* 48 bytes */
    const uint8_t *blob;
    uint16_t blob_len;
} brkvol_tpm_slot;

typedef struct {
    const uint8_t *passphrase; /* NFC UTF-8 bytes, NULL when not supplied */
    size_t passphrase_len;
    const uint8_t *recovery;   /* 32-byte decoded recovery secret or NULL */

    /* TPM: binding id of the local TPM (first 16 bytes of SHA-384(SRK Name)),
     * NULL when no TPM is offered. unseal returns 0 and writes 32 bytes. */
    const uint8_t *tpm_binding;
    int (*tpm_unseal)(void *ctx, const brkvol_tpm_slot *slot, uint8_t secret[32]);
    void *tpm_ctx;

    /* Hybrid KEM: fingerprint of the recipient key the caller holds, and a
     * decapsulation callback producing the 64-byte combined secret. */
    const uint8_t *kem_fingerprint;
    int (*kem_decaps)(void *ctx, const uint8_t ecdh97[97], const uint8_t *ct, uint8_t ss[64]);
    void *kem_ctx;

    /* Argon2id work area: alloc(ctx, bytes) / free(ctx, ptr, bytes). Slots
     * asking for more than argon_max_kib are skipped (no DoS by header). */
    void *(*argon_alloc)(void *ctx, size_t bytes);
    void (*argon_free)(void *ctx, void *p, size_t bytes);
    void *argon_ctx;
    uint32_t argon_max_kib;

    /* Optional: called before each expensive attempt, for logging. */
    void (*on_attempt)(void *ctx, unsigned slot, uint16_t factors);
    void *attempt_ctx;

    /* Nonzero: only slots whose factor mask equals this are tried. A PIN
     * offered for TPM+PIN (0x5) must never be tried against a passphrase-only
     * slot, and a TPM-only slot must not satisfy a TPM+PIN request. */
    uint16_t exact_factors;
} brkvol_factors;

/* Try one slot. BRKVOL_E_NOMATCH when the slot needs a factor that was not
 * supplied (no Argon2id, no TPM call), BRKVOL_E_AUTH when the wrap fails. */
int brkvol_unwrap_slot(const brkvol_header *h, unsigned index, const brkvol_factors *f, uint8_t vmk[32]);
/* Try every active slot in index order; verify the header MAC under the
 * recovered VMK. On success *slot_out names the slot. */
int brkvol_unlock(const brkvol_header *h, const brkvol_factors *f, uint8_t vmk[32], int *slot_out);

/* ---- Enrolment ---- */
typedef void (*brkvol_rng)(void *ctx, uint8_t *out, size_t len);
typedef int (*brkvol_checked_rng)(void *ctx, uint8_t *out, size_t len); /* nonzero on success */

typedef struct {
    uint16_t factors;
    const char *label;          /* UTF-8, truncated to 32 bytes */
    const uint8_t *passphrase;  /* for F_PASSPHRASE */
    size_t passphrase_len;
    uint32_t argon_m_kib, argon_t, argon_p;
    const uint8_t *recovery;    /* 32 bytes, for F_RECOVERY */
    /* F_TPM: the caller sealed tpm_secret already (blob + policy). */
    const uint8_t *tpm_binding; /* 16 */
    uint16_t tpm_pcr_bank;
    uint32_t tpm_pcr_mask;
    const uint8_t *tpm_policy;  /* policy_len bytes (<= 48) */
    size_t tpm_policy_len;
    const uint8_t *tpm_blob;
    uint16_t tpm_blob_len;
    const uint8_t *tpm_secret;  /* 32 */
    /* F_KEM: the caller encapsulated already. */
    const uint8_t *kem_fingerprint; /* 48 */
    const uint8_t *kem_ecdh;        /* 97 */
    const uint8_t *kem_ct;          /* 1568 */
    const uint8_t *kem_ss;          /* 64 */
} brkvol_slot_spec;

/* Build slot `index` wrapping vmk. Uses argon alloc from `mem` when the spec
 * has a passphrase. Does not touch other slots; caller seals the copy. */
int brkvol_build_slot(brkvol_header *h, unsigned index, const uint8_t vmk[32], const brkvol_slot_spec *spec,
                      brkvol_rng rng, void *rng_ctx, const brkvol_factors *mem);
/* The checked variant leaves both the target slot and the header untouched
 * when entropy generation fails. */
int brkvol_build_slot_checked(brkvol_header *h, unsigned index, const uint8_t vmk[32], const brkvol_slot_spec *spec,
                              brkvol_checked_rng rng, void *rng_ctx, const brkvol_factors *mem);
int brkvol_free_slot(const brkvol_header *h); /* first free index or BRKVOL_E_FULL */
int brkvol_remove_slot(brkvol_header *h, unsigned index);

/* ---- VMK rotation (rekey) ----
 * begin: epoch+1, REENCRYPT flag, pointer 0, old VMK wrapped under the new
 * one; every slot is cleared (the caller rebuilds the survivors with
 * brkvol_build_slot against new_vmk before sealing). */
int brkvol_rekey_begin(brkvol_header *h, const uint8_t old_vmk[32], const uint8_t new_vmk[32],
                       brkvol_rng rng, void *rng_ctx);
/* During re-encryption: recover the previous-epoch VMK. */
int brkvol_prev_vmk(const brkvol_header *h, const uint8_t vmk[32], uint8_t prev[32]);
void brkvol_rekey_finish(brkvol_header *h);

/* ---- Recovery key (Crockford base32; see brkvol_recovery_v2.h) ----
 * The material is the v1 key (56 chars). New keys are written in the v3
 * presentation (70 chars: 14 groups of 5, each with its own check, starting
 * '3'); decode accepts v1, v2 and v3, with or without hyphens, spaces or line
 * breaks. */
void brkvol_recovery_encode(const uint8_t secret[32], char out[BRKVOL_RECOVERY_TEXT]);       /* v3 */
void brkvol_recovery_encode_v1(const uint8_t secret[32], char out[BRKVOL_RECOVERY_V1_TEXT]);
int brkvol_recovery_decode(const char *text, size_t len, uint8_t secret[32]);
/* Any valid key text (v1, v2 or v3) -> its v2 / v3 form. BRKVOL_E_FORMAT or
 * BRKVOL_E_CHECKSUM when the input is not a valid key; out is then empty. */
int brkvol_recovery_present_v2(const char *text, size_t len, char out[BRKVOL_RECOVERY_TEXT]);
int brkvol_recovery_present_v3(const char *text, size_t len, char out[BRKVOL_RECOVERY_TEXT]);
/* Line 0..2 of the three-line display of a key text (v1, v2 or v3, any layout).
 * Returns the line length or BRKVOL_E_FORMAT. */
int brkvol_recovery_line(const char *text, size_t len, unsigned line, char out[BRKVOL_RECOVERY_LINE]);

/* ---- Data units ---- */
uint64_t brkvol_units(const brkvol_header *h);

#ifdef __cplusplus
}
#endif

#endif
