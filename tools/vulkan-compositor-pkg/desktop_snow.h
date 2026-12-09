#pragma once

#include "brook_motion_gesture.h"
#include "brook_outputs.h"
#include "snow_pass.h"
#include "frame_cpu_clock.h"

/* The current renderer supplies 32 windows and two keyed shell ledges:
 * one taskbar and one dock. The R8 atlas keeps the protocol's 64-row bound. */
enum { DESKTOP_SNOW_LEDGES = BROOK_DESKTOP_LAYER_LIMIT + 2 };

struct DesktopSnowHead {
    struct GlassSnowHead motion;
    struct QuadRect rect;
    uint32_t id;
};
struct DesktopSnowLedge {
    struct GlassSnowLedge geometry;
    struct GlassSnowRow row;
    uint64_t incarnation,still,shear,fading;
    uint32_t window,kind;
    uint16_t layer,burst_spent;
    uint8_t seen,visible,motion_index,lifecycle;
};
struct DesktopSnow {
    struct DesktopSnowHead heads[BROOK_OUTPUTS_MAX];
    struct DesktopSnowLedge ledges[DESKTOP_SNOW_LEDGES];
    struct BrookMotionGesture motion[BROOK_DESKTOP_LAYER_LIMIT];
    struct SnowBurst bursts[SNOW_BURST_MAX];
    struct GlassSnowShower shower;
    struct DesktopDamageSet owed, footprint;
    struct GlassSnowRect burst_bounds;
    uint64_t wall,clock,air_at,particles_at,deposit_at,melt_at,exit_at,burst_end;
    uint64_t revision, submitted, frames, cpu_ns, cpu_steps, height_cpu_ns, height_cpu_max_ns;
    double sway_time,prefill;
    int prefill_known;
    unsigned burst_next, step, flakes, ledge_count, particles;
    int snowing, leaving, paused, ending;
};
_Static_assert(sizeof(struct DesktopSnow)+sizeof(struct SnowPassFrame)<=128*1024,"bounded snow controller and frame plan");
_Static_assert(BROOK_OUTPUTS_MAX<=SNOW_HEAD_MAX,"every output can be timed as a snow head");
struct DesktopSnowLedgeInput {
    struct BrookDesktopSurface surface;
    unsigned layer;
};
struct DesktopSnowStyle {
    double speed,wind,sway,density,size,near_layer,front,settle_rate,max_height,melt,sparkle,grip,burst,gravity;
};

static inline struct DesktopSnowStyle desktop_snow_style(void)
{
    return (struct DesktopSnowStyle){1,1,1,1,1,1,0,1,1,1,1,1,1,1};
}

static inline uint64_t desktop_snow_age(uint64_t now,uint64_t then)
{
    return now>=then?now-then:0;
}

static inline void desktop_snow_damage(struct DesktopDamageSet *damage,struct GlassSnowRect r,unsigned w,unsigned h)
{
    desktop_damage_add(damage,(struct DesktopDamageRect){r.x0,r.y0,r.x1,r.y1},w,h);
}

static inline int desktop_snow_row_visible(const struct DesktopSnowLedge *ledge)
{
    for (unsigned i=0;i<ledge->geometry.samples;++i)
        if (ledge->row.texels[i]) return 1;
    return 0;
}

static inline void desktop_snow_added(struct DesktopSnow *s,const struct DesktopDamageSet *damage,unsigned w,unsigned h)
{
    if (!damage->count) return;
    for (unsigned i=0;i<damage->count;++i) desktop_damage_add(&s->owed,damage->rects[i],w,h);
    ++s->revision;
    s->submitted=0;
}

static inline void desktop_snow_submit(struct DesktopSnow *s,uint64_t revision)
{
    if (s && revision && revision==s->revision) s->submitted=revision;
}

static inline void desktop_snow_retire(struct DesktopSnow *s,uint64_t revision,int presented)
{
    if (!s || !revision) return;
    if (presented) ++s->frames;
    if (s->revision!=revision) return;
    s->submitted=0;
    if (presented) s->owed.count=0;
}

/* Return disjoint clips. If subtraction exceeds the bounded clip budget,
 * skip that effect region rather than blend through a window. */
