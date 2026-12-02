#pragma once
#include <stdint.h>

namespace brook {
// Material hysteresis is independent of the scanout lease. A GPU renderer
// that misses a deadline still owns the desktop under CpuScanoutPolicy.
struct GlassMaterialHold {
    static constexpr uint64_t DurationMs = 2500;
    uint64_t owner = 0, display = 0, lastPresent = 0;

    void Presented(uint64_t newOwner, uint64_t newDisplay, uint64_t now) {
        owner = newOwner;
        display = newDisplay;
        lastPresent = now;
    }
    bool Covers(uint64_t attachedOwner, uint64_t currentDisplay, uint64_t now) const {
        return owner && owner == attachedOwner && display == currentDisplay &&
               now >= lastPresent && now - lastPresent < DurationMs;
    }
    bool Release(uint64_t departing) {
        if (!owner || owner != departing) return false;
        *this = {};
        return true;
    }
};

struct MaterialFlipRate {
    static constexpr uint64_t Seconds = 60;
    struct Bucket { uint64_t second = 0, flips = 0; };
    Bucket buckets[Seconds]{};

    void Note(uint64_t tickMs) {
        const uint64_t second = tickMs / 1000;
        auto& bucket = buckets[second % Seconds];
        if (bucket.second != second) bucket = {second, 0};
        ++bucket.flips;
    }
    // The current second and the preceding 59 complete one-second buckets.
    uint64_t PerMinute(uint64_t tickMs) const {
        const uint64_t second = tickMs / 1000;
        uint64_t total = 0;
        for (const auto& bucket : buckets)
            if (bucket.second <= second && second - bucket.second < Seconds)
                total += bucket.flips;
        return total;
    }
};
}
