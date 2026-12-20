#pragma once
/* NVIDIA Glass present scheduling (glass-latency, 20 Dec).
 *
 * Why: the NVIDIA present syscall refuses with EAGAIN while every scanout
 * slot of a head is busy (front, armed, and the retired slot that is held for
 * one more LOADV). The renderer used to sleep 1, 2, 4, 8, 16, 16 ms between
 * attempts, so a slot that freed at 15.5 ms was found at 31 ms. On the RTX
 * with BG3 (T37) that retry loop was the whole "present handoff": 6.8 ms per
 * frame at the default image count and 11.3 ms with six images, with the
 * retry histogram stacked at the schedule's cumulative points (3/7/15/31 ms).
 * Light present has no such loop: its EAGAIN goes back to the main loop with a
 * fixed 1 ms wake and latches the newest game image again.
 *
 * Two independent, live controls:
 *
 *  - present poll (nv-glass-present-poll, default on): an EAGAIN is retried
 *    every millisecond instead of with the doubling backoff. Protected and
 *    neutral transactions keep the old schedule.
 *
 *  - present pace (nv-glass-present-pace, default off until an RTX A/B):
 *    even with a 1 ms poll, a frame composed straight after the previous
 *    present waits most of a refresh for the next free slot, holding content
 *    that was latched up to a frame earlier and keeping the game's previous
 *    image (it is released only when its successor is presented). Pace moves
 *    that wait in front of the latch instead: after a present that needed
 *    retries, the next frame starts no earlier than `delay` after it, and
 *    `delay` tracks the measured retry so that about PACE_TARGET_NS of slot
 *    wait remains as the phase detector. A frame that finds a free slot
 *    shrinks the delay. Arming any time before the next LOADV shows the frame
 *    at the same refresh, so a late start costs nothing until it overruns a
 *    whole refresh, and the controller backs off long before that.
 *
 * Pure logic: no syscalls, so the host test can drive it with a modelled
 * flipper. */
#include <stdint.h>

/* Leftover slot wait the controller aims for: a little EAGAIN tells it where
 * the slot frees. 1 ms matches the poll interval. */
#define DESKTOP_PRESENT_PACE_TARGET_NS UINT64_C(1000000)
/* Never hold a frame back more than this: leaves a 60 Hz refresh at least
 * 4.7 ms for the latch, the Glass job and the CE copy. */
#define DESKTOP_PRESENT_PACE_MAX_NS UINT64_C(12000000)
/* Presents further apart than this are not one stream (idle desktop, a menu
 * that redraws on input): start from no delay. */
#define DESKTOP_PRESENT_PACE_STREAM_NS UINT64_C(40000000)
/* Shrink step when a frame found a free slot (we may already be late). */
#define DESKTOP_PRESENT_PACE_BACKOFF_NS UINT64_C(2000000)
/* The EAGAIN poll interval of nv-glass-present-poll. */
#define DESKTOP_PRESENT_POLL_US 1000u

struct DesktopPresentPace {
    uint64_t delayNs;        /* current pre-latch delay after a present */
    uint64_t lastPresentNs;  /* end of the last accepted present (0: none) */
    /* Statistics (renderer stats JSON "present_pace"). */
    uint64_t presents, retried, retryNs, paced, pacedNs, backoffs, streamResets;
};

/* An accepted present ended at presentEndNs after retryNs of EAGAIN waits.
 * Adapts the delay before the next frame. */
static inline void desktop_present_pace_presented(struct DesktopPresentPace *p,uint64_t presentEndNs,uint64_t retryNs){
    ++p->presents;
    if(retryNs){++p->retried;p->retryNs+=retryNs;}
    const int stream=p->lastPresentNs && presentEndNs>=p->lastPresentNs &&
        presentEndNs-p->lastPresentNs<DESKTOP_PRESENT_PACE_STREAM_NS;
    p->lastPresentNs=presentEndNs;
    if(!stream){
        if(p->delayNs)++p->streamResets;
        p->delayNs=0;
        return;
    }
    if(retryNs>DESKTOP_PRESENT_PACE_TARGET_NS){
        /* Half the excess per frame: settles in a few frames, and a single
         * outlier (another head's slot, a CE copy) moves it only halfway. */
        p->delayNs+=(retryNs-DESKTOP_PRESENT_PACE_TARGET_NS)/2;
        if(p->delayNs>DESKTOP_PRESENT_PACE_MAX_NS)p->delayNs=DESKTOP_PRESENT_PACE_MAX_NS;
    }else if(!retryNs){
        /* No wait at all: the slot was already free, so the frame may have
         * started too late. Step back quickly. */
        if(p->delayNs)++p->backoffs;
        p->delayNs=p->delayNs>DESKTOP_PRESENT_PACE_BACKOFF_NS?p->delayNs-DESKTOP_PRESENT_PACE_BACKOFF_NS:0;
    }
}
/* A present that failed or was dropped: the next frame starts at once. */
static inline void desktop_present_pace_dropped(struct DesktopPresentPace *p){
    p->delayNs=0;
}
/* Earliest time the next frame should latch, or 0 for "now". */
static inline uint64_t desktop_present_pace_not_before(const struct DesktopPresentPace *p){
    return p->delayNs && p->lastPresentNs?p->lastPresentNs+p->delayNs:0;
}
/* Account a pre-latch wait the renderer actually spent. */
static inline void desktop_present_pace_waited(struct DesktopPresentPace *p,uint64_t ns){
    ++p->paced;p->pacedNs+=ns;
}
