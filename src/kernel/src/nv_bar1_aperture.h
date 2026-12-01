#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook::nvbar1 {

constexpr uint64_t kSlotBytes = 64 * 1024;

// The caller serializes lookups and holds the backing's lifetime reference
// from publication until CPU aliases have been revoked and the BAR PTE retired.
template <size_t Capacity>
class ApertureSlots {
public:
    static constexpr size_t Invalid = Capacity;

    struct Slot {
        const void* backing;
        uint64_t vram;
        size_t older;
        size_t newer;
        bool quarantined;
    };

    bool Initialize(size_t count) {
        if (count_ || !count || count > Capacity) return false;
        count_ = count;
        oldest_ = 0;
        newest_ = count - 1;
        for (size_t i = 0; i < count; ++i)
            slots_[i] = {nullptr, 0, i ? i - 1 : Invalid, i + 1 < count ? i + 1 : Invalid, false};
        return true;
    }

    size_t Find(const void* backing, uint64_t vram) {
        if (!backing) return Invalid;
        for (size_t i = 0; i < count_; ++i) {
            Slot& slot = slots_[i];
            if (!slot.quarantined && slot.backing == backing && slot.vram == vram) {
                Promote(i);
                return i;
            }
        }
        return Invalid;
    }

    size_t Candidate() const { return oldest_; }
    size_t Newer(size_t index) const { return slots_[index].newer; }
    const Slot& Get(size_t index) const { return slots_[index]; }

    // Only after the CPU TLB and GPU BAR translations no longer name the
    // victim may the caller discard its reference or publish a replacement.
    bool Install(size_t index, const void* backing, uint64_t vram) {
        if (index >= count_ || slots_[index].quarantined ||
            !backing || (vram & (kSlotBytes - 1))) return false;
        slots_[index].backing = backing;
        slots_[index].vram = vram;
        Promote(index);
        return true;
    }

    void Vacate(size_t index) {
        if (index >= count_ || slots_[index].quarantined) return;
        slots_[index].backing = nullptr;
        slots_[index].vram = 0;
        if (index == oldest_) return;
        Unlink(index);
        slots_[index].older = Invalid;
        slots_[index].newer = oldest_;
        slots_[oldest_].older = index;
        oldest_ = index;
    }

    // A failed revoke retains the old backing and permanently removes the
    // address from circulation. A subsequent miss can try another slot.
    void Quarantine(size_t index) {
        if (index >= count_ || slots_[index].quarantined) return;
        Unlink(index);
        slots_[index].quarantined = true;
    }

private:
    void Unlink(size_t index) {
        const Slot& slot = slots_[index];
        if (slot.older == Invalid) oldest_ = slot.newer;
        else slots_[slot.older].newer = slot.newer;
        if (slot.newer == Invalid) newest_ = slot.older;
        else slots_[slot.newer].older = slot.older;
    }

    void Promote(size_t index) {
        if (index == newest_) return;
        Unlink(index);
        slots_[index].older = newest_;
        slots_[index].newer = Invalid;
        slots_[newest_].newer = index;
        newest_ = index;
    }

    Slot slots_[Capacity]{};
    size_t count_ = 0;
    size_t oldest_ = Invalid;
    size_t newest_ = Invalid;
};

} // namespace brook::nvbar1
