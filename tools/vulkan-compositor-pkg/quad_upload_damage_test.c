#include "quad_upload_damage.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    enum { WIDTH=131, STRIDE=141, HEIGHT=5 };
    uint32_t shadow[WIDTH*HEIGHT]={0},pixels[STRIDE*HEIGHT]={0};
    pixels[STRIDE+WIDTH]=1;
    assert(!quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT).height);
    pixels[STRIDE+66]=1;
    struct QuadUploadRect damage=quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT);
    assert(damage.x==64 && damage.y==1 && damage.width==64 && damage.height==1);
    quad_upload_save(shadow,WIDTH,pixels,STRIDE,damage);
    assert(!quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT).height);
    pixels[0]=1;
    pixels[4*STRIDE+130]=1;
    damage=quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT);
    assert(damage.x==0 && damage.y==0 && damage.width==WIDTH && damage.height==HEIGHT);
    quad_upload_save(shadow,WIDTH,pixels,STRIDE,damage);
    assert(!quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT).height);
    pixels[4*STRIDE+130]=0;
    damage=quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT);
    assert(damage.x==128 && damage.y==4 && damage.width==3 && damage.height==1);
    uint32_t random=7;
    for(unsigned step=0;step<512;++step){
        for(unsigned n=0;n<(step%17);++n){
            random=random*1664525u+1013904223u;
            pixels[(random>>8)%(STRIDE*HEIGHT)]=random;
        }
        damage=quad_upload_damage(pixels,STRIDE,shadow,WIDTH,HEIGHT);
        assert(damage.x+damage.width<=WIDTH && damage.y+damage.height<=HEIGHT);
        quad_upload_save(shadow,WIDTH,pixels,STRIDE,damage);
        for(unsigned y=0;y<HEIGHT;++y)
            for(unsigned x=0;x<WIDTH;++x)assert(shadow[y*WIDTH+x]==pixels[y*STRIDE+x]);
    }
    puts("QUAD_UPLOAD_DAMAGE_PASS");
}
