#pragma once
#include <stdint.h>
#include <string.h>

struct QuadUploadRect { uint32_t x, y, width, height; };

/* Compare the visible rows against the exact pixels last uploaded. Return
 * one rectangle covering all changes and ignore padding in the producer's
 * stride. Round the horizontal bounds to 64 pixels for efficient copies. */
static inline struct QuadUploadRect quad_upload_damage(const uint32_t *pixels, uint32_t stride,
                                                       const uint32_t *shadow, uint32_t width,
                                                       uint32_t height)
{
    uint32_t left=width,right=0,top=height,bottom=0;
    for(uint32_t y=0;y<height;++y){
        const uint32_t *src=pixels+(uint64_t)y*stride,*old=shadow+(uint64_t)y*width;
        if(!memcmp(src,old,(size_t)width*4))continue;
        if(y<top)top=y;
        bottom=y+1;
        for(uint32_t x=0;x<left;){
            const uint32_t n=width-x<64?width-x:64;
            if(memcmp(src+x,old+x,(size_t)n*4)){left=x;break;}
            x+=n;
        }
        for(uint32_t end=width;end>right;){
            const uint32_t x=(end-1)&~63u;
            if(memcmp(src+x,old+x,(size_t)(end-x)*4)){right=end;break;}
            end=x;
        }
    }
    if(!bottom)return (struct QuadUploadRect){0};
    return (struct QuadUploadRect){left,top,right-left,bottom-top};
}

static inline void quad_upload_save(uint32_t *shadow, uint32_t width, const uint32_t *pixels,
                                    uint32_t stride, struct QuadUploadRect rect)
{
    for(uint32_t y=rect.y;y<rect.y+rect.height;++y)
        memcpy(shadow+(uint64_t)y*width+rect.x,pixels+(uint64_t)y*stride+rect.x,(size_t)rect.width*4);
}
