/* A dmabuf whose import fails fails only that buffer: create sends `failed`, create_immed gets
 * an inert wl_buffer plus `failed`, attaching the inert buffer releases it and keeps the surface,
 * and no protocol error reaches the client (2 Dec int30h trial: a fatal invalid_wl_buffer made
 * Xwayland exit and took Steam and every X client with it). */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <string.h>
#include <wayland-server.h>
static unsigned errors, failed_events, other_events;
static void test_protocol_error(struct wl_resource *resource,uint32_t error,const char *format,...) {
    (void)resource;(void)error;(void)format;++errors;
}
static void test_post_event(struct wl_resource *resource,uint32_t opcode,...) {
    const char *name=wl_resource_get_class(resource);
    if (!strcmp(name,"zwp_linux_buffer_params_v1") && opcode==1) ++failed_events;
    else ++other_events;
}
#define wl_resource_post_error test_protocol_error
#define wl_resource_post_event(resource,...) test_post_event(resource,__VA_ARGS__)
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef wl_resource_post_event
#undef wl_resource_post_error
/* wl_buffer.release is compiled into wayland-server.h's inline sender before the event hook
 * above, so it is read off the client's socket instead: count release events for `id`. */
static unsigned releases_on_wire(struct wl_client *client,int peer,uint32_t id) {
    wl_client_flush(client);
    static uint8_t wire[65536];static size_t have;
    ssize_t n;
    while ((n=recv(peer,wire+have,sizeof(wire)-have,MSG_DONTWAIT))>0) have+=(size_t)n;
    unsigned count=0;
    for (size_t at=0;at+8<=have;) {
        uint32_t header[2];memcpy(header,wire+at,8);
        const uint32_t size=header[1]>>16,opcode=header[1]&0xffff;
        if (size<8) break;
        if (header[0]==id && opcode==0) ++count;
        at+=size;
    }
    return count;
}
static int plane_fd(void) {
    int fd=memfd_create("failed-import",0);assert(fd>=0);assert(ftruncate(fd,4096)==0);return fd;
}
static struct wl_resource *params_resource(struct wl_client *client,struct brook_dmabuf_params *params) {
    *params=(struct brook_dmabuf_params){.fd=-1};
    struct wl_resource *r=wl_resource_create(client,&zwp_linux_buffer_params_v1_interface,4,0);assert(r);
    wl_resource_set_user_data(r,params);
    params_add(client,r,plane_fd(),0,0,64*4,0,0);
    assert(!errors && params->fd>=0);
    return r;
}
int main(void) {
    int sockets[2];assert(socketpair(AF_UNIX,SOCK_STREAM,0,sockets)==0);
    struct wl_display *display=wl_display_create();assert(display);
    struct wl_client *client=wl_client_create(display,sockets[0]);assert(client);
    g_xwayland_client=client;   /* the client whose loss took the X session down */
    assert(g_drm_fd<0 && g_nv_fd<0);   /* no import device: every import fails */

    /* create: one `failed` event, no buffer, no protocol error */
    struct brook_dmabuf_params a;struct wl_resource *ra=params_resource(client,&a);
    params_create(client,ra,64,64,BROOK_DMABUF_XRGB8888,0);
    assert(!errors && failed_events==1 && a.fd==-1 && a.used && g_dmabuf_inert_created==1);
    wl_resource_destroy(ra);

    /* create_immed: an inert wl_buffer with the client's id, `failed`, no protocol error */
    struct brook_dmabuf_params b;struct wl_resource *rb=params_resource(client,&b);
    const uint32_t id=2;   /* the client's next new_id (1 is wl_display), as create_immed sends */
    struct wl_resource *made=params_make_buffer(client,rb,id,64,64,BROOK_DMABUF_XRGB8888,0);
    assert(!made && !errors && failed_events==2 && g_dmabuf_inert_created==2);
    struct wl_resource *inert=wl_client_get_object(client,id);
    assert(inert && is_inert_dmabuf_buffer(inert) && !is_dmabuf_buffer(inert) && !wl_resource_get_user_data(inert));
    wl_resource_destroy(rb);

    /* attaching it keeps the surface's pending state and releases the buffer at once */
    struct brook_surface *surface=calloc(1,sizeof(*surface));assert(surface);
    struct wl_resource *sr=wl_resource_create(client,&wl_surface_interface,6,0);assert(sr);
    wl_resource_set_user_data(sr,surface);
    surface_attach(client,sr,inert,0,0);
    assert(!errors && releases_on_wire(client,sockets[1],id)==1 && !surface->pending_attach && !surface->pending_buffer && g_dmabuf_inert_attached==1);
    surface_attach(client,sr,inert,0,0);
    assert(!errors && releases_on_wire(client,sockets[1],id)==2 && g_dmabuf_inert_attached==2);

    /* the inert buffer is destroyed like any other, and the client is still connected */
    wl_resource_destroy(inert);
    assert(!wl_client_get_object(client,id));
    struct brook_dmabuf_params c;struct wl_resource *rc=params_resource(client,&c);
    params_create(client,rc,16,16,BROOK_DMABUF_XRGB8888,0);
    assert(!errors && failed_events==3);
    wl_resource_destroy(rc);

    /* invalid parameters stay fatal: that is a client bug, not a refused import */
    struct brook_dmabuf_params d;struct wl_resource *rd=params_resource(client,&d);
    assert(!params_make_buffer(client,rd,id,0,64,BROOK_DMABUF_XRGB8888,0) && errors==1 && g_dmabuf_inert_created==3);
    wl_resource_destroy(rd);

    wl_resource_set_user_data(sr,NULL);wl_resource_destroy(sr);free(surface);
    wl_client_destroy(client);wl_display_destroy(display);close(sockets[1]);
    puts("DMABUF_FAILED_PASS create/create_immed/inert-attach/client-kept/invalid-still-fatal");
    return 0;
}
