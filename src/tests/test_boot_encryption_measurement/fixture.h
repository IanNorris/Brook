#pragma once

#include <Uefi.h>

typedef struct {
    EFI_BOOT_SERVICES bs;
    unsigned located, extended, submitted;
    UINT32 banks;
    BOOLEAN present, legacyLogOnly;
    EFI_STATUS locateResult, extendResult, capResult;
    // Non-zero: every command other than PCR_Read fails with this status
    // (counted in refused); zero keeps the PCR_Read-only assertion.
    EFI_STATUS otherResult;
    unsigned refused;
    UINT8 data[48];
    UINT64 size;
} Tcg2Fixture;

#ifdef __cplusplus
extern "C" {
#endif
void AttachTcg2Fixture(Tcg2Fixture* fixture);
#ifdef __cplusplus
}
#endif