static inline unsigned desktop_snow_clips(struct QuadRect start,const struct QuadRect *cover,
                                           unsigned count,struct QuadRect clips[QUAD_PLAN_MAX_PIECES])
{
    if (quad_rect_empty(start)) return 0;
    unsigned pieces=1;
    clips[0]=start;
    for (unsigned i=0;i<count && pieces;++i)
        if (!quad_subtract(clips,&pieces,cover[i])) return 0;
    return pieces;
}

static inline void desktop_snow_batch(struct SnowPassFrame *frame,const struct SnowBatch *batch,
                                      const struct QuadRect *clips,unsigned n)
{
    if (!n || frame->batch_count>=SNOW_BATCH_MAX || n>SNOW_CLIP_MAX-frame->clip_count) return;
    unsigned i=frame->batch_count++;
    while (i && frame->batches[i-1].before_layer>batch->before_layer) {
        frame->batches[i]=frame->batches[i-1];
        --i;
    }
    frame->batches[i]=*batch;
    frame->batches[i].clip_start=(uint16_t)frame->clip_count;
    frame->batches[i].clip_count=(uint16_t)n;
    memcpy(frame->clips+frame->clip_count,clips,n*sizeof(*clips));
    frame->clip_count+=n;
}

static inline struct DesktopSnowLedge *desktop_snow_find(struct DesktopSnow *s,const struct DesktopSnowLedgeInput *input)
{
    const struct BrookDesktopSurface *surface=&input->surface;
    struct DesktopSnowLedge *free_ledge=NULL;
    for (unsigned i=0;i<DESKTOP_SNOW_LEDGES;++i) {
        struct DesktopSnowLedge *ledge=&s->ledges[i];
        if (ledge->geometry.samples && ledge->window==surface->window && ledge->incarnation==surface->incarnation &&
            (surface->window || ledge->kind==surface->kind)) return ledge;
        if (!ledge->geometry.samples && !free_ledge) free_ledge=ledge;
    }
    return free_ledge;
}

static inline void desktop_snow_shelter(const struct GlassSnowLedge *ledge,const struct QuadRect *above,
                                        unsigned count,uint8_t covered[GLASS_SNOW_MAX_SAMPLES])
{
    for (unsigned i=0;i<count;++i) {
        const struct QuadRect r=above[i];
        if (r.y0>=ledge->top || r.y1<=ledge->top-48*ledge->scale) continue;
        const double step=(ledge->samples-1)/(double)ledge->width;
        const unsigned lo=(unsigned)fmin(ledge->samples,fmax(0,ceil((r.x0-(double)ledge->x)*step)));
        const unsigned hi=(unsigned)fmin(ledge->samples,fmax(0,ceil((r.x1-(double)ledge->x)*step)));
        if (hi>lo) memset(covered+lo,1,hi-lo);
    }
}

static inline double desktop_snow_burst_age(float now,const struct SnowBurst *b)
{
    return glass_snow_wrap(now-b->start,840);
}

static inline double desktop_snow_burst_clock(const struct DesktopSnow *s)
{
    return fmod((double)s->clock*1e-9,840.0);
}

