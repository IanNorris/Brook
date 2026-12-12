/* Cross-check: the kernel's vendored Monocypher Argon2id must reproduce the
 * BRKVOL1 passphrase factor computed by pyca/OpenSSL in the prototype.
 * usage: argon2_monocypher_check PASS SALT_HEX AD_HEX M_KIB T P  -> hex digest */
#include "monocypher.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t unhex(const char *s, uint8_t *out, size_t max)
{
    size_t n = strlen(s) / 2;
    if (n > max) exit(2);
    for (size_t i = 0; i < n; ++i) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) exit(2);
        out[i] = (uint8_t)v;
    }
    return n;
}

int main(int argc, char **argv)
{
    if (argc != 7) return 2;
    uint8_t salt[64], ad[128], hash[32];
    const uint32_t salt_n = (uint32_t)unhex(argv[2], salt, sizeof salt);
    const uint32_t ad_n = (uint32_t)unhex(argv[3], ad, sizeof ad);
    const crypto_argon2_config config = {CRYPTO_ARGON2_ID, (uint32_t)atoi(argv[4]),
                                         (uint32_t)atoi(argv[5]), (uint32_t)atoi(argv[6])};
    const crypto_argon2_inputs inputs = {(const uint8_t *)argv[1], salt,
                                         (uint32_t)strlen(argv[1]), salt_n};
    const crypto_argon2_extras extras = {NULL, ad, 0, ad_n};
    void *work = malloc((size_t)config.nb_blocks * 1024);
    if (!work) return 3;
    crypto_argon2(hash, sizeof hash, work, config, inputs, extras);
    free(work);
    for (unsigned i = 0; i < sizeof hash; ++i) printf("%02x", hash[i]);
    printf("\n");
    return 0;
}
