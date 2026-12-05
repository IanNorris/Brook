#pragma once
#include <stdint.h>

namespace brook {

// One bounded round of a TLB-shootdown initiator's wait. At the end of a round
// the initiator re-evaluates its targets (forgive the ones that left the target
// address space, re-IPI the rest) and starts another; it never gives up on a
// CPU that may still hold a stale entry.
//
// The bound is elapsed time on the stable clock. It used to be 10,000,000
// `pause` iterations, documented as "~10 ms" but measured on hardware as more
// than 227 ms, so a lost IPI or a target that had switched away was noticed a
// quarter of a second late, with interrupts off. The clock is sampled every
// ClockStride iterations; if it cannot be read (no kvmclock and no selected
// TSC) the old iteration bound still ends the round.
class TlbAckRound {
    uint64_t bound_, start_, spins_ = 0;
public:
    static constexpr uint64_t BoundNs = 10000000;       // 10 ms
    static constexpr uint64_t ClockStride = 64;         // pause iterations per clock read
    static constexpr uint64_t FallbackSpins = 10000000; // clockless bound

    // `now` is a stable-clock sample in ns, 0 if the clock is unavailable.
    explicit TlbAckRound(uint64_t now, uint64_t boundNs = BoundNs) : bound_(boundNs), start_(now) {}

    void Restart(uint64_t now) { start_ = now; spins_ = 0; }

    // Call once per pause iteration. `clock()` returns ns or 0. True when the
    // round has run for the bound.
    template<class Clock>
    bool Expired(Clock&& clock)
    {
        ++spins_;
        if (spins_ >= FallbackSpins) return true;
        if (spins_ % ClockStride) return false;
        const uint64_t now = clock();
        if (!now) return false;
        // The clock appeared mid-round, or a sample from another CPU preceded
        // the start by the bounded cross-CPU offset: measure from here.
        if (!start_ || now < start_) { start_ = now; return false; }
        return now - start_ >= bound_;
    }
    uint64_t Spins() const { return spins_; }
};

} // namespace brook
