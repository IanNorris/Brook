#pragma once
#include <stdint.h>

namespace brook {
// Permanent read-only seals on block device byte ranges (until reboot).
// Pure state: the caller serializes every call with the write admission lock.
// A seal on a partition is recorded once per device in its ancestry (the
// partition itself and each parent at the partition's physical offset), so a
// write through any alias overlapping the range is refused. Seals are never
// removed, so no later caller can reopen a sealed range.
struct BlockReadOnlySeal { uintptr_t device = 0; uint64_t start = 0, length = 0; };
class BlockReadOnlySeals {
public:
    // Removable volumes seal each disk and partition (volumes.cpp); hot-plug
    // adds a few entries per insertion and seals are never removed.
    static constexpr uint32_t Capacity = 256;
private:
    BlockReadOnlySeal seals_[Capacity]{};
    uint32_t count_ = 0;
    static bool Overlaps(const BlockReadOnlySeal& seal, uintptr_t device, uint64_t start, uint64_t length) {
        if (seal.device != device) return false;
        // Treat a wrapping request as reaching the end of the device.
        const uint64_t end = start > ~uint64_t{0} - length ? ~uint64_t{0} : start + length;
        const uint64_t sealEnd = seal.start > ~uint64_t{0} - seal.length ? ~uint64_t{0} : seal.start + seal.length;
        return start < sealEnd && seal.start < end;
    }
public:
    // Install all entries or none. Duplicates of an existing seal are free.
    bool Install(const BlockReadOnlySeal* requested, uint32_t count) {
        if (!requested || !count) return false;
        uint32_t fresh = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (!requested[i].device || !requested[i].length) return false;
            if (!Contains(requested[i])) ++fresh;
        }
        if (fresh > Capacity - count_) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (!Contains(requested[i])) seals_[count_++] = requested[i];
        return true;
    }
    bool Contains(const BlockReadOnlySeal& seal) const {
        for (uint32_t i = 0; i < count_; ++i)
            if (seals_[i].device == seal.device && seals_[i].start <= seal.start &&
                seal.length <= seals_[i].length && seal.start - seals_[i].start <= seals_[i].length - seal.length)
                return true;
        return false;
    }
    // Zero-length requests (flush-like) are always allowed.
    bool AllowWrite(uintptr_t device, uint64_t start, uint64_t length) const {
        if (!length) return true;
        for (uint32_t i = 0; i < count_; ++i) if (Overlaps(seals_[i], device, start, length)) return false;
        return true;
    }
    uint32_t Count() const { return count_; }
};
} // namespace brook
