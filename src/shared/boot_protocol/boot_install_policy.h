#pragma once

#include <stdint.h>

namespace brook {

inline constexpr uint16_t BootInstallPolicyVersion = 1;
inline constexpr uint16_t BootInstallRecoveryLogVersion = 1;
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

struct BootInstallRecoveryLog {
    uint16_t version, size;
    uint8_t operatorCount;
    uint8_t reserved[3];
    uint8_t operatorKeys[BootInstallMaxOperators][32];
};
static_assert(sizeof(BootInstallRecoveryLog) == 72);
static_assert(__builtin_offsetof(BootInstallRecoveryLog, operatorKeys) == 8);

constexpr bool BootInstallOperatorKeysValid(unsigned count,
                                            const uint8_t (&keys)[BootInstallMaxOperators][32]) {
    if (count > BootInstallMaxOperators) return false;
    for (unsigned i = 0; i < BootInstallMaxOperators; ++i) {
        uint8_t present = 0;
        for (uint8_t byte : keys[i]) present |= byte;
        if ((i < count) != (present != 0)) return false;
    }
    if (count == 2) {
        uint8_t differ = 0;
        for (unsigned i = 0; i < sizeof(keys[0]); ++i)
            differ |= keys[0][i] ^ keys[1][i];
        if (!differ) return false;
    }
    return true;
}

constexpr bool BootInstallPolicyValid(const BootInstallPolicy& policy) {
    if (policy.version != BootInstallPolicyVersion || policy.size != sizeof(policy) || policy.flags ||
        (policy.scheduler != BootInstallScheduler::Eevdf && policy.scheduler != BootInstallScheduler::Rr))
        return false;
    for (uint8_t reserved : policy.reserved)
        if (reserved) return false;
    return BootInstallOperatorKeysValid(policy.operatorCount, policy.operatorKeys);
}

constexpr bool BootInstallRecoveryLogValid(const BootInstallRecoveryLog& recovery) {
    return recovery.version == BootInstallRecoveryLogVersion && recovery.size == sizeof(recovery) &&
           recovery.operatorCount && !recovery.reserved[0] && !recovery.reserved[1] &&
           !recovery.reserved[2] &&
           BootInstallOperatorKeysValid(recovery.operatorCount, recovery.operatorKeys);
}

} // namespace brook
