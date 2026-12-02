/* brook_frame_stamps.h (int30o): off by default, marker toggles, buffered
 * output only at the flush interval, overflow counted as a drop line. */
#define BROOK_FRAME_STAMPS_BYTES 256u
#include "brook_frame_stamps.h"
#include <assert.h>
#include <sys/stat.h>

static size_t file_text(const char *path,char *out,size_t cap){
    int fd=open(path,O_RDONLY);if(fd<0){out[0]=0;return 0;}
    ssize_t n=read(fd,out,cap-1);close(fd);if(n<0)n=0;out[n]=0;return (size_t)n;
}
int main(void){
    char dir[]="/tmp/frame-stamps-test-XXXXXX";assert(mkdtemp(dir));
    char marker[128],out[128];snprintf(marker,sizeof(marker),"%s/marker",dir);snprintf(out,sizeof(out),"%s/out.jsonl",dir);
    setenv("FST_OUT",out,1);unsetenv("FST_ON");
    struct brook_frame_stamps s=BROOK_FRAME_STAMPS_INIT("test","FST_ON",marker,"FST_OUT");
    uint64_t now=1000000000ull;
    assert(!brook_frame_stamps_poll(&s,now) && !s.on);
    brook_frame_stamps_emit(&s,"{\"ev\":\"x\"}");assert(!s.events);
    close(open(marker,O_CREAT|O_WRONLY,0644));
    now+=500000000ull;assert(!brook_frame_stamps_poll(&s,now) && !s.on);   /* checked once a second */
    now+=600000000ull;assert(brook_frame_stamps_poll(&s,now) && s.on);
    brook_frame_stamps_emit(&s,"{\"ev\":\"hdr\",\"t\":%llu}",(unsigned long long)now);
    brook_frame_stamps_emit(&s,"{\"ev\":\"tick\",\"t\":%d}",2);
    char text[4096];
    assert(!file_text(out,text,sizeof(text)));            /* nothing written before the flush interval */
    now+=BROOK_FRAME_STAMPS_FLUSH_NS;brook_frame_stamps_poll(&s,now);
    file_text(out,text,sizeof(text));
    assert(!strcmp(text,"{\"ev\":\"hdr\",\"t\":2100000000}\n{\"ev\":\"tick\",\"t\":2}\n"));
    for(int i=0;i<64;++i)brook_frame_stamps_emit(&s,"{\"ev\":\"cb\",\"n\":%d}",i);
    assert(s.dropped>0);
    unlink(marker);now+=BROOK_FRAME_STAMPS_CHECK_NS;assert(!brook_frame_stamps_poll(&s,now) && !s.on);
    file_text(out,text,sizeof(text));
    assert(strstr(text,"{\"ev\":\"cb\",\"n\":0}\n") && strstr(text,"{\"ev\":\"drop\","));
    /* Every line is a whole JSON object. */
    for(char *p=text;*p;){char *e=strchr(p,'\n');assert(e && *p=='{' && e[-1]=='}');p=e+1;}
    unlink(out);rmdir(dir);
    printf("FRAME_STAMPS_PASS\n");
    return 0;
}
