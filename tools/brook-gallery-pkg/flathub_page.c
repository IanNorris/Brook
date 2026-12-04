#include "flathub_page.h"
#include "flathub_actions.h"
#include <json-glib/json-glib.h>

enum { ROW_ICON_SIZE = 40 };
typedef enum { SCREENSHOT, DETAIL_ICON, ROW_ICON, LOCAL_ROW_ICON } MediaKind;
typedef enum { LIST_APPS, LIST_CATEGORIES, APP_DETAILS } View;

typedef struct {
    GtkWidget *box, *search, *category, *status, *heading, *loading_row, *spinner;
    GtkWidget *title, *summary, *details, *icon, *screenshots;
    GtkWidget *apps;
    GtkAdjustment *app_scroll, *detail_scroll;
    FlathubActions *actions;
    GCancellable *media, *row_media;
    guint64 selection;
    guint debounce;
    gboolean destroyed, clearing_apps;
} Page;

typedef struct {
    guint64 selection;
    View view;
    char *operation;
    char *value;
} Query;

typedef struct {
    guint64 selection;
    GtkWidget *widget;
    char *url;
    MediaKind kind;
} Media;

static void media_free(Media *media)
{
    g_object_unref(media->widget);
    g_free(media->url);
    g_free(media);
}

static void cancel_media(Page *page)
{
    if (!page->media) return;
    g_cancellable_cancel(page->media);
    g_clear_object(&page->media);
}

static void status(Page *page, const char *message, gboolean busy)
{
    gtk_label_set_text(GTK_LABEL(page->status), message);
    if (busy) gtk_spinner_start(GTK_SPINNER(page->spinner));
    else gtk_spinner_stop(GTK_SPINNER(page->spinner));
    gtk_widget_set_visible(page->spinner, busy);
    gtk_widget_set_visible(page->loading_row, busy || *message);
}

static void scroll_to_top(GtkAdjustment *scroll)
{
    gtk_adjustment_set_value(scroll, gtk_adjustment_get_lower(scroll));
}

static void reset_details(Page *page, const char *text)
{
    cancel_media(page);
    scroll_to_top(page->detail_scroll);
    gtk_widget_hide(page->heading);
    gtk_widget_hide(page->icon);
    gtk_image_clear(GTK_IMAGE(page->icon));
    gtk_label_set_text(GTK_LABEL(page->title), "");
    gtk_label_set_text(GTK_LABEL(page->summary), "");
    g_autoptr(GList) children = gtk_container_get_children(GTK_CONTAINER(page->screenshots));
    for (GList *child = children; child; child = child->next)
        gtk_widget_destroy(GTK_WIDGET(child->data));
    gtk_label_set_text(GTK_LABEL(page->details), text);
}

static void query_free(Query *query)
{
    g_free(query->operation);
    g_free(query->value);
    g_free(query);
}

static void page_free(Page *page)
{
    if (page->debounce) g_source_remove(page->debounce);
    cancel_media(page);
    g_clear_object(&page->row_media);
    g_free(page);
}

static const char *member_text(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : "";
}

static void clear_apps(Page *page)
{
    g_cancellable_cancel(page->row_media);
    g_clear_object(&page->row_media);
    page->row_media = g_cancellable_new();
    page->clearing_apps = TRUE;
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(page->apps));
    for (GList *row = rows; row; row = row->next)
        gtk_widget_destroy(GTK_WIDGET(row->data));
    page->clearing_apps = FALSE;
    scroll_to_top(page->app_scroll);
}

