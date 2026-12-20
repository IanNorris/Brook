/* glass_rain_beads.h: exactly-once water accounting, beads stay on their
 * glass, still water makes no weather damage, drips splash onto the glass
 * below, pane changes, determinism, and the step cost at two 4K heads. */
#define _POSIX_C_SOURCE 200809L
#include "glass_rain_beads.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

static struct GlassBeads g_a,g_b;

/* Two 4K heads side by side: taskbars, a launcher over head 0 with a gap
 * above the taskbar, a titlebar strip above a panel, and a tall panel on
 * head 1. */
static const struct GlassBeadPane kScene[]={
    {0,2064,3840,2160,1},{3840,2064,7680,2160,2},
    {2200,900,3200,1400,3},{2000,300,3400,340,4},
    {4200,200,5000,1800,5},{100,600,1800,2000,6},
};
#define SCENE_PANES (sizeof(kScene)/sizeof(kScene[0]))

static double now_us(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}

static void check_invariants(const struct GlassBeads *m)
{
    uint32_t live=0;
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i){const struct GlassBead *b=&m->bead[i];
        if(b->state==GLASS_BEAD_FREE)continue;
        ++live;
        assert(b->r>0.0f && b->r<200.0f);
        if(b->state==GLASS_BEAD_AIR)continue;
        assert(b->pane<m->paneCount);
        const struct GlassBeadPane *p=&m->pane[b->pane];
        assert(b->x>=0.0f && b->x<=(float)(p->x1-p->x0));
        assert(b->y>=0.0f && b->y<=(float)(p->y1-p->y0));
        if(b->state==GLASS_BEAD_EDGE)assert(m->edgeBead[b->pane][b->edge]==(int32_t)i);
    }
    assert(live==m->used && live+m->freeCount==GLASS_BEADS_MAX);
    for(uint32_t p=0;p<m->paneCount;++p)for(unsigned c=0;c<GLASS_BEAD_EDGE_CELLS;++c){const int32_t e=m->edgeBead[p][c];
        if(e>=0)assert(m->bead[e].state==GLASS_BEAD_EDGE && m->bead[e].pane==p && m->bead[e].edge==c);}
    /* Exactly once: every drop of water that ever landed is on the glass,
     * in the air, gone off the screen or dropped with its pane. */
    const double have=glass_beads_volume(m)+m->stats.volumeOffscreen+m->stats.volumeDropped;
    assert(fabs(have-m->stats.volumeLanded)<=1e-6*m->stats.volumeLanded+1e-3);
}

static unsigned dirty_bins(const struct GlassBeads *m)
{
    unsigned n=0;
    for(unsigned y=0;y<GLASS_BEAD_DIRTY_Y;++y)for(unsigned x=0;x<GLASS_BEAD_DIRTY_X;++x)n+=m->dirty[y][x];
    return n;
}

