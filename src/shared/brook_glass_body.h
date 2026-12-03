#ifndef BROOK_GLASS_BODY_H
#define BROOK_GLASS_BODY_H

#include <stdint.h>

/* (operation, version, window, incarnation, flags, 0). Only the owner of the
 * matching live window can set material or obtain its effective status. */
#define BROOK_SYS_WM_GLASS_BODY 0xB2E
#define BROOK_GLASS_BODY_VERSION 1u
#define BROOK_GLASS_BODY_SET 0u
#define BROOK_GLASS_BODY_STATUS 1u

#define BROOK_GLASS_BODY_MATERIAL 1u
#define BROOK_GLASS_BODY_RAIN 2u
#define BROOK_GLASS_BODY_FLAGS (BROOK_GLASS_BODY_MATERIAL | BROOK_GLASS_BODY_RAIN)

#define BROOK_GLASS_BODY_NONE 0u
#define BROOK_GLASS_BODY_OPAQUE 1u
#define BROOK_GLASS_BODY_EFFECTIVE 2u

static inline int brook_glass_body_flags_valid(uint64_t flags)
{
    return flags == 0 || flags == BROOK_GLASS_BODY_MATERIAL || flags == BROOK_GLASS_BODY_FLAGS;
}

#endif
