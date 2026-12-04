#ifndef BROOK_GTK_SCROLL_H
#define BROOK_GTK_SCROLL_H
/* GTK3: the mouse wheel over a combo box or a scale that does not have the
 * keyboard focus scrolls the page instead of changing the value, as in GNOME.
 * A focused control keeps GTK's own wheel behaviour. Call once after
 * gtk_init(); it covers every combo box and scale in the process, including
 * ones created later, by wrapping the two classes' scroll handlers. */
#include <gtk/gtk.h>

static gboolean (*brook_gtk_combo_scroll)(GtkWidget *, GdkEventScroll *);
static gboolean (*brook_gtk_range_scroll)(GtkWidget *, GdkEventScroll *); /* the scale's own */

/* The widget, or a widget inside it (a combo box's button), has the focus. */
static inline int brook_gtk_scroll_focused(GtkWidget *widget)
{
    GtkWidget *top = gtk_widget_get_toplevel(widget);
    GtkWidget *focus = GTK_IS_WINDOW(top) ? gtk_window_get_focus(GTK_WINDOW(top)) : NULL;
    return focus && (focus == widget || gtk_widget_is_ancestor(focus, widget));
}

/* Unfocused: give the wheel to the enclosing scrolled window, if any; without
 * one the event propagates to the parents as if the control ignored it. */
static inline gboolean brook_gtk_scroll_pass(GtkWidget *widget, GdkEventScroll *event)
{
    GtkWidget *scroller = gtk_widget_get_ancestor(widget, GTK_TYPE_SCROLLED_WINDOW);
    return scroller ? gtk_widget_event(scroller, (GdkEvent *)event) : FALSE;
}

static gboolean brook_gtk_combo_scroll_event(GtkWidget *widget, GdkEventScroll *event)
{
    if (brook_gtk_scroll_focused(widget))
        return brook_gtk_combo_scroll ? brook_gtk_combo_scroll(widget, event) : FALSE;
    return brook_gtk_scroll_pass(widget, event);
}

static gboolean brook_gtk_scale_scroll_event(GtkWidget *widget, GdkEventScroll *event)
{
    if (brook_gtk_scroll_focused(widget))
        return brook_gtk_range_scroll ? brook_gtk_range_scroll(widget, event) : FALSE;
    return brook_gtk_scroll_pass(widget, event);
}

/* Each class has its own copy of the handler (copied from the parent when the
 * class initialises), so patch the classes in use, not their parents. Scroll
 * bars (ranges that are not scales) keep scrolling their own view. */
static inline void brook_gtk_wheel_scrolls_page(void)
{
    const GType combos[] = {GTK_TYPE_COMBO_BOX, GTK_TYPE_COMBO_BOX_TEXT};
    for (unsigned i = 0; i < G_N_ELEMENTS(combos); ++i) {
        GtkWidgetClass *k = g_type_class_ref(combos[i]);
        if (k->scroll_event == brook_gtk_combo_scroll_event) continue;
        if (!brook_gtk_combo_scroll) brook_gtk_combo_scroll = k->scroll_event;
        k->scroll_event = brook_gtk_combo_scroll_event;
    }
    GtkWidgetClass *scale = g_type_class_ref(GTK_TYPE_SCALE);
    if (scale->scroll_event != brook_gtk_scale_scroll_event) {
        brook_gtk_range_scroll = scale->scroll_event;
        scale->scroll_event = brook_gtk_scale_scroll_event;
    }
}
#endif
