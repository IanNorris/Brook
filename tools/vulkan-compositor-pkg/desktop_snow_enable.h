#pragma once
/* Snow by choice (9 Dec, Ian D1): the renderer builds the snow pipelines the
 * first time the resolved weather is Snow, not at start. glass-snow is only a
 * kill switch (allowed=0 never builds them). One state per quad pass: the
 * caller steps it between frames, while that pass has no frame pending.
 *
 * Also the head-scoped snow statistics (G4): per head, the presented frames
 * that drew snow there, the GPU time of the snow passes clipped to that head,
 * and the whole-frame GPU time of the frames that drew on it. */
#include <stdint.h>
#include "snow_pass.h"

enum { DESKTOP_SNOW_ENABLE_TRIES = 3 };
enum { DESKTOP_SNOW_ENABLE_RETRY_NS = 1000000000ull };

struct DesktopSnowEnable {
    uint64_t retry_at;
    unsigned attempts;
    int ready, failed;
};

/* Returns 1 when this pass may draw snow in the frame being prepared. Calls
 * enable(pass) at most once per frame, never unless want (the resolved weather
 * is Snow) and allowed (kill switch on, supported tier), and never again after
 * it succeeded. A refusal is retried after a second, up to three times; then
 * failed is set and the caller withdraws the capability. */
static inline int desktop_snow_enable_step(struct DesktopSnowEnable *e,int allowed,int want,uint64_t now,
                                           int (*enable)(void *),void *pass,uint64_t *enables)
{
    if (!allowed || e->failed) return 0;
    if (e->ready) return 1;
    if (!want || (e->attempts && now<e->retry_at)) return 0;
    ++e->attempts;
    if (enable(pass)) {
        e->ready=1;
        if (enables) ++*enables;
        return 1;
    }
    if (e->attempts>=DESKTOP_SNOW_ENABLE_TRIES) e->failed=1;
    e->retry_at=now+DESKTOP_SNOW_ENABLE_RETRY_NS;
    return 0;
}

struct DesktopSnowHeadStats {
    uint64_t frames;                  /* presented frames that drew snow on this head */
    uint64_t gpu_ns;                  /* snow passes clipped to this head (GPU timestamps) */
    uint64_t timed_frames;            /* frames that contributed to gpu_ns */
    uint64_t frame_ns, frame_timed;   /* whole-frame GPU time of timed snow frames drawing on this head */
    uint64_t solo_ns, solo_timed;     /* ...of those, frames that drew on no other head */
};

/* Heads (by output index) that a snow plan touches. */
static inline unsigned desktop_snow_plan_heads(const struct SnowPassFrame *frame)
{
    unsigned mask=0;
    if (!frame) return 0;
    for (unsigned h=0;h<frame->head_count && h<SNOW_HEAD_MAX;++h) {
        if (quad_rect_empty(frame->heads[h])) continue;
        for (unsigned i=0;i<frame->batch_count && !(mask&(1u<<h));++i) {
            const struct SnowBatch *b=&frame->batches[i];
            for (unsigned j=0;j<b->clip_count;++j)
                if (!quad_rect_empty(quad_rect_intersect(frame->clips[b->clip_start+j],frame->heads[h]))) {
                    mask|=1u<<h;
                    break;
                }
        }
    }
    return mask;
}

/* Heads that a frame's draw rectangles touch. */
static inline unsigned desktop_snow_draw_heads(const struct QuadRect *heads,unsigned head_count,
                                               const struct QuadRect *draws,unsigned draw_count)
{
    unsigned mask=0;
    for (unsigned h=0;h<head_count && h<SNOW_HEAD_MAX;++h)
        for (unsigned i=0;i<draw_count;++i)
            if (!quad_rect_empty(quad_rect_intersect(draws[i],heads[h]))) {
                mask|=1u<<h;
                break;
            }
    return mask;
}

/* A presented frame: snow_heads from desktop_snow_plan_heads, draw_heads every
 * head the frame drew on (a superset). gpu_valid/gpu_ns: whole-frame time. */
static inline void desktop_snow_head_presented(struct DesktopSnowHeadStats stats[SNOW_HEAD_MAX],
                                               unsigned snow_heads,unsigned draw_heads,int gpu_valid,uint64_t gpu_ns)
{
    draw_heads|=snow_heads;
    for (unsigned h=0;h<SNOW_HEAD_MAX;++h) {
        if (!(snow_heads&(1u<<h))) continue;
        ++stats[h].frames;
        if (!gpu_valid) continue;
        stats[h].frame_ns+=gpu_ns;
        ++stats[h].frame_timed;
        if (draw_heads==(1u<<h)) {
            stats[h].solo_ns+=gpu_ns;
            ++stats[h].solo_timed;
        }
    }
}
