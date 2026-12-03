/* Native Glass body protocol lifecycle using real server-side resources. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
static long test_syscall(long, ...);
#define syscall test_syscall
#define main brook_test_waylandd
#include "waylandd.c"
#undef main
#undef syscall

static unsigned calls;
static uint32_t kernel_flags;
static uint64_t identity = 400;

static long test_syscall(long number, ...)
{
    va_list args;
    va_start(args, number);
    switch (number) {
    case BROOK_SYS_WM_WINDOW_STATE: {
        const long window = va_arg(args, long);
        assert(window == 12 && va_arg(args, long) == 0);
        BrookWindowState *state = (void *)va_arg(args, long);
        assert(va_arg(args, long) == (long)sizeof(*state));
        *state = (BrookWindowState){ .version = BROOK_WINDOW_STATE_VERSION, .window = 12, .incarnation = identity };
        break;
    }
    case BROOK_SYS_WM_GLASS_BODY: {
        const long operation = va_arg(args, long);
        assert(va_arg(args, long) == BROOK_GLASS_BODY_VERSION);
        assert(va_arg(args, long) == 12 && va_arg(args, long) == (long)identity);
        const long flags = va_arg(args, long);
        assert(brook_glass_body_flags_valid(flags) && va_arg(args, long) == 0);
        if (operation == BROOK_GLASS_BODY_SET) {
            ++calls;
            kernel_flags = flags;
        }
        break;
    }
    }
    va_end(args);
    return 0;
}

int main(void)
{
    int one[2], two[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, one));
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, two));
    struct wl_display *display = wl_display_create();
    assert(display);
    struct wl_client *client = wl_client_create(display, one[0]);
    struct wl_client *foreign = wl_client_create(display, two[0]);
    assert(client && foreign);
    struct wl_resource *compositor = wl_resource_create(client, &wl_compositor_interface, 4, 0);
    assert(compositor);
    compositor_create_surface(client, compositor, 0);
    struct brook_surface *top = g_surfaces;
    assert(top);
    struct wl_resource *foreign_manager = wl_resource_create(foreign, &brook_glass_material_v1_interface, 1, 0);
    assert(foreign_manager);
    /* Exercise the explicit same-client check even though the normal wire
     * transport resolves object IDs within the requesting client's table. */
    glass_manager_get_surface(foreign, foreign_manager, 0, top->resource);
    assert(!top->glass_body_resource);
    wl_client_destroy(foreign);

    struct wl_resource *manager = wl_resource_create(client, &brook_glass_material_v1_interface, 1, 0);
    assert(manager);
    glass_manager_get_surface(client, manager, 0, top->resource);
    struct wl_resource *material = top->glass_body_resource;
    assert(material);
    glass_body_set(client, material, BROOK_GLASS_SURFACE_V1_MATERIAL_GLASS, 1);
    assert(top->glass_body_staged && !calls);
    glass_body_commit(top, 1); /* Role is not assigned yet. */
    assert(top->glass_body_staged && !calls);
    top->role = 1;
    top->xdg_toplevel = wl_resource_create(client, &xdg_toplevel_interface, 1, 0);
    assert(top->xdg_toplevel);
    top->wm_id = 12;
    glass_body_commit(top, 1);
    assert(top->glass_body_staged && !calls); /* No acknowledged configure. */
    top->xdg_acked = 1;
    glass_body_commit(top, 0);
    assert(!calls); /* No image. */
    glass_body_commit(top, 1);
    assert(calls == 1 && kernel_flags == BROOK_GLASS_BODY_FLAGS);
    assert(top->glass_body_effective == BROOK_GLASS_BODY_OPAQUE);
    surface_unmap(top);
    assert(calls == 2 && !kernel_flags && !top->glass_body_window_identity && !top->glass_body_staged);
    top->wm_id = 12;
    top->xdg_acked = 1;
    ++identity;
    glass_body_commit(top, 1);
    assert(calls == 2); /* Remapping does not restore the old request. */
    glass_body_set(client, material, BROOK_GLASS_SURFACE_V1_MATERIAL_GLASS, 0);
    glass_body_commit(top, 1);
    assert(calls == 3 && kernel_flags == BROOK_GLASS_BODY_MATERIAL);
    wl_resource_destroy(top->resource);
    assert(calls == 4 && !kernel_flags && !wl_resource_get_user_data(material));
    wl_resource_destroy(material);

    compositor_create_surface(client, compositor, 0);
    struct brook_surface *popup = g_surfaces;
    popup->role = 3;
    popup->xdg_popup = wl_resource_create(client, &xdg_popup_interface, 1, 0);
    assert(popup->xdg_popup);
    glass_manager_get_surface(client, manager, 0, popup->resource);
    glass_body_set(client, popup->glass_body_resource, BROOK_GLASS_SURFACE_V1_MATERIAL_GLASS, 1);
    glass_body_commit(popup, 1);
    assert(calls == 4 && !popup->glass_body_staged && !popup->glass_body_flags);
    wl_client_destroy(client);
    wl_display_destroy(display);
    close(one[1]);
    close(two[1]);
    puts("GLASS_BODY_WAYLAND_PASS staged ownership, popup rejection, unmap, remap and destroy");
    return 0;
}
