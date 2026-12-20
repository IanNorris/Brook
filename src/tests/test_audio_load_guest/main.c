// QEMU guest for scripts/test_audio_load_qemu.py: play a square-wave tone
// through /dev/dsp twice, first on an idle machine, then while `spinners`
// busy processes saturate every vCPU. The host checks the captured WAV for
// gaps; the guest reports only what it did.
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int configure(int fd,unsigned long command,int wanted){int actual=wanted;return ioctl(fd,command,&actual)==0 && actual==wanted;}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
// One tone phase of `seconds`; amplitude identifies the phase in the WAV.
static int play(int fd,double seconds,int16_t amplitude){
    static int16_t samples[2048];unsigned long frame=0;const double end=now()+seconds;
    while(now()<end){
        for(unsigned i=0;i<1024;++i,++frame)samples[i*2]=samples[i*2+1]=((frame/50)&1)?amplitude:(int16_t)-amplitude;
        unsigned done=0;while(done<sizeof(samples)){ssize_t n=write(fd,(const char*)samples+done,sizeof(samples)-done);if(n<=0)return 0;done+=(unsigned)n;}
    }
    return 1;
}
int main(int argc,char** argv){
    setvbuf(stdout,NULL,_IONBF,0);
    const int spinners=argc>1?atoi(argv[1]):8;const double seconds=argc>2?atof(argv[2]):8;
    int fd=open("/dev/dsp",O_WRONLY);
    if(fd<0 || !configure(fd,0xC0045005,16) || !configure(fd,0xC0045006,2) || !configure(fd,0xC0045002,44100)){puts("AUDIO_LOAD_FAIL open");return 1;}
    printf("AUDIO_LOAD_PHASE idle\n");
    if(!play(fd,seconds/2,4000)){puts("AUDIO_LOAD_FAIL idle write");return 1;}
    pid_t pids[64];int count=spinners>64?64:spinners;
    for(int i=0;i<count;++i){pids[i]=fork();if(!pids[i]){volatile unsigned long x=0;for(;;)++x;}}
    printf("AUDIO_LOAD_PHASE loaded spinners=%d\n",count);
    const int ok=play(fd,seconds,8000);
    for(int i=0;i<count;++i)if(pids[i]>0)kill(pids[i],SIGKILL);
    for(int i=0;i<count;++i)if(pids[i]>0)waitpid(pids[i],NULL,0);
    if(ioctl(fd,0x5001,0)<0)usleep(1000000); // SNDCTL_DSP_SYNC
    close(fd);
    puts(ok?"AUDIO_LOAD_OK":"AUDIO_LOAD_FAIL loaded write");return ok?0:1;
}
