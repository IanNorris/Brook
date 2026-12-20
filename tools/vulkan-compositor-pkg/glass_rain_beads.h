#pragma once
/* Stateful rain on glass (backlog 24b; "rain-beads"): a small bead buffer
 * stepped once per weather tick, instead of the procedural search quad.frag
 * runs at every glass pixel of every weather frame.
 *
 * Why: rain v1 (e40b4c724) cost 5.52 ms GPU a frame at intensity 1.0 on the
 * RTX (0.78 ms before it) because every weather tick re-ran the whole
 * procedural pipeline over every eligible glass pixel and damaged whole
 * panes. Here the water is state: beads rest where they landed, and a tick
 * changes only what moved. The cost then scales with the moving water, not
 * with the glass area:
 *  - the step is O(beads) on the CPU (a few thousand beads at most);
 *  - beads are binned into 64 px screen bins, at most GLASS_BEAD_BIN_CAP a
 *    bin, so the shader reads one short list per pixel, not a cell search;
 *  - weather damage is the 16 px cells a bead left or entered (old and
 *    new footprints): a pane whose water is still produces none.
 *
 * Physics (Ian, 12 Dec): beads land and rest; a bead grown past the slide
 * size by landing and merging lets go and slides with stick-slip, sweeping
 * up the beads in its path; at the pane's bottom edge its water collects in
 * hanging edge beads, which drip once they are heavy; a drip falls and
 * splashes onto the first visible glass below (the topmost pane at that
 * point whose top is below the drip), or leaves the screen.
 *
 * Positions are pane-local, so moving a pane moves its water with it. Volume
 * is r^3 (any constant cancels). Every pseudo-random choice comes from the
 * model's own xorshift, so a run is a function of its seed and inputs.
 * Mist is not modelled here: it stays the shader's. */
#include <stdint.h>
#include <string.h>
#include <math.h>

#define GLASS_BEADS_MAX 4096u
#define GLASS_BEAD_PANES_MAX 32u
#define GLASS_BEAD_BIN_PX 64
#define GLASS_BEAD_BIN_CAP 16u
#define GLASS_BEAD_BINS_X 128u            /* 8192 px: two 4K heads side by side */
#define GLASS_BEAD_BINS_Y 40u             /* 2560 px */
#define GLASS_BEAD_EDGE_PX 24             /* one hanging edge bead per 24 px of bottom edge */
#define GLASS_BEAD_EDGE_CELLS 192u        /* 4608 px: wider panes share cells at the right end */
#define GLASS_BEAD_AA_PX 1.5f             /* the shader's antialiased rim reaches past r */
#define GLASS_BEAD_DIRTY_PX 16            /* weather damage grid: finer than the bins, so a landing costs ~1k px, not 4k-16k */
#define GLASS_BEAD_DIRTY_X (GLASS_BEAD_BINS_X*GLASS_BEAD_BIN_PX/GLASS_BEAD_DIRTY_PX)
#define GLASS_BEAD_DIRTY_Y (GLASS_BEAD_BINS_Y*GLASS_BEAD_BIN_PX/GLASS_BEAD_DIRTY_PX)

enum GlassBeadState { GLASS_BEAD_FREE, GLASS_BEAD_REST, GLASS_BEAD_SLIDE, GLASS_BEAD_EDGE, GLASS_BEAD_AIR };

struct GlassBeadPane { int32_t x0,y0,x1,y1; uint32_t id; };   /* screen rect; a later pane is on top */

struct GlassBead {
    float x,y,r,vy;          /* pane-local position (AIR: screen), radius, fall speed px/s */
    float px,py,pr;          /* last tick's drawn screen footprint (pr 0: not drawn) */
    float hold;              /* SLIDE: seconds left in a stick; REST: seconds until it may let go */
    uint32_t seed;           /* the shader's per-bead shape and glint variation */
    uint16_t pane;           /* index into the pane list (AIR: the pane it left) */
    uint8_t state,edge;      /* edge: EDGE cell */
};

