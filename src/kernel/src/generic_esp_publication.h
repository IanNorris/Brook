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

// Trusted synchronous kernel operations. Stage copies these kernel-resident
// buffers before taking the filesystem lock. There is no userspace entry.
TrustedPublication StageGenericEsp(uint8_t drive, StagePayload);
TrustedPublication ConfirmGenericEsp(uint8_t drive, const BootGuardSlot&);

} // namespace brook::install_boot::esp_update
