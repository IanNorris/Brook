#pragma once

#include <stdint.h>

namespace brook {

inline constexpr uint16_t BootInstallPolicyVersion = 1;
inline constexpr unsigned BootInstallMaxOperators = 2;

enum class BootInstallScheduler : uint8_t { Eevdf = 1, Rr = 2 };

// Configuration data only. The kernel decides whether to admit operators and
// enables the requested scheduler only after its usual module checks.
struct BootInstallPolicy {
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    BootInstallScheduler scheduler;
    uint8_t operatorCount;
    uint8_t reserved[6];
    uint8_t operatorKeys[BootInstallMaxOperators][32];
};
static_assert(sizeof(BootInstallPolicy) == 80);
static_assert(__builtin_offsetof(BootInstallPolicy, operatorKeys) == 16);

constexpr bool BootInstallPolicyValid(const BootInstallPolicy& policy) {
    if (policy.version != BootInstallPolicyVersion || policy.size != sizeof(policy) || policy.flags ||
        policy.operatorCount > BootInstallMaxOperators ||
        (policy.scheduler != BootInstallScheduler::Eevdf && policy.scheduler != BootInstallScheduler::Rr))
        return false;
    for (uint8_t reserved : policy.reserved)
        if (reserved) return false;
    for (unsigned i = 0; i < BootInstallMaxOperators; ++i) {
        uint8_t present = 0;
        for (uint8_t byte : policy.operatorKeys[i]) present |= byte;
        const bool listed = i < policy.operatorCount;
        if (listed != (present != 0)) return false;
    }
    if (policy.operatorCount == 2) {
        uint8_t differ = 0;
        for (unsigned i = 0; i < sizeof(policy.operatorKeys[0]); ++i)
            differ |= policy.operatorKeys[0][i] ^ policy.operatorKeys[1][i];
        if (!differ) return false;
    }
    return true;
}

} // namespace brook
