#pragma once

#include "device.h"

namespace brook {

// The USB system session holds the parent for the life of the checked mount.
// Its worker must still pass a fresh write-fence check before using /nix.
class UsbSystemPairingBacking {
public:
    void PublishChecked(Device* parent, uint64_t mountPublication)
    {
        __atomic_store_n(&publication_, mountPublication, __ATOMIC_RELAXED);
        __atomic_store_n(&parent_, mountPublication ? parent : nullptr, __ATOMIC_RELEASE);
    }

    bool MatchesMount(uint64_t publication) const
    {
        return publication && __atomic_load_n(&parent_, __ATOMIC_ACQUIRE) &&
               publication == __atomic_load_n(&publication_, __ATOMIC_RELAXED);
    }

    // Nonzero only while a checked mount is published. Paired bridge policy
    // is scoped to this exact publication for the rest of the boot.
    uint64_t Publication() const
    {
        return __atomic_load_n(&parent_, __ATOMIC_ACQUIRE) ?
            __atomic_load_n(&publication_, __ATOMIC_RELAXED) : 0;
    }

    bool Available(bool schedulerRunning, bool launchAllowed, bool windowOpen,
                   bool uncertain, bool finalAttempted) const
    {
        if (!schedulerRunning || !launchAllowed || !windowOpen || uncertain || finalAttempted)
            return false;
        auto* parent = __atomic_load_n(&parent_, __ATOMIC_ACQUIRE);
        return parent && parent->ops && parent->ops->ioctl &&
               parent->ops->ioctl(parent, DEVICE_IOCTL_WRITE_FENCED, nullptr) == 0;
    }

private:
    Device* parent_ = nullptr;
    uint64_t publication_ = 0;
};

} // namespace brook
