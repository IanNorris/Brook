/* QEMU guest for scripts/test_audio_persist_qemu.py. One boot per phase:
 *   first   - no saved file: unmuted 30% and audible; set muted 65, check the file
 *   second  - restored muted 65; set 42 unmuted, check the file, then tear it
 *   corrupt - torn file: default 30% unmuted; a change rewrites a valid file
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "../../shared/brook_audio_control.h"

static const char *path = "/data/home/.config/brook/audio.json";
static int fail(const char *why){printf("AUDIO_PERSIST_FAIL %s errno=%d\n",why,errno);return 1;}
static long query(void){return syscall(BROOK_SYS_AUDIO_CONTROL,0L,0L);}
static int set(unsigned v){return syscall(BROOK_SYS_AUDIO_CONTROL,1L,(long)v)==0;}
static int read_file(char *buf,size_t cap){
    int fd=open(path,O_RDONLY);if(fd<0)return -1;
    ssize_t n=read(fd,buf,cap-1);close(fd);if(n<0)return -1;buf[n]=0;return (int)n;
}
/* The saver debounces (~0.75 s quiet); allow a few seconds. */
static int wait_file(const char *expected){
    char buf[256];
    for(int i=0;i<100;++i){
        if(read_file(buf,sizeof(buf))>=0 && !strcmp(buf,expected))return 1;
        usleep(100000);
    }
    printf("AUDIO_PERSIST_FILE got='%s'\n",read_file(buf,sizeof(buf))>=0?buf:"(none)");
    return 0;
}
static int configure(int fd,unsigned long command,int wanted){int actual=wanted;return ioctl(fd,command,&actual)==0 && actual==wanted;}
static int play_tone(void){
    int fd=open("/dev/dsp",O_WRONLY);if(fd<0)return 0;
    if(!configure(fd,0xC0045005,16) || !configure(fd,0xC0045006,2) || !configure(fd,0xC0045002,44100)){close(fd);return 0;}
    static int16_t samples[2048];
    for(unsigned chunk=0;chunk<22;++chunk){
        for(unsigned i=0;i<1024;++i)samples[i*2]=samples[i*2+1]=(((chunk*1024+i)/50)&1)?8000:-8000;
        unsigned done=0;while(done<sizeof(samples)){ssize_t n=write(fd,(const char*)samples+done,sizeof(samples)-done);if(n<=0){close(fd);return 0;}done+=(unsigned)n;}
    }
    if(ioctl(fd,0x5001,0)<0)usleep(1000000);
    close(fd);return 1;
}
int main(int argc,char **argv){
    setvbuf(stdout,NULL,_IONBF,0);
    if(argc<2)return fail("usage");
    const char *phase=argv[1];
    /* The session restore runs when the window manager activates (INIT.RC
     * 'set wm' precedes this program). */
    const long boot=query();
    printf("AUDIO_PERSIST_BOOT phase=%s control=%ld\n",phase,boot);
    char buf[256];
    if(!strcmp(phase,"first")){
        if(read_file(buf,sizeof(buf))>=0)return fail("saved file before first change");
        if(boot!=30)return fail("first-boot default is not unmuted 30%");
        if(!play_tone())return fail("tone");
        puts("AUDIO_PERSIST_TONE_DONE");
        if(!set(BROOK_AUDIO_MUTED|65))return fail("set muted 65");
        if(!wait_file("{\"version\":1,\"volume\":65,\"muted\":true}\n"))return fail("saved muted 65");
    } else if(!strcmp(phase,"second")){
        if(boot!=(long)(BROOK_AUDIO_MUTED|65))return fail("muted 65 not restored");
        /* A slider-like burst: one save of the final value. */
        for(unsigned v=50;v>=42;--v){if(!set(v))return fail("set burst");usleep(20000);}
        if(!wait_file("{\"version\":1,\"volume\":42,\"muted\":false}\n"))return fail("saved 42");
        if(query()!=42)return fail("live 42");
        /* Tear the file as a crash without the atomic rename would. */
        int fd=open(path,O_WRONLY|O_TRUNC);if(fd<0)return fail("open for corruption");
        const char torn[]="{\"version\":1,\"vol";
        if(write(fd,torn,sizeof(torn)-1)!=(ssize_t)(sizeof(torn)-1) || fsync(fd))return fail("corrupt write");
        close(fd);
    } else if(!strcmp(phase,"corrupt")){
        if(boot!=30)return fail("corrupt file did not fall back to unmuted 30%");
        if(read_file(buf,sizeof(buf))<0 || strcmp(buf,"{\"version\":1,\"vol"))return fail("corrupt file was rewritten without a change");
        if(!set(BROOK_AUDIO_MUTED|30))return fail("set mute");
        if(!wait_file("{\"version\":1,\"volume\":30,\"muted\":true}\n"))return fail("rewrite after corrupt");
    } else return fail("unknown phase");
    sync();
    printf("AUDIO_PERSIST_OK %s\n",phase);
    return 0;
}
