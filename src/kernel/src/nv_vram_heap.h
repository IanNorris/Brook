#pragma once
// GSP-RM owns its reserved regions. Brook explicitly admits the client regions
// it can use. The caller serialises admission, allocation and release.
#include <stdint.h>

namespace brook::nvdrm {

class VramHeap {
public:
    static constexpr uint64_t kGranule = 64ull << 10;
    static constexpr uint32_t kMaxExtents = 2048;  // legacy API constant
    static constexpr uint32_t kMaxRanges = 32;
    static constexpr uint64_t kMaxBytes = 128ull << 30;

    // [lo, hi) is rounded inwards to granules. Init(0, 0) resets an empty pool.
    void Init(uint64_t lo, uint64_t hi) {
        for (uint32_t word = 0; word < (granules_ + 63) / 64; ++word) occupied_[word] = 0;
        ranges_ = granules_ = used_ = 0;
        AddRange(lo, hi);
    }

    // Admit a disjoint region. Adjacent admissions remain separate placement
    // domains so that BOs never span boundaries defined by the caller.
    bool AddRange(uint64_t lo, uint64_t hi) {
        if (!RoundUp(lo, kGranule, &lo)) return false;
        hi &= ~(kGranule - 1);
        if (lo >= hi || ranges_ == kMaxRanges) return false;
        const uint64_t count = (hi - lo) / kGranule;
        if (count > kMaxGranules - granules_) return false;

        uint32_t i = 0;
        while (i < ranges_ && range_[i].lo < lo) ++i;
        if ((i && range_[i - 1].hi > lo) || (i < ranges_ && range_[i].lo < hi)) return false;
        for (uint32_t j = ranges_; j > i; --j) range_[j] = range_[j - 1];
        range_[i] = {lo, hi, granules_};
        ++ranges_;
        granules_ += static_cast<uint32_t>(count);
        return true;
    }

    uint64_t Lo() const { return ranges_ ? range_[0].lo : 0; }
    uint64_t Hi() const { return ranges_ ? range_[ranges_ - 1].hi : 0; }
    uint64_t Total() const { return uint64_t(granules_) * kGranule; }
    uint64_t Used() const { return uint64_t(used_) * kGranule; }
    uint64_t Free() const { return Total() - Used(); }

    // Tests admission independently of current occupancy.
    bool Contains(uint64_t lo, uint64_t hi) const { return FindRange(lo, hi) != nullptr; }

    uint32_t Extents() const {
        uint32_t count = 0;
        ForEachFree(0, kAllBits, 1, [&](const Range&, uint32_t, uint32_t) {
            ++count;
            return 1u;
        });
        return count;
    }

    uint64_t LargestFree(uint64_t align = kGranule, uint64_t lo = 0, uint64_t hi = kAllBits) const {
        if (!NormalizeAlignment(&align)) return 0;
        uint64_t largest = 0;
        ForEachFree(lo, hi, 1, [&](const Range& range, uint32_t first, uint32_t last) {
            uint64_t base;
            const uint64_t end = Address(range, last);
            if (RoundUp(Address(range, first), align, &base) && base < end && end - base > largest)
                largest = end - base;
            return static_cast<uint32_t>(largest / kGranule) + 1;
        });
        return largest;
    }

    // Take a fixed extent without rounding its size or base.
    bool Take(uint64_t base, uint64_t bytes) {
        if ((bytes & (kGranule - 1)) || !ValidSpan(base, bytes)) return false;
        const Range* range = FindRange(base, base + bytes);
        if (!range) return false;
        const uint32_t first = Index(*range, base), last = Index(*range, base + bytes);
        if (FindBit(first, last, true) != last) return false;
        SetBits(first, last, true);
        return true;
    }

    bool Alloc(uint64_t bytes, uint64_t align, uint64_t* out) {
        return AllocInRange(bytes, align, 0, kAllBits, out);
    }

    // First fit within the half-open placement window, rounded inwards.
    bool AllocInRange(uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi, uint64_t* out) {
        if (!out || !bytes || !RoundUp(bytes, kGranule, &bytes) || !NormalizeAlignment(&align) ||
            !RoundUp(lo, kGranule, &lo)) return false;
        hi &= ~(kGranule - 1);
        if (bytes > Free()) return false;
        const uint32_t granules = static_cast<uint32_t>(bytes / kGranule);
        for (uint32_t i = 0; i < ranges_; ++i) {
            const Range& range = range_[i];
            const uint64_t start = range.lo > lo ? range.lo : lo;
            const uint64_t end = range.hi < hi ? range.hi : hi;
            if (start >= end || bytes > end - start) continue;
            const uint32_t limit = Index(range, end);
            uint32_t next = Index(range, start);
            while ((next = FindBit(next, limit, false, granules)) < limit) {
                uint64_t base;
                if (!RoundUp(Address(range, next), align, &base) || base >= end || bytes > end - base)
                    break;
                const uint32_t first = Index(range, base), last = Index(range, base + bytes);
                const uint32_t occupied = FindBit(first, last, true);
                if (occupied == last) {
                    SetBits(first, last, true);
                    *out = base;
                    return true;
                }
                next = occupied + 1;
            }
        }
        return false;
    }

