/* desktop_present_pace.h: unit checks plus a modelled NVIDIA present.
 *
 * The model mirrors the kernel flipper (src/kernel/src/nv_disp_flipper.h):
 * three slots per head; a present needs a slot that is not front, armed,
 * queued or retired; at each LOADV the armed slot becomes front, the old front
 * becomes retired and stays busy until the next LOADV, and a queued slot is
 * armed. A Glass frame must be accepted by every damaged head (an accepted
 * head keeps the serial while another retries). A game produces a ready image
 * every `gamePeriodUs`; Glass latches the newest ready image, composes for
 * 3.4-4.4 ms (T37 own fence 3.4 ms plus the CPU side), then presents.
 *
 * Measured per policy: retry wait per Glass frame (the T37 "present handoff"),
 * game images shown per second, the hold (ready -> superseded by a presented
 * frame, which is when Glass releases the previous image), and the age of
 * the content when it reaches the screen. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "desktop_retry.h"
#include "desktop_present_pace.h"

static void unit(void){
    struct DesktopPresentPace p={0};
    assert(!desktop_present_pace_not_before(&p));
    desktop_present_pace_presented(&p,100000000ull,9000000ull);   /* first present: no stream yet */
    assert(!p.delayNs && !desktop_present_pace_not_before(&p));
    desktop_present_pace_presented(&p,116000000ull,9000000ull);   /* 8 ms over target: +4 ms */
    assert(p.delayNs==4000000ull);
    assert(desktop_present_pace_not_before(&p)==120000000ull);
    desktop_present_pace_presented(&p,132700000ull,1000000ull);   /* on target: unchanged */
    assert(p.delayNs==4000000ull);
    desktop_present_pace_presented(&p,149400000ull,0);            /* free slot: step back 2 ms */
    assert(p.delayNs==2000000ull && p.backoffs==1);
    desktop_present_pace_presented(&p,166000000ull,0);
    desktop_present_pace_presented(&p,182700000ull,0);
    assert(!p.delayNs);
    for(unsigned i=0;i<20;++i)desktop_present_pace_presented(&p,200000000ull+i*16700000ull,30000000ull);
    assert(p.delayNs==DESKTOP_PRESENT_PACE_MAX_NS);                 /* clamped */
    desktop_present_pace_presented(&p,900000000ull,30000000ull);   /* 0.4 s gap: a new stream */
    assert(!p.delayNs && p.streamResets==1);
    desktop_present_pace_presented(&p,916000000ull,5000000ull);
    assert(p.delayNs==2000000ull);
    desktop_present_pace_dropped(&p);
    assert(!p.delayNs && !desktop_present_pace_not_before(&p));
    assert(p.presents==28 && p.retried==25);
}

/* ---- the model ------------------------------------------------------- */
enum { SLOTS=3, HEADS=2, MAXCONTENT=4096 };
#define PERIOD_US 16667
struct Head { int front,armed,retired,queued,armedLate;unsigned loadv,retiredLoadv;long content[SLOTS];int64_t phase,nextLoadv; };
/* T17/T18: a kick in the last ~40% of a refresh (raster line > ~1300 of 2222)
 * fails the immediate ARM proof and completes one LOADV later. */
#define LATE_KICK_US (PERIOD_US*6/10)
struct Model {
    struct Head h[HEADS];unsigned heads;
    int64_t ready[MAXCONTENT];int64_t released[MAXCONTENT];int64_t shown[MAXCONTENT];
    long newestPresented;
    uint64_t rng;
};
static unsigned rnd(struct Model *m,unsigned n){m->rng=m->rng*6364136223846793005ull+1442695040888963407ull;return (unsigned)((m->rng>>33)%n);}
static void head_init(struct Head *h,int64_t phase){*h=(struct Head){.front=0,.armed=-1,.retired=-1,.queued=-1,.phase=phase,.nextLoadv=phase};
    for(unsigned i=0;i<SLOTS;++i)h->content[i]=-1;}
