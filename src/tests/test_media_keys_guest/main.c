/* QEMU guest for scripts/test_media_keys_qemu.py: report every master volume
 * change the host's injected volume keys cause. */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include "../../shared/brook_audio_control.h"
int main(void){
    setvbuf(stdout,NULL,_IONBF,0);
    long last=syscall(BROOK_SYS_AUDIO_CONTROL,0L,0L);
    printf("MEDIA_KEYS_READY control=%ld\n",last);
    for(int i=0;i<1800;++i){  /* 90 s */
        long now=syscall(BROOK_SYS_AUDIO_CONTROL,0L,0L);
        if(now!=last){printf("MEDIA_KEYS_CONTROL %ld\n",now);last=now;}
        usleep(50000);
    }
    return 0;
}
