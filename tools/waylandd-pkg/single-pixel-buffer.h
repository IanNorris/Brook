/* wp_single_pixel_buffer_manager_v1: a wl_buffer that is one solid colour, for backgrounds,
 * dim overlays and borders (GTK4 and SDL3 use it). It has no storage, so there is nothing to
 * map or import: commit turns the colour into a 1x1 snapshot (surface-scene's image_snapshot)
 * and the surface is sized by wp_viewport, exactly as the protocol intends. Included from
 * waylandd.c after the generic buffer code; buffer_hold() recognises these through
 * single_pixel_buffer_colour(). */
#include "single-pixel-buffer-v1-server-protocol.h"

struct single_pixel_buffer { uint32_t argb; };

static void single_pixel_buffer_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static const struct wl_buffer_interface single_pixel_buffer_impl = {
    .destroy = single_pixel_buffer_destroy_request,
};
static void single_pixel_buffer_resource_destroyed(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}

static int single_pixel_buffer_colour(struct wl_resource *buffer, uint32_t *argb)
{
    if (!buffer || !wl_resource_instance_of(buffer, &wl_buffer_interface, &single_pixel_buffer_impl)) return 0;
    *argb = ((struct single_pixel_buffer *)wl_resource_get_user_data(buffer))->argb;
    return 1;
}

/* The protocol's channels are premultiplied 32-bit fractions of full scale; the snapshot is
 * premultiplied ARGB8888, so each channel is simply its top byte. A channel above alpha is a
 * client bug the spec leaves undefined, so it is clamped rather than refused. */
static uint32_t single_pixel_pack(uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha)
{
    const uint32_t a = alpha >> 24;
    uint32_t r = red >> 24, g = green >> 24, b = blue >> 24;
    if (r > a) r = a;
    if (g > a) g = a;
    if (b > a) b = a;
    return a << 24 | r << 16 | g << 8 | b;
}

static void single_pixel_create(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                                uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha)
{
    (void)manager;
    struct single_pixel_buffer *pixel = calloc(1, sizeof(*pixel));
    if (!pixel) { wl_client_post_no_memory(client); return; }
    struct wl_resource *buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!buffer) { free(pixel); wl_client_post_no_memory(client); return; }
    pixel->argb = single_pixel_pack(red, green, blue, alpha);
    wl_resource_set_implementation(buffer, &single_pixel_buffer_impl, pixel, single_pixel_buffer_resource_destroyed);
}

static void single_pixel_manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static const struct wp_single_pixel_buffer_manager_v1_interface single_pixel_manager_impl = {
    .destroy = single_pixel_manager_destroy,
    .create_u32_rgba_buffer = single_pixel_create,
};

static void single_pixel_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wp_single_pixel_buffer_manager_v1_interface, (int)version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &single_pixel_manager_impl, NULL, NULL);
}