static void append_app(Page *page, JsonObject *app)
{
    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data_full(G_OBJECT(row), "app-id", g_strdup(member_text(app, "id")), g_free);
    g_object_set_data_full(G_OBJECT(row), "app-name", g_strdup(member_text(app, "name")), g_free);
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(content), "gallery-app-row");
    gtk_container_add(GTK_CONTAINER(row), content);

    GtkWidget *icon = gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), ROW_ICON_SIZE);
    gtk_widget_set_size_request(icon, ROW_ICON_SIZE, ROW_ICON_SIZE);
    gtk_box_pack_start(GTK_BOX(content), icon, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(row), "app-icon", icon);
    const char *path = member_text(app, "local_icon");
    const char *url = member_text(app, "icon");
    if (*path || *url) {
        g_object_set_data_full(G_OBJECT(row), "app-icon-source", g_strdup(*path ? path : url), g_free);
        g_object_set_data(G_OBJECT(row), "app-icon-local", GINT_TO_POINTER(*path != 0));
    }

    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(content), labels, TRUE, TRUE, 0);
    GtkWidget *name = gtk_label_new(member_text(app, "name"));
    GtkWidget *summary = gtk_label_new(member_text(app, "summary"));
    gtk_style_context_add_class(gtk_widget_get_style_context(name), "gallery-app-name");
    gtk_style_context_add_class(gtk_widget_get_style_context(summary), "gallery-app-summary");
    GtkWidget *text[] = {name, summary};
    for (guint i = 0; i < G_N_ELEMENTS(text); ++i) {
        gtk_label_set_xalign(GTK_LABEL(text[i]), 0);
        gtk_label_set_single_line_mode(GTK_LABEL(text[i]), TRUE);
        gtk_label_set_ellipsize(GTK_LABEL(text[i]), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(labels), text[i], FALSE, FALSE, 0);
    }
    const char *blurb = member_text(app, "summary");
    if (*blurb) gtk_widget_set_tooltip_text(row, blurb);
    gtk_container_add(GTK_CONTAINER(page->apps), row);
    gtk_widget_show_all(row);
}

static gboolean is_local_view(const char *view)
{
    return view && (g_str_equal(view, "installed") || g_str_equal(view, "updates"));
}

static void show_installed(JsonArray *apps, const char *error, guint64 selection, gpointer data)
{
    Page *page = data;
    if (page->destroyed || selection != page->selection) return;
    if (error) {
        status(page, error, FALSE);
        return;
    }
    clear_apps(page);
    const char *view = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    gtk_label_set_text(GTK_LABEL(page->details), json_array_get_length(apps)
        ? "Choose an app to view its details."
        : g_strcmp0(view, "updates") == 0 ? "No app updates found." : "No Flathub apps installed.");
    status(page, "", FALSE);
    for (guint i = 0; i < json_array_get_length(apps); ++i) {
        JsonObject *app = json_array_get_object_element(apps, i);
        if (app) append_app(page, app);
    }
}

static void fetch(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Query *query = data;
    const char *helper = g_getenv("BROOK_FLATHUB_CATALOG");
    if (!helper) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                "The Flathub catalogue helper is unavailable.");
        return;
    }
    const char *argv[] = {helper, "--", query->operation, query->value, NULL};
    GError *error = NULL;
    GSubprocess *child = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    if (!child) {
        g_task_return_error(task, error);
        return;
    }
    char *output = NULL;
    if (g_subprocess_communicate_utf8(child, NULL, cancel, &output, NULL, &error))
        g_task_return_pointer(task, output, g_free);
    else
        g_task_return_error(task, error);
    g_object_unref(child);
}