static inline unsigned desktop_snow_emit(struct DesktopSnow *s,const struct DesktopSnowLedge *ledge,double area,
    double vx,double vy,unsigned cap,const struct DesktopSnowStyle *style,const struct GlassSnowLedge *retained)
{
    if (!(area>0) || !ledge->geometry.samples) return 0;
    const double scale=ledge->geometry.scale;
    const unsigned count=(unsigned)fmin(cap,area * style->burst / (40*scale*scale));
    if (!count) return 0;
    unsigned columns[GLASS_SNOW_MAX_SAMPLES],eligible=0;
    for (unsigned j=0;j<ledge->geometry.samples;++j) {
        if (!ledge->row.height[j]) continue;
        const double x=ledge->geometry.x+glass_snow_sample_x(&ledge->geometry,j);
        if (!retained || x<retained->x || x>retained->x+(double)retained->width)
            columns[eligible++]=j;
    }
    if (!eligible) return 0;
    const double now=desktop_snow_burst_clock(s);
    unsigned emitted=0;
    for (unsigned i=0;i<count;++i) {
        unsigned slot=s->burst_next;
        unsigned tries=0;
        while (tries<SNOW_BURST_MAX && s->bursts[slot].seed &&
               desktop_snow_burst_age(now,&s->bursts[slot])<1.6) {
            slot=(slot+1)%SNOW_BURST_MAX;
            ++tries;
        }
        if (tries==SNOW_BURST_MAX) break;
        const uint32_t seed=glass_snow_hash((uint32_t)s->clock+slot*197u+i)+1u;
        const unsigned column=columns[glass_snow_hash(seed)%eligible];
        const double carry=0.6+0.5*glass_snow_unit(seed+1);
        const double spread=(glass_snow_unit(seed+2)*2-1)*(retained?40:120)*scale;
        const double kick=retained?0:(80+180*glass_snow_unit(seed+3))*scale;
        s->bursts[slot]=(struct SnowBurst){
            {(float)(ledge->geometry.x+glass_snow_sample_x(&ledge->geometry,column)),
             (float)(ledge->geometry.top-ledge->row.height[column]/256.0)},
            {(float)(vx*carry+spread),(float)(vy*carry-kick)},(float)now,seed?seed:1};
        s->burst_next=(slot+1)%SNOW_BURST_MAX;
        ++emitted;
    }
    if (!emitted) return 0;
    const int32_t horizontal=(int32_t)ceil((fabs(vx)*1.1+120*scale)*0.72+16*scale);
    const int32_t vertical=(int32_t)ceil((fabs(vy)*1.1+260*scale)*0.72+(1100*style->gravity+16)*scale);
    const struct GlassSnowRect region={ledge->geometry.x-horizontal,ledge->geometry.top-vertical,
        ledge->geometry.x+(int32_t)ledge->geometry.width+horizontal,ledge->geometry.top+vertical};
    if (s->clock>=s->burst_end) s->burst_bounds=region;
    else {
        s->burst_bounds.x0=s->burst_bounds.x0<region.x0?s->burst_bounds.x0:region.x0;
        s->burst_bounds.y0=s->burst_bounds.y0<region.y0?s->burst_bounds.y0:region.y0;
        s->burst_bounds.x1=s->burst_bounds.x1>region.x1?s->burst_bounds.x1:region.x1;
        s->burst_bounds.y1=s->burst_bounds.y1>region.y1?s->burst_bounds.y1:region.y1;
    }
    s->burst_end=s->clock+1600000000ull;
    return emitted;
}

static inline double desktop_snow_life(const struct SnowBurst *burst)
{
    return 0.9+0.7*(glass_snow_hash(burst->seed+8u)>>8)*(1.0/16777216.0);
}

static inline void desktop_snow_burst_plan(struct DesktopSnow *s,struct SnowPassFrame *frame,
    unsigned layer,unsigned width,unsigned height,double opacity,const struct DesktopSnowStyle *style)
{
    s->particles=0;
    if (!(opacity>0) || !s->burst_end || s->clock>=s->burst_end) return;
    const double now=desktop_snow_burst_clock(s),scale=glass_snow_scale(height);
    const struct QuadRect clip=quad_rect_intersect((struct QuadRect){0,0,(int32_t)width,(int32_t)height},
        (struct QuadRect){s->burst_bounds.x0,s->burst_bounds.y0,s->burst_bounds.x1,s->burst_bounds.y1});
    if (quad_rect_empty(clip)) return;
    frame->bursts=s->bursts;
    unsigned i=0,runs=0;
    while (i<SNOW_BURST_MAX && runs<16) {
        while (i<SNOW_BURST_MAX && (!s->bursts[i].seed || desktop_snow_burst_age(now,&s->bursts[i])>=desktop_snow_life(&s->bursts[i]))) ++i;
        const unsigned first=i;
        while (i<SNOW_BURST_MAX && s->bursts[i].seed && desktop_snow_burst_age(now,&s->bursts[i])<desktop_snow_life(&s->bursts[i])) ++i;
        if (i==first) break;
        const struct SnowBatch b={.before_layer=(uint16_t)layer,.first=(uint16_t)first,.count=(uint16_t)(i-first),.kind=SNOW_BURST,
            .push={.output={width,height},.scale=scale,.time=now,.motion={1400*scale*style->gravity},.appearance={0,0,opacity,0}}};
        desktop_snow_batch(frame,&b,&clip,1);
        s->particles+=i-first;
        ++runs;
    }
}