struct GlassBeadTuning {
    float scale;             /* device px per 1080p px: the shader's scale */
    float landPerMpxS;       /* beads landing per Mpx of glass per second at intensity 1 */
    float rMin,rMax;         /* landing radius range, 1080p px (the shader's 2-12) */
    float slideR;            /* radius at which a resting bead lets go */
    float slideSpeed;        /* px/s per px of radius, sliding */
    float dripR;             /* hanging edge bead radius at which it drips */
    float gravity;           /* px/s^2 for drips in the air */
};

struct GlassBeadStats {
    uint64_t ticks,landed,merged,slides,edgeDeposits,drips,splashes,offscreen,dropped,binOverflow,
             paneResets,dirtyCells,dirtyTicks,stillTicks;
    double volumeLanded,volumeOffscreen,volumeDropped;   /* r^3, for the exactly-once accounting */
};

struct GlassBeads {
    struct GlassBead bead[GLASS_BEADS_MAX];
    uint32_t freeList[GLASS_BEADS_MAX],freeCount,used;
    struct GlassBeadPane pane[GLASS_BEAD_PANES_MAX];
    uint32_t paneCount,paneEpoch;
    int32_t edgeBead[GLASS_BEAD_PANES_MAX][GLASS_BEAD_EDGE_CELLS];   /* -1: no hanging bead */
    uint16_t binCount[GLASS_BEAD_BINS_Y][GLASS_BEAD_BINS_X];
    uint16_t binList[GLASS_BEAD_BINS_Y][GLASS_BEAD_BINS_X][GLASS_BEAD_BIN_CAP];
    uint8_t dirty[GLASS_BEAD_DIRTY_Y][GLASS_BEAD_DIRTY_X];
    struct GlassBeadTuning tune;
    struct GlassBeadStats stats;
    uint64_t rng;
    float spawnCarry;
};

static inline uint32_t glass_beads_rand(struct GlassBeads *m)
{
    uint64_t x=m->rng;x^=x<<13;x^=x>>7;x^=x<<17;m->rng=x;
    return (uint32_t)(x>>32);
}
static inline float glass_beads_unit(struct GlassBeads *m){return (float)(glass_beads_rand(m)>>8)*(1.0f/16777216.0f);}
static inline double glass_bead_volume(float r){return (double)r*r*r;}

static inline void glass_beads_tuning_default(struct GlassBeadTuning *t,float scale)
{
    *t=(struct GlassBeadTuning){.scale=scale,.landPerMpxS=380.0f,.rMin=2.0f,.rMax=12.0f,.slideR=9.5f,
        .slideSpeed=26.0f,.dripR=8.0f,.gravity=2400.0f};
}

static inline void glass_beads_init(struct GlassBeads *m,uint64_t seed,float scale)
{
    memset(m,0,sizeof(*m));
    m->rng=seed?seed:0x9e3779b97f4a7c15ull;
    glass_beads_tuning_default(&m->tune,scale);
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i)m->freeList[i]=GLASS_BEADS_MAX-1u-i;
    m->freeCount=GLASS_BEADS_MAX;
    memset(m->edgeBead,0xff,sizeof(m->edgeBead));
}

static inline int glass_beads_alloc(struct GlassBeads *m)
{
    if(!m->freeCount)return -1;
    const uint32_t i=m->freeList[--m->freeCount];
    m->bead[i]=(struct GlassBead){0};
    m->bead[i].seed=glass_beads_rand(m);
    ++m->used;
    return (int)i;
}
static inline void glass_beads_free(struct GlassBeads *m,uint32_t i)
{
    struct GlassBead *b=&m->bead[i];
    if(b->state==GLASS_BEAD_EDGE && b->pane<m->paneCount && m->edgeBead[b->pane][b->edge]==(int32_t)i)
        m->edgeBead[b->pane][b->edge]=-1;
    b->state=GLASS_BEAD_FREE;
    m->freeList[m->freeCount++]=i;--m->used;
}

