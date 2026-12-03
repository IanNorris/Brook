#pragma once
#include "brook_rain_preferences.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

struct GlassRainPreferencesFile {
    struct stat identity;
    int initialized,present;
};

/* Open a bounded snapshot so a rename during read cannot mix generations.
 * The settings app produces regular files via atomic replacement. */
static inline int glass_rain_open_config(const char *path,struct stat *identity)
{
    const int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return -1;
    if(fstat(fd,identity)<0 || !S_ISREG(identity->st_mode)){
        close(fd);errno=EINVAL;return -1;
    }
    return fd;
}

static inline size_t glass_rain_read_text(int fd,char *text,size_t capacity)
{
    size_t count=0;
    while(count<capacity){
        const ssize_t n=read(fd,text+count,capacity-count);
        if(n==0)return count;
        if(n>0)count+=(size_t)n;
        else if(errno!=EINTR)return capacity;
    }
    return capacity;
}

static inline int glass_rain_file_same(const struct stat *a,const struct stat *b)
{
    return a->st_dev==b->st_dev && a->st_ino==b->st_ino && a->st_size==b->st_size &&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec && a->st_mtim.tv_nsec==b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec && a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}

static inline void glass_rain_reload_preferences(struct GlassRainPreferencesFile *file,const char *path,
                                                  struct BrookRainPreferences *settings)
{
    struct stat identity;
    const int fd=glass_rain_open_config(path,&identity);
    if(fd<0){
        if(errno==ENOENT){
            *settings=brook_rain_defaults();
            file->initialized=1;file->present=0;
        }
        return;
    }
    if(!file->present || !glass_rain_file_same(&file->identity,&identity)){
        char text[BROOK_RAIN_FILE_MAX+1];
        const size_t n=glass_rain_read_text(fd,text,sizeof(text));
        if(n<sizeof(text) && !memchr(text,0,n)){
            struct BrookRainPreferences candidate;
            text[n]=0;
            if(brook_rain_parse_preferences(text,&candidate) || !file->initialized)*settings=candidate;
        }
        file->identity=identity;
        file->initialized=1;file->present=1;
    }
    close(fd);
}
