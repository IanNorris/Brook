#pragma once
#include <stdint.h>

namespace brook {

struct NvGlassCaptureStamp {
    uint64_t order = 0, epoch = 0, tick = 0, session = 0;
    bool Eligible(uint64_t currentSession, uint64_t protection) const {
        return order && epoch && session == currentSession && !protection;
    }
};

// Serialize a provider's direct-scanout offer with CE reads. Keeping a
// PRIME ref alone would let the provider overwrite its released offer.
struct NvGlassDirectCaptureHold {
    uint32_t head = 0;
    int8_t slot = -1;
    bool quarantined = false;

    bool Holds(uint32_t output, int8_t candidate) const {
        return slot >= 0 && output == head && candidate == slot;
    }
    bool Begin(uint32_t output, int8_t candidate) {
        if (slot >= 0 || candidate < 0) return false;
        head=output;
        slot=candidate;
        return true;
    }
    void Retired(int result) {
        if (slot < 0 || quarantined || !result) return;
        if (result < 0) quarantined=true;
        else slot=-1;
    }
};

template <unsigned Slots>
struct NvGlassCaptureHistory {
    NvGlassCaptureStamp slots[Slots]{};
    uint64_t serial = 0;

    void Invalidate(unsigned slot) { slots[slot] = {}; }
    void Reset() { for (auto& slot : slots) slot = {}; }
    void Completed(unsigned slot, uint64_t epoch, uint64_t tick,
                   uint64_t session, uint64_t currentSession, uint64_t protection) {
        if (session != currentSession || protection || !epoch || serial == ~uint64_t{0}) return;
        slots[slot] = {++serial, epoch, tick, session};
    }
    int8_t Front(int8_t slot, unsigned count, uint64_t epoch,
                 uint64_t session, uint64_t protection) const {
        if (count > Slots || slot < 0 || unsigned(slot) >= count) return -1;
        const auto& stamp = slots[slot];
        return stamp.epoch == epoch && stamp.Eligible(session, protection) ? slot : -1;
    }
    int8_t Newest(unsigned count, uint64_t session, uint64_t protection) const {
        if (count > Slots) return -1;
        int8_t chosen = -1;
        for (unsigned i = 0; i < count; ++i) {
            const auto& slot = slots[i];
            if (slot.Eligible(session, protection) &&
                (chosen < 0 || slot.order > slots[chosen].order))
                chosen = static_cast<int8_t>(i);
        }
        return chosen;
    }
};

} // namespace brook