static inline void glass_beads_clamp_bins(int *bx0,int *by0,int *bx1,int *by1)
{
    if(*bx0<0)*bx0=0;
    if(*by0<0)*by0=0;
    if(*bx1>=(int)GLASS_BEAD_BINS_X)*bx1=(int)GLASS_BEAD_BINS_X-1;
    if(*by1>=(int)GLASS_BEAD_BINS_Y)*by1=(int)GLASS_BEAD_BINS_Y-1;
}
/* Mark the damage cells under a screen disk (with the rim's reach) dirty. */
static inline void glass_beads_dirty_disk(struct GlassBeads *m,float x,float y,float r)
{
    if(r<=0.0f)return;
    const float e=r+GLASS_BEAD_AA_PX;
    int cx0=(int)floorf((x-e)/GLASS_BEAD_DIRTY_PX),cx1=(int)floorf((x+e)/GLASS_BEAD_DIRTY_PX);
    int cy0=(int)floorf((y-e)/GLASS_BEAD_DIRTY_PX),cy1=(int)floorf((y+e)/GLASS_BEAD_DIRTY_PX);
    if(cx0<0)cx0=0;
    if(cy0<0)cy0=0;
    if(cx1>=(int)GLASS_BEAD_DIRTY_X)cx1=(int)GLASS_BEAD_DIRTY_X-1;
    if(cy1>=(int)GLASS_BEAD_DIRTY_Y)cy1=(int)GLASS_BEAD_DIRTY_Y-1;
    for(int cy=cy0;cy<=cy1;++cy)for(int cx=cx0;cx<=cx1;++cx)m->dirty[cy][cx]=1;
}

/* The pane list changed (open, close, move, resize, restack): water stays
 * on panes that keep their id (moving with them, clipped if they shrank);
 * water on panes that went away is dropped. Every bin is dirty: the quad
 * pass repairs such frames conservatively anyway. */
static inline void glass_beads_set_panes(struct GlassBeads *m,const struct GlassBeadPane *panes,uint32_t count)
{
    if(count>GLASS_BEAD_PANES_MAX)count=GLASS_BEAD_PANES_MAX;
    if(count==m->paneCount && !memcmp(panes,m->pane,count*sizeof(*panes)))return;
    int map[GLASS_BEAD_PANES_MAX];
    int32_t edges[GLASS_BEAD_PANES_MAX][GLASS_BEAD_EDGE_CELLS];
    memset(edges,0xff,sizeof(edges));
    for(uint32_t o=0;o<m->paneCount;++o){map[o]=-1;
        for(uint32_t n=0;n<count;++n)if(panes[n].id==m->pane[o].id){map[o]=(int)n;break;}
        if(map[o]>=0)memcpy(edges[map[o]],m->edgeBead[o],sizeof(edges[0]));}
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i){struct GlassBead *b=&m->bead[i];
        if(b->state==GLASS_BEAD_FREE || b->state==GLASS_BEAD_AIR)continue;
        const int n=b->pane<m->paneCount?map[b->pane]:-1;
        if(n<0){m->stats.volumeDropped+=glass_bead_volume(b->r);++m->stats.dropped;
            b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;continue;}
        b->pane=(uint16_t)n;
        const float w=(float)(panes[n].x1-panes[n].x0),h=(float)(panes[n].y1-panes[n].y0);
        if(b->x>w || b->y>h){
            if(b->state==GLASS_BEAD_EDGE)edges[n][b->edge]=-1;
            m->stats.volumeDropped+=glass_bead_volume(b->r);++m->stats.dropped;
            b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;}
        else if(b->state==GLASS_BEAD_EDGE)b->y=h;
    }
    memcpy(m->pane,panes,count*sizeof(*panes));m->paneCount=count;++m->paneEpoch;
    memcpy(m->edgeBead,edges,sizeof(edges));
    memset(m->dirty,1,sizeof(m->dirty));
    ++m->stats.paneResets;
}

