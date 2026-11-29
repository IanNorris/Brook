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
