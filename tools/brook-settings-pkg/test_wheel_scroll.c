/* brook_gtk_scroll.h under a real X display (Xvfb): the wheel over an
 * unfocused combo box or scale scrolls the page and leaves the value alone;
 * once the control has the keyboard focus the wheel changes it, as before. */
#include <assert.h>
#include <stdio.h>
#include "brook_gtk_scroll.h"

static void settle(void)
{
    for (int i = 0; i < 50; ++i)
        while (gtk_events_pending()) gtk_main_iteration_do(FALSE);
}

static void wheel(GtkWidget *widget, GdkScrollDirection direction)
{
    GdkEvent *event = gdk_event_new(GDK_SCROLL);
    event->scroll.window = g_object_ref(gtk_widget_get_window(widget));
    event->scroll.direction = direction;
    event->scroll.time = GDK_CURRENT_TIME;
    GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(widget));
    gdk_event_set_device(event, gdk_seat_get_pointer(seat));
    gtk_widget_event(widget, event);
    gdk_event_free(event);
    settle();
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    brook_gtk_wheel_scrolls_page();
    brook_gtk_wheel_scrolls_page(); /* idempotent */
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 400, 300);
    GtkWidget *scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(window), scroller);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(scroller), box);
    GtkWidget *combo = gtk_combo_box_text_new();
    for (int i = 0; i < 4; ++i) {
        char label[8];
        snprintf(label, sizeof label, "%d", i);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), label);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 1);
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_range_set_value(GTK_RANGE(scale), 50);
    GtkWidget *entry = gtk_entry_new();  /* takes the focus first */
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scale, FALSE, FALSE, 0);
    GtkWidget *filler = gtk_label_new("filler");
    gtk_widget_set_size_request(filler, -1, 2000);
    gtk_box_pack_start(GTK_BOX(box), filler, FALSE, FALSE, 0);
    gtk_widget_show_all(window);
    gtk_widget_grab_focus(entry);
    settle();
    GtkAdjustment *page = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));

    /* Unfocused: the page scrolls, the values stay. */
    double before = gtk_adjustment_get_value(page);
    wheel(combo, GDK_SCROLL_DOWN);
    assert(gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) == 1);
    double after = gtk_adjustment_get_value(page);
    assert(after > before);
    wheel(scale, GDK_SCROLL_DOWN);
    assert(gtk_range_get_value(GTK_RANGE(scale)) == 50);
    assert(gtk_adjustment_get_value(page) > after);

    /* Focused: GTK's own wheel behaviour changes the value. */
    gtk_widget_grab_focus(combo);
    settle();
    wheel(combo, GDK_SCROLL_DOWN);
    assert(gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) != 1);
    gtk_widget_grab_focus(scale);
    settle();
    wheel(scale, GDK_SCROLL_UP);
    assert(gtk_range_get_value(GTK_RANGE(scale)) != 50);
    puts("WHEEL_SCROLL_PASS unfocused combo/scale scroll the page; focused ones change");
    return 0;
}
