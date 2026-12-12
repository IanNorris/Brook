#pragma once
#include "payload.h"

#define BROOK_BOOT_COMPRESSED_MAGIC "BRKCMP01"
#define BROOK_BOOT_COMPRESSED_MAGIC_BYTES 8u
#define BROOK_BOOT_COMPRESSED_PREFIX_BYTES 128u

static inline int BrookBootCompressed(const uint8_t* file, BrookUpdateSize bytes) {
    return file && bytes >= BROOK_BOOT_COMPRESSED_MAGIC_BYTES &&
        BrookUpdateEqual(file, (const uint8_t*)BROOK_BOOT_COMPRESSED_MAGIC,
                         BROOK_BOOT_COMPRESSED_MAGIC_BYTES);
}
