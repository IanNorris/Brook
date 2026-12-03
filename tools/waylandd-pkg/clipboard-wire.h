/* waylandd <-> brook-xwm clipboard channel: a private inherited
 * SOCK_SEQPACKET pair (BROOK_XWM_CLIPBOARD_FD in the helper). One record per
 * message: a type letter, then "\n<mime>" per mime type. A transfer carries
 * its pipe end as SCM_RIGHTS on the same record.
 *   waylandd -> helper  O  the Wayland-side selection now offers these types
 *                          (none: it was cleared); the helper owns CLIPBOARD.
 *                       F  fetch this type from the X owner into the fd.
 *   helper -> waylandd  X  an X client owns CLIPBOARD with these types.
 *                       x  CLIPBOARD has no X owner any more.
 *                       W  an X client wants this type: write it to the fd.
 * Mime types are printable ASCII without spaces, as on the control socket. */
#ifndef BROOK_CLIPBOARD_WIRE_H
#define BROOK_CLIPBOARD_WIRE_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

enum {
    CLIP_WIRE_OFFER='O', CLIP_WIRE_FETCH='F',
    CLIP_WIRE_X_OWNER='X', CLIP_WIRE_X_GONE='x', CLIP_WIRE_REQUEST='W',
    CLIP_WIRE_MAX=4096, CLIP_WIRE_MAX_MIMES=32, CLIP_WIRE_MIME_MAX=255
};

static int clip_wire_mime_valid(const char *mime) {
    size_t n=0;int slash=0;
    if (!mime) return 0;
    for (;mime[n];++n) {
        const unsigned char ch=(unsigned char)mime[n];
        if (ch<=' ' || ch>=0x7f) return 0;
        if (ch=='/') slash=1;
    }
    return n>2 && n<=CLIP_WIRE_MIME_MAX && slash;
}
/* Returns the record length, or 0 when it would not fit (types are dropped
 * from the end rather than truncated). */
static size_t clip_wire_format(char *out,size_t capacity,char type,const char *const *mimes,unsigned count) {
    if (capacity<1) return 0;
    size_t used=0;out[used++]=type;
    for (unsigned i=0;i<count;++i) {
        const size_t n=strlen(mimes[i]);
        if (!clip_wire_mime_valid(mimes[i]) || used+1+n>capacity) continue;
        out[used++]='\n';memcpy(out+used,mimes[i],n);used+=n;
    }
    return used;
}
struct clip_wire_parsed {
    char type;unsigned count;
    char text[CLIP_WIRE_MAX+1];
    const char *mimes[CLIP_WIRE_MAX_MIMES];
};
static int clip_wire_parse(const char *message,size_t length,struct clip_wire_parsed *out) {
    if (!length || length>CLIP_WIRE_MAX) return 0;
    memcpy(out->text,message,length);out->text[length]=0;
    if (memchr(out->text,0,length)) return 0;
    out->type=out->text[0];out->count=0;
    for (char *p=out->text+1;*p;) {
        if (*p!='\n') return 0;
        *p++=0;
        char *end=strchr(p,'\n');
        if (end) *end=0;
        if (clip_wire_mime_valid(p) && out->count<CLIP_WIRE_MAX_MIMES) out->mimes[out->count++]=p;
        if (!end) break;
        *end='\n';p=end;
    }
    return 1;
}
static ssize_t clip_wire_send(int socket_fd,const char *message,size_t length,int fd) {
    struct iovec io={(void *)message,length};
    union { char buffer[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    struct msghdr msg={.msg_iov=&io,.msg_iovlen=1};
    if (fd>=0) {
        memset(&control,0,sizeof(control));
        msg.msg_control=control.buffer;msg.msg_controllen=sizeof(control.buffer);
        struct cmsghdr *header=CMSG_FIRSTHDR(&msg);
        header->cmsg_level=SOL_SOCKET;header->cmsg_type=SCM_RIGHTS;header->cmsg_len=CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header),&fd,sizeof(int));
    }
    ssize_t n;
    do n=sendmsg(socket_fd,&msg,MSG_DONTWAIT|MSG_NOSIGNAL); while (n<0 && errno==EINTR);
    return n;
}
/* Returns the record length (0 at EOF, -1 with errno). *fd is a received
 * descriptor or -1; extra descriptors are closed. */
static ssize_t clip_wire_receive(int socket_fd,char *message,size_t capacity,int *fd) {
    union { char buffer[CMSG_SPACE(4*sizeof(int))]; struct cmsghdr align; } control;
    struct iovec io={message,capacity};
    struct msghdr msg={.msg_iov=&io,.msg_iovlen=1,.msg_control=control.buffer,.msg_controllen=sizeof(control.buffer)};
    *fd=-1;
    ssize_t n=recvmsg(socket_fd,&msg,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
    if (n<0) return n;
    for (struct cmsghdr *h=CMSG_FIRSTHDR(&msg);h;h=CMSG_NXTHDR(&msg,h)) {
        if (h->cmsg_level!=SOL_SOCKET || h->cmsg_type!=SCM_RIGHTS) continue;
        const size_t count=(h->cmsg_len-CMSG_LEN(0))/sizeof(int);
        for (size_t i=0;i<count;++i) {
            int received;memcpy(&received,CMSG_DATA(h)+i*sizeof(int),sizeof(int));
            if (*fd<0) *fd=received; else close(received);
        }
    }
    if (msg.msg_flags&MSG_TRUNC) { if (*fd>=0) close(*fd);*fd=-1;errno=EMSGSIZE;return -1; }
    return n;
}
#endif
