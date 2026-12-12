#pragma once

#include <Uefi.h>

#ifdef __cplusplus
extern "C" {
#endif

struct tdEFI_TCG2_PROTOCOL;
struct tdEFI_TCG2_PROTOCOL* BootTcg2Find(EFI_BOOT_SERVICES* bs);
int BootTcg2Sha256Active(struct tdEFI_TCG2_PROTOCOL* tpm);
int BootTcg2ExtendPcr12(struct tdEFI_TCG2_PROTOCOL* tpm, const UINT8* payload, UINTN bytes);
int BootTcg2Submit(struct tdEFI_TCG2_PROTOCOL* tpm, const UINT8* command, UINT32 commandBytes,
                   UINT8* response, UINT32 capacity);
// SubmitCommand status (EFI_NOT_READY when the protocol is missing), for diagnostics.
EFI_STATUS BootTcg2SubmitStatus(struct tdEFI_TCG2_PROTOCOL* tpm, const UINT8* command, UINT32 commandBytes,
                                UINT8* response, UINT32 capacity);

#ifdef __cplusplus
}
#endif
