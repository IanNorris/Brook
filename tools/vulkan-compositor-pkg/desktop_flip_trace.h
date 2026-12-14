#pragma once

/* Opt-in, finite diagnostic. Consume at most one flip-log page per head per
 * sample. Never chase a backlog or use observations to schedule presents. */
#include <inttypes.h>
#include "gpu_output_abi.h"
#include "brook_outputs.h"

#define FLIP_TRACE_SAMPLE_NS UINT64_C(400000000)
#define FLIP_TRACE_REPORT_NS UINT64_C(2000000000)
#define FLIP_TRACE_LIMIT_NS UINT64_C(120000000000)

struct DesktopFlipHead {
    uint64_t cursor, observed, serial, maxKickUs, maxGapUs;
    uint32_t seq, mask, count, line;
    int slot;
};
struct DesktopFlipTrace {
    struct DesktopFlipHead head[2];
    uint64_t start, sample, report, display, layout, maxPollUs;
    int ready;
};

/* Require an observed absence followed by a new, trusted marker. A marker
 * left behind cannot start a fresh renderer or restart an expired trace. */
static inline void desktop_flip_marker(struct DesktopFlipTrace *t,int absent,int trusted,uint64_t now){
    if(!trusted){
        *t=(struct DesktopFlipTrace){.ready=absent};
    }else if(t->ready && now){
        *t=(struct DesktopFlipTrace){.start=now,.report=now};
    }
}

static inline int desktop_flip_page(struct DesktopFlipHead *h,const struct BrookGpuNvFlipLog *log,
                                    int baseline,uint64_t start,uint64_t now){
    if(log->dropped || log->count>=BROOK_GPU_NV_FLIP_LOG_MAX)return 0;
    if(baseline){
        if(log->count || log->cursor==UINT64_MAX)return 0;
        h->cursor=log->cursor;
        return 1;
    }
    if(log->cursor<h->cursor || log->cursor-h->cursor!=log->count)return 0;
    for(unsigned i=0;i<log->count;++i){
        const struct BrookGpuNvFlipEvent *e=&log->events[i];
        if(!e->serial || !e->completes || e->slot<1 || e->slot>3 ||
           !e->armNs || e->armNs>e->completeNs || e->completeNs<start || e->completeNs>now ||
           (h->observed && (e->completeNs<=h->observed || e->armNs<h->observed ||
                            e->completes!=h->seq+1u || e->serial<=h->serial)))return 0;
        const uint64_t kick=(e->completeNs-e->armNs)/1000;
        const uint64_t gap=h->observed?(e->armNs-h->observed)/1000:0;
        if(kick>h->maxKickUs)h->maxKickUs=kick;
        if(gap>h->maxGapUs)h->maxGapUs=gap;
        h->observed=e->completeNs;h->seq=e->completes;h->serial=e->serial;
        h->slot=e->slot;h->mask|=1u<<e->slot;h->line=e->line;++h->count;
    }
    h->cursor=log->cursor;
    return 1;
}

/* Only the renderer owner can read the kernel's existing ring. UINT64_MAX
 * starts at its present end, so no old completions enter the sample. */
enum DesktopFlipResult {
    FLIP_STALE=-1, FLIP_LAYOUT=-2, FLIP_READ=-3, FLIP_INVALID=-4, FLIP_EXPIRED=-5
};
static inline int desktop_flip_sample(struct DesktopFlipTrace *t,uint64_t now,uint64_t display){
    if(!t->start)return 0;
    if(!display || (t->display && t->display!=display) || now<t->start ||
       now<t->sample)return FLIP_STALE;
    if(now-t->start>=FLIP_TRACE_LIMIT_NS)return FLIP_EXPIRED;
    if(t->sample && now-t->sample<FLIP_TRACE_SAMPLE_NS)return 0;
    struct brook_outputs_header header={0};
    struct brook_output_desc outputs[2]={0};
    const unsigned live=BROOK_OUTPUT_CONNECTED|BROOK_OUTPUT_ENABLED;
    if(brook_wm_get_outputs(&header,outputs,2)!=2 || header.count!=2 || !header.generation ||
       (t->layout && header.generation!=t->layout))return FLIP_LAYOUT;
    for(unsigned i=0;i<2;++i)
        if(outputs[i].id!=i || (outputs[i].flags&live)!=live)return FLIP_LAYOUT;
    for(unsigned i=0;i<2;++i){
        struct BrookGpuNvFlipLog log={.cursor=t->sample?t->head[i].cursor:UINT64_MAX,
            .head=i,.capacity=BROOK_GPU_NV_FLIP_LOG_MAX};
        if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_FLIP_LOG,&log,0,0,0,0))return FLIP_READ;
        if(log.head!=i || !desktop_flip_page(&t->head[i],&log,!t->sample,t->start,monotonic_ns()))return FLIP_INVALID;
    }
    if(t->sample && (now-t->sample)/1000>t->maxPollUs)t->maxPollUs=(now-t->sample)/1000;
    if(!t->sample){
        t->report=now;
        fprintf(stderr,"DESKTOP_NV_FLIP_TRACE start t_ms=%" PRIu64 " display=%" PRIu64 " generation=%" PRIu64 "\n",
            now/1000000,display,header.generation);
    }
    t->display=display;t->layout=header.generation;t->sample=now;
    return now-t->report>=FLIP_TRACE_REPORT_NS;
}

static inline void desktop_flip_poll(struct DesktopFlipTrace *t,uint64_t now,uint64_t display){
    const int saved=errno;
    const int result=desktop_flip_sample(t,now,display);
    if(result<0){
        fprintf(stderr,"DESKTOP_NV_FLIP_TRACE stopped t_ms=%" PRIu64 " reason=%d errno=%d\n",
            now/1000000,result,result==FLIP_READ?errno:0);
        *t=(struct DesktopFlipTrace){0};
    }else if(result){
        /* No locks held here. armNs is submission time, completeNs is
         * software observation of promotion, not a memory-release fence. */
        for(unsigned i=0;i<2;++i){
            struct DesktopFlipHead *h=&t->head[i];
            if(!h->count)fprintf(stderr,"DESKTOP_NV_FLIP_TRACE t_ms=%" PRIu64 " head=%u n=0\n",now/1000000,i);
            else fprintf(stderr,"DESKTOP_NV_FLIP_TRACE t_ms=%" PRIu64 " span_ms=%" PRIu64
                " head=%u n=%u seq=%u serial=%" PRIu64 " slot=%d mask=%x line=%u last_us=%" PRIu64
                " kick_max_us=%" PRIu64 " gap_max_us=%" PRIu64 " poll_max_us=%" PRIu64 "\n",
                now/1000000,(now-t->report)/1000000,i,h->count,h->seq,h->serial,h->slot,h->mask,h->line,
                h->observed/1000,h->maxKickUs,h->maxGapUs,t->maxPollUs);
            h->count=h->mask=0;h->maxKickUs=h->maxGapUs=0;
        }
        t->report=now;t->maxPollUs=0;
    }
    errno=saved;
}
