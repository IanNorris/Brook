/* Typed messages on the existing private helper socket. DnD selections and
 * transfer descriptors do not share the clipboard's owner or generation. */
#ifndef BROOK_XDND_WIRE_H
#define BROOK_XDND_WIRE_H
#include "clipboard-wire.h"

#define XDND_WIRE_MAGIC 0x31444e7fu
enum xdnd_operation {
    XDND_ENTER=1, XDND_MOVE, XDND_LEAVE, XDND_DROP, XDND_STATUS,
    XDND_FINISH, XDND_REQUEST,
    XDND_IN_SOURCE, XDND_IN_CLAIM, XDND_IN_READY, XDND_IN_ROUTE,
    XDND_IN_TYPES, XDND_IN_ACCEPT, XDND_IN_RELEASE, XDND_IN_DROP,
    XDND_IN_FETCH, XDND_IN_FINISH
};
enum xdnd_format { XDND_URI=1, XDND_UTF8=2, XDND_PLAIN=4 };
struct xdnd_packet {
    uint32_t magic,operation;
    uint64_t generation;
    uint32_t window,formats;
    int32_t x,y;
    uint32_t accepted,peer;
};
_Static_assert(sizeof(struct xdnd_packet)==40,"xdnd packet ABI");

static const char *xdnd_mime(uint32_t format) {
    switch (format) {
    case XDND_URI: return "text/uri-list";
    case XDND_UTF8: return "text/plain;charset=utf-8";
    case XDND_PLAIN: return "text/plain";
    default: return NULL;
    }
}
static uint32_t xdnd_format(const char *mime) {
    if (!strcmp(mime,"text/uri-list")) return XDND_URI;
    if (!strcmp(mime,"text/plain;charset=utf-8")) return XDND_UTF8;
    if (!strcmp(mime,"text/plain")) return XDND_PLAIN;
    return 0;
}
static int xdnd_decode(const char *message,size_t length,int fd,struct xdnd_packet *p) {
    if(length!=sizeof(*p))return 0;
    memcpy(p,message,sizeof(*p));
    if(p->magic!=XDND_WIRE_MAGIC || !p->generation || !p->window ||
       p->accepted>1 || p->operation<XDND_ENTER || p->operation>XDND_IN_FINISH ||
       (p->formats&~(XDND_URI|XDND_UTF8|XDND_PLAIN)))return 0;
    if(p->operation==XDND_IN_CLAIM)
        return fd<0 && p->peer && !p->formats && !p->accepted && !p->x && !p->y;
    if(p->peer)return 0;
    if(p->operation==XDND_REQUEST || p->operation==XDND_IN_FETCH)
        return fd>=0 && xdnd_mime(p->formats) && !p->accepted && !p->x && !p->y;
    if(fd>=0)return 0;
    if(p->operation==XDND_ENTER || p->operation==XDND_IN_TYPES)
        return p->formats && !p->accepted && !p->x && !p->y;
    if(p->formats)return 0;
    if(p->operation==XDND_MOVE || p->operation==XDND_IN_ROUTE)
        return (p->operation==XDND_IN_ROUTE || !p->accepted) &&
               p->x>=INT16_MIN && p->x<=INT16_MAX && p->y>=INT16_MIN && p->y<=INT16_MAX;
    if(p->x || p->y)return 0;
    switch (p->operation) {
    case XDND_STATUS: case XDND_FINISH: case XDND_IN_SOURCE: case XDND_IN_READY:
    case XDND_IN_ACCEPT: case XDND_IN_RELEASE: case XDND_IN_FINISH:
        return 1;
    default: return !p->accepted;
    }
}
static int xdnd_send(int fd,uint32_t operation,uint64_t generation,uint32_t window,
                     uint32_t formats,int32_t x,int32_t y,int accepted,int passed) {
    const struct xdnd_packet packet={.magic=XDND_WIRE_MAGIC,.operation=operation,.generation=generation,
        .window=window,.formats=formats,.x=x,.y=y,.accepted=!!accepted};
    return fd>=0 && clip_wire_send(fd,(const char *)&packet,sizeof(packet),passed)==sizeof(packet);
}
static int xdnd_claim(int fd,uint64_t generation,uint32_t owner,uint32_t origin) {
    const struct xdnd_packet packet={.magic=XDND_WIRE_MAGIC,.operation=XDND_IN_CLAIM,
        .generation=generation,.window=owner,.peer=origin};
    return fd>=0 && clip_wire_send(fd,(const char *)&packet,sizeof(packet),-1)==sizeof(packet);
}
#endif
