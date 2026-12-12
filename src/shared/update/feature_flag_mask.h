#pragma once
// A set of feature flag indices sized by the registry (kFlagCount), for the
// in-memory admission/change bookkeeping of one running kernel. Indices are
// never persisted or sent across a version boundary: the signed override
// records, the journal and the boot handoff are keyed by flag name, and the
// Settings API resolves names (BROOK_FEATURE_LOOKUP / REQUEST_NAMED). There
// is no 64-flag ceiling. Host-tested in src/tests/test_feature_flags.
#include "feature_flags.h"

namespace brook::features {

template<BrookUpdateSize Bits>
class FlagSet {
public:
    static constexpr BrookUpdateSize Words = Bits ? (Bits + 63) / 64 : 1;

    constexpr FlagSet() = default;
    static constexpr FlagSet Only(BrookUpdateSize index) {
        FlagSet mask;
        mask.Set(index);
        return mask;
    }

    constexpr void Set(BrookUpdateSize index) {
        if (index < Bits) words_[index / 64] |= uint64_t{1} << (index % 64);
    }
    constexpr void Clear(BrookUpdateSize index) {
        if (index < Bits) words_[index / 64] &= ~(uint64_t{1} << (index % 64));
    }
    constexpr bool Test(BrookUpdateSize index) const {
        return index < Bits && (words_[index / 64] >> (index % 64)) & 1;
    }
    constexpr bool Any() const {
        for (auto word : words_) if (word) return true;
        return false;
    }
    constexpr explicit operator bool() const { return Any(); }
    constexpr BrookUpdateSize Count() const {
        BrookUpdateSize n = 0;
        for (auto word : words_) for (; word; word &= word - 1) ++n;
        return n;
    }
    // The lowest set index, or Bits when empty.
    constexpr BrookUpdateSize First() const {
        for (BrookUpdateSize i = 0; i < Bits; ++i) if (Test(i)) return i;
        return Bits;
    }
    // Every index in `other` is also in this set.
    constexpr bool Contains(const FlagSet& other) const {
        for (BrookUpdateSize w = 0; w < Words; ++w)
            if ((words_[w] & other.words_[w]) != other.words_[w]) return false;
        return true;
    }

    constexpr FlagSet& operator|=(const FlagSet& other) {
        for (BrookUpdateSize w = 0; w < Words; ++w) words_[w] |= other.words_[w];
        return *this;
    }
    constexpr FlagSet& operator&=(const FlagSet& other) {
        for (BrookUpdateSize w = 0; w < Words; ++w) words_[w] &= other.words_[w];
        return *this;
    }
    friend constexpr FlagSet operator|(FlagSet a, const FlagSet& b) { return a |= b; }
    friend constexpr FlagSet operator&(FlagSet a, const FlagSet& b) { return a &= b; }
    friend constexpr bool operator==(const FlagSet& a, const FlagSet& b) {
        for (BrookUpdateSize w = 0; w < Words; ++w) if (a.words_[w] != b.words_[w]) return false;
        return true;
    }
    friend constexpr bool operator!=(const FlagSet& a, const FlagSet& b) { return !(a == b); }

    // Lock-free publication for one writer bit at a time (kernel admissions).
    void AtomicSet(BrookUpdateSize index) {
        if (index < Bits)
            __atomic_fetch_or(&words_[index / 64], uint64_t{1} << (index % 64), __ATOMIC_RELEASE);
    }
    FlagSet AtomicLoad() const {
        FlagSet copy;
        for (BrookUpdateSize w = 0; w < Words; ++w) copy.words_[w] = __atomic_load_n(&words_[w], __ATOMIC_ACQUIRE);
        return copy;
    }

private:
    uint64_t words_[Words]{};
};

using AdmissionMask = FlagSet<kFlagCount>;

} // namespace brook::features
