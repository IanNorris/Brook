/* The owner can tune live weather with get, set, reset or keys. */
#define _POSIX_C_SOURCE 200809L
#include "glass_snow_tune.h"
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *path(void)
{
    const char *override=getenv("BROOK_SNOW_PARAMS");
    return override && *override?override:GLASS_SNOW_TUNE_PATH;
}

static int load(const char *filename,struct GlassSnowTune *t)
{
    const int fd=open(filename,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0){
        if(errno!=ENOENT)return -1;
        glass_snow_tune_defaults(t);
        return 0;
    }
    struct stat st;
    const int stat_result=fstat(fd,&st);
    if(stat_result || !S_ISREG(st.st_mode)){
        const int error=stat_result?errno:EINVAL;
        close(fd);
        errno=error;
        return -1;
    }
    FILE *f=fdopen(fd,"r");
    if(!f){const int error=errno;close(fd);errno=error;return -1;}
    char text[GLASS_SNOW_TUNE_FILE_MAX+1];
    const size_t n=fread(text,1,sizeof(text),f);
    const int error=ferror(f)?errno:n==sizeof(text)?EFBIG:0;
    const int closed=fclose(f);
    if(error){errno=error;return -1;}
    if(closed)return -1;
    glass_snow_tune_parse(text,n,t);
    return 0;
}

static int print(FILE *f,const struct GlassSnowTune *t)
{
    for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i)
        if(fprintf(f,"%s=%.9g\n",glassSnowTuneKeys[i].name,(double)t->v[i])<0)return -1;
    return 0;
}

static int store(const char *filename,const struct GlassSnowTune *t)
{
    const char suffix[]=".XXXXXX";
    const size_t path_length=strlen(filename);
    if(path_length>=4096-sizeof(suffix)){errno=ENAMETOOLONG;return -1;}
    char temporary[4096];
    memcpy(temporary,filename,path_length);
    memcpy(temporary+path_length,suffix,sizeof(suffix));
    const int fd=mkstemp(temporary);
    if(fd<0)return -1;
    FILE *f=fdopen(fd,"w");
    int error=0;
    if(f){
        // The renderer may run under a different desktop UID from this tool.
        if(print(f,t) || fflush(f) || fchmod(fd,0644) || fsync(fd))error=errno;
        if(fclose(f) && !error)error=errno;
    }else{error=errno;close(fd);}
    if(!error && rename(temporary,filename)==0)return 0;
    if(!error)error=errno;
    unlink(temporary);
    errno=error;
    return -1;
}

static int set(const char *filename,int argc,char **argv)
{
    struct GlassSnowTune edited;
    bool touched[GLASS_SNOW_TUNE_KEYS]={false};
    for(int i=0;i<argc;++i){
        const char *equals=strchr(argv[i],'=');
        const int key=equals?glass_snow_tune_key(argv[i],(size_t)(equals-argv[i])):-1;
        if(key<0){
            fprintf(stderr,"brook-snow-tune: unknown key in '%s' (see: brook-snow-tune keys)\n",argv[i]);
            return 2;
        }
        int clamped=0;
        if(!glass_snow_tune_value((unsigned)key,equals+1,strlen(equals+1),&edited.v[key],&clamped)){
            fprintf(stderr,"brook-snow-tune: '%s' is not a finite number\n",equals+1);
            return 2;
        }
        touched[key]=true;
        if(clamped)
            fprintf(stderr,"brook-snow-tune: %s clamped to %g\n",glassSnowTuneKeys[key].name,(double)edited.v[key]);
    }
    struct GlassSnowTune current;
    if(load(filename,&current))return -1;
    for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i)
        if(touched[i])current.v[i]=edited.v[i];
    return store(filename,&current);
}

int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"keys")){
        for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i){
            const struct GlassSnowTuneSpec *spec=&glassSnowTuneKeys[i];
            printf("%-12s %g-%g (default %g)  %s\n",spec->name,
                   (double)spec->minimum,(double)spec->maximum,(double)spec->initial,spec->description);
        }
        return 0;
    }

    const char *filename=path();
    int outcome;
    if(argc==2 && !strcmp(argv[1],"get")){
        struct GlassSnowTune current;
        if(load(filename,&current)){perror(filename);return 1;}
        if(print(stdout,&current) || fflush(stdout)){perror("brook-snow-tune");return 1;}
        return 0;
    }else if(argc>2 && !strcmp(argv[1],"set")){
        outcome=set(filename,argc-2,argv+2);
    }else if(argc==2 && !strcmp(argv[1],"reset")){
        outcome=unlink(filename) && errno!=ENOENT?-1:0;
    }else{
        fprintf(stderr,"usage: brook-snow-tune get | set key=value ... | reset | keys\n");
        return 2;
    }
    if(outcome<0){perror(filename);return 1;}
    return outcome;
}
