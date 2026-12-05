#pragma once

#include "../update/install_volume_access.h"
#include "boot_install_volumes.h"

namespace brook {

inline constexpr uint16_t BootInstallAccessVersion = 1;

struct BootInstallAccess {
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    install_boot::AccessPolicy policy;
    uint8_t reserved[3];
};
static_assert(sizeof(install_boot::AccessUuids) == 129);
static_assert(sizeof(install_boot::AccessPolicy) == 389);
static_assert(sizeof(BootInstallAccess) == 400);
static_assert(__builtin_offsetof(BootInstallAccess, policy) == 8);
static_assert(__builtin_offsetof(BootInstallAccess, reserved) == 397);

constexpr bool BootInstallAccessListValid(const install_boot::AccessUuids& list) {
    using namespace install_boot;
    if (list.count > MaxAccessUuids) return false;
    for (unsigned i = 0; i < MaxAccessUuids; ++i) {
        const bool listed = i < list.count;
        const bool nonzero = !(list.uuids[i] == PartUuid{});
        if (listed != nonzero) return false;
        for (unsigned j = 0; listed && j < i; ++j)
            if (list.uuids[i] == list.uuids[j]) return false;
    }
    return true;
}

constexpr bool BootInstallAccessValid(const BootInstallAccess& access,
                                      const BootInstallVolumes& volumes) {
    using namespace install_boot;
    const auto& policy = access.policy;
    if (access.version != BootInstallAccessVersion || access.size != sizeof(access) || access.flags ||
        policy.hasWrite > 1 || (!policy.hasWrite && policy.write.count) ||
        (policy.removable != VolumeMode::None && policy.removable != VolumeMode::ReadOnly &&
         policy.removable != VolumeMode::Write) ||
        !BootInstallAccessListValid(policy.none) || !BootInstallAccessListValid(policy.readOnly) ||
        !BootInstallAccessListValid(policy.write)) return false;
    for (const auto byte : access.reserved)
        if (byte) return false;
    PartUuid esp{}, data{};
    for (unsigned i = 0; i < sizeof(esp.bytes); ++i) {
        esp.bytes[i] = volumes.espPartUuid[i];
        data.bytes[i] = volumes.dataPartUuid[i];
    }
    if (Contains(policy.none, esp) || Contains(policy.readOnly, esp)) return false;
    if (volumes.dataMatch == BootInstallDataMatch::PartUuid &&
        (Contains(policy.none, data) || Contains(policy.readOnly, data))) return false;
    return true;
}

} // namespace brook
