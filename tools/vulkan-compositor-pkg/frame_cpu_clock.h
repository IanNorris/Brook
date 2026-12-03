#pragma once

#include <errno.h>
#include <stdint.h>
#include <time.h>

/* UINT64_MAX is distinct from a thread CPU clock at zero. */
static inline uint64_t frame_thread_cpu_ns(void){
    struct timespec t;
    const int saved=errno;
    const int result=clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    errno=saved;
    if(result || t.tv_sec<0 || t.tv_nsec<0 || t.tv_nsec>=1000000000L ||
       (uint64_t)t.tv_sec>=UINT64_MAX/1000000000ull)return UINT64_MAX;
    return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;
}

static inline uint64_t frame_thread_cpu_add(uint64_t total,uint64_t from,uint64_t to){
    if(total==UINT64_MAX || from==UINT64_MAX || to==UINT64_MAX || to<from ||
       to-from>=UINT64_MAX-total)return UINT64_MAX;
    return total+(to-from);
}
