#pragma once
#include <stdint.h>

namespace brook {

struct NvGlassCaptureStamp {
    uint64_t order = 0, epoch = 0, tick = 0, session = 0;
    bool Eligible(uint64_t currentSession, uint64_t protection) const {
        return order && epoch && session == currentSession && !protection;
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
