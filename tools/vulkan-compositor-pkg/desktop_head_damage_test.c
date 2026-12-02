#include "desktop_head_damage.h"
#include <assert.h>
#include <stdio.h>

static uint64_t area(const struct DesktopDamageSet *s){
    uint64_t a=0;
    for(uint32_t i=0;i<s->count;++i)a+=(uint64_t)(s->rects[i].right-s->rects[i].left)*(uint64_t)(s->rects[i].bottom-s->rects[i].top);
    return a;
}
static int covers(const struct DesktopDamageSet *s,int64_t x,int64_t y){
    for(uint32_t i=0;i<s->count;++i){const struct DesktopDamageRect r=s->rects[i];
        if(x>=r.left && x<r.right && y>=r.top && y<r.bottom)return 1;}
    return 0;
}
int main(void){
    const struct DesktopDamageRect heads[2]={{0,0,3840,2160},{3840,0,7680,2160}};
    /* int30e-switch2: meters at the bottom of head 0, Mission Control on head 1. */
    struct DesktopDamageSet damage={0},out={0};
    desktop_damage_add(&damage,(struct DesktopDamageRect){3600,2100,3800,2140},7680,2160);
    desktop_damage_add(&damage,(struct DesktopDamageRect){3300,2110,3400,2130},7680,2160);
    desktop_damage_add(&damage,(struct DesktopDamageRect){3900,80,4500,480},7680,2160);
    assert(desktop_head_damage(&damage,heads,2,&out)==2);
    assert(out.rects[0].left==3300 && out.rects[0].top==2100 && out.rects[0].right==3800 && out.rects[0].bottom==2140);
    assert(out.rects[1].left==3900 && out.rects[1].top==80 && out.rects[1].right==4500 && out.rects[1].bottom==480);
    struct DesktopDamageSet box={1,{{3300,80,4500,2140}}};
    assert(area(&out)*5<area(&box));
    for(uint32_t i=0;i<damage.count;++i)
        for(int64_t y=damage.rects[i].top;y<damage.rects[i].bottom;y+=7)
            for(int64_t x=damage.rects[i].left;x<damage.rects[i].right;x+=7)assert(covers(&out,x,y));
    /* Only head 0 changed: one rectangle, nothing for head 1. */
    struct DesktopDamageSet one={0};
    desktop_damage_add(&one,(struct DesktopDamageRect){10,10,20,20},7680,2160);
    assert(desktop_head_damage(&one,heads,2,&out)==1 && out.rects[0].right==20);
    /* Across the seam: split into two clipped boxes. */
    struct DesktopDamageSet seam={1,{{3830,0,3850,20}}};
    assert(desktop_head_damage(&seam,heads,2,&out)==2);
    assert(out.rects[0].right==3840 && out.rects[1].left==3840 && out.rects[1].right==3850);
    /* Damage outside every output, or no outputs: the caller keeps its union. */
    const struct DesktopDamageRect narrow[1]={{0,0,3840,2160}};
    assert(desktop_head_damage(&seam,narrow,1,&out)==0);
    assert(desktop_head_damage(&seam,heads,0,&out)==0);
    /* A rejected regional plan is redrawn as one full Glass frame, once. */
    struct DesktopDamageSet redraw=out;redraw.count=2;
    assert(desktop_glass_full_redraw(&redraw,7680,2160)==1);
    assert(redraw.count==1 && !redraw.rects[0].left && !redraw.rects[0].top &&
           redraw.rects[0].right==7680 && redraw.rects[0].bottom==2160);
    assert(desktop_glass_full_redraw(&redraw,7680,2160)==0);
    struct DesktopDamageSet small={1,{{0,0,100,100}}};
    assert(desktop_glass_full_redraw(&small,7680,2160)==1 && small.rects[0].right==7680);
    puts("DESKTOP_HEAD_DAMAGE_PASS");
    return 0;
}
