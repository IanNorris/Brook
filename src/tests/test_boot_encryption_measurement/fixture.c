#include <assert.h>
#include <string.h>
#undef NULL
#include "fixture.h"
#include <Protocol/Tcg2Protocol.h>

static Tcg2Fixture* active;
static EFI_TCG2_PROTOCOL tpm;

static EFI_STATUS EFIAPI Locate(EFI_GUID* guid, void* registration, void** result)
{
    EFI_GUID expected = EFI_TCG2_PROTOCOL_GUID;
    assert(!registration);
    if (memcmp(guid, &expected, sizeof(expected)) != 0) return EFI_NOT_FOUND;
    ++active->located;
    *result = &tpm;
    return active->locateResult;
}

static EFI_STATUS EFIAPI Capability(EFI_TCG2_PROTOCOL* self, EFI_TCG2_BOOT_SERVICE_CAPABILITY* cap)
{
    assert(self == &tpm && cap->Size == sizeof(*cap));
    cap->StructureVersion = (EFI_TCG2_VERSION){1, 1};
    cap->ProtocolVersion = (EFI_TCG2_VERSION){1, 1};
    cap->TPMPresentFlag = active->present;
    cap->HashAlgorithmBitmap = cap->ActivePcrBanks = EFI_TCG2_BOOT_HASH_ALG_SHA256;
    cap->SupportedEventLogs = active->legacyLogOnly ? EFI_TCG2_EVENT_LOG_FORMAT_TCG_1_2
                                                   : EFI_TCG2_EVENT_LOG_FORMAT_TCG_2;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI ActiveBanks(EFI_TCG2_PROTOCOL* self, UINT32* banks)
{
    assert(self == &tpm);
    *banks = active->banks;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI Extend(EFI_TCG2_PROTOCOL* self, UINT64 flags, EFI_PHYSICAL_ADDRESS address,
                               UINT64 size, EFI_TCG2_EVENT* event)
{
    assert(self == &tpm && flags == 0);
    assert(event->Header.PCRIndex == 12 && event->Header.EventType == 0x0000000d);
    assert(event->Header.HeaderVersion == 1 && event->Header.HeaderSize == 14);
    assert(event->Size == 18 + size && size <= sizeof(active->data));
    const UINT8* payload = (const UINT8*)address;
    const UINT8* log = (const UINT8*)event + 18;
    assert(memcmp(payload, log, size) == 0);
    memcpy(active->data, payload, size);
    active->size = size;
    ++active->extended;
    if (active->extended == 2 && active->capResult != EFI_SUCCESS) return active->capResult;
    return active->extendResult;
}

static EFI_STATUS EFIAPI Submit(EFI_TCG2_PROTOCOL* self, UINT32 bytes, UINT8* input,
                              UINT32 capacity, UINT8* response)
{
    const UINT8 prefix[] = {
        0x80, 1, 0, 0, 0, 130, 0, 0, 0, 0, // successful TPM_ST_NO_SESSIONS
        0, 0, 0, 1, 0, 0, 0, 1, 0, 11, 3, 0x90, 0x10, 0, 0, 0, 0, 3,
    };
    if (active->otherResult && !(bytes == 20 && input[8] == 1 && input[9] == 0x7e)) {
        assert(self == &tpm);
        ++active->refused;
        return active->otherResult;
    }
    assert(self == &tpm && bytes == 20 && input[8] == 1 && input[9] == 0x7e);
    assert(active->extended == 1 && capacity >= 130);
    memset(response, 0, 130);
    memcpy(response, prefix, sizeof(prefix));
    for (unsigned i = 0; i < 3; ++i) response[29 + 34 * i] = 32;
    ++active->submitted;
    return EFI_SUCCESS;
}

void AttachTcg2Fixture(Tcg2Fixture* fixture)
{
    active = fixture;
    fixture->bs.LocateProtocol = Locate;
    fixture->present = TRUE;
    fixture->banks = EFI_TCG2_BOOT_HASH_ALG_SHA256 | EFI_TCG2_BOOT_HASH_ALG_SHA1;
    tpm.GetCapability = Capability;
    tpm.GetActivePcrBanks = ActiveBanks;
    tpm.HashLogExtendEvent = Extend;
    tpm.SubmitCommand = Submit;
}
