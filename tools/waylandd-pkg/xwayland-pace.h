#ifndef BROOK_XWAYLAND_PACE_H
#define BROOK_XWAYLAND_PACE_H
/* Xwayland present-chain histograms (int30j). Bounds are vblank multiples at
 * 60 Hz so a long game frame reads directly as "held for N refreshes":
 * <=17, <=34, <=50, <=67, <=84, <=100, <=117, <=150, >150 ms.
 *
 * callback  commit to wl_callback.done (Xwayland's MSC, so PresentComplete);
 * safe      commit to the renderer's SAFE for that buffer (Glass let it go);
 * release   commit to wl_buffer.release (Xwayland's PresentIdleNotify, which
 *           is what vkAcquireNextImageKHR waits for in a FIFO swapchain).
 *
 * Callback reasons say which rule released a root's frame callbacks:
 * offer     at the GPU offer (early Xwayland pacing);
 * tick_early on the 60 Hz frame clock, offered but not yet PRESENTED;
 * tick_due  on the frame clock, PRESENTED or CPU pixels ready;
 * presented on the renderer's PRESENTED;
 * fallback  on the frame clock only because GPU_CALLBACK_FALLBACK_MS passed. */
#include <stdint.h>

static const uint32_t xpace_bounds_ms[] = {17, 34, 50, 67, 84, 100, 117, 150};
enum { XPACE_BUCKETS = sizeof(xpace_bounds_ms) / sizeof(xpace_bounds_ms[0]) + 1 };
enum { XPACE_CALLBACK, XPACE_SAFE, XPACE_RELEASE, XPACE_KINDS };
enum { XPACE_REASON_OFFER, XPACE_REASON_TICK_EARLY, XPACE_REASON_TICK_DUE, XPACE_REASON_PRESENTED,
       XPACE_REASON_FALLBACK, XPACE_REASONS };

struct xpace_hist { uint64_t buckets[XPACE_BUCKETS], count, sum_us, max_us; };

static inline unsigned xpace_bucket(uint64_t elapsed_us) {
    unsigned b = 0;
    while (b + 1 < XPACE_BUCKETS && elapsed_us > 1000ull * xpace_bounds_ms[b]) ++b;
    return b;
}
static inline void xpace_record(struct xpace_hist *h, uint64_t start_us, uint64_t end_us) {
    if (!start_us || end_us < start_us) return;
    const uint64_t d = end_us - start_us;
    ++h->buckets[xpace_bucket(d)];
    ++h->count; h->sum_us += d;
    if (d > h->max_us) h->max_us = d;
}
/* The strongest reason across a root's layers decides what released them:
 * one fallback layer means the whole root waited for the fallback. */
static inline int xpace_reason_merge(int current, int layer) {
    static const int rank[XPACE_REASONS] = {0, 1, 0, 0, 2};
    if (current < 0) return layer;
    return rank[layer] > rank[current] ? layer : current;
}
#endif