/* The topmost pane containing a screen point, or -1. */
static inline int glass_beads_pane_at(const struct GlassBeads *m,float x,float y)
{
    for(int i=(int)m->paneCount-1;i>=0;--i){const struct GlassBeadPane *p=&m->pane[i];
        if(x>=(float)p->x0 && x<(float)p->x1 && y>=(float)p->y0 && y<(float)p->y1)return i;}
    return -1;
}
/* A point of pane i is visible (no pane above it covers it). */
static inline int glass_beads_visible(const struct GlassBeads *m,uint32_t i,float lx,float ly)
{
    return glass_beads_pane_at(m,(float)m->pane[i].x0+lx,(float)m->pane[i].y0+ly)==(int)i;
}

/* Bead j overlaps bead i (same pane), touching by more than a third of the smaller. */
static inline int glass_beads_touch(const struct GlassBead *a,const struct GlassBead *b)
{
    const float dx=a->x-b->x,dy=a->y-b->y,s=a->r+b->r-0.33f*fminf(a->r,b->r);
    return dx*dx+dy*dy<s*s;
}

/* Put bead i on pane p at a local point: merges with a touching resting bead. */
static inline void glass_beads_settle(struct GlassBeads *m,uint32_t i)
{
    struct GlassBead *b=&m->bead[i];
    const struct GlassBeadPane *p=&m->pane[b->pane];
    const int bx=(int)floorf(((float)p->x0+b->x)/GLASS_BEAD_BIN_PX),by=(int)floorf(((float)p->y0+b->y)/GLASS_BEAD_BIN_PX);
    if(bx<0 || by<0 || bx>=(int)GLASS_BEAD_BINS_X || by>=(int)GLASS_BEAD_BINS_Y)return;
    for(unsigned k=0;k<m->binCount[by][bx] && k<GLASS_BEAD_BIN_CAP;++k){
        const uint32_t j=m->binList[by][bx][k];
        struct GlassBead *o=&m->bead[j];
        if(j==i || o->state!=GLASS_BEAD_REST || o->pane!=b->pane || !glass_beads_touch(b,o))continue;
        /* The merged drop sits at the volume-weighted centre. */
        const double va=glass_bead_volume(b->r),vb=glass_bead_volume(o->r),v=va+vb;
        o->x=(float)((o->x*vb+b->x*va)/v);o->y=(float)((o->y*vb+b->y*va)/v);o->r=(float)cbrt(v);
        b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;
        ++m->stats.merged;
        return;
    }
}

static inline void glass_beads_land(struct GlassBeads *m,uint32_t pane,float lx,float ly,float r)
{
    const int i=glass_beads_alloc(m);
    m->stats.volumeLanded+=glass_bead_volume(r);
    if(i<0){m->stats.volumeDropped+=glass_bead_volume(r);++m->stats.dropped;return;}
    struct GlassBead *b=&m->bead[i];
    /* Splash satellites thrown past a side or the bottom stay on the glass. */
    const float w=(float)(m->pane[pane].x1-m->pane[pane].x0),h=(float)(m->pane[pane].y1-m->pane[pane].y0);
    b->x=fminf(fmaxf(lx,0.0f),w);b->y=fminf(fmaxf(ly,0.0f),h);b->r=r;b->pane=(uint16_t)pane;b->state=GLASS_BEAD_REST;
    b->hold=0.5f+3.0f*glass_beads_unit(m);
    ++m->stats.landed;
    glass_beads_settle(m,(uint32_t)i);
}

/* Bead i reached its pane's bottom edge: its water joins the hanging bead
 * of that edge cell (made if there is none). */
