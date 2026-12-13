#include "boot_tcg2.h"
// These EDK2 headers contain C field names reserved as C++ keywords.
#include <Protocol/Tcg2Protocol.h>
#include "crypt/crypt_prims.h"

enum { PcrIndex = 12, InitialProgramLoad = 0x0000000d /* EV_IPL */ };

int BootTcg2Sha256Active(EFI_TCG2_PROTOCOL* tpm)
{
    UINT32 active = 0;
    return tpm->GetActivePcrBanks(tpm, &active) == EFI_SUCCESS &&
           (active & EFI_TCG2_BOOT_HASH_ALG_SHA256);
}

EFI_TCG2_PROTOCOL* BootTcg2Find(EFI_BOOT_SERVICES* bs)
{
    EFI_GUID guid = EFI_TCG2_PROTOCOL_GUID;
    void* protocol = NULL;
    if (!bs || !bs->LocateProtocol || bs->LocateProtocol(&guid, NULL, &protocol) != EFI_SUCCESS || !protocol)
        return NULL;
    EFI_TCG2_PROTOCOL* tpm = protocol;
    if (!tpm->GetCapability || !tpm->GetActivePcrBanks || !tpm->HashLogExtendEvent)
        return NULL;

    EFI_TCG2_BOOT_SERVICE_CAPABILITY cap = {0};
    cap.Size = sizeof(cap);
    const UINTN activeBanksEnd = __builtin_offsetof(EFI_TCG2_BOOT_SERVICE_CAPABILITY, ActivePcrBanks) +
                                sizeof(cap.ActivePcrBanks);
    if (tpm->GetCapability(tpm, &cap) != EFI_SUCCESS || cap.Size < activeBanksEnd ||
        cap.StructureVersion.Major != 1 || cap.ProtocolVersion.Major != 1 || !cap.TPMPresentFlag ||
        !(cap.HashAlgorithmBitmap & EFI_TCG2_BOOT_HASH_ALG_SHA256) ||
        !(cap.ActivePcrBanks & EFI_TCG2_BOOT_HASH_ALG_SHA256) ||
        !(cap.SupportedEventLogs & EFI_TCG2_EVENT_LOG_FORMAT_TCG_2) || !BootTcg2Sha256Active(tpm))
        return NULL;
    return tpm;
}

int BootTcg2ExtendPcr12(EFI_TCG2_PROTOCOL* tpm, const UINT8* payload, UINTN bytes)
{
    return BootTcg2ExtendPcr12Status(tpm, payload, bytes) == EFI_SUCCESS;
}

EFI_STATUS BootTcg2ExtendPcr12Status(EFI_TCG2_PROTOCOL* tpm, const UINT8* payload, UINTN bytes)
{
    struct {
        EFI_TCG2_EVENT event;
        UINT8 tail[BROOK_SHA384_BYTES - 1];
    } packet = {0};
    const UINTN prefix = __builtin_offsetof(EFI_TCG2_EVENT, Event);
    if (!bytes || bytes > sizeof(packet) - prefix)
        return EFI_INVALID_PARAMETER;
    EFI_TCG2_EVENT* event = &packet.event;
    event->Size = (UINT32)(prefix + bytes);
    event->Header.HeaderSize = sizeof(event->Header);
    event->Header.HeaderVersion = EFI_TCG2_EVENT_HEADER_VERSION;
    event->Header.PCRIndex = PcrIndex;
    event->Header.EventType = InitialProgramLoad;
    UINT8* log = (UINT8*)&packet + prefix;
    for (UINTN i = 0; i < bytes; ++i) log[i] = payload[i];
    // EFI_VOLUME_FULL can mean the PCR changed while the event was discarded.
    return tpm->HashLogExtendEvent(tpm, 0, (EFI_PHYSICAL_ADDRESS)payload, bytes, event);
}

EFI_STATUS BootTcg2SubmitStatus(EFI_TCG2_PROTOCOL* tpm, const UINT8* command, UINT32 commandBytes,
                                UINT8* response, UINT32 capacity)
{
    if (!tpm || !tpm->SubmitCommand) return EFI_NOT_READY;
    return tpm->SubmitCommand(tpm, commandBytes, (UINT8*)command, capacity, response);
}

int BootTcg2Submit(EFI_TCG2_PROTOCOL* tpm, const UINT8* command, UINT32 commandBytes,
                   UINT8* response, UINT32 capacity)
{
    return BootTcg2SubmitStatus(tpm, command, commandBytes, response, capacity) == EFI_SUCCESS;
}

int BootTcg2EventLog(EFI_TCG2_PROTOCOL* tpm, const UINT8** log, UINT64* lastEntryOffset, int* truncated)
{
    *log = NULL;
    *lastEntryOffset = 0;
    *truncated = 0;
    if (!tpm || !tpm->GetEventLog) return 0;
    EFI_PHYSICAL_ADDRESS location = 0, last = 0;
    BOOLEAN cut = FALSE;
    if (tpm->GetEventLog(tpm, EFI_TCG2_EVENT_LOG_FORMAT_TCG_2, &location, &last, &cut) != EFI_SUCCESS ||
        !location || last < location)
        return 0;
    *log = (const UINT8*)(UINTN)location;
    *lastEntryOffset = last - location;
    *truncated = cut ? 1 : 0;
    return 1;
}