static inline unsigned desktop_snow_motion_slot(const struct DesktopSnow *s)
{
    uint32_t used=0;
    for (unsigned i=0;i<DESKTOP_SNOW_LEDGES;++i)
        if (s->ledges[i].geometry.samples && s->ledges[i].motion_index)
            used|=1u<<(s->ledges[i].motion_index-1);
    for (unsigned i=0;i<BROOK_DESKTOP_LAYER_LIMIT;++i) if (!(used&(1u<<i))) return i+1;
    return 0;
}

static inline struct GlassSnowLedge desktop_snow_geometry(const struct DesktopSnowLedgeInput *input,
    const struct DesktopSnowHead *heads,unsigned head_count)
{
    struct GlassSnowLedge geometry={0};
    const struct BrookDesktopSurface *surface=&input->surface;
    if (!surface->opacity) return geometry;
    double scale=0,room=0;
    for (unsigned i=0;i<head_count;++i) {
        const struct QuadRect r=heads[i].rect;
        if (surface->x>=r.x1 || surface->x+(int64_t)surface->width<=r.x0 ||
            surface->y<r.y0 || surface->y>=r.y1) continue;
        if (!scale) scale=glass_snow_scale((unsigned)(r.y1-r.y0));
        room=fmax(room,surface->y-r.y0);
    }
    if (!scale) return geometry;
    /* Retain measured head room even when the top snap disqualifies the
     * ledge, so the former cap can fade until its tracked strip is clean. */
    geometry.room=room;geometry.scale=scale;
    const unsigned radius=surface->radii[0]>surface->radii[1]?surface->radii[0]:surface->radii[1];
    (void)glass_snow_ledge_geometry(&geometry,surface->kind,surface->x,surface->y,surface->width,room,radius,scale);
    return geometry;
}

static inline void desktop_snow_set_outputs(struct DesktopSnow *s,const struct brook_output_desc *outputs,
                                             unsigned count,unsigned width,unsigned height)
{
    for (unsigned i=0;i<BROOK_OUTPUTS_MAX;++i) {
        struct DesktopSnowHead *head=&s->heads[i];
        const struct brook_output_desc *o=i<count?&outputs[i]:NULL;
        if (o && (o->flags&BROOK_OUTPUT_ENABLED) && o->width && o->height &&
            o->x>=0 && o->y>=0 && o->x+(int64_t)o->width<=width && o->y+(int64_t)o->height<=height) {
            if (head->id!=o->id || !head->motion.seed)
                head->motion=(struct GlassSnowHead){.seed=glass_snow_hash(o->id+0x1ab9u)};
            head->id=o->id;
            head->rect=(struct QuadRect){o->x,o->y,o->x+(int32_t)o->width,o->y+(int32_t)o->height};
        } else head->rect=(struct QuadRect){0};
    }
    if (!count) {
        if (!s->heads[0].motion.seed) s->heads[0].motion.seed=0x325ca3u;
        s->heads[0].rect=(struct QuadRect){0,0,(int32_t)width,(int32_t)height};
    }
}

