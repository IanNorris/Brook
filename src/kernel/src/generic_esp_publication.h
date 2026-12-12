#pragma once
#include "../../shared/update/generic_esp_publish.h"
#include "generic_running_pair.h"

namespace brook::install_boot::esp_update {

struct StagePayload { Buffer kernel, capsule, manifest; };
struct TrustedPublication {
    Publication publication{PublishStatus::Refused};
    RunningPairMatch slotA = RunningPairMatch::Unavailable;
    RunningPairMatch slotB = RunningPairMatch::Unavailable;
};

struct PublicationAdmission {
    bool (*current)(void*);
    bool (*start)(void*);
    void* context;
};

struct TrustedEspStatus {
    bool readable = false;
    Slots slots{};
    Slot running = Slot::None;
    uint8_t slotAManifest[32]{}, slotBManifest[32]{};
    RunningPairMatch slotA = RunningPairMatch::Unavailable;
    RunningPairMatch slotB = RunningPairMatch::Unavailable;
};

bool GenericEspPublicationConfigured();
bool ValidateGenericEspManifest(Buffer, uint64_t kernelBytes, uint64_t capsuleBytes);
uint8_t GenericEspFreeDrive();
TrustedEspStatus ReadGenericEspStatus(uint8_t drive);
// Input stays resident through signature checking. Revalidate the policy just
// before opening the private writer, then consume admission before publication.
TrustedPublication StageGenericEsp(uint8_t drive, StagePayload, PublicationAdmission);
TrustedPublication ConfirmGenericEsp(uint8_t drive, const BootGuardSlot&, PublicationAdmission);

} // namespace brook::install_boot::esp_update
