/* Initial mapping, activation and resize against real libwayland SHM buffers. */
#define _GNU_SOURCE
#include <assert.h>
#include <wayland-client.h>
#include <stdarg.h>
static long test_syscall(long,...);
#define syscall test_syscall
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef syscall

static unsigned created_windows;
static uint32_t screen_width, screen_height;
static uint32_t remap_vfb[4];
static BrookWindowState managed_window;
static BrookWindowState dialog_parent;
static long relative_child, relative_parent, relative_x, relative_y;
static unsigned window_flags;
static long test_syscall(long number,...) {
    if (number==0xB06) { errno=EOPNOTSUPP;return -1; }
    if (number==BROOK_SYS_WM_GET_SCREEN_INFO) {
        va_list ap; va_start(ap,number); uint32_t *out=(void *)va_arg(ap,long); va_end(ap);
        out[0]=screen_width; out[1]=screen_height;
    }
    if (number==BROOK_SYS_WM_CREATE_WINDOW) {
        va_list ap;va_start(ap,number);long w=va_arg(ap,long),h=va_arg(ap,long);
        (void)va_arg(ap,long);struct brook_wm_create_out *out=(void *)va_arg(ap,long);
        window_flags=(unsigned)va_arg(ap,long);va_end(ap);
        assert(w==2 && h==2);++created_windows;*out=(struct brook_wm_create_out){2,2,(uintptr_t)remap_vfb};
    }
    if (number==BROOK_SYS_WM_WINDOW_STATE) {
        va_list ap; va_start(ap,number);
        const long id=va_arg(ap,long); (void)va_arg(ap,long);
        BrookWindowState *out=(void *)va_arg(ap,long); va_end(ap);
        *out=id==dialog_parent.window ? dialog_parent : managed_window;
    }
    if (number==BROOK_SYS_WM_MOVE_RELATIVE) {
        va_list ap; va_start(ap,number);
        relative_child=va_arg(ap,long); relative_parent=va_arg(ap,long);
        relative_x=va_arg(ap,long); relative_y=va_arg(ap,long); va_end(ap);
    }
    return 0;
}
static struct wl_shm *client_shm;
static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
    (void)data; (void)version;
    if (!strcmp(interface, "wl_shm"))
        client_shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
}
static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