int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);
    const float dt=1.0f/30.0f;
    glass_beads_init(&g_a,12345,2.0f);glass_beads_init(&g_b,12345,2.0f);
    glass_beads_set_panes(&g_a,kScene,SCENE_PANES);glass_beads_set_panes(&g_b,kScene,SCENE_PANES);
    assert(dirty_bins(&g_a)==GLASS_BEAD_DIRTY_X*GLASS_BEAD_DIRTY_Y);
    double paneArea=0;for(unsigned p=0;p<SCENE_PANES;++p)paneArea+=(double)(kScene[p].x1-kScene[p].x0)*(kScene[p].y1-kScene[p].y0);

    /* 60 s of pouring rain, timed; the twin run checks determinism. */
    double sumUs=0,maxUs=0;uint64_t dirtySum=0;unsigned maxBeads=0;
    const unsigned ticks=60*30;
    for(unsigned k=0;k<ticks;++k){
        const double t0=now_us();
        glass_beads_step(&g_a,dt,1.0f);glass_beads_bin(&g_a);
        const double us=now_us()-t0;
        if(k>=30){sumUs+=us;if(us>maxUs)maxUs=us;}
        dirtySum+=dirty_bins(&g_a);if(g_a.used>maxBeads)maxBeads=g_a.used;
        glass_beads_step(&g_b,dt,1.0f);glass_beads_bin(&g_b);
        assert(g_a.used==g_b.used && g_a.stats.merged==g_b.stats.merged && g_a.stats.splashes==g_b.stats.splashes);
        if(k%30==0)check_invariants(&g_a);
    }
    check_invariants(&g_a);
    assert(!memcmp(&g_a.stats,&g_b.stats,sizeof(g_a.stats)));
    const struct GlassBeadStats *s=&g_a.stats;
    assert(s->landed>10000 && s->merged>0 && s->slides>0 && s->edgeDeposits>0 && s->drips>0);
    assert(s->splashes>0 && s->offscreen>0 && !s->dropped);
    const double binPx=(double)GLASS_BEAD_DIRTY_PX*GLASS_BEAD_DIRTY_PX;
    printf("GLASS_BEADS_POUR ticks=%u step_us mean=%.1f max=%.1f beads=%u max=%u landed=%llu merged=%llu slides=%llu "
           "drips=%llu splashes=%llu offscreen=%llu bin_overflow=%llu\n",ticks,sumUs/(ticks-30),maxUs,g_a.used,maxBeads,
           (unsigned long long)s->landed,(unsigned long long)s->merged,(unsigned long long)s->slides,
           (unsigned long long)s->drips,(unsigned long long)s->splashes,(unsigned long long)s->offscreen,
           (unsigned long long)s->binOverflow);
    printf("GLASS_BEADS_DAMAGE glass_mpx=%.2f weather_damage_mpx_per_tick=%.3f (%.1f%% of the glass; the procedural rain redraws 100%%)\n",
           paneArea/1e6,dirtySum*binPx/ticks/1e6,100.0*dirtySum*binPx/ticks/paneArea);

    /* The rain stops: once the last sliders and drips have settled, a tick
     * with still water damages nothing. */
    unsigned quiet=0;
    for(unsigned k=0;k<60*30 && quiet<30;++k){glass_beads_step(&g_a,dt,0.0f);glass_beads_bin(&g_a);quiet=dirty_bins(&g_a)?0:quiet+1;}
    assert(quiet>=30 && g_a.used>0);
    check_invariants(&g_a);
    printf("GLASS_BEADS_STILL beads=%u still_ticks=%llu: resting water makes no weather damage\n",
           g_a.used,(unsigned long long)g_a.stats.stillTicks);

    /* The launcher moves: its water goes with it; every bin is repaired once. */
    struct GlassBeadPane moved[SCENE_PANES];memcpy(moved,kScene,sizeof(moved));
    moved[5].x0+=300;moved[5].x1+=300;
    const uint32_t before=g_a.used;
    glass_beads_set_panes(&g_a,moved,SCENE_PANES);
    assert(g_a.used==before && dirty_bins(&g_a)==GLASS_BEAD_DIRTY_X*GLASS_BEAD_DIRTY_Y);
    glass_beads_bin(&g_a);check_invariants(&g_a);
    /* It closes: its water is dropped and accounted. */
    glass_beads_set_panes(&g_a,moved,SCENE_PANES-1);
    assert(g_a.used<before && g_a.stats.dropped>0);
    glass_beads_bin(&g_a);check_invariants(&g_a);
    for(unsigned k=0;k<90;++k){glass_beads_step(&g_a,dt,0.5f);glass_beads_bin(&g_a);}
    check_invariants(&g_a);

    /* A drip lands on the first visible glass below it, never on the pane it
     * left, and not on a top that a pane above covers. */
    {static struct GlassBeads m;glass_beads_init(&m,7,1.0f);
     const struct GlassBeadPane two[]={{0,500,400,600,1},{0,100,400,200,2},{150,400,250,800,3}};
     glass_beads_set_panes(&m,two,3);glass_beads_bin(&m);
     /* A heavy bead on pane 1 (y 100..200) at x 50 slides, hangs, drips and
      * falls past nothing until pane 0's top at y 500. */
     glass_beads_land(&m,1,50.0f,20.0f,12.0f);
     const uint64_t splashes=m.stats.splashes;
     for(unsigned k=0;k<300 && m.stats.splashes==splashes;++k){glass_beads_step(&m,dt,0.0f);glass_beads_bin(&m);}
     assert(m.stats.splashes==splashes+1 && m.stats.drips>=1);
     unsigned on0=0;for(uint32_t i=0;i<GLASS_BEADS_MAX;++i)if(m.bead[i].state==GLASS_BEAD_REST && m.bead[i].pane==0)++on0;
     assert(on0>=1);
     check_invariants(&m);
     /* At x 200 pane 0's top (y 500) is under pane 2 (150..250 x 400..800):
      * the drip lands on pane 2's top at y 400 instead. */
     glass_beads_land(&m,1,200.0f,20.0f,12.0f);
     const uint64_t s2=m.stats.splashes;
     for(unsigned k=0;k<300 && m.stats.splashes==s2;++k){glass_beads_step(&m,dt,0.0f);glass_beads_bin(&m);}
     unsigned on2=0;for(uint32_t i=0;i<GLASS_BEADS_MAX;++i)if(m.bead[i].state==GLASS_BEAD_REST && m.bead[i].pane==2)++on2;
     assert(m.stats.splashes==s2+1 && on2>=1);
     check_invariants(&m);
     puts("GLASS_BEADS_SPLASH_PASS drip lands once on the visible glass below");}
    puts("glass_rain_beads_test: ok");
    return 0;
}
