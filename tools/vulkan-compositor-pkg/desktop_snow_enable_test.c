/* Snow by choice: lazy pipeline creation and head-scoped snow statistics. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "desktop_snow_enable.h"

static unsigned g_calls;
static int g_result=1;
static int fake_enable(void *pass)
{
    assert(pass==&g_calls);
    ++g_calls;
    return g_result;
}

static int step(struct DesktopSnowEnable *e,int allowed,int want,uint64_t now,uint64_t *enables)
{
    return desktop_snow_enable_step(e,allowed,want,now,fake_enable,&g_calls,enables);
}

int main(void)
{
    const uint64_t s=1000000000ull;
    uint64_t enables=0;

    /* Rain or Off: no snow pipeline is ever created and the frame path stays closed. */
    struct DesktopSnowEnable e={0};
    for (unsigned frame=0;frame<600;++frame) assert(!step(&e,1,0,frame*s/60,&enables));
    assert(!g_calls && !enables && !e.ready && !e.attempts);

    /* Snow chosen, no restart: enable runs exactly once, on the first Snow frame. */
    assert(step(&e,1,1,10*s,&enables));
    assert(g_calls==1 && enables==1 && e.ready);
    for (unsigned frame=0;frame<600;++frame) assert(step(&e,1,frame%2,10*s+frame*s/60,&enables));
    assert(g_calls==1 && enables==1);

    /* Kill switch off (or an unsupported tier): never created, even when Snow is chosen. */
    struct DesktopSnowEnable off={0};
    for (unsigned frame=0;frame<600;++frame) assert(!step(&off,0,1,frame*s/60,&enables));
    assert(g_calls==1 && !off.attempts);
    /* A ready pass is withdrawn by the switch too (the caller passes allowed=0). */
    assert(!step(&e,0,1,20*s,&enables) && g_calls==1);

    /* A transient refusal (a frame still pending) retries after a second. */
    struct DesktopSnowEnable retry={0};
    g_calls=0;g_result=0;
    assert(!step(&retry,1,1,0,&enables) && g_calls==1);
    assert(!step(&retry,1,1,s/2,&enables) && g_calls==1);
    g_result=1;
    assert(step(&retry,1,1,s,&enables) && g_calls==2 && retry.ready && !retry.failed);

    /* A lasting refusal gives up after three attempts and reports failure. */
    struct DesktopSnowEnable broken={0};
    g_calls=0;g_result=0;
    for (unsigned i=0;i<10;++i) assert(!step(&broken,1,1,i*s,&enables));
    assert(g_calls==DESKTOP_SNOW_ENABLE_TRIES && broken.failed);
    g_result=1;
    assert(!step(&broken,1,1,100*s,&enables) && g_calls==DESKTOP_SNOW_ENABLE_TRIES);

    /* Head-scoped stats: two 4K heads side by side. */
    static struct SnowPassFrame frame;
    memset(&frame,0,sizeof(frame));
    frame.heads[0]=(struct QuadRect){0,0,3840,2160};
    frame.heads[1]=(struct QuadRect){3840,0,7680,2160};
    frame.head_count=SNOW_HEAD_MAX;
    assert(!desktop_snow_plan_heads(&frame) && !desktop_snow_plan_heads(NULL));
    frame.clips[0]=(struct QuadRect){100,100,900,700};
    frame.batches[0]=(struct SnowBatch){.count=10,.clip_start=0,.clip_count=1,.kind=SNOW_AIR};
    frame.batch_count=1;frame.clip_count=1;
    assert(desktop_snow_plan_heads(&frame)==1u);
    frame.clips[1]=(struct QuadRect){3000,0,4200,40};   /* a cap on a window spanning both heads */
    frame.batches[1]=(struct SnowBatch){.count=1,.clip_start=1,.clip_count=1,.kind=SNOW_CAP};
    frame.batch_count=2;frame.clip_count=2;
    assert(desktop_snow_plan_heads(&frame)==3u);
    frame.head_count=0;
    assert(!desktop_snow_plan_heads(&frame));
    frame.head_count=SNOW_HEAD_MAX;

    const struct QuadRect left[]={{0,0,640,480}},both[]={{0,0,640,480},{4000,0,4100,100}};
    assert(desktop_snow_draw_heads(frame.heads,SNOW_HEAD_MAX,left,1)==1u);
    assert(desktop_snow_draw_heads(frame.heads,SNOW_HEAD_MAX,both,2)==3u);

    struct DesktopSnowHeadStats stats[SNOW_HEAD_MAX];
    memset(stats,0,sizeof(stats));
    desktop_snow_head_presented(stats,1u,1u,1,800000);        /* head 0 only: solo */
    desktop_snow_head_presented(stats,1u,3u,1,1500000);       /* snow on 0, a redraw on 1 */
    desktop_snow_head_presented(stats,3u,3u,0,0);             /* both, untimed */
    desktop_snow_head_presented(stats,0u,3u,1,900000);        /* no snow: not counted */
    assert(stats[0].frames==3 && stats[1].frames==1);
    assert(stats[0].frame_timed==2 && stats[0].frame_ns==2300000);
    assert(stats[0].solo_timed==1 && stats[0].solo_ns==800000);
    assert(stats[1].frame_timed==0 && !stats[1].solo_timed && !stats[2].frames && !stats[3].frames);

    printf("DESKTOP_SNOW_ENABLE_PASS lazy once-only enable, kill switch, retry/give-up, head-scoped stats\n");
    return 0;
}
