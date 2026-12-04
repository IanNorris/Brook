#define _POSIX_C_SOURCE 200809L
#include "glass_rain.h"
#include "glass_rain_preferences_file.h"
#include <assert.h>
#include <stdio.h>

#define MS 1000000ull
#define S (1000*MS)

static uint64_t sample(unsigned cpu,int cpuValid,unsigned gpu,int gpuValid)
{
    return cpu | (uint64_t)gpu<<16 | (uint64_t)!!cpuValid<<32 | (uint64_t)!!gpuValid<<33;
}

static void debug_override(void)
{
    float value=0;
    assert(glass_rain_parse_override(NULL,0,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("junk",4,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("auto\n",5,&value)==GLASS_RAIN_OVERRIDE_AUTO);
    assert(glass_rain_parse_override("0\n",2,&value)==GLASS_RAIN_OVERRIDE_OFF);
    assert(glass_rain_parse_override(" 0.7 \n",6,&value)==GLASS_RAIN_OVERRIDE_FORCED && fabsf(value-0.7f)<1e-6f);
    assert(glass_rain_parse_override("1.5",3,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("nan",3,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("0.7\0junk",8,&value)==GLASS_RAIN_OVERRIDE_NONE);
}

static void drivers_and_modes(void)
{
    struct GlassRain rain;
    glass_rain_init(&rain,1,0);
    assert(rain.settings.mode==BROOK_RAIN_ON && rain.settings.scale==100);
    assert(!glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    glass_rain_feed(&rain,S,sample(95,1,999,1));
    assert(glass_rain_target(&rain)==1);  // System uses the maximum.
    rain.settings.driver=BROOK_RAIN_CPU;
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    rain.settings.driver=BROOK_RAIN_GPU;
    for(unsigned scale=0;scale<=200;scale=scale?scale*2:50){
        rain.settings.scale=scale;
        assert(glass_rain_target(&rain)==fminf((float)scale/100,1));
    }
    rain.settings.scale=50;
    glass_rain_feed(&rain,2*S,sample(999,1,999,0));
    assert(!glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    assert(!strcmp(glass_rain_status(&rain),"load-unavailable"));
    rain.settings.driver=BROOK_RAIN_SYSTEM;
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0.5);
    glass_rain_feed(&rain,3*S,sample(999,0,999,1));
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0.5);
    rain.settings.mode=BROOK_RAIN_OFF;
    assert(glass_rain_target(&rain)==0);
    assert(!glass_rain_tile_eligible(&rain,0,0) && !glass_rain_tile_eligible(&rain,1,1));
    rain.settings.mode=BROOK_RAIN_APP_DECIDES;
    assert(glass_rain_target(&rain)==0.5);
    assert(!glass_rain_tile_eligible(&rain,0,0) && !glass_rain_tile_eligible(&rain,1,0));
    assert(glass_rain_tile_eligible(&rain,1,1));
    rain.settings.mode=BROOK_RAIN_ALWAYS;
    assert(glass_rain_target(&rain)==0.5);
    assert(glass_rain_tile_eligible(&rain,0,0) && glass_rain_tile_eligible(&rain,1,1));
    assert(!glass_rain_tile_eligible(&rain,1,0));
    rain.settings.scale=0;
    assert(glass_rain_target(&rain)==0);
    rain.settings.scale=200;
    assert(glass_rain_target(&rain)==1);
    rain.override=GLASS_RAIN_OVERRIDE_OFF;
    assert(glass_rain_target(&rain)==0);
    rain.settings.mode=BROOK_RAIN_OFF;
    rain.settings.driver=BROOK_RAIN_CPU;
    rain.settings.scale=0;
    rain.override=GLASS_RAIN_OVERRIDE_AUTO;
    assert(glass_rain_target(&rain)==1); // Debug auto picks System and 100%.
    rain.override=GLASS_RAIN_OVERRIDE_FORCED;
    rain.forced=0.7f;
    assert(glass_rain_target(&rain)==0.7f);
    rain.paused=1;
    assert(glass_rain_target(&rain)==0 && glass_rain_effective_override(&rain)==GLASS_RAIN_OVERRIDE_NONE);
    rain.paused=0;rain.enabled=0;
    assert(glass_rain_target(&rain)==0 && glass_rain_effective_override(&rain)==GLASS_RAIN_OVERRIDE_NONE);
}

static void smoothing(void)
{
    struct GlassRain a,b;
    glass_rain_init(&a,1,0);
    glass_rain_init(&b,1,0);
    glass_rain_feed(&a,S,sample(0,1,0,0));
    glass_rain_feed(&b,S,sample(0,1,0,0));
    for(uint64_t t=S+10*MS;t<=7*S;t+=10*MS)
        glass_rain_feed(&a,t,sample(1000,1,0,0));
    for(uint64_t t=S+500*MS;t<=7*S;t+=500*MS)
        glass_rain_feed(&b,t,sample(1000,1,0,0));
    assert(fabsf(a.load[BROOK_RAIN_SYSTEM].value-b.load[BROOK_RAIN_SYSTEM].value)<1e-5f);
    assert(fabsf(a.load[BROOK_RAIN_SYSTEM].value-(1.0f-expf(-1.0f)))<1e-5f);
}

static void frame_lifecycle(void)
{
    struct GlassRain rain;
    glass_rain_init(&rain,1,0);
    assert(!glass_rain_frame(&rain,S,1));
    rain.override=GLASS_RAIN_OVERRIDE_FORCED;rain.forced=0.7f;
    uint64_t revision=glass_rain_frame(&rain,2*S,1);
    assert(revision && rain.drawn==0.7f);
    glass_rain_submitted(&rain,revision);
    assert(!glass_rain_frame(&rain,2*S+10*MS,1));
    glass_rain_retired(&rain,revision,2*S+11*MS,0);
    assert(glass_rain_frame(&rain,2*S+12*MS,1)==revision);
    glass_rain_submitted(&rain,revision);
    glass_rain_retired(&rain,revision,2*S+13*MS,1);
    assert(!glass_rain_frame(&rain,2*S+43*MS,1));
    revision=glass_rain_frame(&rain,2*S+47*MS,1);
    assert(revision);
    glass_rain_submitted(&rain,revision);

    // A fullscreen transition owns its own clearing frame even with a wet
    // submission in flight. Retiring the older frame cannot clear that debt.
    rain.paused=1;
    const uint64_t dry=glass_rain_frame(&rain,2*S+48*MS,1);
    assert(dry && dry!=revision && rain.drawn==0);
    glass_rain_retired(&rain,revision,2*S+49*MS,1);
    assert(glass_rain_frame(&rain,2*S+50*MS,1)==dry);
    glass_rain_submitted(&rain,dry);
    assert(!glass_rain_frame(&rain,2*S+51*MS,1));
    glass_rain_retired(&rain,dry,2*S+52*MS,1);
    for(uint64_t t=3*S;t<5*S;t+=MS)assert(!glass_rain_frame(&rain,t,1));
    rain.paused=0;
    unsigned frames=0;
    for(uint64_t t=5*S;t<6*S;t+=MS){
        revision=glass_rain_frame(&rain,t,1);
        if(revision){++frames;glass_rain_retired(&rain,revision,t,1);}
    }
    assert(frames==30);
    assert(!glass_rain_frame(&rain,6*S,0) && rain.drawn==0);
}

static void replace(const char *path,const char *text)
{
    char temporary[512];
    assert(snprintf(temporary,sizeof(temporary),"%s.tmp",path)>0);
    FILE *file=fopen(temporary,"w");
    assert(file && fputs(text,file)>=0 && !fclose(file));
    assert(!rename(temporary,path));
}

static void preferences_reload(void)
{
    char temp[]="/tmp/brook-rain-test-XXXXXX",path[512],desktop[512];
    assert(mkdtemp(temp));
    assert(snprintf(desktop,sizeof(desktop),"%s/settings.ini",temp)>0);
    assert(brook_rain_preferences_path(desktop,path,sizeof(path)));
    assert(strstr(path,"/rain.ini"));
    struct GlassRainPreferencesFile file={0};
    struct BrookRainPreferences preferences=brook_rain_defaults();

    // Initial invalid value uses the default, with the other fields retained.
    replace(path,"[Rain]\nmode=app-decides\nscale_percent=garbage\ndriver=gpu\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_APP_DECIDES && preferences.scale==100 && preferences.driver==BROOK_RAIN_GPU);
    replace(path,"[Rain]\nmode=always\nscale_percent=200\ndriver=cpu\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_ALWAYS && preferences.scale==200 && preferences.driver==BROOK_RAIN_CPU);
    // An incomplete live replacement keeps the last valid snapshot.
    replace(path,"[Rain]\nmode=off\nscale_percent=0\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_ALWAYS && preferences.scale==200 && preferences.driver==BROOK_RAIN_CPU);
    assert(!unlink(path));
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(brook_rain_preferences_equal(preferences,brook_rain_defaults()));
    assert(!rmdir(temp));
}

/* Live tuning: the params file's text, clamping, the bytes for the shader
 * and the clock's speed. */
static void tune(void){
    struct GlassRainTune t;uint32_t w[4];
    assert(glass_rain_tune_parse(NULL,0,&t)==0);
    for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)assert(t.v[i]==1.0f);
    glass_rain_tune_pack(&t,w);
    assert(w[0]==0x40404040u && w[1]==0x40404040u && w[2]==0x40404040u && w[3]==0x40u);   /* the built-in look */
    const char *text="# tuning\nrunner_speed=2\n  beads = 0.5  \nfoo=3\nglint=1.5 # brighter\nspeed=0.5\r\nsize\n=3\nmist=\nfilm=abc\nswell=nan\nmeander=1e99\n";
    assert(glass_rain_tune_parse(text,strlen(text),&t)==4);            /* unknown keys and bad values are ignored */
    assert(t.v[GLASS_RAIN_TUNE_RUNNER_SPEED]==2.0f && t.v[GLASS_RAIN_TUNE_BEADS]==0.5f && t.v[GLASS_RAIN_TUNE_GLINT]==1.5f);
    assert(t.v[GLASS_RAIN_TUNE_SPEED]==0.5f && t.v[GLASS_RAIN_TUNE_SIZE]==1.0f && t.v[GLASS_RAIN_TUNE_MIST]==1.0f);
    assert(t.v[GLASS_RAIN_TUNE_FILM]==1.0f && t.v[GLASS_RAIN_TUNE_SWELL]==1.0f && t.v[GLASS_RAIN_TUNE_MEANDER]==1.0f);
    glass_rain_tune_pack(&t,w);                                          /* bytes in 64ths, in the shader's order */
    assert(w[0]==0x40404080u && w[1]==0x20404040u && w[2]==0x60404040u && w[3]==0x40u);
    text="speed=100\nrunner_speed=0\nslide_speed=0.2\nmeander=0\nbeads=7\nsize=0.1\nglint=2\nfilm=3.98\nfade=3";   /* clamped */
    assert(glass_rain_tune_parse(text,strlen(text),&t)==9);
    assert(t.v[GLASS_RAIN_TUNE_SPEED]==4.0f && t.v[GLASS_RAIN_TUNE_RUNNER_SPEED]==0.5f && t.v[GLASS_RAIN_TUNE_SLIDE_SPEED]==0.5f);
    assert(t.v[GLASS_RAIN_TUNE_MEANDER]==0.0f && t.v[GLASS_RAIN_TUNE_BEADS]==2.0f && t.v[GLASS_RAIN_TUNE_SIZE]==0.5f);
    assert(t.v[GLASS_RAIN_TUNE_FADE]==1.0f);
    glass_rain_tune_pack(&t,w);
    assert((w[0]&255u)==32u && ((w[0]>>24)&255u)==0u && ((w[1]>>24)&255u)==128u && ((w[2]>>8)&255u)==32u && ((w[2]>>16)&255u)==255u && (w[2]>>24)==128u);
    /* The switches: 0 turns a part off (for slide_speed and film it is the one value allowed below the range). */
    text="runners=0\nslide_speed=0\nfilm=-1\nbeads=0\nmist=0\nfade=0\nstreaks=0";
    assert(glass_rain_tune_parse(text,strlen(text),&t)==7);
    assert(t.v[GLASS_RAIN_TUNE_RUNNERS]==0.0f && t.v[GLASS_RAIN_TUNE_SLIDE_SPEED]==0.0f && t.v[GLASS_RAIN_TUNE_FILM]==0.0f);
    glass_rain_tune_pack(&t,w);
    assert(w[0]==0x40400040u && w[1]==0x00000040u && w[2]==0x40004000u && w[3]==0u);
    assert(glass_rain_tune_parse("beads=0.25",10,&t)==1 && t.v[GLASS_RAIN_TUNE_BEADS]==0.25f && t.v[GLASS_RAIN_TUNE_SPEED]==1.0f);
    assert(glass_rain_tune_key("glint",5)==GLASS_RAIN_TUNE_GLINT && glass_rain_tune_key("glin",4)<0);
    /* The clock: at speed 1 the time since init; at speed 2 twice as fast
     * from then on, without a jump; always inside the 256 s period. */
    struct GlassRain r;glass_rain_init(&r,1,5*S);r.override=GLASS_RAIN_OVERRIDE_FORCED;r.forced=1.0f;
    assert(glass_rain_frame(&r,6*S,1) && fabsf(r.time-1.0f)<1e-6f);glass_rain_retired(&r,r.revision,6*S,1);
    glass_rain_set_speed(&r,6*S,2.0f);
    assert(glass_rain_frame(&r,6*S+500*MS,1) && fabsf(r.time-2.0f)<1e-6f);glass_rain_retired(&r,r.revision,6*S+500*MS,1);
    glass_rain_set_speed(&r,6*S+500*MS,0.25f);
    assert(glass_rain_frame(&r,10*S+500*MS,1) && fabsf(r.time-3.0f)<1e-6f);glass_rain_retired(&r,r.revision,10*S+500*MS,1);
    glass_rain_set_speed(&r,10*S+500*MS,4.0f);
    assert(glass_rain_frame(&r,10*S+500*MS+70*S,1) && fabsf(r.time-27.0f)<1e-4f && r.time<256.0f);
}

int main(void)
{
    debug_override();
    drivers_and_modes();
    smoothing();
    frame_lifecycle();
    preferences_reload();
    tune();
    puts("GLASS_RAIN_PREFERENCES_RUNTIME_PASS");
}
