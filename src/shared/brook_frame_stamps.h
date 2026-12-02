#pragma once
/* Frame stamps (int30o): a buffered JSON-lines event log for user-space
 * services (waylandd, Glass), off by default.
 *
 * On while the environment variable `env` is "1" (fixed at the first poll) or
 * while the marker file `marker` exists (checked at most once a second, so a
 * trial toggles it at run time). Events are formatted into a memory buffer;
 * brook_frame_stamps_poll() writes the buffer with write(2) at most every
 * 250 ms, when turning off, and at exit (brook_frame_stamps_close). An event
 * that does not fit is dropped and counted; the next flush writes a
 * {"ev":"drop",...} line. No I/O happens on the event path.
 *
 * Output: $out_env, else /tmp/brook-stamps-<name>-<pid>.jsonl, opened for
 * append. Times are CLOCK_MONOTONIC nanoseconds (one clock for every Brook
 * process and the kernel's flip log). */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef BROOK_FRAME_STAMPS_BYTES
#define BROOK_FRAME_STAMPS_BYTES (1u<<20)
#endif
#define BROOK_FRAME_STAMPS_FLUSH_NS 250000000ull
#define BROOK_FRAME_STAMPS_CHECK_NS 1000000000ull

struct brook_frame_stamps {
    const char *name,*env,*marker,*out_env;
    int on,fd,env_on,checked;
    uint64_t next_check_ns,next_flush_ns,events,dropped,dropped_reported,flushes;
    size_t len;
    char *buf;
    char path[256];
};
#define BROOK_FRAME_STAMPS_INIT(name_,env_,marker_,out_env_) \
    {.name=(name_),.env=(env_),.marker=(marker_),.out_env=(out_env_),.fd=-1}

static inline uint64_t brook_frame_stamps_now(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
    return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;
}
static inline int brook_frame_stamps_on(const struct brook_frame_stamps *s){return s->on;}

static inline void brook_frame_stamps_write_all(int fd,const char *p,size_t n){
    while(n){const ssize_t w=write(fd,p,n);
        if(w>0){p+=w;n-=(size_t)w;}
        else if(w<0 && errno==EINTR)continue;
        else return;}
}
static inline void brook_frame_stamps_emit(struct brook_frame_stamps *s,const char *fmt,...)
    __attribute__((format(printf,2,3)));
/* fmt is one JSON object without the newline. */
static inline void brook_frame_stamps_emit(struct brook_frame_stamps *s,const char *fmt,...){
    if(!s->on || !s->buf)return;
    const size_t room=BROOK_FRAME_STAMPS_BYTES-s->len;
    va_list ap;va_start(ap,fmt);
    const int n=room>1?vsnprintf(s->buf+s->len,room-1,fmt,ap):-1;
    va_end(ap);
    if(n<0 || (size_t)n>=room-1){++s->dropped;return;}
    s->len+=(size_t)n;s->buf[s->len++]='\n';++s->events;
}
static inline void brook_frame_stamps_flush(struct brook_frame_stamps *s){
    if(s->fd<0)return;
    if(s->dropped!=s->dropped_reported){
        char line[96];
        const int n=snprintf(line,sizeof(line),"{\"ev\":\"drop\",\"t\":%llu,\"n\":%llu}\n",
            (unsigned long long)brook_frame_stamps_now(),(unsigned long long)(s->dropped-s->dropped_reported));
        if(s->len)brook_frame_stamps_write_all(s->fd,s->buf,s->len);
        s->len=0;
        if(n>0)brook_frame_stamps_write_all(s->fd,line,(size_t)n);
        s->dropped_reported=s->dropped;
    }
    if(s->len)brook_frame_stamps_write_all(s->fd,s->buf,s->len);
    s->len=0;++s->flushes;
}
static inline void brook_frame_stamps_close(struct brook_frame_stamps *s){
    if(s->fd>=0){brook_frame_stamps_flush(s);close(s->fd);}
    s->fd=-1;s->on=0;s->len=0;
}
/* Call often (each loop or frame). Returns 1 when stamping just turned on:
 * the caller then emits its header line. */
static inline int brook_frame_stamps_poll(struct brook_frame_stamps *s,uint64_t now){
    if(!s->checked){
        s->checked=1;
        const char *e=s->env?getenv(s->env):NULL;
        s->env_on=e && !strcmp(e,"1");
        const char *o=s->out_env?getenv(s->out_env):NULL;
        if(o && *o && strlen(o)<sizeof(s->path))snprintf(s->path,sizeof(s->path),"%s",o);
        else snprintf(s->path,sizeof(s->path),"/tmp/brook-stamps-%s-%ld.jsonl",s->name,(long)getpid());
    }
    int turned_on=0;
    if(!s->next_check_ns || now>=s->next_check_ns){
        s->next_check_ns=now+BROOK_FRAME_STAMPS_CHECK_NS;
        const int want=s->env_on || (s->marker && !access(s->marker,F_OK));
        if(want && !s->on){
            if(!s->buf)s->buf=malloc(BROOK_FRAME_STAMPS_BYTES);
            if(s->buf){
                s->fd=open(s->path,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0644);
                if(s->fd>=0){s->on=1;s->len=0;turned_on=1;s->next_flush_ns=now+BROOK_FRAME_STAMPS_FLUSH_NS;}
            }
        }else if(!want && s->on)brook_frame_stamps_close(s);
    }
    if(s->on && now>=s->next_flush_ns){
        brook_frame_stamps_flush(s);s->next_flush_ns=now+BROOK_FRAME_STAMPS_FLUSH_NS;
    }
    return turned_on;
}
