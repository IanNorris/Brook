#pragma once
#include <stdint.h>

namespace brook::tpm {

constexpr uint64_t ServiceBudgetNs = 1'950'000'000;
constexpr uint64_t LocalityBudgetNs = 750'000'000;
constexpr uint64_t CrbTransitionBudgetNs = 200'000'000;
constexpr uint32_t FrozenClockPolls = 32'768;

struct ElapsedDeadline {
    uint64_t last;
    uint32_t unchanged = 0;
    bool lost = false;

    bool Before(uint64_t now, uint64_t deadline) {
        if (lost) return false;
        if (!now || now < last || (now == last && ++unchanged == FrozenClockPolls)) {
            lost = true;
            return false;
        }
        if (now > last) unchanged = 0;
        last = now;
        return now < deadline;
    }

    uint64_t ForPhase(uint64_t overall, uint64_t maximumNs) const {
        if (last >= overall || overall - last <= maximumNs) return overall;
        return last + maximumNs;
    }
};

class FinalStep {
public:
    bool Seal() { return !__atomic_exchange_n(&sealed_, true, __ATOMIC_ACQ_REL); }
    bool Sealed() const { return __atomic_load_n(&sealed_, __ATOMIC_ACQUIRE); }
private:
    bool sealed_ = false;
};

} // namespace brook::tpm
