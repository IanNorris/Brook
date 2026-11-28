#include "flathub_page.h"
#include "flathub_actions.h"
#include <json-glib/json-glib.h>

enum { APP_ID, APP_NAME, APP_SUMMARY, APP_COLUMNS };
typedef enum { LIST_APPS, LIST_CATEGORIES, APP_DETAILS } View;

typedef struct {
    GtkWidget *box, *search, *category, *status, *details;
    GtkListStore *apps;
    FlathubActions *actions;
    guint64 selection;
    guint debounce;
    gboolean destroyed;
} Page;

typedef struct {
    guint64 selection;
    View view;
    char *operation;
    char *value;
} Query;

static void query_free(Query *query)
{
    g_free(query->operation);
    g_free(query->value);
    g_free(query);
}

static void page_free(Page *page)
{
    if (page->debounce) g_source_remove(page->debounce);
    g_object_unref(page->apps);
    g_free(page);
}

static const char *member_text(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : "";
}

static void append_app(Page *page, JsonObject *app)
{
    GtkTreeIter item;
    gtk_list_store_append(page->apps, &item);
    gtk_list_store_set(page->apps, &item, APP_ID, member_text(app, "id"),
                       APP_NAME, member_text(app, "name"), APP_SUMMARY, member_text(app, "summary"), -1);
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
        gtk_label_set_text(GTK_LABEL(page->status), error);
        return;
    }
    gtk_list_store_clear(page->apps);
    const char *view = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    gtk_label_set_text(GTK_LABEL(page->details), json_array_get_length(apps)
        ? "Choose an app to view its details."
        : g_strcmp0(view, "updates") == 0 ? "No app updates found." : "No Flathub apps installed.");
    gtk_label_set_text(GTK_LABEL(page->status), "");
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

static void show_app(Page *page, JsonObject *app)
{
    GString *text = g_string_new(member_text(app, "name"));
    if (json_object_has_member(app, "verified") && json_object_get_boolean_member(app, "verified"))
        g_string_append(text, " · Verified on Flathub");
    g_string_append_printf(text, "\n%s\n\n%s", member_text(app, "summary"), member_text(app, "description"));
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
}