static void load_media(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Media *media = data;
    const char *helper = g_getenv("BROOK_FLATHUB_CATALOG");
    if (g_task_return_error_if_cancelled(task)) return;
    if (media->kind == LOCAL_ROW_ICON) {
        GdkPixbuf *image = gdk_pixbuf_new_from_file_at_scale(media->url, ROW_ICON_SIZE,
                                                           ROW_ICON_SIZE, TRUE, NULL);
        g_task_return_pointer(task, image, image ? g_object_unref : NULL);
        return;
    }
    if (!helper) {
        g_task_return_pointer(task, NULL, NULL);
        return;
    }
    const char *argv[] = {helper, "--", media->kind == SCREENSHOT ? "media" : "icon", media->url, NULL};
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_newv(argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    g_autoptr(GBytes) bytes = NULL;
    if (!child || !g_subprocess_communicate(child, NULL, cancel, &bytes, NULL, &error)) {
        if (child && g_cancellable_is_cancelled(cancel)) g_subprocess_force_exit(child);
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    if (!g_subprocess_get_successful(child)) {
        g_task_return_pointer(task, NULL, NULL);
        return;
    }
    g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes(bytes);
    GdkPixbuf *image = gdk_pixbuf_new_from_stream(stream, cancel, &error);
    if (image)
        g_task_return_pointer(task, image, g_object_unref);
    else
        g_task_return_error(task, g_steal_pointer(&error));
}

static void open_preview(GtkButton *button, gpointer unused)
{
    (void)unused;
    GdkPixbuf *image = g_object_get_data(G_OBJECT(button), "gallery-screenshot");
    if (!image) return;
    GtkWidget *parent = gtk_widget_get_toplevel(GTK_WIDGET(button));
    GtkWidget *dialog = gtk_dialog_new_with_buttons("App screenshot", GTK_WINDOW(parent),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, "_Close", GTK_RESPONSE_CLOSE, NULL);
    gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER_ON_PARENT);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    gtk_box_pack_start(GTK_BOX(content), gtk_image_new_from_pixbuf(image), TRUE, TRUE, 0);
    gtk_widget_show_all(content);
    g_signal_connect(dialog, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show(dialog);
}

static GdkPixbuf *thumbnail(GdkPixbuf *image, int max_width, int max_height)
{
    int width = gdk_pixbuf_get_width(image), height = gdk_pixbuf_get_height(image);
    double scale = MIN(1.0, MIN((double)max_width / width, (double)max_height / height));
    return gdk_pixbuf_scale_simple(image, MAX(1, (int)(width * scale)),
                                   MAX(1, (int)(height * scale)), GDK_INTERP_BILINEAR);
}

static void media_loaded(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    Page *page = g_object_get_data(source, "flathub-page");
    GTask *task = G_TASK(result);
    Media *media = g_task_get_task_data(task);
    g_autoptr(GdkPixbuf) image = g_task_propagate_pointer(task, NULL);
    if (!image || page->destroyed) return;
    if (media->kind == ROW_ICON || media->kind == LOCAL_ROW_ICON) {
        g_autoptr(GdkPixbuf) scaled = thumbnail(image, ROW_ICON_SIZE, ROW_ICON_SIZE);
        if (scaled) gtk_image_set_from_pixbuf(GTK_IMAGE(media->widget), scaled);
        return;
    }
    if (page->selection != media->selection) return;
    if (media->kind == DETAIL_ICON) {
        gtk_image_set_from_pixbuf(GTK_IMAGE(media->widget), image);
        gtk_widget_show(media->widget);
        return;
    }
    g_autoptr(GdkPixbuf) preview = thumbnail(image, 158, 96);
    if (!preview) return;
    g_object_set_data_full(G_OBJECT(media->widget), "gallery-screenshot",
                           g_object_ref(image), g_object_unref);
    gtk_container_add(GTK_CONTAINER(media->widget), gtk_image_new_from_pixbuf(preview));
    gtk_widget_show_all(gtk_widget_get_parent(media->widget));
}

static void request_media(Page *page, GtkWidget *widget, const char *url, MediaKind kind)
{
    Media *media = g_new0(Media, 1);
    media->selection = page->selection;
    media->widget = g_object_ref(widget);
    media->url = g_strdup(url);
    media->kind = kind;
    GCancellable *cancel = kind == ROW_ICON || kind == LOCAL_ROW_ICON ? page->row_media : page->media;
    GTask *task = g_task_new(G_OBJECT(page->box), cancel, media_loaded, NULL);
    g_task_set_task_data(task, media, (GDestroyNotify)media_free);
    g_task_run_in_thread(task, load_media);
    g_object_unref(task);
}

static void load_visible_icons(GtkAdjustment *scroll, Page *page)
{
    if (page->destroyed || !gtk_widget_get_mapped(page->apps)) return;
    double offset = gtk_adjustment_get_value(scroll);
    double end = offset + gtk_adjustment_get_page_size(scroll);
    GtkListBox *list = GTK_LIST_BOX(page->apps);
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(list, (int)offset);
    for (int i = row ? gtk_list_box_row_get_index(row) : 0;
         (row = gtk_list_box_get_row_at_index(list, i)); ++i) {
        GtkAllocation bounds;
        gtk_widget_get_allocation(GTK_WIDGET(row), &bounds);
        if (bounds.y >= end) break;
        const char *source = g_object_get_data(G_OBJECT(row), "app-icon-source");
        if (!source || g_object_get_data(G_OBJECT(row), "app-icon-requested")) continue;
        g_object_set_data(G_OBJECT(row), "app-icon-requested", GINT_TO_POINTER(1));
        gboolean local = g_object_get_data(G_OBJECT(row), "app-icon-local") != NULL;
        request_media(page, g_object_get_data(G_OBJECT(row), "app-icon"), source,
                      local ? LOCAL_ROW_ICON : ROW_ICON);
    }
}

static void apps_allocated(GtkWidget *widget, GtkAllocation *bounds, Page *page)
{
    (void)widget;
    (void)bounds;
    load_visible_icons(page->app_scroll, page);
}

static void show_app(Page *page, JsonObject *app)
{
    gtk_label_set_text(GTK_LABEL(page->title), member_text(app, "name"));
    gtk_label_set_text(GTK_LABEL(page->summary), member_text(app, "summary"));
    gtk_widget_show(page->heading);
    GString *text = g_string_new(member_text(app, "description"));
    if (json_object_has_member(app, "verified") && json_object_get_boolean_member(app, "verified"))
        g_string_append(text, "\n\nVerified on Flathub");
    const char *developer = member_text(app, "developer");
    const char *license = member_text(app, "license");
    if (*developer) g_string_append_printf(text, "\n\nDeveloper: %s", developer);
    if (*license) g_string_append_printf(text, "\nLicence: %s", license);
    JsonNode *size = json_object_get_member(app, "download_bytes");
    if (size && JSON_NODE_HOLDS_VALUE(size) && json_node_get_value_type(size) == G_TYPE_INT64) {
        char *label = g_format_size(json_node_get_int(size));
        g_string_append_printf(text, "\nApp download: %s", label);
        g_free(label);
    }
    JsonNode *node = json_object_get_member(app, "permissions");
    g_string_append(text, "\n\nPermissions");
    if (!node || !JSON_NODE_HOLDS_OBJECT(node)) {
        g_string_append(text, "\nPermission information is unavailable.");
    } else {
        const char *keys[] = {"shared", "sockets", "filesystems", "devices", "session-bus"};
        const char *names[] = {"Sharing", "Sockets", "File access", "Devices", "Session bus"};
        JsonObject *permissions = json_node_get_object(node);
        gboolean listed = FALSE;
        for (guint key = 0; key < G_N_ELEMENTS(keys); ++key) {
            JsonNode *field = json_object_get_member(permissions, keys[key]);
            if (!field || !JSON_NODE_HOLDS_ARRAY(field)) continue;
            JsonArray *items = json_node_get_array(field);
            for (guint i = 0; i < json_array_get_length(items); ++i) {
                const char *value = json_array_get_string_element(items, i);
                g_string_append_printf(text, "\n%s: %s", names[key], value);
                listed = TRUE;
            }
        }
        if (!listed) g_string_append(text, "\nNo listed permissions.");
    }
    gtk_label_set_text(GTK_LABEL(page->details), text->str);
    g_string_free(text, TRUE);
    page->media = g_cancellable_new();
    const char *icon = member_text(app, "icon");
    if (*icon) request_media(page, page->icon, icon, DETAIL_ICON);
    JsonNode *screenshots = json_object_get_member(app, "screenshots");
    if (!screenshots || !JSON_NODE_HOLDS_ARRAY(screenshots)) return;
    JsonArray *items = json_node_get_array(screenshots);
    for (guint i = 0; i < MIN(json_array_get_length(items), 3); ++i) {
        JsonObject *item = json_array_get_object_element(items, i);
        if (!item || !*member_text(item, "url")) continue;
        GtkWidget *preview = gtk_button_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(preview), "gallery-preview");
        gtk_widget_set_halign(preview, GTK_ALIGN_START);
        const char *caption = member_text(item, "caption");
        const char *label = *caption ? caption : "Open screenshot";
        gtk_widget_set_tooltip_text(preview, label);
        atk_object_set_name(gtk_widget_get_accessible(preview), label);
        g_signal_connect(preview, "clicked", G_CALLBACK(open_preview), NULL);
        gtk_flow_box_insert(GTK_FLOW_BOX(page->screenshots), preview, -1);
        request_media(page, preview, member_text(item, "url"), SCREENSHOT);
    }
}

static void fetched(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    Page *page = g_object_get_data(source, "flathub-page");
    GTask *task = G_TASK(result);
    Query *query = g_task_get_task_data(task);
    if (page->destroyed ||
        (query->view != LIST_CATEGORIES && query->selection != page->selection)) return;
    if (query->view != LIST_CATEGORIES) status(page, "", FALSE);
    GError *error = NULL;
    char *output = g_task_propagate_pointer(task, &error);
    JsonParser *parser = json_parser_new();
    if (!output || !json_parser_load_from_data(parser, output, -1, &error)) {
        if (query->view != LIST_CATEGORIES)
            status(page, "Could not read the Flathub catalogue.", FALSE);
        goto out;
    }
    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto out;
    JsonObject *reply = json_node_get_object(root);
    const char *message = member_text(reply, "error");
    if (*message) {
        if (query->view != LIST_CATEGORIES) status(page, message, FALSE);
        goto out;
    }
    JsonNode *data = json_object_get_member(reply, "data");
    if (!data) goto out;
    if (query->view == APP_DETAILS && JSON_NODE_HOLDS_OBJECT(data)) {
        show_app(page, json_node_get_object(data));
    } else if (JSON_NODE_HOLDS_ARRAY(data)) {
        JsonArray *rows = json_node_get_array(data);
        if (query->view == LIST_APPS) {
            clear_apps(page);
            gtk_label_set_text(GTK_LABEL(page->details), "Choose an app to view its details.");
        }
        for (guint i = 0; i < json_array_get_length(rows); ++i) {
            JsonNode *row = json_array_get_element(rows, i);
            if (query->view == LIST_CATEGORIES && JSON_NODE_HOLDS_VALUE(row) &&
                json_node_get_value_type(row) == G_TYPE_STRING) {
                const char *category = json_node_get_string(row);
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(page->category), category, category);
            } else if (query->view == LIST_APPS && JSON_NODE_HOLDS_OBJECT(row)) {
                append_app(page, json_node_get_object(row));
            }
        }
    }
    if (query->view != LIST_CATEGORIES) {
        gboolean cached = json_object_has_member(reply, "cached") && json_object_get_boolean_member(reply, "cached");
        status(page, cached ? "Showing cached Flathub information." : "", FALSE);
    }
out:
    g_object_unref(parser);
    g_clear_error(&error);
    g_free(output);
}