static inline void desktop_snow_air_plan(struct DesktopSnow *s,struct SnowPassFrame *frame,
    const struct QuadRect *covers,unsigned cover_count,unsigned width,unsigned height,unsigned shell_layer,int lite,
    double opacity,int advance,double dt,const struct DesktopSnowStyle *style,struct DesktopDamageSet *changes)
{
    const double wind=glass_snow_wind((double)s->clock*1e-9,0x4102au)*style->wind;
    s->flakes=0;
    for (unsigned head_no=0;head_no<BROOK_OUTPUTS_MAX;++head_no) {
        struct DesktopSnowHead *head=&s->heads[head_no];
        const struct QuadRect r=head->rect;
        if (quad_rect_empty(r)) continue;
        const unsigned w=(unsigned)(r.x1-r.x0),h=(unsigned)(r.y1-r.y0);
        struct QuadRect clips[QUAD_PLAN_MAX_PIECES];
        const unsigned n=desktop_snow_clips(r,covers,cover_count,clips);
        if (!n) continue;
        if (advance) glass_snow_head_step(&head->motion,dt,style->speed,wind,w,h,1);
        if (!(opacity>0) || !(s->shower.density>0)) continue;
        const double scale=glass_snow_scale(h);
        unsigned counts[GLASS_SNOW_LAYERS];
        (void)glass_snow_counts(w,h,(unsigned)fmin(200,s->shower.density*100*style->density),lite,counts);
        counts[2]=(unsigned)fmin(GLASS_SNOW_MAX_FLAKES-counts[0]-counts[1],counts[2]*style->near_layer);
        const unsigned before=s->flakes;
        const unsigned near_front=(unsigned)(counts[2]*style->front);
        counts[2]-=near_front;
        for (unsigned i=0;i<GLASS_SNOW_LAYERS;++i) {
            const struct GlassSnowLayer *a=&glass_snow_layers[i];
            if (!counts[i] && (i!=2 || !near_front)) continue;
            struct SnowBatch batch={.before_layer=1,.kind=SNOW_AIR,.count=(uint16_t)counts[i],
                .push={.rect={r.x0,r.y0,w,h},.output={width,height},.scale=scale,.time=s->sway_time,
                    .motion={head->motion.fall[i],head->motion.drift[i],a->sway*scale*style->sway,a->period_min},
                    .appearance={a->size_min*style->size,a->size_max*style->size,a->alpha*opacity,a->softness},
                    .info={head->motion.seed+19u*i,i,(unsigned)a->period_max}}};
            if (counts[i]) desktop_snow_batch(frame,&batch,clips,n);
            s->flakes+=counts[i];
            if (i==2 && near_front) {
                batch.before_layer=(uint16_t)shell_layer;
                batch.first=(uint16_t)counts[2];batch.count=(uint16_t)near_front;
                desktop_snow_batch(frame,&batch,&r,1);
                s->flakes+=near_front;
                const struct GlassSnowRect front={r.x0,r.y0,r.x1,r.y1};
                desktop_snow_damage(&s->footprint,front,width,height);
                if (advance) desktop_snow_damage(changes,front,width,height);
            }
        }
        if (s->flakes!=before) for (unsigned i=0;i<n;++i) {
            const struct GlassSnowRect rect={clips[i].x0,clips[i].y0,clips[i].x1,clips[i].y1};
            desktop_snow_damage(&s->footprint,rect,width,height);
            if (advance) desktop_snow_damage(changes,rect,width,height);
        }
    }
}

static inline void desktop_snow_cap_plan(struct DesktopSnow *s,struct SnowPassFrame *frame,
    const struct DesktopSnowLedge *ledge,unsigned row,const struct QuadRect *above,unsigned above_count,
    unsigned width,unsigned height,int lite,double opacity,const struct DesktopSnowStyle *style)
{
    if (!(opacity>0) || !ledge->visible) return;
    const struct GlassSnowLedge *g=&ledge->geometry;
    const struct GlassSnowRect strip=glass_snow_strip(g);
    struct QuadRect clips[QUAD_PLAN_MAX_PIECES];
    unsigned n=0;
    for (unsigned j=0;j<BROOK_OUTPUTS_MAX;++j) {
        const struct QuadRect intersection=quad_rect_intersect(s->heads[j].rect,
            (struct QuadRect){strip.x0,strip.y0,strip.x1,strip.y1});
        if (quad_rect_empty(intersection)) continue;
        if (n>=QUAD_PLAN_MAX_PIECES) break;
        /* Heads can mirror. Keep clips disjoint so premultiplied snow draws once. */
        struct QuadRect sub[QUAD_PLAN_MAX_PIECES];
        unsigned more=desktop_snow_clips(intersection,above,above_count,sub);
        for (unsigned i=0;i<n && more;++i) if (!quad_subtract(sub,&more,clips[i])) more=0;
        if (more>QUAD_PLAN_MAX_PIECES-n) continue;
        memcpy(clips+n,sub,more*sizeof(*sub));n+=more;
    }
    if (!n) return;
    frame->rows[row]=ledge->row.texels;
    const struct SnowBatch batch={.before_layer=ledge->layer,.kind=SNOW_CAP,.count=1,
        .push={.rect={g->x,g->top,g->width,(float)g->radius},.output={width,height},.scale=g->scale,.time=s->sway_time,
               .motion={lite || (!s->shower.falling&&!s->ending)?0:style->sparkle*fmin(1,s->shower.density)},
               .appearance={0,0,opacity,opacity*fmin(1,style->max_height)},
               .info={row,g->samples,glass_snow_hash(ledge->window+(uint32_t)ledge->incarnation)}}};
    desktop_snow_batch(frame,&batch,clips,n);
    for (unsigned i=0;i<n;++i)
        desktop_damage_add(&s->footprint,(struct DesktopDamageRect){clips[i].x0,clips[i].y0,clips[i].x1,clips[i].y1},width,height);
    ++s->ledge_count;
}