    // Highest fitting aligned base, for internal allocations that should
    // leave low-address placement windows unfragmented.
    bool AllocHigh(uint64_t bytes, uint64_t align, uint64_t* out) {
        if (!out || !bytes || !RoundUp(bytes, kGranule, &bytes) || !NormalizeAlignment(&align)) return false;
        if (bytes > Free()) return false;
        const uint32_t granules = static_cast<uint32_t>(bytes / kGranule);
        const Range* best = nullptr;
        uint64_t base = 0;
        ForEachFree(0, kAllBits, granules, [&](const Range& range, uint32_t first, uint32_t last) {
            const uint64_t end = Address(range, last);
            const uint64_t start = Address(range, first);
            if (bytes <= end - start) {
                const uint64_t candidate = (end - bytes) & ~(align - 1);
                if (candidate >= start) {
                    best = &range;
                    base = candidate;
                }
            }
            return granules;
        });
        if (!best) return false;
        SetBits(Index(*best, base), Index(*best, base + bytes), true);
        *out = base;
        return true;
    }

    // Free an occupied span in one admitted range. The caller owns the BO
    // record, so partial release is allowed. Release needs no free-list nodes.
    bool Release(uint64_t base, uint64_t bytes) {
        if (!RoundUp(bytes, kGranule, &bytes) || !ValidSpan(base, bytes)) return false;
        const Range* range = FindRange(base, base + bytes);
        if (!range) return false;
        const uint32_t first = Index(*range, base), last = Index(*range, base + bytes);
        if (FindBit(first, last, false) != last) return false;
        SetBits(first, last, false);
        return true;
    }

private:
    static constexpr uint64_t kAllBits = ~uint64_t{0};
    static constexpr uint32_t kMaxGranules = kMaxBytes / kGranule;
    struct Range { uint64_t lo, hi; uint32_t index; };

    static bool RoundUp(uint64_t value, uint64_t align, uint64_t* rounded) {
        const uint64_t padding = (0 - value) & (align - 1);
        if (value > kAllBits - padding) return false;
        *rounded = value + padding;
        return true;
    }

    static bool NormalizeAlignment(uint64_t* align) {
        if (*align < kGranule) *align = kGranule;
        return !(*align & (*align - 1));
    }

    static bool ValidSpan(uint64_t base, uint64_t bytes) {
        return bytes && !(base & (kGranule - 1)) && bytes <= kAllBits - base;
    }

    const Range* FindRange(uint64_t lo, uint64_t hi) const {
        if (lo >= hi) return nullptr;
        for (uint32_t i = 0; i < ranges_ && range_[i].lo <= lo; ++i)
            if (hi <= range_[i].hi) return &range_[i];
        return nullptr;
    }

    static uint32_t Index(const Range& range, uint64_t address) {
        return range.index + static_cast<uint32_t>((address - range.lo) / kGranule);
    }
    static uint64_t Address(const Range& range, uint32_t index) {
        return range.lo + uint64_t(index - range.index) * kGranule;
    }

    // Every eligible start either has the full run within the word or
    // starts in the free tail and might extend into the next word.
    static uint64_t FreeStarts(uint64_t occupied, uint32_t length) {
        if (length == 1 || !occupied) return ~occupied;
        const uint32_t tail = static_cast<uint32_t>(__builtin_clzll(occupied));
        const uint64_t crossing = tail ? kAllBits << (64 - tail) : 0;
        if (length >= 64) return crossing;

        uint64_t runs = ~occupied, starts = kAllBits;
        for (uint32_t step = 1, offset = 0; length; step *= 2) {
            if (length & 1) {
                starts &= runs >> offset;
                offset += step;
            }
            length >>= 1;
            if (length) runs &= runs >> step;
        }
        return starts | crossing;
    }

    uint32_t FindBit(uint32_t first, uint32_t last, bool occupied, uint32_t minRun = 1) const {
        if (first >= last) return last;
        for (uint32_t word = first / 64; word * 64 < last; ++word) {
            const uint64_t state = occupied_[word];
            const uint64_t bits = (occupied ? state : FreeStarts(state, minRun)) &
                                  (kAllBits << (first % 64));
            if (bits) {
                const uint32_t found = word * 64 + static_cast<uint32_t>(__builtin_ctzll(bits));
                return found < last ? found : last;
            }
            first = (word + 1) * 64;
        }
        return last;
    }

    void SetBits(uint32_t first, uint32_t last, bool occupied) {
        const uint32_t count = last - first;
        if (occupied) used_ += count;
        else used_ -= count;
        while (first < last) {
            const uint32_t offset = first % 64;
            const uint32_t remaining = last - first;
            const uint32_t width = remaining < 64 - offset ? remaining : 64 - offset;
            const uint64_t mask = (kAllBits >> (64 - width)) << offset;
            if (occupied) occupied_[first / 64] |= mask;
            else occupied_[first / 64] &= ~mask;
            first += width;
        }
    }

    template <class Visit>
    void ForEachFree(uint64_t lo, uint64_t hi, uint32_t minRun, Visit visit) const {
        if (!RoundUp(lo, kGranule, &lo)) return;
        hi &= ~(kGranule - 1);
        for (uint32_t i = 0; i < ranges_; ++i) {
            const Range& range = range_[i];
            const uint64_t begin = range.lo > lo ? range.lo : lo;
            const uint64_t end = range.hi < hi ? range.hi : hi;
            if (begin >= end) continue;
            const uint32_t limit = Index(range, end);
            uint32_t first = FindBit(Index(range, begin), limit, false, minRun);
            while (first < limit) {
                const uint32_t last = FindBit(first, limit, true);
                minRun = visit(range, first, last);
                first = FindBit(last, limit, false, minRun);
            }
        }
    }

    uint32_t ranges_ = 0, granules_ = 0, used_ = 0;
    Range range_[kMaxRanges] = {};
    uint64_t occupied_[kMaxGranules / 64] = {};
};

}  // namespace brook::nvdrm
