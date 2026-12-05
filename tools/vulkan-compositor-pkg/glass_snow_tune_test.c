#include "glass_snow_tune.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    struct GlassSnowTune t;
    glass_snow_tune_defaults(&t);
    assert(GLASS_SNOW_TUNE_KEYS==15);
    assert(t.v[GLASS_SNOW_TUNE_FRONT]==0);
    for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i)
        if(i!=GLASS_SNOW_TUNE_FRONT)assert(t.v[i]==1);

    static const char text[]=
        "# comment\r\n  speed = 0.5      # slower\r\n"
        "wind = -5\nfront=1.75\nbrush=2\nsettle_rate=0\n"
        "sparkle = nan\nsway = 1.2 junk\nunknown=99\n"
        "density=1\ndensity=1.5\nwind=inf\nnear = 0.25";
    assert(glass_snow_tune_parse(text,sizeof(text)-1,&t)==8);
    assert(t.v[GLASS_SNOW_TUNE_SPEED]==0.5f && t.v[GLASS_SNOW_TUNE_DENSITY]==1.5f);
    assert(t.v[GLASS_SNOW_TUNE_WIND]==0 && t.v[GLASS_SNOW_TUNE_SETTLE_RATE]==0);
    assert(t.v[GLASS_SNOW_TUNE_FRONT]==1 && t.v[GLASS_SNOW_TUNE_NEAR]==0.25f);
    assert(t.v[GLASS_SNOW_TUNE_SPARKLE]==1 && t.v[GLASS_SNOW_TUNE_SWAY]==1 && t.v[GLASS_SNOW_TUNE_BRUSH]==2);

    static const char binary[]="gravity=2\000garbage\ndensity=0.5";
    assert(glass_snow_tune_parse(binary,sizeof(binary)-1,&t)==1);
    assert(t.v[GLASS_SNOW_TUNE_GRAVITY]==1 && t.v[GLASS_SNOW_TUNE_DENSITY]==0.5f);
    assert(glass_snow_tune_parse(NULL,0,&t)==0 && t.v[GLASS_SNOW_TUNE_DENSITY]==1);
    char oversized[GLASS_SNOW_TUNE_FILE_MAX+1]={0};
    assert(glass_snow_tune_parse(oversized,sizeof(oversized),&t)==0);
    puts("SNOW_TUNE_PARSE_PASS defaults, comments, bounds, unknown keys, and finite values");
}
