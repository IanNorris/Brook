#include "xwayland-pace.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    /* Vblank-multiple bins: 17, 34, 50, 67, 84, 100, 117, 150 ms, then above. */
    assert(xpace_bucket(0) == 0 && xpace_bucket(17000) == 0 && xpace_bucket(17001) == 1);
    assert(xpace_bucket(92400) == 5 && xpace_bucket(100000) == 5 && xpace_bucket(106800) == 6);
    assert(xpace_bucket(150000) == 7 && xpace_bucket(150001) == 8 && xpace_bucket(UINT64_MAX / 2) == XPACE_BUCKETS - 1);
    struct xpace_hist h = {0};
    xpace_record(&h, 0, 5000);            /* no start: ignored */
    xpace_record(&h, 9000, 5000);         /* clock went backwards: ignored */
    xpace_record(&h, 1000, 93400);        /* a BG3 long frame */
    xpace_record(&h, 1000, 8000);
    assert(h.count == 2 && h.buckets[5] == 1 && h.buckets[0] == 1 && h.max_us == 92400 && h.sum_us == 99400);
    /* One layer released by the fallback marks the whole root as fallback;
     * early beats a plain due layer. */
    assert(xpace_reason_merge(-1, XPACE_REASON_TICK_DUE) == XPACE_REASON_TICK_DUE);
    assert(xpace_reason_merge(XPACE_REASON_TICK_DUE, XPACE_REASON_TICK_EARLY) == XPACE_REASON_TICK_EARLY);
    assert(xpace_reason_merge(XPACE_REASON_TICK_EARLY, XPACE_REASON_FALLBACK) == XPACE_REASON_FALLBACK);
    assert(xpace_reason_merge(XPACE_REASON_FALLBACK, XPACE_REASON_TICK_DUE) == XPACE_REASON_FALLBACK);
    puts("XWAYLAND_PACE_PASS");
    return 0;
}
