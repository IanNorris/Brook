#pragma once

#include <stdint.h>

namespace brook {

class RtxPairingWorkerLease {
    static constexpr uint64_t Retired = uint64_t{1} << 63;
    uint64_t owner_ = 0;

public:
    // Only the controller of the exact unpublished verified worker may arm
    // this lease, before the worker first becomes runnable.
    bool Arm(uint64_t incarnation)
    {
        uint64_t previous = __atomic_load_n(&owner_, __ATOMIC_ACQUIRE);
        if (!incarnation || incarnation >= Retired || (previous && !(previous & Retired)) ||
            (previous & ~Retired) >= incarnation)
            return false;
        return __atomic_compare_exchange_n(&owner_, &previous, incarnation,
            false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }

    uint64_t Owner() const
    {
        const uint64_t state = __atomic_load_n(&owner_, __ATOMIC_ACQUIRE);
        return state & Retired ? 0 : state;
    }
    bool Current(uint64_t incarnation) const { return incarnation && Owner() == incarnation; }
    bool SensitiveHistory() const { return __atomic_load_n(&owner_, __ATOMIC_ACQUIRE) != 0; }

    // Exec and terminal hooks can run with interrupts disabled. They only
    // fence dispatch here; the controller retires resources in normal context.
    void Retire(uint64_t incarnation)
    {
        if (!Current(incarnation)) return;
        const uint64_t retired = incarnation | Retired;
        __atomic_compare_exchange_n(&owner_, &incarnation, retired,
            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
};

inline RtxPairingWorkerLease g_rtxPairingWorkerLease;

} // namespace brook