static void fetched(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    Page *page = g_object_get_data(source, "flathub-page");
    GTask *task = G_TASK(result);
    Query *query = g_task_get_task_data(task);
    if (page->destroyed ||
        (query->view != LIST_CATEGORIES && query->selection != page->selection)) return;
    GError *error = NULL;
    char *output = g_task_propagate_pointer(task, &error);
    JsonParser *parser = json_parser_new();
    if (!output || !json_parser_load_from_data(parser, output, -1, &error)) {
        if (query->view != LIST_CATEGORIES)
            gtk_label_set_text(GTK_LABEL(page->status), "Could not read the Flathub catalogue.");
        goto out;
    }
    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto out;
    JsonObject *reply = json_node_get_object(root);
    const char *message = member_text(reply, "error");
    if (*message) {
        if (query->view != LIST_CATEGORIES) gtk_label_set_text(GTK_LABEL(page->status), message);
        goto out;
    }
    JsonNode *data = json_object_get_member(reply, "data");
    if (!data) goto out;
    if (query->view == APP_DETAILS && JSON_NODE_HOLDS_OBJECT(data)) {
        show_app(page, json_node_get_object(data));
    } else if (JSON_NODE_HOLDS_ARRAY(data)) {
        JsonArray *rows = json_node_get_array(data);
        if (query->view == LIST_APPS) {
            gtk_list_store_clear(page->apps);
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
        gtk_label_set_text(GTK_LABEL(page->status), cached ? "Showing cached Flathub information." : "");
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
        gtk_label_set_text(GTK_LABEL(page->status), "Reading Flathub…");
    GTask *task = g_task_new(G_OBJECT(page->box), NULL, fetched, NULL);
    g_task_set_task_data(task, query, (GDestroyNotify)query_free);
    g_task_run_in_thread(task, fetch);
    g_object_unref(task);
}

static gboolean browse(gpointer data)
{
    Page *page = data;
    page->debounce = 0;
    const char *query = gtk_entry_get_text(GTK_ENTRY(page->search));
    const char *category = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
    if (is_local_view(category)) {
        gtk_list_store_clear(page->apps);
        gtk_label_set_text(GTK_LABEL(page->details), "");
        gtk_label_set_text(GTK_LABEL(page->status), g_str_equal(category, "updates")
            ? "Checking for Flathub updates…" : "Reading installed apps…");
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
    flathub_actions_select(page->actions, NULL, FALSE);
    if (page->debounce) g_source_remove(page->debounce);
    page->debounce = g_timeout_add(250, browse, page);
}

static void category_changed(GtkWidget *widget, Page *page)
{
    gtk_entry_set_text(GTK_ENTRY(page->search), "");
    gtk_widget_set_sensitive(page->search,
        !is_local_view(gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category))));
    browse_changed(widget, page);
}

static void destroyed(GtkWidget *widget, Page *page)
{
    (void)widget;
    page->destroyed = TRUE;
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

static void app_selected(GtkTreeSelection *selection, Page *page)
{
    GtkTreeModel *model;
    GtkTreeIter item;
    if (!gtk_tree_selection_get_selected(selection, &model, &item)) {
        flathub_actions_select(page->actions, NULL, FALSE);
        return;
    }
    char *id = NULL;
    gtk_tree_model_get(model, &item, APP_ID, &id, -1);
    if (id) {
        const char *view = gtk_combo_box_get_active_id(GTK_COMBO_BOX(page->category));
        flathub_actions_select(page->actions, id, g_strcmp0(view, "updates") == 0);
        request(page, APP_DETAILS, "details", id);
    }
    g_free(id);
}

GtkWidget *flathub_page_new(void)
{
    Page *page = g_new0(Page, 1);
    page->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(page->box), 20);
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

    GtkWidget *split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_position(GTK_PANED(split), 460);
    gtk_box_pack_start(GTK_BOX(page->box), split, TRUE, TRUE, 0);
    page->apps = gtk_list_store_new(APP_COLUMNS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    GtkWidget *list = gtk_tree_view_new_with_model(GTK_TREE_MODEL(page->apps));
    gtk_tree_view_set_tooltip_column(GTK_TREE_VIEW(list), APP_SUMMARY);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(list), -1, "App",
                                                gtk_cell_renderer_text_new(), "text", APP_NAME, NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_paned_pack1(GTK_PANED(split), scroll, TRUE, FALSE);
    page->details = gtk_label_new("Choose an app to view its details.");
    gtk_label_set_line_wrap(GTK_LABEL(page->details), TRUE);
    gtk_label_set_xalign(GTK_LABEL(page->details), 0);
    gtk_label_set_yalign(GTK_LABEL(page->details), 0);
    gtk_widget_set_margin_start(page->details, 12);
    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), page->details);
    gtk_paned_pack2(GTK_PANED(split), scroll, TRUE, FALSE);
    page->status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(page->status), 0);
    gtk_box_pack_start(GTK_BOX(page->box), page->status, FALSE, FALSE, 0);
    page->actions = flathub_actions_new(page->box, show_installed, operations_changed, page);
    gtk_box_pack_start(GTK_BOX(page->box), flathub_actions_widget(page->actions), FALSE, FALSE, 0);
    g_signal_connect(page->box, "map", G_CALLBACK(mapped), page);
    g_signal_connect(page->search, "search-changed", G_CALLBACK(browse_changed), page);
    g_signal_connect(page->category, "changed", G_CALLBACK(category_changed), page);
    g_signal_connect(page->box, "destroy", G_CALLBACK(destroyed), page);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(list)), "changed", G_CALLBACK(app_selected), page);
    return page->box;
}
