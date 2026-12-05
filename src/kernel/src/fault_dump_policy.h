#pragma once
#include <stdint.h>

namespace brook {

// Fixed-window admission for one stream of fault diagnostics, with a count of
// what the window refused. The count is handed out once, with the first
// admission of the next window, so a storm leaves one "suppressed" record
// instead of a line per fault. Not internally synchronised.
struct FaultRateWindow {
    uint64_t identity = 0, start = 0;
    uint32_t count = 0, suppressed = 0;

    struct Decision {
        bool admitted;
        uint32_t suppressedBefore; // refused in this stream's previous window
    };

    // `id` names the owner of the stream (a process incarnation). A new owner
    // starts clean: the previous owner's refusals are not attributed to it.
    Decision Admit(uint64_t id, uint64_t now, uint32_t burst, uint64_t window)
    {
        uint32_t report = 0;
        if (identity != id) {
            *this = FaultRateWindow{id, now, 0, 0};
        } else if (now - start >= window) {
            report = suppressed;
            start = now;
            count = 0;
            suppressed = 0;
        }
        if (count < burst) {
            ++count;
            return {true, report};
        }
        // Only a zero burst reaches here with a report in hand; keep it pending.
        const uint64_t total = uint64_t{suppressed} + report + 1;
        suppressed = total > ~uint32_t{0} ? ~uint32_t{0} : static_cast<uint32_t>(total);
        return {false, 0};
    }
};

// Defaults for user-fault diagnostics (see fault_signal_log.cpp).
struct FaultDumpLimits {
    // FAULT_SIG / FAULT_SIG_IMAGE pairs per thread group.
    static constexpr uint32_t SignalBurst = 4;
    // Compact fatal summaries, machine-wide: a crash loop cannot fill the tail.
    static constexpr uint32_t FatalBurst = 8;
    static constexpr uint64_t WindowMs = 1000;
};

} // namespace brook
