#pragma once
#include "desktop_layers_abi.h"
#include "quad_backdrop.h"

struct DesktopGlassFrameEdges {
    unsigned count;
    struct QuadBackdropTile tiles[3 * BROOK_DESKTOP_LAYER_LIMIT];
};

/* The side and bottom fills in ChromeBuildFrame leave the outer physical
 * pixel as opaque ink. The captured client interior contributes no glass. */
static inline void desktop_glass_frame(struct QuadBackdrop *blur,
                                       struct DesktopGlassFrameEdges *edges,
                                       const struct BrookDesktopSurface *surface,
                                       const struct QuadRect hole,
                                       struct QuadRect layer,unsigned slot,unsigned below)
{
    if(!surface || surface->material!=BROOK_DESKTOP_MATERIAL_GLASS ||
       (surface->kind!=BROOK_DESKTOP_SURFACE_FRAME && surface->kind!=BROOK_DESKTOP_SURFACE_CAPTION_BLOCK))
        return;
    const int32_t right=surface->x+(int32_t)surface->width;
    const int32_t bottom=surface->y+(int32_t)surface->height;
    const int frame=surface->kind==BROOK_DESKTOP_SURFACE_FRAME;
    const struct QuadRect title={surface->x,surface->y,right,frame?surface->clientY:bottom};
    quad_backdrop_add(blur,quad_rect_intersect(layer,title),slot,below,surface->level);
    if(!edges || !frame || !surface->level || quad_rect_empty(hole) ||
       (surface->flags&BROOK_DESKTOP_SURFACE_OPAQUE))return;

    /* Require both the captured layer and the material record to agree on
     * the hole. A stale geometry pair can retain the existing title. */
    const struct QuadRect client={surface->clientX,surface->clientY,
        surface->clientX+(int32_t)surface->clientWidth,surface->clientY+(int32_t)surface->clientHeight};
    const struct QuadRect outer={surface->x,surface->y,right,bottom};
    if(!quad_rect_contains(outer,hole) || !quad_rect_contains(hole,client) ||
       !quad_rect_contains(client,hole))return;
    const struct QuadRect strips[]={
        {outer.x0+1,hole.y0,hole.x0,hole.y1},
        {hole.x1,hole.y0,outer.x1-1,hole.y1},
        {outer.x0+1,hole.y1,outer.x1-1,outer.y1-1}
    };
    for(unsigned i=0;i<sizeof(strips)/sizeof(strips[0]);++i){
        const struct QuadRect clipped=quad_rect_intersect(layer,strips[i]);
        if(quad_rect_empty(clipped) || edges->count>=sizeof(edges->tiles)/sizeof(edges->tiles[0]))continue;
        edges->tiles[edges->count++]=(struct QuadBackdropTile){.screen=clipped,.layer=slot,
            .below=below,.radius=surface->level>24?24:surface->level};
    }
}