static void request(Page *page, View view, const char *operation, const char *value)
{
    Query *query = g_new0(Query, 1);
    query->selection = view == LIST_CATEGORIES ? page->selection : ++page->selection;
    query->view = view;
    query->operation = g_strdup(operation);
    query->value = g_strdup(value);
    if (view != LIST_CATEGORIES)
        status(page, view == APP_DETAILS ? "Reading app details…" : "Reading Flathub…", TRUE);
    GTask *task = g_task_new(G_OBJECT(page->box), NULL, fetched, NULL);
    g_task_set_task_data(task, query, (GDestroyNotify)query_free);
    g_task_run_in_thread(task, fetch);
    g_object_unref(task);
}

static gboolean browse(gpointer data)
{
    Page *page = data;
    page->debounce = 0;
    reset_details(page, "");
    flathub_actions_select(page->actions, NULL, NULL, FALSE);
    const char *query = gtk_entry_get_text(GTK_ENTRY(page->search));
    const char *category = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    clear_apps(page);
    if (is_local_view(category)) {
        gtk_label_set_text(GTK_LABEL(page->details), "");
        status(page, g_str_equal(category, "updates")
            ? "Checking for Flathub updates…" : "Reading installed apps…", TRUE);
        flathub_actions_list(page->actions, category, ++page->selection);
    } else if (*query)
        request(page, LIST_APPS, "search", query);
    else if (category && !g_str_equal(category, "popular") && !g_str_equal(category, "trending"))
        request(page, LIST_APPS, "category", category);
    else
        request(page, LIST_APPS, category ? category : "popular", "");
    return G_SOURCE_REMOVE;
}

