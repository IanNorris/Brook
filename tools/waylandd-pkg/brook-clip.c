/* brook-clip: set or read the desktop clipboard through waylandd's control
 * socket (<runtime dir>/<WAYLAND_DISPLAY>-clipboard; only waylandd's own user
 * or root may connect). waylandd keeps the bytes, so the clipboard outlives
 * this program, and offers them to Wayland clients and, through brook-xwm,
 * to X11 (Xwayland) clients.
 *
 *   brook-clip [--type MIME]... [--file PATH]   set (stdin without --file)
 *   brook-clip --get MIME                       write the bytes to stdout
 *   brook-clip --targets                        list the offered types
 *   brook-clip --clear
 * Without --type, a .png/.jpg/.jpeg/.bmp/.gif/.webp/.txt file name decides;
 * stdin defaults to UTF-8 text. Exit: 0 ok, 1 failed or nothing to read,
 * 2 usage, 3 no clipboard service (waylandd not running). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "clipboard-wire.h"

#define MAX_BYTES (96u<<20)

static int usage(void) {
    fprintf(stderr,"usage: brook-clip [--type MIME]... [--file PATH] | --get MIME | --targets | --clear\n");
    return 2;
}
static int connect_service(void) {
    const char *display=getenv("WAYLAND_DISPLAY");
    if (!display || !*display) display="wayland-0";
    if (display[0]!='/' && strchr(display,'/')) return -1;
    const char *dirs[2]={getenv("XDG_RUNTIME_DIR"),"/tmp"};
    for (unsigned i=0;i<2;++i) {
        if (!dirs[i] || !*dirs[i]) continue;
        struct sockaddr_un a;memset(&a,0,sizeof(a));a.sun_family=AF_UNIX;
        const int n=display[0]=='/'?snprintf(a.sun_path,sizeof(a.sun_path),"%s-clipboard",display):
            snprintf(a.sun_path,sizeof(a.sun_path),"%s/%s-clipboard",dirs[i],display);
        if (n<0 || (size_t)n>=sizeof(a.sun_path)) continue;
        int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);
        if (fd<0) return -1;
        if (!connect(fd,(struct sockaddr *)&a,sizeof(a))) return fd;
        close(fd);
    }
    return -1;
}
static int write_all(int fd,const void *data,size_t size) {
    const uint8_t *p=data;
    while (size) {
        ssize_t n=write(fd,p,size);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return 0;
        p+=n;size-=(size_t)n;
    }
    return 1;
}
static uint8_t *read_all(int fd,size_t *size) {
    size_t capacity=65536,used=0;uint8_t *data=malloc(capacity);
    if (!data) return NULL;
    for (;;) {
        if (used==capacity) {
            if (capacity>=MAX_BYTES) { free(data);errno=EFBIG;return NULL; }
            capacity*=2;uint8_t *grown=realloc(data,capacity);
            if (!grown) { free(data);return NULL; }
            data=grown;
        }
        ssize_t n=read(fd,data+used,capacity-used);
        if (n<0 && errno==EINTR) continue;
        if (n<0) { free(data);return NULL; }
        if (!n) break;
        used+=(size_t)n;
    }
    if (used>MAX_BYTES) { free(data);errno=EFBIG;return NULL; }
    *size=used;return data;
}
static const char *type_for(const char *path) {
    const char *dot=path?strrchr(path,'.'):NULL;
    if (!dot) return NULL;
    static const char *const map[][2]={{".png","image/png"},{".jpg","image/jpeg"},{".jpeg","image/jpeg"},
        {".bmp","image/bmp"},{".gif","image/gif"},{".webp","image/webp"},{".txt","text/plain;charset=utf-8"}};
    for (unsigned i=0;i<sizeof(map)/sizeof(map[0]);++i) if (!strcasecmp(dot,map[i][0])) return map[i][1];
    return NULL;
}
static int simple(const char *line,int to_stdout) {
    int fd=connect_service();
    if (fd<0) { fprintf(stderr,"brook-clip: no clipboard service\n");return 3; }
    if (!write_all(fd,line,strlen(line))) { close(fd);return 1; }
    size_t size=0;uint8_t *reply=read_all(fd,&size);close(fd);
    if (!reply) return 1;
    int ok=1;
    if (to_stdout) ok=size && write_all(1,reply,size);
    else ok=size>=3 && !memcmp(reply,"OK\n",3);
    if (!to_stdout && !ok) fprintf(stderr,"brook-clip: %.*s",(int)size,(const char *)reply);
    free(reply);return ok?0:1;
}
int main(int argc,char **argv) {
    const char *types[CLIP_WIRE_MAX_MIMES];unsigned type_count=0;
    const char *file=NULL,*get=NULL;int targets=0,clear=0;
    for (int i=1;i<argc;++i) {
        if (!strcmp(argv[i],"--type") && i+1<argc) {
            if (type_count==CLIP_WIRE_MAX_MIMES || !clip_wire_mime_valid(argv[i+1])) return usage();
            types[type_count++]=argv[++i];
        } else if (!strcmp(argv[i],"--file") && i+1<argc) file=argv[++i];
        else if (!strcmp(argv[i],"--get") && i+1<argc) get=argv[++i];
        else if (!strcmp(argv[i],"--targets")) targets=1;
        else if (!strcmp(argv[i],"--clear")) clear=1;
        else return usage();
    }
    if ((get!=NULL)+targets+clear>1 || ((get || targets || clear) && (file || type_count))) return usage();
    if (targets) return simple("TARGETS\n",1);
    if (clear) return simple("CLEAR\n",0);
    if (get) {
        if (!clip_wire_mime_valid(get)) return usage();
        char line[CLIP_WIRE_MIME_MAX+8];snprintf(line,sizeof(line),"GET %s\n",get);
        return simple(line,1);
    }
    if (!type_count) {
        const char *guess=file?type_for(file):"text/plain;charset=utf-8";
        if (!guess) { fprintf(stderr,"brook-clip: give --type for %s\n",file);return 2; }
        types[type_count++]=guess;
    }
    int in=0;
    if (file && (in=open(file,O_RDONLY|O_CLOEXEC))<0) { fprintf(stderr,"brook-clip: %s: %s\n",file,strerror(errno));return 1; }
    size_t size=0;uint8_t *data=read_all(in,&size);
    if (file) close(in);
    if (!data) { fprintf(stderr,"brook-clip: read failed: %s\n",strerror(errno));return 1; }
    int fd=connect_service();
    if (fd<0) { free(data);fprintf(stderr,"brook-clip: no clipboard service\n");return 3; }
    char header[CLIP_WIRE_MAX+64];size_t used=(size_t)snprintf(header,sizeof(header),"SET %zu",size);
    for (unsigned i=0;i<type_count && used<sizeof(header)-1;++i)
        used+=(size_t)snprintf(header+used,sizeof(header)-used," %s",types[i]);
    if (used>=sizeof(header)-1) { free(data);close(fd);return usage(); }
    header[used++]='\n';
    int ok=write_all(fd,header,used) && write_all(fd,data,size);
    free(data);
    if (!ok) { close(fd);fprintf(stderr,"brook-clip: write failed\n");return 1; }
    char reply[64];size_t got=0;
    while (got<sizeof(reply)-1) {
        ssize_t n=read(fd,reply+got,sizeof(reply)-1-got);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        got+=(size_t)n;
        if (memchr(reply,'\n',got)) break;
    }
    close(fd);reply[got]=0;
    if (got>=3 && !memcmp(reply,"OK\n",3)) return 0;
    fprintf(stderr,"brook-clip: %s",got?reply:"no reply\n");
    return 1;
}
