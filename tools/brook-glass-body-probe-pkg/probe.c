#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>
#include "brook-glass-material-v1.h"

struct Probe {
    const char *name;
    GtkWidget *window, *canvas;
    struct brook_glass_surface_v1 *body;
    uint32_t state;
    gboolean requested, rain;
};

static struct brook_glass_material_v1 *manager;

static void body_state(void *opaque, struct brook_glass_surface_v1 *body, uint32_t state)
{
    (void)body;
    struct Probe *probe = opaque;
    probe->state = state;
    printf("GLASS_BODY_PROBE window=%s state=%u\n", probe->name, state);
    fflush(stdout);
    gtk_widget_queue_draw(probe->canvas);
}

static const struct brook_glass_surface_v1_listener body_listener = { .state = body_state };

static void request_body(struct Probe *probe)
{
    if (!probe->body) return;
    brook_glass_surface_v1_set_material(probe->body,
        probe->requested ? BROOK_GLASS_SURFACE_V1_MATERIAL_GLASS : BROOK_GLASS_SURFACE_V1_MATERIAL_NONE,
        probe->requested && probe->rain);
    /* GDK owns the surface commit. A normal redraw applies the new state. */
    gtk_widget_queue_draw(probe->canvas);
}

static void realise_body(GtkWidget *widget, gpointer data)
{
    struct Probe *probe = data;
    if (!manager || !probe->requested) return;
    struct wl_surface *surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(widget));
    if (!surface) return;
    probe->body = brook_glass_material_v1_get_surface(manager, surface);
    brook_glass_surface_v1_add_listener(probe->body, &body_listener, probe);
    request_body(probe);
}

static void unrealise_body(GtkWidget *widget, gpointer data)
{
    (void)widget;
    struct Probe *probe = data;
    if (probe->body) brook_glass_surface_v1_destroy(probe->body);
    probe->body = NULL;
    probe->state = 0;
}

static void toggle_body(GtkButton *button, gpointer data)
{
    struct Probe *probe = data;
    probe->requested = !probe->requested;
    gtk_button_set_label(button, probe->requested ? "Withdraw Glass" : "Request Glass");
    request_body(probe);
}

static gboolean draw_body(GtkWidget *widget, cairo_t *cr, gpointer data)
{
    (void)widget;
    const struct Probe *probe = data;
    const double alpha = probe->state == BROOK_GLASS_SURFACE_V1_STATE_GLASS ? .22 : 1;
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, .12, .18, .24, alpha);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 24);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, 24, 48);
    cairo_show_text(cr, probe->name);
    return FALSE;
}

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (!strcmp(interface, brook_glass_material_v1_interface.name))
        manager = wl_registry_bind(registry, name, &brook_glass_material_v1_interface, 1);
}

static void remove_global(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    GdkDisplay *display = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(display)) {
        fputs("GLASS_BODY_PROBE requires GDK Wayland\n", stderr);
        return 2;
    }
    static const struct wl_registry_listener listener = { .global = global, .global_remove = remove_global };
    struct wl_display *wayland = gdk_wayland_display_get_wl_display(display);
    struct wl_registry *registry = wl_display_get_registry(wayland);
    wl_registry_add_listener(registry, &listener, NULL);
    if (wl_display_roundtrip(wayland) < 0) return 2;
    wl_registry_destroy(registry);
    printf("GLASS_BODY_PROBE protocol=%s\n", manager ? "bound" : "unavailable");
    fflush(stdout);

    struct Probe probes[] = {
        {.name="Body probe Rain", .requested=TRUE, .rain=TRUE},
        {.name="Body probe Dry", .requested=TRUE},
        {.name="Body probe Control"}
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(probes); ++i) {
        struct Probe *probe = &probes[i];
        probe->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(probe->window), probe->name);
        gtk_window_set_default_size(GTK_WINDOW(probe->window), 320, 260);
        gtk_widget_set_visual(probe->window, gdk_screen_get_rgba_visual(gtk_widget_get_screen(probe->window)));
        gtk_widget_set_app_paintable(probe->window, TRUE);
        GtkWidget *overlay = gtk_overlay_new();
        gtk_container_add(GTK_CONTAINER(probe->window), overlay);
        probe->canvas = gtk_drawing_area_new();
        gtk_container_add(GTK_CONTAINER(overlay), probe->canvas);
        if (probe->requested) {
            GtkWidget *toggle = gtk_button_new_with_label("Withdraw Glass");
            gtk_widget_set_halign(toggle, GTK_ALIGN_CENTER);
            gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
            gtk_overlay_add_overlay(GTK_OVERLAY(overlay), toggle);
            g_signal_connect(toggle, "clicked", G_CALLBACK(toggle_body), probe);
        }
        g_signal_connect(probe->canvas, "draw", G_CALLBACK(draw_body), probe);
        g_signal_connect(probe->window, "realize", G_CALLBACK(realise_body), probe);
        g_signal_connect(probe->window, "unrealize", G_CALLBACK(unrealise_body), probe);
        g_signal_connect(probe->window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
        gtk_widget_show_all(probe->window);
    }
    gtk_main();
    if (manager) brook_glass_material_v1_destroy(manager);
    return 0;
}
