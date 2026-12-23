#pragma once
// Taking the flag that serialises users of the GSP firmware (live: g_busy) when it is worth a short
// wait. No kernel dependencies (host test: src/tests/test_nv_gpu_clock).
#include <stdint.h>

namespace brook::nvgsp {

// Tries now and then once after each of up to `waits` calls of `wait`, which returns false when
// the caller's context cannot wait at all.
template <class Wait>
bool TakeBusyWithin(volatile uint32_t& busy, uint32_t waits, Wait wait) {
    for (uint32_t waited = 0;; ++waited) {
        if (!__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return true;
        if (waited == waits || !wait()) return false;
    }
}

} // namespace brook::nvgsp