static inline void glass_beads_deposit(struct GlassBeads *m,uint32_t i)
{
    struct GlassBead *b=&m->bead[i];
    const struct GlassBeadPane *p=&m->pane[b->pane];
    unsigned cell=(unsigned)(b->x/GLASS_BEAD_EDGE_PX);
    if(cell>=GLASS_BEAD_EDGE_CELLS)cell=GLASS_BEAD_EDGE_CELLS-1;
    const int32_t e=m->edgeBead[b->pane][cell];
    ++m->stats.edgeDeposits;
    if(e>=0){struct GlassBead *h=&m->bead[e];
        h->r=(float)cbrt(glass_bead_volume(h->r)+glass_bead_volume(b->r));
        b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;return;}
    b->state=GLASS_BEAD_EDGE;b->edge=(uint8_t)cell;b->vy=0.0f;
    b->x=fminf(((float)cell+0.5f)*GLASS_BEAD_EDGE_PX,(float)(p->x1-p->x0)-1.0f);b->y=(float)(p->y1-p->y0);
    m->edgeBead[b->pane][cell]=(int32_t)i;
}

/* One weather tick of dt seconds at intensity I (0..1). Afterwards
 * glass_beads_bin() lists what to draw and m->dirty holds the weather damage. */
static inline void glass_beads_step(struct GlassBeads *m,float dt,float I)
{
    const struct GlassBeadTuning *t=&m->tune;
    const float s=t->scale;
    ++m->stats.ticks;
    memset(m->dirty,0,sizeof(m->dirty));
    /* Landing rain: Poisson by area of visible glass (whole panes; a drop
     * landing where a pane above covers it lands on that pane instead). */
    double area=0.0;
    for(uint32_t p=0;p<m->paneCount;++p)area+=(double)(m->pane[p].x1-m->pane[p].x0)*(double)(m->pane[p].y1-m->pane[p].y0);
    float want=(float)(area*1e-6)*t->landPerMpxS*powf(fmaxf(I,0.0f),1.8f)*dt+m->spawnCarry;
    unsigned n=(unsigned)want;m->spawnCarry=want-(float)n;
    for(unsigned k=0;k<n && m->paneCount;++k){
        double pick=glass_beads_unit(m)*area;uint32_t p=0;
        for(;p+1<m->paneCount;++p){const double a=(double)(m->pane[p].x1-m->pane[p].x0)*(double)(m->pane[p].y1-m->pane[p].y0);
            if(pick<a)break;
            pick-=a;}
        const float sx=(float)m->pane[p].x0+glass_beads_unit(m)*(float)(m->pane[p].x1-m->pane[p].x0);
        const float sy=(float)m->pane[p].y0+glass_beads_unit(m)*(float)(m->pane[p].y1-m->pane[p].y0);
        const int top=glass_beads_pane_at(m,sx,sy);
        if(top<0)continue;
        const float u=glass_beads_unit(m);
        const float r=s*(t->rMin+(t->rMax-t->rMin)*u*u*u);       /* long-tailed: mostly small */
        glass_beads_land(m,(uint32_t)top,sx-(float)m->pane[top].x0,sy-(float)m->pane[top].y0,r);
    }
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i){struct GlassBead *b=&m->bead[i];
        switch(b->state){
        case GLASS_BEAD_REST:{
            /* On a short pane (a taskbar) a bead lets go at a fifth of its
             * height, and one grown well past the slide size goes at once. */
            const float h=(float)(m->pane[b->pane].y1-m->pane[b->pane].y0),slideR=fminf(t->slideR*s,0.2f*h);
            b->hold-=dt;
            if(b->r>=slideR && (b->hold<=0.0f || b->r>=1.3f*slideR)){b->state=GLASS_BEAD_SLIDE;b->vy=0.0f;b->hold=0.0f;++m->stats.slides;}
            break;}
        case GLASS_BEAD_SLIDE:{
            /* Stick-slip: darts at a speed set by its size, short sticks between. */
            if(b->hold>0.0f){b->hold-=dt;break;}
            const float v=t->slideSpeed*b->r;
            b->vy+=(v-b->vy)*fminf(1.0f,dt*8.0f);
            b->y+=b->vy*dt;
            if(glass_beads_unit(m)<dt*1.2f)b->hold=0.05f+0.2f*glass_beads_unit(m);
            /* Sweep: absorb resting beads it now touches (same pane). */
            const struct GlassBeadPane *p=&m->pane[b->pane];
            const int bx=(int)floorf(((float)p->x0+b->x)/GLASS_BEAD_BIN_PX),by=(int)floorf(((float)p->y0+b->y)/GLASS_BEAD_BIN_PX);
            if(bx>=0 && by>=0 && bx<(int)GLASS_BEAD_BINS_X && by<(int)GLASS_BEAD_BINS_Y)
                for(unsigned k=0;k<m->binCount[by][bx] && k<GLASS_BEAD_BIN_CAP;++k){
                    const uint32_t j=m->binList[by][bx][k];struct GlassBead *o=&m->bead[j];
                    if(j==i || o->state!=GLASS_BEAD_REST || o->pane!=b->pane || !glass_beads_touch(b,o))continue;
                    b->r=(float)cbrt(glass_bead_volume(b->r)+glass_bead_volume(o->r));
                    o->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=j;--m->used;++m->stats.merged;
                }
            /* A slider sheds a little water behind it now and then. */
            if(b->r>4.0f*s && glass_beads_unit(m)<dt*3.0f){
                const float rs=b->r*0.28f;const double left=glass_bead_volume(b->r)-glass_bead_volume(rs);
                const int k=glass_beads_alloc(m);
                if(k>=0){struct GlassBead *o=&m->bead[k];b=&m->bead[i];
                    o->x=b->x;o->y=fmaxf(b->y-b->r*1.3f,0.0f);o->r=rs;o->pane=b->pane;o->state=GLASS_BEAD_REST;o->hold=1e9f;
                    b->r=(float)cbrt(left);}
            }
            if(b->y+b->r*0.5f>=(float)(p->y1-p->y0))glass_beads_deposit(m,i);
            break;}
        case GLASS_BEAD_EDGE:
            if(b->r>=fminf(t->dripR*s,0.22f*(float)(m->pane[b->pane].y1-m->pane[b->pane].y0))){
                /* Drip: the hanging bead leaves the glass; it keeps the pane it
                 * left so it cannot land back on it. */
                const struct GlassBeadPane *p=&m->pane[b->pane];
                m->edgeBead[b->pane][b->edge]=-1;
                b->state=GLASS_BEAD_AIR;b->x+=(float)p->x0;b->y=(float)p->y1+1.0f;b->vy=60.0f;
                ++m->stats.drips;
            }
            break;
        case GLASS_BEAD_AIR:{
            const float y0=b->y;
            b->vy+=t->gravity*dt;b->y+=b->vy*dt;
            /* The first pane top crossed in (y0, y], topmost at that point. */
            int hit=-1;float top=1e30f;
            for(uint32_t p=0;p<m->paneCount;++p){const struct GlassBeadPane *q=&m->pane[p];
                if(p==b->pane && (float)q->y0<y0)continue;
                if(b->x<(float)q->x0 || b->x>=(float)q->x1 || (float)q->y0<y0 || (float)q->y0>b->y)continue;
                if((float)q->y0<top || ((float)q->y0==top && (int)p>hit)){top=(float)q->y0;hit=(int)p;}}
            if(hit>=0 && glass_beads_pane_at(m,b->x,top)!=hit)hit=-1;   /* that top is under another pane: it falls on */
            if(hit>=0){
                /* Splash: most of the water stays as one drop at the landing,
                 * the rest as two to four satellites; exactly once. */
                const double v=glass_bead_volume(b->r);const unsigned sat=2u+glass_beads_rand(m)%3u;
                const float lx=b->x-(float)m->pane[hit].x0,ly=2.0f*s;
                const float r0=b->r;
                b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;
                m->stats.volumeLanded-=v;   /* re-landed water is not new water */
                glass_beads_land(m,(uint32_t)hit,lx,ly+r0*0.4f,(float)cbrt(v*0.6));
                for(unsigned k=0;k<sat;++k){
                    const float a=3.14159265f*(0.1f+0.8f*glass_beads_unit(m)),d=r0*(1.5f+2.5f*glass_beads_unit(m));
                    glass_beads_land(m,(uint32_t)hit,lx+cosf(a)*d*(k&1?1.0f:-1.0f),ly+sinf(a)*d*0.6f,(float)cbrt(v*0.4/sat));
                }
                ++m->stats.splashes;
            }else if(b->y>(float)(GLASS_BEAD_BINS_Y*GLASS_BEAD_BIN_PX)){
                m->stats.volumeOffscreen+=glass_bead_volume(b->r);++m->stats.offscreen;
                b->state=GLASS_BEAD_FREE;m->freeList[m->freeCount++]=i;--m->used;
            }
            break;}
        default:break;
        }
    }
}

