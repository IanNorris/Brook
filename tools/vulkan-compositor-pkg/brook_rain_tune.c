/* brook-rain-tune: set the live tuning of the rain on glass (glass_rain.h).
 *
 *   brook-rain-tune get                  the values in force, one key=value a line
 *   brook-rain-tune set key=value ...    change some, keeping the others
 *   brook-rain-tune reset                back to the built-in look (removes the file)
 *   brook-rain-tune keys                 the keys, their ranges and what they scale
 *
 * The values live in /tmp/brook-glass-rain-params (BROOK_RAIN_PARAMS names
 * another file, for tests), which the Glass renderer re-reads within a
 * quarter of a second of a change. The file is replaced by rename, so the
 * renderer never reads half of one. Every value is a multiplier of the
 * built-in look, 1 by default, clamped to the key's range. */
#define _POSIX_C_SOURCE 200809L
#include "glass_rain.h"
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

static const char *path(void)
{
    const char *p=getenv("BROOK_RAIN_PARAMS");
    return p && *p?p:"/tmp/brook-glass-rain-params";
}
static void load(struct GlassRainTune *t)
{
    char text[2048];size_t n=0;
    FILE *f=fopen(path(),"r");
    if(f){n=fread(text,1,sizeof(text),f);fclose(f);}
    glass_rain_tune_parse(text,n,t);
}
static void print(FILE *f,const struct GlassRainTune *t)
{
    for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)fprintf(f,"%s=%g\n",glassRainTuneKeys[i].name,(double)t->v[i]);
}
static int store(const struct GlassRainTune *t)
{
    char tmp[512];
    if(snprintf(tmp,sizeof(tmp),"%s.%ld.tmp",path(),(long)getpid())>=(int)sizeof(tmp))return -1;
    FILE *f=fopen(tmp,"w");
    if(!f)return -1;
    print(f,t);
    if(fclose(f) || rename(tmp,path())){unlink(tmp);return -1;}
    return 0;
}
static int usage(void)
{
    fprintf(stderr,"usage: brook-rain-tune get | set key=value ... | reset | keys\n");
    return 2;
}
int main(int argc,char **argv)
{
    struct GlassRainTune t;
    if(argc<2)return usage();
    if(!strcmp(argv[1],"keys") && argc==2){
        for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)
            printf("%-13s %s%g-%g (default 1)  %s\n",glassRainTuneKeys[i].name,glassRainTuneKeys[i].off?"0, ":"",
                (double)glassRainTuneKeys[i].lo,(double)glassRainTuneKeys[i].hi,glassRainTuneKeys[i].what);
        return 0;
    }
    if(!strcmp(argv[1],"get") && argc==2){load(&t);print(stdout,&t);return 0;}
    if(!strcmp(argv[1],"reset") && argc==2){
        if(unlink(path()) && errno!=ENOENT){perror(path());return 1;}
        return 0;
    }
    if(!strcmp(argv[1],"set") && argc>2){
        load(&t);
        for(int i=2;i<argc;++i){
            const char *eq=strchr(argv[i],'=');
            const int key=eq?glass_rain_tune_key(argv[i],(size_t)(eq-argv[i])):-1;
            char *end=NULL;const double v=eq?strtod(eq+1,&end):0.0;
            if(key<0){fprintf(stderr,"brook-rain-tune: unknown key in '%s' (see: brook-rain-tune keys)\n",argv[i]);return 2;}
            if(end==eq+1 || *end || !(v==v) || v<-1e9 || v>1e9){fprintf(stderr,"brook-rain-tune: '%s' is not a number\n",eq+1);return 2;}
            t.v[key]=glass_rain_tune_clamp((unsigned)key,(float)v);
            if((double)t.v[key]!=v)fprintf(stderr,"brook-rain-tune: %s clamped to %g (range %g-%g)\n",glassRainTuneKeys[key].name,
                (double)t.v[key],(double)glassRainTuneKeys[key].lo,(double)glassRainTuneKeys[key].hi);
        }
        if(store(&t)){perror(path());return 1;}
        return 0;
    }
    return usage();
}
