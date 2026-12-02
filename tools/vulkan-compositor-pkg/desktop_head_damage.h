#pragma once
#include "desktop_damage.h"

/* Regional Glass damage per output. One bounding box over a two-head desktop
 * turned small updates on each head (panel meters on head 0, a window on
 * head 1) into a full copy of both 4K heads (int30e-switch2: ~33 MB CE per
 * frame, glass_partial 0). Instead, each output gets the bounds of the damage
 * inside it; an output without damage gets nothing. Returns the number of
 * rectangles written (0: no damage inside any output, use the union). */
enum { DESKTOP_HEAD_DAMAGE_MAX=4 };
static inline unsigned desktop_head_damage(const struct DesktopDamageSet *damage,
                                           const struct DesktopDamageRect *heads,unsigned headCount,
                                           struct DesktopDamageSet *out){
    if(!damage || !heads || !out || !headCount || headCount>DESKTOP_HEAD_DAMAGE_MAX)return 0;
    struct DesktopDamageSet result={0};
    for(unsigned h=0;h<headCount;++h){
        const struct DesktopDamageRect head=heads[h];
        if(head.right<=head.left || head.bottom<=head.top)continue;
        int any=0;struct DesktopDamageRect box={0,0,0,0};
        for(uint32_t i=0;i<damage->count && i<DESKTOP_DAMAGE_MAX_RECTS;++i){
            struct DesktopDamageRect r=damage->rects[i];
            if(r.left<head.left)r.left=head.left;
            if(r.top<head.top)r.top=head.top;
            if(r.right>head.right)r.right=head.right;
            if(r.bottom>head.bottom)r.bottom=head.bottom;
            if(r.right<=r.left || r.bottom<=r.top)continue;
            box=any?desktop_damage_union(box,r):r;any=1;
        }
        if(any)result.rects[result.count++]=box;
    }
    /* Every damaged pixel must stay covered: damage outside all outputs (or
     * overlapping outputs) falls back to the caller's union. */
    for(uint32_t i=0;i<damage->count && i<DESKTOP_DAMAGE_MAX_RECTS;++i){
        const struct DesktopDamageRect r=damage->rects[i];
        if(r.right<=r.left || r.bottom<=r.top)continue;
        int64_t covered=0;
        for(unsigned h=0;h<headCount;++h){
            const struct DesktopDamageRect head=heads[h];
            const int64_t x0=r.left>head.left?r.left:head.left,x1=r.right<head.right?r.right:head.right;
            const int64_t y0=r.top>head.top?r.top:head.top,y1=r.bottom<head.bottom?r.bottom:head.bottom;
            if(x1>x0 && y1>y0)covered+=(x1-x0)*(y1-y0);
        }
        if(covered!=(r.right-r.left)*(r.bottom-r.top))return 0;
    }
    *out=result;
    return result.count;
}

/* A regional Glass plan the quad pass rejected (or could not plan) is redrawn
 * as one full Glass frame, never handed to the software presenter (the
 * 3b1e6846 policy: only conditions that end Glass on a head leave Glass).
 * Returns 1 when draw was partial and is now the whole desktop; 0 when it was
 * already full (the rejection is real). */
static inline int desktop_glass_full_redraw(struct DesktopDamageSet *draw,int64_t width,int64_t height){
    if(!draw || width<=0 || height<=0)return 0;
    if(draw->count==1 && !draw->rects[0].left && !draw->rects[0].top &&
       draw->rects[0].right==width && draw->rects[0].bottom==height)return 0;
    draw->count=1;draw->rects[0]=(struct DesktopDamageRect){0,0,width,height};
    return 1;
}