static void operations_changed(gpointer data)
{
    Page *page = data;
    const char *view = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    if (is_local_view(view)) browse(page);
}

static void browse_changed(GtkWidget *widget, Page *page)
{
    (void)widget;
    if (!gtk_widget_get_mapped(page->box)) return;
    ++page->selection;
    reset_details(page, "Choose an app to view its details.");
    flathub_actions_select(page->actions, NULL, NULL, FALSE);
    if (page->debounce) g_source_remove(page->debounce);
    page->debounce = g_timeout_add(250, browse, page);
}

static void category_changed(GtkWidget *widget, Page *page)
{
    scroll_to_top(page->app_scroll);
    gtk_entry_set_text(GTK_ENTRY(page->search), "");
    gtk_widget_set_sensitive(page->search,
        !is_local_view(gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category))));
    browse_changed(widget, page);
}

static void destroyed(GtkWidget *widget, Page *page)
{
    (void)widget;
    page->destroyed = TRUE;
    g_cancellable_cancel(page->row_media);
    cancel_media(page);
    if (page->debounce) {
        g_source_remove(page->debounce);
        page->debounce = 0;
    }
}

static void mapped(GtkWidget *widget, Page *page)
{
    (void)widget;
    if (page->selection) return;
    browse(page);
    request(page, LIST_CATEGORIES, "categories", "");
    flathub_actions_refresh(page->actions);
}

