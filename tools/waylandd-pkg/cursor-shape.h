/* wp_cursor_shape_v1 for wl_pointer. Tablet devices are not advertised. */
#include "cursor-shape-v1-server-protocol.h"
#include <X11/Xcursor/Xcursor.h>
#ifndef BROOK_WAYLAND_CURSOR_DIR
#define BROOK_WAYLAND_CURSOR_DIR "/usr/share/icons/default/cursors"
#endif

struct cursor_shape_device {
    struct brook_seat_client *seat;
    struct wl_resource *pointer;
    struct wl_listener pointer_destroy;
};

static const char *const cursor_shape_names[] = {
    NULL, "default", "context-menu", "help", "pointer", "progress", "wait",
    "cell", "crosshair", "text", "vertical-text", "alias", "copy", "move",
    "no-drop", "not-allowed", "grab", "grabbing", "e-resize", "n-resize",
    "ne-resize", "nw-resize", "s-resize", "se-resize", "sw-resize", "w-resize",
    "ew-resize", "ns-resize", "nesw-resize", "nwse-resize", "col-resize",
    "row-resize", "all-scroll", "zoom-in", "zoom-out",
    /* v2 additions (non-CSS names): the Xcursor name first, with a CSS-named stand-in below
     * for themes that lack it, so the client never falls through to the plain arrow. */
    "dnd-ask", "all-resize"
};
/* The cursor a theme without the v2 glyph is given instead; NULL for every v1 shape. */
static const char *const cursor_shape_fallbacks[sizeof(cursor_shape_names)/sizeof(*cursor_shape_names)] = {
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK] = "alias",
    [WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE] = "all-scroll",
};

static const XcursorImage *cursor_shape_image(unsigned shape, uint32_t side)
{
    static XcursorImages *variants[sizeof(cursor_shape_names)/sizeof(*cursor_shape_names)];
    static unsigned char loaded[sizeof(cursor_shape_names)/sizeof(*cursor_shape_names)];
    if (!loaded[shape]) {
        char path[sizeof(BROOK_WAYLAND_CURSOR_DIR) + 32];   /* longest name is "vertical-text" */
        snprintf(path, sizeof(path), "%s/%s", BROOK_WAYLAND_CURSOR_DIR, cursor_shape_names[shape]);
        variants[shape] = XcursorFilenameLoadAllImages(path);
        if (!variants[shape] && cursor_shape_fallbacks[shape]) {
            snprintf(path, sizeof(path), "%s/%s", BROOK_WAYLAND_CURSOR_DIR, cursor_shape_fallbacks[shape]);
            variants[shape] = XcursorFilenameLoadAllImages(path);
        }
        loaded[shape] = 1;
    }
    const XcursorImages *images = variants[shape];
    const XcursorImage *best = NULL;
    if (!images) return NULL;
    for (int i = 0; i < images->nimage; ++i) {
        const XcursorImage *image = images->images[i];
        if (!image->size || !image->width || !image->height) continue;
        if (!best || (best->size < side && image->size > best->size) ||
            (image->size >= side && image->size < best->size)) best = image;
    }
    return best;
}

static uint32_t cursor_theme_sample(const XcursorImage *image, uint32_t x, uint32_t y,
                                    uint32_t width, uint32_t height)
{
    // Xcursor stores premultiplied ARGB. Average coverage and colour before
    // converting to the kernel cursor's straight-alpha representation.
    const uint32_t x0 = x * image->width / width, y0 = y * image->height / height;
    const uint32_t x1 = ((x + 1) * image->width + width - 1) / width;
    const uint32_t y1 = ((y + 1) * image->height + height - 1) / height;
    uint32_t a = 0, r = 0, g = 0, b = 0;
    for (uint32_t yy = y0; yy < y1; ++yy)
        for (uint32_t xx = x0; xx < x1; ++xx) {
            const uint32_t pixel = image->pixels[yy * image->width + xx];
            a += pixel >> 24;
            r += (pixel >> 16) & 255;
            g += (pixel >> 8) & 255;
            b += pixel & 255;
        }
    if (!a) return 0;
    return ((a / ((x1 - x0) * (y1 - y0))) << 24) |
           ((255 * r / a) << 16) | ((255 * g / a) << 8) | (255 * b / a);
}

static struct brook_surface *cursor_focus_owner(const struct brook_seat_client *seat)
{
    struct brook_surface *owner = seat->entered_surface;
    while (owner && !owner->wm_id && (owner->subsurface_parent || owner->popup_parent))
        owner = owner->subsurface_parent ? owner->subsurface_parent : owner->popup_parent;
    return owner;
}

