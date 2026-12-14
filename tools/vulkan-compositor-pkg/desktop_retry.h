#pragma once
#include <errno.h>
#include <stdint.h>

/* Unsupported scenes use software fallback. Limit new GPU preparations while
 * they persist; callers must continue polling outstanding GPU work. */
struct DesktopRetry { uint64_t unsupportedSince; };
/* The synchronous path has no outstanding fence to poll between attempts. */
static inline unsigned desktop_sync_retry_delay_us(int error){
    return error==ENOTSUP || error==EBUSY || error==E2BIG?50000u:10000u;
}

#define DESKTOP_NV_FENCE_INITIAL_NS UINT64_C(250000000)
#define DESKTOP_NV_FAILURE_NS UINT64_C(10000000000)
enum { DESKTOP_NV_MIN_FAILURES=3 };
struct DesktopNvFenceWait {
    uint64_t firstTimeoutNs, waitNs, requestedNs;
    unsigned timeouts;
};

/* Keep the submitted work alive across soft timeouts. Return zero only
 * after repeated pending results spanning the recovery window. */
static inline uint64_t desktop_nv_fence_retry_ns(struct DesktopNvFenceWait *state,uint64_t now){
    if(!state->timeouts)state->firstTimeoutNs=now;
    ++state->timeouts;
    state->requestedNs+=state->waitNs;
    const uint64_t elapsed=state->firstTimeoutNs && now>=state->firstTimeoutNs?
        now-state->firstTimeoutNs:state->requestedNs;
    if(state->timeouts>=DESKTOP_NV_MIN_FAILURES && elapsed>=DESKTOP_NV_FAILURE_NS)return 0;
    uint64_t next=state->waitNs?state->waitNs*2:UINT64_C(50000000);
    if(next>UINT64_C(500000000))next=UINT64_C(500000000);
    if(elapsed<DESKTOP_NV_FAILURE_NS && next>DESKTOP_NV_FAILURE_NS-elapsed)
        next=DESKTOP_NV_FAILURE_NS-elapsed;
    state->waitNs=next;
    return next;
}

/* A busy Glass handoff is a dropped frame, separate from preparation
 * failures. Only watch mode waits for it indefinitely. */
static inline unsigned desktop_nv_present_retry_delay_us(int error,int handoff,int watch,unsigned previous){
    if(error!=EAGAIN || !handoff || !watch)return 0;
    if(!previous)return 16000u;
    return previous>=64000u?128000u:previous*2u;
}
/* The kernel refused a Glass present with EAGAIN (a scanout slot still on
 * screen, armed or retired, or the shared CE busy). The output BO is already
 * complete, so only the handoff is retried. Default: 1, 2, 4, 8, 16, 16 ... ms.
 * A retired slot can take another LOADV to free. With a moving cursor,
 * limit the requested sleep to 2 ms. The independent regional experiment
 * caps ordinary handoffs at 4 ms. This only
 * affects polling, never the point at which client buffers are released. */
enum DesktopNvSlotRetry { DESKTOP_NV_SLOT_NORMAL, DESKTOP_NV_SLOT_FAST,
                          DESKTOP_NV_SLOT_CURSOR, DESKTOP_NV_SLOT_REGIONAL };
/* Check the existing 100 ms deadline after each refused handoff. */
static inline int desktop_nv_slot_retry_allowed(int error,uint64_t start,uint64_t now){
    return error==EAGAIN && now && now>=start && now-start<100000000ull;
}
static inline unsigned desktop_nv_slot_retry_next_us(unsigned current,enum DesktopNvSlotRetry mode){
    if(!current || mode==DESKTOP_NV_SLOT_FAST)return 1000u;
    const unsigned cap=mode==DESKTOP_NV_SLOT_CURSOR?2000u:
        mode==DESKTOP_NV_SLOT_REGIONAL?4000u:16000u;
    return current<cap/2?current*2u:cap;
}
/* Time a frame spent in that retry loop, in refresh-sized bins:
 * none, <2, <5, <10, <17, <34, <67, >=67 ms. */
enum { DESKTOP_NV_RETRY_BINS=8 };
static inline unsigned desktop_nv_retry_bin(uint64_t waitNs){
    static const uint64_t bounds[DESKTOP_NV_RETRY_BINS-2]={2000000ull,5000000ull,10000000ull,17000000ull,34000000ull,67000000ull};
    if(!waitNs)return 0;
    unsigned b=1;
    while(b<DESKTOP_NV_RETRY_BINS-1 && waitNs>=bounds[b-1])++b;
    return b;
}
static inline void desktop_retry_failure(struct DesktopRetry *retry,int error,unsigned active,uint64_t now){
    /* E2BIG: a layer the kernel will not export at all (a corrupt size;
     * oversized copies degrade by dropping layers instead). Like ENOTSUP,
     * back off and let the software compositor keep the display. */
    retry->unsupportedSince=(error==ENOTSUP || error==E2BIG || (error==EBUSY && !active))?now:0;
}
static inline void desktop_retry_success(struct DesktopRetry *retry){retry->unsupportedSince=0;}
static inline int desktop_retry_waiting(struct DesktopRetry *retry,uint64_t now){
    if(!retry->unsupportedSince)return 0;
    if(!now || now<retry->unsupportedSince || now-retry->unsupportedSince>=50000000ull){
        retry->unsupportedSince=0;return 0;
    }
    return 1;
}
