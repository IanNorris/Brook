/* zxdg_output_manager_v1 v3: the logical position and size of each wl_output.
 *
 * wl_output.mode is in device pixels and wl_output.geometry carries the physical layout, so a
 * client that needs "how big is this monitor in surface coordinates" (Xwayland's X root, Wine's
 * monitor layout, SDL3, GTK) can only get it from here. The logical size is the device size
 * divided by the output scale the client lives at: Xwayland and native-scale clients use scale 1
 * (see output_client_scale), everyone else the fractional desktop scale.
 *
 * Included from waylandd.c after the wl_output code; output_send_size() calls back into
 * xdg_output_resend() so a mode or scale change reaches both objects in one wl_output.done. */
#include "xdg-output-unstable-v1-server-protocol.h"

struct brook_xdg_output {
    struct wl_resource *resource;
    struct wl_resource *output;          /* the wl_output it describes; NULL once that is gone */
    struct wl_listener output_destroy;
    struct wl_list link;
};
static struct wl_list g_xdg_outputs;   /* zero until the first bind: libwayland 1.24 has no WL_LIST_INIT */
/* xdg_output.done is deprecated from v3 (numeric: the 1.24 scanner emits no *_DEPRECATED_SINCE macro). */
#define XDG_OUTPUT_DONE_DEPRECATED_SINCE 3

static int32_t xdg_output_scaled(int32_t value, uint32_t scale120)
{
    return (int32_t)((int64_t)value * BROOK_WL_SCALE_ONE / (int64_t)scale120);
}

/* Same naming rule as wl_output.name, so the two objects always agree. */
static void xdg_output_name(unsigned index, char *name, size_t size)
{
    if (index) snprintf(name, size, "%s", g_xoutputs[index].desc.name[0] ? g_xoutputs[index].desc.name : "BROOK-2");
    else snprintf(name, size, "BROOK-1");
}

/* The index of the head behind a wl_output resource, or BROOK_OUTPUTS_MAX once it was removed. */
static unsigned xdg_output_index(struct wl_resource *output)
{
    struct wl_listener *l = wl_resource_get_destroy_listener(output, output_resource_destroyed);
    if (!l) return BROOK_OUTPUTS_MAX;
    struct brook_output *o = wl_container_of(l, o, destroy);
    return o->index;
}

static void xdg_output_send_logical(struct brook_xdg_output *x)
{
    if (!x->output) return;
    const unsigned index = xdg_output_index(x->output);
    if (index >= BROOK_OUTPUTS_MAX) return;
    const struct brook_output_desc *d = index ? &g_xoutputs[index].desc : NULL;
    const struct brook_output_desc *primary = &g_xoutputs[0].desc;
    const uint32_t width = d ? d->width : primary->width ? primary->width : g_output_width;
    const uint32_t height = d ? d->height : primary->height ? primary->height : g_output_height;
    struct wl_client *client = wl_resource_get_client(x->resource);
    const uint32_t scale120 = client == g_xwayland_client || client_native_scale(client)
        ? BROOK_WL_SCALE_ONE : output_scale120(index);
    zxdg_output_v1_send_logical_position(x->resource,
        xdg_output_scaled(d ? d->x : 0, scale120), xdg_output_scaled(d ? d->y : 0, scale120));
    zxdg_output_v1_send_logical_size(x->resource,
        (int32_t)physical_to_logical(width, scale120), (int32_t)physical_to_logical(height, scale120));
}

/* Called from output_send_size(): a wl_output was re-described, so refresh every xdg_output on it.
 * v1/v2 clients need their own done; v3 clients get the wl_output.done the caller sends next. */
static void xdg_output_resend(struct wl_resource *output)
{
    struct brook_xdg_output *x;
    if (!g_xdg_outputs.next) return;
    wl_list_for_each(x, &g_xdg_outputs, link) {
        if (x->output != output) continue;
        xdg_output_send_logical(x);
        if (wl_resource_get_version(x->resource) < XDG_OUTPUT_DONE_DEPRECATED_SINCE)
            zxdg_output_v1_send_done(x->resource);
    }
}

static void xdg_output_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static const struct zxdg_output_v1_interface xdg_output_impl = { .destroy = xdg_output_destroy_request };

static void xdg_output_resource_destroyed(struct wl_resource *resource)
{
    struct brook_xdg_output *x = wl_resource_get_user_data(resource);
    wl_list_remove(&x->link);
    if (x->output) wl_list_remove(&x->output_destroy.link);
    free(x);
}

/* The wl_output went away; the xdg_output stays valid but inert, as the protocol requires. */
static void xdg_output_output_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct brook_xdg_output *x = wl_container_of(listener, x, output_destroy);
    wl_list_remove(&listener->link);
    x->output = NULL;
}

static void xdg_output_manager_get(struct wl_client *client, struct wl_resource *manager,
                                   uint32_t id, struct wl_resource *output)
{
    if (!wl_resource_instance_of(output, &wl_output_interface, &output_impl)) {
        wl_resource_post_error(manager, WL_DISPLAY_ERROR_INVALID_OBJECT, "not a wl_output");
        return;
    }
    struct brook_xdg_output *x = calloc(1, sizeof(*x));
    if (!x) { wl_client_post_no_memory(client); return; }
    if (!g_xdg_outputs.next) wl_list_init(&g_xdg_outputs);
    const uint32_t version = wl_resource_get_version(manager);
    x->resource = wl_resource_create(client, &zxdg_output_v1_interface, (int)version, id);
    if (!x->resource) { free(x); wl_client_post_no_memory(client); return; }
    x->output = output;
    x->output_destroy.notify = xdg_output_output_destroyed;
    wl_resource_add_destroy_listener(output, &x->output_destroy);
    wl_list_insert(&g_xdg_outputs, &x->link);
    wl_resource_set_implementation(x->resource, &xdg_output_impl, x, xdg_output_resource_destroyed);

    xdg_output_send_logical(x);
    if (version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION) {
        /* Deprecated from v3 in favour of wl_output.name, but a client may have bound wl_output
         * below v4, where this is its only source for a stable connector name. */
        char name[24];
        const unsigned index = xdg_output_index(output);
        xdg_output_name(index < BROOK_OUTPUTS_MAX ? index : 0, name, sizeof(name));
        zxdg_output_v1_send_name(x->resource, name);
        zxdg_output_v1_send_description(x->resource, "Brook virtual display");
    }
    if (version < XDG_OUTPUT_DONE_DEPRECATED_SINCE)
        zxdg_output_v1_send_done(x->resource);
    else if (wl_resource_get_version(output) >= 2)
        wl_output_send_done(output);   /* v3: atomicity comes from wl_output.done */
}

static void xdg_output_manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}
static const struct zxdg_output_manager_v1_interface xdg_output_manager_impl = {
    .destroy = xdg_output_manager_destroy, .get_xdg_output = xdg_output_manager_get,
};

static void xdg_output_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &zxdg_output_manager_v1_interface, (int)version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &xdg_output_manager_impl, NULL, NULL);
}
