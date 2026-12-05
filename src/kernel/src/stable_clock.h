#pragma once
#include <stdint.h>

namespace brook {

// Which source backs the kernel's stable elapsed-nanosecond clock: the clock
// used where a sample must be comparable across CPUs (wake-scan handoff,
// per-CPU timer arrival diagnostics, latency probes).
//
//   Pvclock    KVM guest with the cross-vCPU stable-clock guarantee. Samples
//              are ns since VM start.
//   NativeTsc  Bare metal (or a hypervisor without kvmclock) with an invariant
//              TSC that passed the boot rendezvous (tsc_clock.cpp). Samples are
//              in the ApicTickCount()*1e6 domain. A global published floor makes
//              them non-decreasing across CPUs; the residual per-CPU offset is
//              bounded by the measured sync bound (`clock status`:
//              tsc_sync_max_ns, required to be far below any consumer's
//              millisecond-scale threshold by ClockSelect()).
//
// The two domains have different origins, so a boot never mixes them: once
// kvmclock is registered the TSC is not consulted, even when one pvclock read
// fails (the caller sees a failure, never a sample from the other domain).
enum class StableClockSource : uint8_t { None, Pvclock, NativeTsc };

inline StableClockSource StableClockSelect(bool kvmclockRegistered, bool tscSelected) {
    return kvmclockRegistered ? StableClockSource::Pvclock :
           tscSelected ? StableClockSource::NativeTsc : StableClockSource::None;
}

inline const char* StableClockSourceName(StableClockSource source) {
    return source == StableClockSource::Pvclock ? "pvclock" :
           source == StableClockSource::NativeTsc ? "tsc" : "none";
}

// One bounded read. Failure leaves *now unchanged. A zero TSC sample means the
// clock was not available at the read and is a failure, since consumers use 0
// as "no timestamp".
template<class PvclockRead, class TscRead>
inline bool StableClockRead(StableClockSource source, PvclockRead&& pvclock, TscRead&& tsc, uint64_t* now) {
    if (!now) return false;
    if (source == StableClockSource::Pvclock) return pvclock(now);
    if (source != StableClockSource::NativeTsc) return false;
    const uint64_t sample = tsc();
    if (!sample) return false;
    *now = sample;
    return true;
}

} // namespace brook