/* Intel throttle immediately removes the effect. Preserve one strip/air
 * repair in the normal damage debt until an ordinary present completes. */
static inline uint64_t desktop_snow_throttle(struct DesktopSnow *s,unsigned width,unsigned height)
{
    desktop_snow_added(s,&s->footprint,width,height);
    s->footprint.count=0;
    s->flakes=s->ledge_count=s->particles=0;
    s->paused=1;
    return s->owed.count && !s->submitted?s->revision:0;
}

/* Output and visibility are already validated by the renderer. The returned
 * debt is carried through the app-cadence deferral and actual presentation. */
static inline uint64_t desktop_snow_prepare(struct DesktopSnow *s,struct SnowPassFrame *frame,
    const struct BrookWeatherPreferences *prefs,const struct DesktopSnowStyle *style,
    const struct DesktopSnowLedgeInput *ledges,unsigned ledge_count,
    const struct QuadRect *covers,const unsigned *cover_layer,unsigned cover_count,
    unsigned width,unsigned height,unsigned shell_layer,uint64_t now,
    int pause,int lite,double prefill,
    uint32_t (*lifecycle)(uint32_t,uint64_t))
{
    memset(frame,0,sizeof(*frame));
    const int want=prefs->kind==BROOK_WEATHER_SNOW;
    if (pause) {
        s->paused=1;
        s->wall=now;
        return 0;
    }
    const int resumed=s->paused;
    s->paused=0;
    const uint64_t elapsed=s->wall && !resumed?desktop_snow_age(now,s->wall):0;
    s->wall=now;
    s->clock+=elapsed;
    if (want && !s->snowing) {
        s->snowing=1;
        s->leaving=0;
    } else if (!want && s->snowing) {
        s->snowing=0;
        s->leaving=1;
        s->exit_at=s->clock;
    }
    if (!want && !s->leaving) return s->owed.count && !s->submitted?s->revision:0;
    const struct DesktopDamageSet previous=s->footprint;
    s->footprint.count=0;
    struct DesktopDamageSet changes={0};
    const struct GlassSnowTransition fade=s->leaving?glass_snow_switch_away(prefs->kind,s->clock-s->exit_at):
        (struct GlassSnowTransition){1,1,0,0};
    if (s->leaving && !fade.changing) {
        s->leaving=0;
        s->shower=(struct GlassSnowShower){.seed=s->shower.seed};
        memset(s->ledges,0,sizeof(s->ledges));
        memset(s->bursts,0,sizeof(s->bursts));
        s->burst_end=0;s->flakes=s->ledge_count=s->particles=0;
        desktop_snow_added(s,&previous,width,height);
        return s->owed.count && !s->submitted?s->revision:0;
    }

    const int was_air=s->flakes!=0;
    const double dt=elapsed*1e-9;
    if (want) glass_snow_shower_step(&s->shower,dt*style->speed,prefs->fall,prefs->amount_percent,1);
    s->ending=!s->shower.falling && s->shower.density>0;
    const uint64_t air_interval=lite?50000000ull:GLASS_SNOW_FRAME_NS;
    const uint64_t air_elapsed=desktop_snow_age(s->clock,s->air_at);
    const int air_due=air_elapsed>=air_interval || resumed;
    if (air_due) {
        s->air_at=s->clock;
        s->sway_time=glass_snow_wrap(s->sway_time+air_elapsed*1e-9*style->speed,840);
    }
    desktop_snow_air_plan(s,frame,covers,cover_count,width,height,shell_layer,lite,fade.air_alpha,
                           air_due,air_due?air_elapsed*1e-9:0,style,&changes);
    if (was_air && !s->flakes) for (unsigned i=0;i<previous.count;++i)
        desktop_damage_add(&changes,previous.rects[i],width,height);

    const uint64_t deposit_age=desktop_snow_age(s->clock,s->deposit_at),melt_age=desktop_snow_age(s->clock,s->melt_at);
    const int deposit=want && s->shower.falling && deposit_age>=GLASS_SNOW_DEPOSIT_NS;
    const int melt=want && !s->shower.falling && melt_age>=60000000000ull;
    if (!s->shower.falling || deposit) s->deposit_at=s->clock;
    if (s->shower.falling || melt) s->melt_at=s->clock;
    s->ledge_count=0;
    const int reset_prefill=want && prefill>=0 && (!s->prefill_known || prefill!=s->prefill);
    s->prefill=prefill;s->prefill_known=prefill>=0;
    for (unsigned i=0;i<DESKTOP_SNOW_LEDGES;++i) s->ledges[i].seen=0;
    const uint64_t height_before=s->height_cpu_ns;
    if (prefs->settle || s->leaving) for (unsigned i=0;i<ledge_count;++i) {
        struct DesktopSnowLedge *l=desktop_snow_find(s,&ledges[i]);
        if (!l) continue;
        const struct BrookDesktopSurface *surface=&ledges[i].surface;
        struct GlassSnowLedge g=desktop_snow_geometry(&ledges[i],s->heads,BROOK_OUTPUTS_MAX);
        if (!g.samples || l->seen) {
            if (!g.samples && g.scale && g.room<8*g.scale && l->visible && !l->lifecycle) {
                l->fading=s->clock;l->lifecycle=BROOK_DESKTOP_SNOW_MAXIMIZED;
            }
            continue;
        }
        if (l->lifecycle) {
            desktop_snow_damage(&changes,glass_snow_strip(&l->geometry),width,height);
            *l=(struct DesktopSnowLedge){0};
        }
        l->seen=1;
        l->layer=(uint16_t)ledges[i].layer;
        const unsigned row=(unsigned)(l-s->ledges);
        const uint32_t seed=glass_snow_hash(surface->window+(uint32_t)surface->incarnation+surface->kind);
        const struct GlassSnowLedge old=l->geometry;
        const int old_visible=l->visible;
        int changed=0;
        if (!old.samples) {
            if (!want) continue;
            l->window=surface->window;l->incarnation=surface->incarnation;l->kind=surface->kind;
            l->motion_index=surface->window?(uint8_t)desktop_snow_motion_slot(s):0;
            if (l->motion_index) memset(&s->motion[l->motion_index-1],0,sizeof(s->motion[0]));
            l->still=s->clock;
            l->geometry=g;
            if (prefill>0) changed=glass_snow_row_prefill(&l->row,&g,seed,prefill);
        } else if (old.width!=g.width || old.samples!=g.samples) {
            struct GlassSnowRow resized={0};
            const double lost=glass_snow_row_resize(&resized,&l->row,&old,&g);
            if (want) desktop_snow_emit(s,l,lost,0,0,400,style,&g);
            l->row=resized;
            changed=1;
        }
        if (!old.samples || old.x!=g.x || old.top!=g.top || old.width!=g.width)
            l->still=s->clock;
        l->geometry=g;
        if (reset_prefill && old.samples) changed|=glass_snow_row_prefill(&l->row,&g,seed,prefill);
        struct QuadRect above[BROOK_DESKTOP_LAYER_LIMIT+16];
        unsigned above_count=0;
        for (unsigned j=0;j<cover_count && above_count<sizeof(above)/sizeof(above[0]);++j)
            if (cover_layer[j]>=l->layer) above[above_count++]=covers[j];
        if (want && l->motion_index) {
            const struct BrookMotionResult motion=brook_motion_sample(&s->motion[l->motion_index-1],g.x,g.top,s->clock,g.scale,style->grip);
            if (motion.shake) {l->shear=s->clock;l->burst_spent=0;}
            if (!l->shear && motion.shed) l->burst_spent=0;
            const uint64_t shear_age=desktop_snow_age(s->clock,l->shear);
            const double fraction=l->shear?glass_snow_shake_fraction(shear_age>elapsed?shear_age-elapsed:0,shear_age):motion.shed;
            if (fraction>0) {
                double area=0;
                for (unsigned j=0;j<g.samples;++j) area+=l->row.height[j]/256.0;
                l->burst_spent+=(uint16_t)desktop_snow_emit(s,l,area*g.width/(g.samples-1)*fraction,motion.vx,motion.vy,
                    400u-l->burst_spent,style,NULL);
                changed|=glass_snow_row_shed(&l->row,&g,fraction,NULL);
            }
            if (l->shear && shear_age>=GLASS_SNOW_SHEAR_NS) l->shear=0;
        }
        if (deposit && desktop_snow_age(s->clock,l->still)>=GLASS_SNOW_STILL_NS) {
            const uint64_t start=frame_thread_cpu_ns();
            uint8_t sheltered[GLASS_SNOW_MAX_SAMPLES]={0};
            desktop_snow_shelter(&g,above,above_count,sheltered);
            const double deposit_dt=fmin(deposit_age*1e-9,0.5)*style->settle_rate*style->speed;
            changed|=glass_snow_row_step(&l->row,&g,sheltered,seed,s->step,deposit_dt,prefs->amount_percent,1);
            const uint64_t end=frame_thread_cpu_ns();
            if (end>=start && end!=UINT64_MAX) s->height_cpu_ns+=end-start;
        }
        if (melt) {
            const uint64_t start=frame_thread_cpu_ns();
            changed|=glass_snow_row_step(&l->row,&g,NULL,seed,s->step,melt_age*1e-9*style->melt,0,0);
            const uint64_t end=frame_thread_cpu_ns();
            if (end>=start && end!=UINT64_MAX) s->height_cpu_ns+=end-start;
        }
        if (changed || resumed) l->visible=(uint8_t)desktop_snow_row_visible(l);
        if (old_visible && (changed || old.x!=g.x || old.top!=g.top || old.width!=g.width))
            desktop_snow_damage(&changes,glass_snow_strip(&old),width,height);
        if (l->visible && (changed || resumed || old.x!=g.x || old.top!=g.top ||
            (s->leaving && air_due))) desktop_snow_damage(&changes,glass_snow_strip(&g),width,height);
        desktop_snow_cap_plan(s,frame,l,row,above,above_count,width,height,lite,fade.cap_alpha,style);
    }
    for (unsigned i=0;i<DESKTOP_SNOW_LEDGES;++i) {
        struct DesktopSnowLedge *l=&s->ledges[i];
        if (!l->geometry.samples || l->seen) continue;
        unsigned event=l->lifecycle;
        if (!event && want && l->visible && l->window && lifecycle) {
            event=lifecycle(l->window,l->incarnation);
            l->fading=s->clock;
            l->lifecycle=(uint8_t)event;
            if (event==BROOK_DESKTOP_SNOW_CLOSED) {
                double area=0;
                for (unsigned j=0;j<l->geometry.samples;++j) area+=l->row.height[j]/256.0;
                desktop_snow_emit(s,l,area*l->geometry.width/(l->geometry.samples-1),0,0,120,style,NULL);
            }
        }
        if (l->visible) {
            const uint64_t duration=event==BROOK_DESKTOP_SNOW_MINIMIZED?GLASS_SNOW_MINIMISE_NS:
                event==BROOK_DESKTOP_SNOW_MAXIMIZED?GLASS_SNOW_MAXIMISE_NS:0;
            const uint64_t age=desktop_snow_age(s->clock,l->fading);
            if (duration>age) {
                l->layer=(uint16_t)shell_layer;
                desktop_snow_cap_plan(s,frame,l,i,covers,cover_count,width,height,lite,
                    fade.cap_alpha*(1-(double)age/duration),style);
                if (air_due) desktop_snow_damage(&changes,glass_snow_strip(&l->geometry),width,height);
                continue;
            }
            desktop_snow_damage(&changes,glass_snow_strip(&l->geometry),width,height);
        }
        *l=(struct DesktopSnowLedge){0};
    }
    if (deposit) ++s->step;
    if (s->height_cpu_ns>height_before) {
        ++s->cpu_steps;
        const uint64_t work=s->height_cpu_ns-height_before;
        if (work>s->height_cpu_max_ns) s->height_cpu_max_ns=work;
    }
    const int had_bursts=s->particles!=0;
    desktop_snow_burst_plan(s,frame,shell_layer,width,height,fade.air_alpha,style);
    if (s->particles) desktop_snow_damage(&s->footprint,s->burst_bounds,width,height);
    const uint64_t particle_interval=lite?50000000ull:16666667ull;
    if ((s->particles && desktop_snow_age(s->clock,s->particles_at)>=particle_interval) ||
        (had_bursts && !s->particles)) {
        desktop_snow_damage(&changes,s->burst_bounds,width,height);
        s->particles_at=s->clock;
    }
    desktop_snow_added(s,&changes,width,height);
    return s->owed.count && !s->submitted?s->revision:0;
}