/* Draw list and damage: bins each drawn bead's footprint, and marks dirty the
 * bins of every footprint that changed (old and new). A bead hidden under a
 * pane above is not drawn (its pane's glass is not visible there). */
static inline void glass_beads_bin(struct GlassBeads *m)
{
    memset(m->binCount,0,sizeof(m->binCount));
    unsigned dirtyBefore=0;
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i){struct GlassBead *b=&m->bead[i];
        float x=0,y=0,r=0;
        if(b->state==GLASS_BEAD_REST || b->state==GLASS_BEAD_SLIDE || b->state==GLASS_BEAD_EDGE){
            const struct GlassBeadPane *p=&m->pane[b->pane];
            x=(float)p->x0+b->x;y=(float)p->y0+b->y;r=b->r;
            if(b->state==GLASS_BEAD_EDGE)y-=r*0.55f;                     /* hangs from the edge */
            if(!glass_beads_visible(m,b->pane,b->x,fminf(b->y,(float)(p->y1-p->y0)-1.0f)))r=0.0f;
        }
        if(x!=b->px || y!=b->py || r!=b->pr){
            glass_beads_dirty_disk(m,b->px,b->py,b->pr);glass_beads_dirty_disk(m,x,y,r);
            b->px=x;b->py=y;b->pr=r;
        }
        if(r<=0.0f)continue;
        const float e=r+GLASS_BEAD_AA_PX;
        int bx0=(int)floorf((x-e)/GLASS_BEAD_BIN_PX),bx1=(int)floorf((x+e)/GLASS_BEAD_BIN_PX);
        int by0=(int)floorf((y-e)/GLASS_BEAD_BIN_PX),by1=(int)floorf((y+e)/GLASS_BEAD_BIN_PX);
        glass_beads_clamp_bins(&bx0,&by0,&bx1,&by1);
        for(int by=by0;by<=by1;++by)for(int bx=bx0;bx<=bx1;++bx){
            uint16_t *c=&m->binCount[by][bx];
            /* Overflow keeps the larger beads: the shader draws the largest on top anyway. */
            if(*c<GLASS_BEAD_BIN_CAP){m->binList[by][bx][(*c)++]=(uint16_t)i;continue;}
            ++m->stats.binOverflow;
            unsigned small=0;
            for(unsigned k=1;k<GLASS_BEAD_BIN_CAP;++k)
                if(m->bead[m->binList[by][bx][k]].r<m->bead[m->binList[by][bx][small]].r)small=k;
            if(m->bead[m->binList[by][bx][small]].r<r)m->binList[by][bx][small]=(uint16_t)i;
        }
    }
    for(unsigned cy=0;cy<GLASS_BEAD_DIRTY_Y;++cy)for(unsigned cx=0;cx<GLASS_BEAD_DIRTY_X;++cx)dirtyBefore+=m->dirty[cy][cx];
    m->stats.dirtyCells+=dirtyBefore;
    if(dirtyBefore)++m->stats.dirtyTicks;
    else ++m->stats.stillTicks;
}

/* Water on the glass now (r^3 summed over drawn and hanging beads, and drips in the air). */
static inline double glass_beads_volume(const struct GlassBeads *m)
{
    double v=0.0;
    for(uint32_t i=0;i<GLASS_BEADS_MAX;++i)if(m->bead[i].state!=GLASS_BEAD_FREE)v+=glass_bead_volume(m->bead[i].r);
    return v;
}