static void cursor_shape_present(struct brook_seat_client *seat, uint32_t logical_size)
{
    const struct brook_surface *owner = cursor_focus_owner(seat);
    if (!seat->cursor_shape || !owner || !owner->wm_id) return;
    uint32_t side = logical_to_physical(logical_size, output_scale120(surface_output_root(owner)->output_index));
    if (side > BROOK_CURSOR_PHYSICAL_MAX) side = BROOK_CURSOR_PHYSICAL_MAX;
    if (seat->cursor_shape_side == side) return;
    const XcursorImage *image = cursor_shape_image(seat->cursor_shape, side);
    if (!image) image = cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, side);
    if (!image) {
        wm_set_cursor_image(NULL, 0, 0, 0, 0);
        return;
    }
    // If an individual glyph has no larger variant, keep its largest raster.
    uint32_t target = side < image->size ? side : image->size;
    const uint32_t largest = image->width > image->height ? image->width : image->height;
    if ((uint64_t)target * largest > (uint64_t)BROOK_CURSOR_PHYSICAL_MAX * image->size)
        target = (uint64_t)BROOK_CURSOR_PHYSICAL_MAX * image->size / largest;
    uint32_t width = (uint64_t)image->width * target / image->size;
    uint32_t height = (uint64_t)image->height * target / image->size;
    if (!width) width = 1;
    if (!height) height = 1;
    static uint32_t pixels[BROOK_CURSOR_PHYSICAL_MAX*BROOK_CURSOR_PHYSICAL_MAX];
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            pixels[y * width + x] = cursor_theme_sample(image, x, y, width, height);
    const int32_t hot_x = (uint64_t)image->xhot * width / image->width;
    const int32_t hot_y = (uint64_t)image->yhot * height / image->height;
    if (!syscall(BROOK_SYS_WM_SET_CURSOR_IMAGE, (long)pixels, (long)width, (long)height,
                 (long)hot_x, (long)hot_y, (long)(BROOK_CURSOR_NATIVE_TAG|owner->wm_id)))
        seat->cursor_shape_side = side;
}

static uint32_t cursor_theme_preference(void)
{
    long size = syscall(BROOK_SYS_INPUT_PREFERENCES, (long)BROOK_INPUT_PREF_CURSOR, 0L, 0L, 0L, 0L, 0L);
    return size >= 0 && brook_cursor_size_valid((uint32_t)size) ? (uint32_t)size : BROOK_CURSOR_SIZE_DEFAULT;
}

static void cursor_shape_refresh(uint32_t now)
{
    static uint32_t next;
    if ((int32_t)(now - next) < 0) return;
    next = now + 200;
    for (struct brook_seat_client *seat = g_seat_clients; seat; seat = seat->next)
        if (seat->cursor_shape && seat->entered_surface)
            cursor_shape_present(seat, cursor_theme_preference());
}

static void cursor_shape_set(struct wl_client *client, struct wl_resource *resource,
                             uint32_t serial, uint32_t shape)
{
    (void)client;
    if (!shape || shape >= sizeof(cursor_shape_names)/sizeof(*cursor_shape_names)) {
        wl_resource_post_error(resource, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                               "invalid cursor shape %u", shape);
        return;
    }
    struct cursor_shape_device *device = wl_resource_get_user_data(resource);
    struct brook_seat_client *seat = device->seat;
    if (g_input_trace)
        fprintf(stderr, "[waylandd] trace cursor_shape %s serial=%u enter=%u entered=%d\n", cursor_shape_names[shape],
                serial, seat->cursor_enter_serial, seat->entered_surface != NULL);
    if (!device->pointer || device->pointer != seat->pointer || !seat->entered_surface ||
        serial != seat->cursor_enter_serial) return;
    seat_clear_cursor(seat);
    seat->cursor_shape = shape;
    seat->cursor_visible = 1;
    seat_apply_cursor_visibility(seat);
    cursor_shape_present(seat, cursor_theme_preference());
}

static void cursor_shape_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wp_cursor_shape_device_v1_interface cursor_shape_device_impl = {
    .destroy = cursor_shape_destroy, .set_shape = cursor_shape_set,
};

static void cursor_shape_pointer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct cursor_shape_device *device = wl_container_of(listener, device, pointer_destroy);
    wl_list_remove(&listener->link);
    device->pointer = NULL;
}

static void cursor_shape_device_destroyed(struct wl_resource *resource)
{
    struct cursor_shape_device *device = wl_resource_get_user_data(resource);
    if (device->pointer) wl_list_remove(&device->pointer_destroy.link);
    seat_unref(device->seat);
    free(device);
}

static void cursor_shape_get_pointer(struct wl_client *client, struct wl_resource *manager,
                                     uint32_t id, struct wl_resource *pointer)
{
    if (!wl_resource_instance_of(pointer, &wl_pointer_interface, &pointer_impl)) {
        wl_resource_post_error(manager, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid pointer");
        return;
    }
    struct cursor_shape_device *device = calloc(1, sizeof(*device));
    if (!device) { wl_client_post_no_memory(client); return; }
    struct wl_resource *resource = wl_resource_create(client, &wp_cursor_shape_device_v1_interface,
                                                 wl_resource_get_version(manager), id);
    if (!resource) { free(device); wl_client_post_no_memory(client); return; }
    device->seat = seat_for_resource(pointer);
    ++device->seat->refs;
    device->pointer = pointer;
    device->pointer_destroy.notify = cursor_shape_pointer_destroyed;
    wl_resource_add_destroy_listener(pointer, &device->pointer_destroy);
    wl_resource_set_implementation(resource, &cursor_shape_device_impl, device, cursor_shape_device_destroyed);
}

static void cursor_shape_get_tablet(struct wl_client *client, struct wl_resource *manager,
                                    uint32_t id, struct wl_resource *tool)
{
    (void)client; (void)id; (void)tool;
    wl_resource_post_error(manager, WL_DISPLAY_ERROR_INVALID_OBJECT, "tablet tools are unavailable");
}

static const struct wp_cursor_shape_manager_v1_interface cursor_shape_manager_impl = {
    .destroy = cursor_shape_destroy, .get_pointer = cursor_shape_get_pointer,
    .get_tablet_tool_v2 = cursor_shape_get_tablet,
};

static void cursor_shape_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, (int)version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &cursor_shape_manager_impl, NULL, NULL);
}