static void app_selected(GtkListBox *list, GtkListBoxRow *row, Page *page)
{
    (void)list;
    if (page->destroyed || page->clearing_apps) return;
    if (!row) {
        ++page->selection;
        flathub_actions_select(page->actions, NULL, NULL, FALSE);
        reset_details(page, "Choose an app to view its details.");
        return;
    }
    const char *id = g_object_get_data(G_OBJECT(row), "app-id");
    const char *name = g_object_get_data(G_OBJECT(row), "app-name");
    const char *view = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    reset_details(page, "");
    flathub_actions_select(page->actions, id, name, g_strcmp0(view, "updates") == 0);
    request(page, APP_DETAILS, "details", id);
}

GtkWidget *flathub_page_new(void)
{
    Page *page = g_new0(Page, 1);
    page->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(page->box), 18);
    g_object_set_data_full(G_OBJECT(page->box), "flathub-page", page, (GDestroyNotify)page_free);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(page->box), bar, FALSE, FALSE, 0);
    page->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(page->search), "Search Flathub");
    gtk_box_pack_start(GTK_BOX(bar), page->search, TRUE, TRUE, 0);
    page->category = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(page->category), "popular", "Popular");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(page->category), "trending", "Trending");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(page->category), "installed", "Installed");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(page->category), "updates", "Updates");
    gtk_combo_box_set_active(GTK_COMBO_BOX(page->category), 0);
    gtk_box_pack_start(GTK_BOX(bar), page->category, FALSE, FALSE, 0);
    page->loading_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_no_show_all(page->loading_row, TRUE);
    page->spinner = gtk_spinner_new();
    gtk_box_pack_start(GTK_BOX(page->loading_row), page->spinner, FALSE, FALSE, 0);
    page->status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(page->status), 0);
    gtk_label_set_line_wrap(GTK_LABEL(page->status), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(page->status), PANGO_WRAP_WORD_CHAR);
    gtk_style_context_add_class(gtk_widget_get_style_context(page->status), "muted");
    gtk_box_pack_start(GTK_BOX(page->loading_row), page->status, TRUE, TRUE, 0);
    gtk_widget_show(page->status);
    gtk_box_pack_start(GTK_BOX(page->box), page->loading_row, FALSE, FALSE, 0);

    GtkWidget *split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_position(GTK_PANED(split), 304);
    gtk_paned_set_wide_handle(GTK_PANED(split), TRUE);
    gtk_box_pack_start(GTK_BOX(page->box), split, TRUE, TRUE, 0);
    page->apps = gtk_list_box_new();
    page->row_media = g_cancellable_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(page->apps), "gallery-app-list");
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroll), 196);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll), FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(scroll), "gallery-list-panel");
    gtk_container_add(GTK_CONTAINER(scroll), page->apps);
    page->app_scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    g_signal_connect(page->app_scroll, "changed", G_CALLBACK(load_visible_icons), page);
    g_signal_connect(page->app_scroll, "value-changed", G_CALLBACK(load_visible_icons), page);
    g_signal_connect_after(page->apps, "size-allocate", G_CALLBACK(apps_allocated), page);
    gtk_paned_pack1(GTK_PANED(split), scroll, FALSE, TRUE);
    GtkWidget *detail_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    /* The 20 px inset is CSS padding (.gallery-detail-card), not a container
     * border width: GTK draws a widget's background inside its border width,
     * which left the card's plain colour as a frame around the gradient. */
    gtk_style_context_add_class(gtk_widget_get_style_context(detail_box), "gallery-detail-card");
    page->heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_box_pack_start(GTK_BOX(detail_box), page->heading, FALSE, FALSE, 0);
    page->icon = gtk_image_new();
    gtk_widget_set_valign(page->icon, GTK_ALIGN_START);
    gtk_widget_set_no_show_all(page->icon, TRUE);
    gtk_box_pack_start(GTK_BOX(page->heading), page->icon, FALSE, FALSE, 0);

    GtkWidget *intro = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(page->heading), intro, TRUE, TRUE, 0);
    page->title = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(page->title), "gallery-detail-title");
    page->summary = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(page->summary), "gallery-detail-summary");
    GtkWidget *intro_labels[] = {page->title, page->summary};
    for (guint i = 0; i < G_N_ELEMENTS(intro_labels); ++i) {
        GtkWidget *label = intro_labels[i];
        gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 46);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_box_pack_start(GTK_BOX(intro), label, FALSE, FALSE, 0);
    }

    page->screenshots = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(page->screenshots), GTK_SELECTION_NONE);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(page->screenshots), 8);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(page->screenshots), 8);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(page->screenshots), 3);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(page->screenshots), 1);
    gtk_box_pack_start(GTK_BOX(detail_box), page->screenshots, FALSE, FALSE, 0);

    page->details = gtk_label_new("Choose an app to view its details.");
    gtk_label_set_line_wrap(GTK_LABEL(page->details), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(page->details), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(page->details), 0);
    gtk_label_set_yalign(GTK_LABEL(page->details), 0);
    gtk_label_set_max_width_chars(GTK_LABEL(page->details), 58);
    gtk_box_pack_start(GTK_BOX(detail_box), page->details, FALSE, FALSE, 0);
    gtk_widget_show_all(page->heading);
    gtk_widget_hide(page->heading);
    gtk_widget_set_no_show_all(page->heading, TRUE);
    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroll), 298);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll), FALSE);
    page->detail_scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    gtk_style_context_add_class(gtk_widget_get_style_context(scroll), "gallery-detail");
    gtk_container_add(GTK_CONTAINER(scroll), detail_box);
    GtkWidget *detail_column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_pack_start(GTK_BOX(detail_column), scroll, TRUE, TRUE, 0);
    gtk_paned_pack2(GTK_PANED(split), detail_column, TRUE, TRUE);
    page->actions = flathub_actions_new(page->box, show_installed, operations_changed, page);
    gtk_box_pack_start(GTK_BOX(bar), flathub_actions_queue_widget(page->actions), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail_column), flathub_actions_widget(page->actions), FALSE, FALSE, 0);
    g_signal_connect(page->box, "map", G_CALLBACK(mapped), page);
    g_signal_connect(page->search, "search-changed", G_CALLBACK(browse_changed), page);
    g_signal_connect(page->category, "changed", G_CALLBACK(category_changed), page);
    g_signal_connect(page->box, "destroy", G_CALLBACK(destroyed), page);
    g_signal_connect(page->apps, "row-selected", G_CALLBACK(app_selected), page);
    return page->box;
}