static void advance(struct Model *m,int64_t t){
    for(unsigned k=0;k<m->heads;++k){struct Head *h=&m->h[k];
        while(h->nextLoadv<=t){
            ++h->loadv;
            if(h->armed>=0 && h->armedLate){h->armedLate=0;h->nextLoadv+=PERIOD_US;continue;}
            if(h->armed>=0){
                h->retired=h->front;h->retiredLoadv=h->loadv;h->front=h->armed;h->armed=-1;
                const long c=h->content[h->front];
                if(k==0 && c>=0 && c<MAXCONTENT && !m->shown[c])m->shown[c]=h->nextLoadv;
                if(h->queued>=0){h->armed=h->queued;h->queued=-1;}
            }
            h->nextLoadv+=PERIOD_US;
        }
    }
}
static int back(struct Head *h){
    if(h->retired>=0 && h->loadv!=h->retiredLoadv)h->retired=-1;
    for(int i=0;i<SLOTS;++i)if(i!=h->front && i!=h->armed && i!=h->retired && i!=h->queued)return i;
    if(h->queued>=0){const int q=h->queued;h->queued=-1;return q;}
    return -1;
}
static int head_present(struct Head *h,long content,int64_t t){
    const int bb=back(h);
    if(bb<0)return -1;
    h->content[bb]=content;
    if(h->armed<0){h->armed=bb;h->armedLate=t-(h->nextLoadv-PERIOD_US)>LATE_KICK_US;}
    else h->queued=bb;
    return 0;
}
enum Policy { LEGACY, POLL, PACE };
struct Result { double retryMs,shownPerS,holdMs,ageMs,glassPerS; };
static struct Result simulate(enum Policy policy,unsigned heads,int64_t gamePeriodUs,uint64_t seed){
    static struct Model m;memset(&m,0,sizeof(m));m.rng=seed;m.heads=heads;m.newestPresented=-1;
    head_init(&m.h[0],0);head_init(&m.h[1],7300);
    const int64_t end=20000000;   /* 20 s */
    long games=0;
    for(;games<MAXCONTENT;++games){m.ready[games]=1000+games*gamePeriodUs+rnd(&m,1500);if(m.ready[games]>end)break;}
    struct DesktopPresentPace pace={0};
    int64_t t=0,retrySum=0;long composed=-1;unsigned frames=0;
    while(t<end){
        uint64_t nb=policy==PACE?desktop_present_pace_not_before(&pace):0;
        if(nb && (int64_t)(nb/1000)>t)t=(int64_t)(nb/1000);
        long newest=-1;
        for(long g=composed+1;g<games && m.ready[g]<=t;++g)newest=g;
        if(newest<0){   /* nothing new: the 1 ms latch poll */
            long g=composed+1;if(g>=games)break;
            t=m.ready[g]>t?m.ready[g]+rnd(&m,1000):t+1000;continue;
        }
        composed=newest;
        t+=3400+rnd(&m,1000);
        const int64_t first=t;unsigned accepted=0,delayUs=0;
        for(;;){
            advance(&m,t);
            for(unsigned k=0;k<heads;++k)if(!(accepted&(1u<<k)) && !head_present(&m.h[k],newest,t))accepted|=1u<<k;
            if(accepted==(1u<<heads)-1)break;
            delayUs=policy==LEGACY?desktop_nv_slot_retry_next_us(delayUs,DESKTOP_NV_SLOT_NORMAL):DESKTOP_PRESENT_POLL_US;
            t+=delayUs+20;   /* sleep plus syscall */
        }
        retrySum+=t-first;++frames;
        for(long g=m.newestPresented+1;g<newest;++g)m.released[g]=t;   /* older images: SAFE */
        if(newest>m.newestPresented){if(m.newestPresented>=0)m.released[m.newestPresented]=t;m.newestPresented=newest;}
        desktop_present_pace_presented(&pace,(uint64_t)t*1000ull,(uint64_t)(t-first)*1000ull);
    }
    advance(&m,end+3*PERIOD_US);
    struct Result r={0};
    double hold=0,age=0;unsigned nh=0,ns=0;
    const long warm=games/10;
    for(long g=warm;g<games-10;++g){
        if(m.released[g]){hold+=(double)(m.released[g]-m.ready[g]);++nh;}
        if(m.shown[g]){age+=(double)(m.shown[g]-m.ready[g]);++ns;}
    }
    r.retryMs=frames?(double)retrySum/frames/1000.0:0;
    r.holdMs=nh?hold/nh/1000.0:0;r.ageMs=ns?age/ns/1000.0:0;
    r.shownPerS=ns/((double)(games-10-warm)*gamePeriodUs/1e6);
    r.glassPerS=frames/(end/1e6);
    return r;
}
static void model(void){
    static const char *const names[]={"legacy backoff","1 ms poll","1 ms poll + pace"};
    const int64_t periods[]={16100,24000};   /* T37 R2 62 upd/s, R1 41.6 upd/s */
    for(unsigned heads=1;heads<=2;++heads)for(unsigned p=0;p<2;++p){
        struct Result r[3];
        for(int pol=0;pol<3;++pol){
            struct Result sum={0};
            for(uint64_t seed=1;seed<=8;++seed){struct Result x=simulate((enum Policy)pol,heads,periods[p],seed*7919);
                sum.retryMs+=x.retryMs/8;sum.shownPerS+=x.shownPerS/8;sum.holdMs+=x.holdMs/8;sum.ageMs+=x.ageMs/8;sum.glassPerS+=x.glassPerS/8;}
            r[pol]=sum;
            printf("model heads=%u game=%.1f/s %-17s retry %5.2f ms  glass %5.1f/s  shown %5.1f/s  hold %5.1f ms  age %5.1f ms\n",
                heads,1e6/periods[p],names[pol],sum.retryMs,sum.glassPerS,sum.shownPerS,sum.holdMs,sum.ageMs);
        }
        /* Never fewer images on screen than the old backoff. */
        assert(r[POLL].shownPerS>=r[LEGACY].shownPerS-0.2);
        assert(r[PACE].shownPerS>=r[LEGACY].shownPerS-0.2);
        if(r[LEGACY].retryMs>2.0){
            /* Display-bound (the game outruns the refresh, T37 R2): the slot
             * wait is intrinsic, so a 1 ms poll alone does not shorten it and
             * only moves Glass's phase. Pace moves the wait in front of the
             * latch: little retry left, and the images are fresher and are
             * released sooner. */
            assert(r[PACE].retryMs<2.5);
            assert(r[PACE].holdMs<r[LEGACY].holdMs-5.0 && r[PACE].holdMs<r[POLL].holdMs-5.0);
            assert(r[PACE].ageMs<r[LEGACY].ageMs-3.0 && r[PACE].ageMs<r[POLL].ageMs-3.0);
        }else{
            /* Not display-bound: pace never engages and changes nothing. */
            assert(r[PACE].retryMs<=r[POLL].retryMs+0.1);
            assert(r[PACE].holdMs<r[POLL].holdMs+0.5 && r[PACE].ageMs<r[POLL].ageMs+0.5);
        }
    }
}

int main(void){
    setvbuf(stdout,NULL,_IONBF,0);
    unit();
    model();
    printf("desktop_present_pace_test: ok\n");
    return 0;
}
