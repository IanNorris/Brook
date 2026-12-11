#pragma once
#include "../../shared/update/generic_esp_publish.h"

namespace brook {
struct Device;
namespace install_boot::esp_update {

// Kernel-only. The caller supplies the authenticated pair, independently
// verified running identity and immutable storage for this synchronous call.
Publication StageGenericEsp(uint8_t drive, Device* esp, uint64_t epoch, const Candidate&,
                            const RunningSite&, const VerifiedSite& confirmed, Scratch&);
Publication ConfirmGenericEsp(uint8_t drive, Device* esp, uint64_t epoch, const VerifiedSite&,
                              const RunningSite&, const BootGuardSlot&, Scratch&);
} // namespace install_boot::esp_update
} // namespace brook