static void requests(struct wl_display *connection, struct wl_event_loop *loop) {
    assert(wl_display_flush(connection) >= 0);
    assert(wl_event_loop_dispatch(loop, 0) == 0);
}
static uint32_t observed_toplevel;
static int32_t observed_width,observed_height;
static uint32_t observed_states;
static unsigned bounds_events, capability_events;
static int32_t bounds_width, bounds_height;
static uint32_t configure_serial(struct wl_display *display, int fd, uint32_t object) {
    wl_display_flush_clients(display);
    uint32_t wire[256];
    ssize_t bytes = recv(fd, wire, sizeof(wire), MSG_DONTWAIT);
    assert(bytes > 0);
    uint32_t serial = 0;
    unsigned count = 0;
    int configured = 0;
    bounds_events = capability_events = 0;
    for (size_t i = 0; i < (size_t)bytes / 4;) {
        uint32_t id = wire[i], op = wire[i+1] & 65535, size = wire[i+1] >> 16;
        assert(size >= 8 && i * 4 + size <= (size_t)bytes);
        if (id == observed_toplevel && op == XDG_TOPLEVEL_CONFIGURE) {
            observed_width = (int32_t)wire[i+2];
            observed_height = (int32_t)wire[i+3];
            observed_states = 0;
            assert(size == 20 + wire[i+4] && !(wire[i+4] % 4));
            for (unsigned j = 0; j < wire[i+4] / 4; ++j) {
                assert(wire[i+5+j] < 32);
                observed_states |= UINT32_C(1) << wire[i+5+j];
            }
            configured = 1;
        }
        if (id == observed_toplevel && op == XDG_TOPLEVEL_CONFIGURE_BOUNDS) {
            assert(!configured && !count && size == 16);
            ++bounds_events;
            bounds_width = (int32_t)wire[i+2];
            bounds_height = (int32_t)wire[i+3];
        }
        if (id == observed_toplevel && op == XDG_TOPLEVEL_WM_CAPABILITIES) {
            assert(!configured && !count && size == 28 && wire[i+2] == 16);
            assert(wire[i+3] == XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU);
            assert(wire[i+4] == XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE);
            assert(wire[i+5] == XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
            assert(wire[i+6] == XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
            ++capability_events;
        }
        if (id == object && op == XDG_SURFACE_CONFIGURE) {
            assert(size == 12); serial = wire[i+2]; ++count;
        }
        i += size / 4;
    }
    assert(count == 1);
    return serial;
}
static void check_managed_resize(struct wl_display *display, struct wl_client *client, int fd)
{
    const unsigned previous_scale = g_output_scale120;
    g_output_scale120 = 2 * BROOK_WL_SCALE_ONE;
    screen_width = 3200;
    screen_height = 1800;
    struct brook_surface surface = {0};
    surface_tree_init(&surface);
    surface.resource = wl_resource_create(client, &wl_surface_interface, 4, 0);
    surface.xdg_surface = wl_resource_create(client, &xdg_surface_interface, 5, 0);
    assert(surface.resource && surface.xdg_surface);
    wl_resource_set_user_data(surface.resource, &surface);
    wl_resource_set_user_data(surface.xdg_surface, &surface);
    xdg_surface_get_toplevel(client, surface.xdg_surface, 0);
    assert(surface.xdg_toplevel);
    wl_resource_set_user_data(surface.xdg_toplevel, &surface);
    observed_toplevel = wl_resource_get_id(surface.xdg_toplevel);
    surface_commit(client, surface.resource);
    const uint32_t object = wl_resource_get_id(surface.xdg_surface);
    xdg_surface_ack_configure(client, surface.xdg_surface, configure_serial(display, fd, object));

    // GTK's buffer adds 25 logical shadow pixels to each edge. The client's
    // window geometry is therefore 800x477 in a 1700x1054 physical VFB.
    surface.wm_id = 1;
    surface.deco_sent_mode = 1;
    surface.vfb_w = 1700; surface.vfb_h = 1054;
    surface.window_geometry_w = 800; surface.window_geometry_h = 477;
    // The old buffer is at 200%, but the WM picked the secondary output
    // at 125%. Configure must use the destination before the periodic poll.
    g_xoutputs[0].desc.width = screen_width;
    g_xoutputs[0].desc.height = screen_height;
    g_xoutputs[1].global = (void *)&g_xoutputs[1];
    g_xoutputs[1].desc = (struct brook_output_desc){
        .x=3200, .width=3200, .height=1800, .scale_percent=125};
    managed_window = (BrookWindowState){.version=BROOK_WINDOW_STATE_VERSION,
        .window=1,.client_x=3200,.width=3200,.height=1704};
    xdg_toplevel_set_maximized(client, surface.xdg_toplevel);
    struct brook_wm_event event = {.type = WM_EVT_RESIZED, .x = 3200, .y = 1704,
                                   .reserved = WM_RESIZE_MAXIMIZED};
    dispatch_window_event(&surface, &event, 0);
    const uint32_t now_maximized = configure_serial(display, fd, object);
    assert(surface.output_index == 1 && observed_width == 2560 && observed_height == 1363);
    assert(observed_states == (1u << XDG_TOPLEVEL_STATE_MAXIMIZED));
    xdg_surface_ack_configure(client, surface.xdg_surface, now_maximized);

    // Restore using GTK's own control. Include the old kernel's resizing bit
    // to exercise the compatibility path if the provider is updated first.
    surface.vfb_w = 3200; surface.vfb_h = 1704;
    surface.window_geometry_w = 2560; surface.window_geometry_h = 1363;
    managed_window.client_x=100;
    managed_window.width=1700; managed_window.height=1054;
    xdg_toplevel_unset_maximized(client, surface.xdg_toplevel);
    event.x = 1700; event.y = 1054; event.reserved = WM_RESIZE_RESIZING;
    dispatch_window_event(&surface, &event, 0);
    const uint32_t restored = configure_serial(display, fd, object);
    assert(now_maximized != restored && observed_width == 800 && observed_height == 477 && !observed_states);
    assert(surface.output_index == 0);

    // A focus configure arriving before a new buffer retains the restore size.
    toplevel_set_activated(&surface, 1);
    const uint32_t activated = configure_serial(display, fd, object);
    assert(activated != restored && observed_width == 800 && observed_height == 477);
    assert(observed_states == (1u << XDG_TOPLEVEL_STATE_ACTIVATED));
    xdg_surface_ack_configure(client, surface.xdg_surface, activated);

    // Resize the now-normal outer rectangle by the WM. Subtract the shadow
    // once, and keep the independent activated and interactive flags.
    surface.vfb_w = 1700; surface.vfb_h = 1054;
    surface.window_geometry_w = 800; surface.window_geometry_h = 477;
    event.x = 1900; event.y = 1154; event.reserved = WM_RESIZE_RESIZING;
    dispatch_window_event(&surface, &event, 0);
    configure_serial(display, fd, object);
    assert(observed_width == 900 && observed_height == 527);
    assert(observed_states == ((1u << XDG_TOPLEVEL_STATE_ACTIVATED) | (1u << XDG_TOPLEVEL_STATE_RESIZING)));

    // Release carries the final size without RESIZING, even when the client
    // has yet to acknowledge any configure from the active drag.
    event.reserved = 0;
    dispatch_window_event(&surface, &event, 0);
    configure_serial(display, fd, object);
    assert(observed_width == 900 && observed_height == 527);
    assert(observed_states == (1u << XDG_TOPLEVEL_STATE_ACTIVATED));

    // Side-edge resize changes the logical width without changing height.
    event.x = 1600; event.y = 1054;
    dispatch_window_event(&surface, &event, 0);
    configure_serial(display, fd, object);
    assert(observed_width == 750 && observed_height == 477);

    // A client without set_window_geometry uses its logical buffer view.
    // 501 logical pixels at 125% round to 626 physical pixels, and dividing
    // that number back would incorrectly offer 500 on restore.
    surface.window_geometry_w=surface.window_geometry_h=0;
    surface.configure_size_pending=0;
    surface.vfb_w=626; surface.vfb_h=416; surface.rendered_scale=150;
    struct brook_image *view_image=calloc(1,sizeof(*view_image));
    assert(view_image);
    view_image->refs=1; view_image->width=501; view_image->height=333;
    assert(surface_tree_commit(&surface,view_image)); image_unref(view_image);
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=3200,.y=1704,.reserved=WM_RESIZE_MAXIMIZED};
    dispatch_window_event(&surface,&event,0);
    configure_serial(display,fd,object);
    event=(struct brook_wm_event){.type=WM_EVT_RESIZED,.x=626,.y=416};
    dispatch_window_event(&surface,&event,0);
    configure_serial(display,fd,object);
    assert(observed_width==501 && observed_height==333);

    surface.wm_id = 0;
    wl_resource_destroy(surface.xdg_toplevel);
    wl_resource_destroy(surface.xdg_surface);
    wl_resource_destroy(surface.resource);
    g_xoutputs[0] = (struct brook_xoutput){0};
    g_xoutputs[1] = (struct brook_xoutput){0};
    managed_window = (BrookWindowState){0};
    g_output_scale120 = previous_scale;
}

static void init_test_toplevel(struct wl_client *client, struct brook_surface *surface) {
    surface_tree_init(surface);
    surface->resource=wl_resource_create(client,&wl_surface_interface,4,0);
    surface->xdg_surface=wl_resource_create(client,&xdg_surface_interface,1,0);
    assert(surface->resource && surface->xdg_surface);
    wl_resource_set_user_data(surface->resource,surface);
    wl_resource_set_user_data(surface->xdg_surface,surface);
    xdg_surface_get_toplevel(client,surface->xdg_surface,0);
    assert(surface->xdg_toplevel);
    surface->next=g_surfaces;
    g_surfaces=surface;
}

static void check_transient_placement(struct wl_display *display, struct wl_client *client, int fd) {
    struct brook_surface owner={0}, parent={0}, dialog={0};
    init_test_toplevel(client,&owner);
    init_test_toplevel(client,&parent);
    init_test_toplevel(client,&dialog);
    owner.wm_id=99;
    owner.capture_excluded=1;
    // A hidden parent is equivalent to NULL, even when its role exists.
    xdg_toplevel_set_parent(client,dialog.xdg_toplevel,parent.xdg_toplevel);
    assert(!dialog.toplevel_parent);
    parent.wm_id=98;
    dialog_parent=(BrookWindowState){.version=BROOK_WINDOW_STATE_VERSION,.window=parent.wm_id,
        .width=502,.height=308};
    xdg_toplevel_set_parent(client,parent.xdg_toplevel,owner.xdg_toplevel);
    xdg_toplevel_set_parent(client,dialog.xdg_toplevel,parent.xdg_toplevel);
    assert(dialog.toplevel_parent==&parent && capture_excluded(&dialog));

    // A parented dialog chooses its own initial size; its first native
    // backing is placed before any pixels publish.
    observed_toplevel=wl_resource_get_id(dialog.xdg_toplevel);
    surface_commit(client,dialog.resource);
    uint32_t serial=configure_serial(display,fd,wl_resource_get_id(dialog.xdg_surface));
    assert(!observed_width && !observed_height);
    xdg_surface_ack_configure(client,dialog.xdg_surface,serial);
    struct brook_view view={.geometry={.w=2,.h=2}};
    assert(surface_window(&dialog,&view));
    assert(window_flags & BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED);
    assert(relative_child==dialog.wm_id && relative_parent==parent.wm_id);
    assert(relative_x==250 && relative_y==153);

    surface_unmap(&parent);
    assert(!parent.toplevel_parent && dialog.toplevel_parent==&owner && capture_excluded(&dialog));
    surface_unmap(&owner);
    assert(!dialog.toplevel_parent);
    surface_unmap(&dialog);
    g_surfaces=NULL;
    struct brook_surface *surfaces[]={&dialog,&parent,&owner};
    for (size_t i=0; i<sizeof(surfaces)/sizeof(*surfaces); ++i) {
        wl_resource_destroy(surfaces[i]->xdg_toplevel);
        wl_resource_destroy(surfaces[i]->xdg_surface);
        wl_resource_destroy(surfaces[i]->resource);
    }
    dialog_parent=(BrookWindowState){0};
    created_windows=0;
    wl_display_flush_clients(display);
    uint32_t deleted[32];
    while (recv(fd,deleted,sizeof(deleted),MSG_DONTWAIT)>0) {}
}

static void check_toplevel_versions(struct wl_display *display, struct wl_client *client, int fd)
{
    const unsigned previous_scale = g_output_scale120;
    g_output_scale120 = 2 * BROOK_WL_SCALE_ONE;
    for (int version = 3; version <= BROOK_XDG_WM_BASE_VERSION; ++version) {
        screen_width = 3200; screen_height = 1800;
        struct brook_surface surface = {0};
        surface_tree_init(&surface);
        surface.resource = wl_resource_create(client, &wl_surface_interface, 4, 0);
        surface.xdg_surface = wl_resource_create(client, &xdg_surface_interface, version, 0);
        assert(surface.resource && surface.xdg_surface);
        wl_resource_set_user_data(surface.resource, &surface);
        wl_resource_set_user_data(surface.xdg_surface, &surface);
        xdg_surface_get_toplevel(client, surface.xdg_surface, 0);
        assert(surface.xdg_toplevel && wl_resource_get_version(surface.xdg_toplevel) == version);
        observed_toplevel = wl_resource_get_id(surface.xdg_toplevel);
        const uint32_t id = wl_resource_get_id(surface.xdg_surface);
        surface_commit(client, surface.resource);
        configure_serial(display, fd, id);
        assert(observed_width == 800 && observed_height == 600);
        assert(bounds_events == (version >= 4) && capability_events == (version >= 5));
        if (version >= 4) assert(bounds_width == 1600 && bounds_height == 900);

        assert(toplevel_send_state(&surface, 800, 600));
        configure_serial(display, fd, id);
        assert(!bounds_events && !capability_events);

        screen_width = 2560; screen_height = 1440;
        assert(toplevel_send_state(&surface, 800, 600));
        configure_serial(display, fd, id);
        assert(bounds_events == (version >= 4) && !capability_events);
        if (version >= 4) assert(bounds_width == 1280 && bounds_height == 720);

        /* xdg_toplevel v6 suspended: a hidden window is told so, in a state-only configure; a v3-v5
         * client never sees the unknown state value, and is not sent a pointless configure either. */
        toplevel_update_suspended(&surface, 1);
        if (version >= 6) {
            configure_serial(display, fd, id);
            assert(observed_states & (UINT32_C(1) << XDG_TOPLEVEL_STATE_SUSPENDED));
            toplevel_update_suspended(&surface, 1);   /* unchanged: nothing is sent */
            toplevel_update_suspended(&surface, 0);
            configure_serial(display, fd, id);
            assert(!(observed_states & (UINT32_C(1) << XDG_TOPLEVEL_STATE_SUSPENDED)));
        } else {
            wl_display_flush_clients(display);
            uint32_t none[64];
            assert(recv(fd, none, sizeof(none), MSG_DONTWAIT) < 0 && surface.toplevel_suspended);
            assert(toplevel_send_state(&surface, 800, 600));
            configure_serial(display, fd, id);
            assert(!(observed_states & (UINT32_C(1) << XDG_TOPLEVEL_STATE_SUSPENDED)));
            toplevel_update_suspended(&surface, 0);
        }

        wl_resource_destroy(surface.xdg_toplevel);
        wl_resource_destroy(surface.xdg_surface);
        wl_resource_destroy(surface.resource);
        wl_display_flush_clients(display);
        uint32_t deleted[64];
        while (recv(fd, deleted, sizeof(deleted), MSG_DONTWAIT) > 0) {}
    }
    screen_width = screen_height = 0;
    g_output_scale120 = previous_scale;
}
int main(void) {
    int sockets[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct wl_display *display = wl_display_create(); assert(display);
    assert(wl_display_init_shm(display) == 0);
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wl_client *client = wl_client_create(display, sockets[0]); assert(client);
    check_managed_resize(display, client, sockets[1]);
    check_transient_placement(display, client, sockets[1]);
    check_toplevel_versions(display, client, sockets[1]);
    struct wl_display *connection = wl_display_connect_to_fd(sockets[1]); assert(connection);
    struct wl_registry *registry = wl_display_get_registry(connection); assert(registry);
    assert(wl_registry_add_listener(registry, &registry_listener, NULL) == 0);
    requests(connection, loop); wl_display_flush_clients(display);
    assert(wl_display_dispatch(connection) >= 0 && client_shm);
    requests(connection, loop);

    int fd = memfd_create("configure-surface", 0); assert(fd >= 0);
    assert(ftruncate(fd, 16) == 0);
    uint32_t *pixels = mmap(NULL, 16, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(pixels != MAP_FAILED);
    struct wl_shm_pool *pool = wl_shm_create_pool(client_shm, fd, 16); assert(pool);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, 2, 2, 8, WL_SHM_FORMAT_XRGB8888);
    assert(buffer); requests(connection, loop);
    struct wl_resource *server_buffer = wl_client_get_object(client, wl_proxy_get_id((struct wl_proxy *)buffer));
    assert(server_buffer && wl_shm_buffer_get(server_buffer));

    struct brook_surface surface = {0};
    surface_tree_init(&surface);
    surface.role=1;
    surface.resource = wl_resource_create(client, &wl_surface_interface, 4, 0);
    surface.xdg_surface = wl_resource_create(client, &xdg_surface_interface, 1, 0);
    surface.xdg_toplevel = wl_resource_create(client, &xdg_toplevel_interface, 1, 0);
    assert(surface.resource && surface.xdg_surface && surface.xdg_toplevel);
    wl_resource_set_user_data(surface.resource, &surface);
    wl_resource_set_user_data(surface.xdg_surface, &surface);
    wl_resource_set_user_data(surface.xdg_toplevel,&surface);
    observed_toplevel=wl_resource_get_id(surface.xdg_toplevel);
    uint32_t vfb[4] = {0};
    surface.wm_id = 1; surface.vfb = vfb;
    surface.vfb_w = surface.vfb_h = surface.vfb_stride = 2;
    g_serial = 1;
    surface_commit(client, surface.resource);
    uint32_t initial = configure_serial(display, sockets[1], wl_resource_get_id(surface.xdg_surface));
    assert(!surface.xdg_acked);
    assert(observed_width==800 && observed_height==600);
    // Double-buffered min/max hints influence only the next committed size.
    struct brook_surface hints={0};surface_tree_init(&hints);
    hints.resource=wl_resource_create(client,&wl_surface_interface,4,0);
    hints.xdg_surface=wl_resource_create(client,&xdg_surface_interface,1,0);
    hints.xdg_toplevel=wl_resource_create(client,&xdg_toplevel_interface,1,0);
    assert(hints.resource&&hints.xdg_surface&&hints.xdg_toplevel);
    wl_resource_set_user_data(hints.resource,&hints);wl_resource_set_user_data(hints.xdg_toplevel,&hints);
    xdg_toplevel_set_max_size(client,hints.xdg_toplevel,440,620);
    xdg_toplevel_set_min_size(client,hints.xdg_toplevel,440,620);
    assert(hints.size_hints.min_w==0 && hints.size_hints.max_w==0);
    observed_toplevel=wl_resource_get_id(hints.xdg_toplevel);
    surface_commit(client,hints.resource);
    configure_serial(display,sockets[1],wl_resource_get_id(hints.xdg_surface));
    assert(observed_width==440 && observed_height==620);
    // Reset then replace constraints in the opposite request order.
    surface_unmap(&hints);assert(!hints.size_hints.min_w&&!hints.size_hints.max_w);
    hints.xdg_initial_commit_done=0;
    xdg_toplevel_set_min_size(client,hints.xdg_toplevel,0,700);
    xdg_toplevel_set_max_size(client,hints.xdg_toplevel,0,0);
    surface_commit(client,hints.resource);
    configure_serial(display,sockets[1],wl_resource_get_id(hints.xdg_surface));
    assert(observed_width==800 && observed_height==700);
    assert(!toplevel_size_valid(&(struct toplevel_size_hints){440,0,400,0}));
    assert(!toplevel_size_valid(&(struct toplevel_size_hints){-1,0,0,0}));
    assert(toplevel_initial_axis(800,INT32_MAX,0,1920)==1920);
    assert(toplevel_initial_axis(600,0,0,1080)==600);
    observed_toplevel=wl_resource_get_id(surface.xdg_toplevel);

    for (unsigned i = 0; i < 4; ++i) pixels[i] = 0x00112233;
    surface_attach(client, surface.resource, server_buffer, 0, 0);
    surface_commit(client, surface.resource);
    assert(!surface.xdg_acked && !vfb[0] && !vfb[3]);
    xdg_surface_ack_configure(client, surface.xdg_surface, initial);
    surface_attach(client, surface.resource, server_buffer, 0, 0);
    surface_commit(client, surface.resource);
    assert(vfb[0] == 0xff112233 && vfb[3] == 0xff112233);

    toplevel_set_activated(&surface, 1);
    uint32_t active = configure_serial(display, sockets[1], wl_resource_get_id(surface.xdg_surface));
    assert(active != initial); /* Old independent allocators both emitted 1. */
    /* A mapped client may keep submitting while a newer configure is pending. */
    for (unsigned i = 0; i < 4; ++i) pixels[i] = 0x00445566;
    surface_attach(client, surface.resource, server_buffer, 0, 0);
    surface_commit(client, surface.resource);
    assert(surface.xdg_acked && vfb[0] == 0xff445566 && vfb[3] == 0xff445566);
    xdg_surface_ack_configure(client, surface.xdg_surface, active);
    struct brook_wm_event resize = {.type = WM_EVT_RESIZED, .x = 2, .y = 2};
    dispatch_window_event(&surface, &resize, 0);
    uint32_t resized = configure_serial(display, sockets[1], wl_resource_get_id(surface.xdg_surface));
    assert(resized != initial && resized != active && surface.xdg_acked);
    for (unsigned i = 0; i < 4; ++i) pixels[i] = 0x00778899;
    surface_attach(client, surface.resource, server_buffer, 0, 0);
    surface_commit(client, surface.resource);
    assert(vfb[0] == 0xff778899 && vfb[3] == 0xff778899);
    xdg_surface_ack_configure(client, surface.xdg_surface, resized);

    const unsigned long long skipped=g_shm_damage_skipped,partial=g_shm_damage_partial;
    assert(!setenv("BROOK_WAYLAND_SHM_DAMAGE","0",1));
    assert(!shm_damage_requested() && !g_shm_damage_enabled);
    surface_attach(client,surface.resource,server_buffer,0,0);
    surface_damage(client,surface.resource,0,0,2,2);
    surface_commit(client,surface.resource);
    assert(g_shm_damage_skipped==skipped && g_shm_damage_partial==partial);
    assert(!setenv("BROOK_WAYLAND_SHM_DAMAGE","1",1));
    g_shm_damage_enabled=shm_damage_requested();
    assert(g_shm_damage_enabled);
    const struct brook_view *view=surface.tree.current->value;
    struct brook_image *old_image=view->image;
    // XRGB's ignored high byte does not make a frame visually dirty.
    pixels[0]=0x55778899;
    surface_attach(client,surface.resource,server_buffer,0,0);
    surface_damage(client,surface.resource,0,0,2,2);
    surface_commit(client,surface.resource);
    view=surface.tree.current->value;
    assert(view->image==old_image && g_shm_damage_skipped==skipped+1);
    pixels[0]=0x00010203;
    surface_attach(client,surface.resource,server_buffer,0,0);
    surface_damage(client,surface.resource,0,0,1,1);
    surface_commit(client,surface.resource);
    assert(vfb[0]==0xff010203 && vfb[3]==0xff778899 && g_shm_damage_partial==partial+1);
    assert(brook_damage_empty(surface.pending_damage));
    puts("SHM_DAMAGE_PASS logical damage, duplicate buffer, partial publication");

    /* Initial popup and reposition serials share the same allocator too. */
    struct brook_surface popup = {0};
    surface_tree_init(&popup);
    popup.resource = wl_resource_create(client, &wl_surface_interface, 4, 0);
    popup.xdg_surface = wl_resource_create(client, &xdg_surface_interface, 3, 0);
    popup.xdg_popup = wl_resource_create(client, &xdg_popup_interface, 3, 0);
    assert(popup.resource && popup.xdg_surface && popup.xdg_popup);
    wl_resource_set_user_data(popup.resource, &popup);
    wl_resource_set_user_data(popup.xdg_popup, &popup);
    surface_commit(client, popup.resource);
    uint32_t popup_initial = configure_serial(display, sockets[1], wl_resource_get_id(popup.xdg_surface));
    assert(popup_initial > resized);
    xdg_popup_reposition(client, popup.xdg_popup, NULL, 1);
    uint32_t repositioned = configure_serial(display, sockets[1], wl_resource_get_id(popup.xdg_surface));
    assert(repositioned > popup_initial);

    /* A committed attachment owns the SHM storage, independently of both
     * protocol resources. Destroying the buffer/pool before commit must not
     * turn a valid pending attachment into NULL or a dangling wl_resource. */
    for (unsigned i=0;i<4;++i) pixels[i]=0x00aabbcc;
    surface_attach(client,surface.resource,server_buffer,0,0);
    assert(surface.pending_buffer && surface.pending_buffer->resource==server_buffer);
    wl_buffer_destroy(buffer);wl_shm_pool_destroy(pool);requests(connection,loop);
    assert(surface.pending_buffer && !surface.pending_buffer->resource && surface.pending_buffer->shm);
    surface_commit(client,surface.resource);
    assert(!surface.pending_buffer && vfb[0]==0xffaabbcc && vfb[3]==0xffaabbcc);
    surface_attach(client,surface.resource,NULL,0,0);surface_commit(client,surface.resource);
    assert(!surface.wm_id && !surface.xdg_initial_commit_done && !surface.xdg_acked);
    surface_commit(client,surface.resource);
    uint32_t remap=configure_serial(display,sockets[1],wl_resource_get_id(surface.xdg_surface));
    xdg_surface_ack_configure(client,surface.xdg_surface,remap);
    struct wl_shm_pool *again_pool=wl_shm_create_pool(client_shm,fd,16);assert(again_pool);
    struct wl_buffer *again=wl_shm_pool_create_buffer(again_pool,0,2,2,8,WL_SHM_FORMAT_XRGB8888);assert(again);
    requests(connection,loop);
    struct wl_resource *again_server=wl_client_get_object(client,wl_proxy_get_id((struct wl_proxy *)again));assert(again_server);
    surface_attach(client,surface.resource,again_server,0,0);surface_commit(client,surface.resource);
    assert(created_windows==1 && surface.wm_id==2 && remap_vfb[0]==0xffaabbcc && surface.xdg_acked);
    wl_buffer_destroy(again);wl_shm_pool_destroy(again_pool);requests(connection,loop);
    puts("XDG_REMAP_PASS mapped/NULL/unconfigured/new-configure/ack/remap");
    bt_state_set(&surface.tree.current,NULL);bt_state_set(&surface.tree.latest,NULL);free(surface.composite);
    puts("SHM_ATTACHMENT_LIFETIME_PASS buffer/pool destruction before commit retains pixels");
    munmap(pixels, 16); close(fd);
    wl_shm_destroy(client_shm);client_shm=NULL;wl_registry_destroy(registry);
    wl_display_disconnect(connection); wl_client_destroy(client); wl_display_destroy(display);
    return 0;
}
