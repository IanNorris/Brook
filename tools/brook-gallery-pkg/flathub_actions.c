#include "flathub_actions.h"

typedef enum { INVENTORY, LIST, ACTION } JobKind;

typedef struct {
    char *id, *name, *result;
} Install;


struct FlathubActions {
    GtkWidget *owner, *box, *status, *progress;
    GtkWidget *install, *update, *remove, *open, *queue_button, *queue_rows;
    GQueue pending, recent;
    Install *active_install;
    GHashTable *installed;
    char *selected, *selected_name;
    gboolean loaded, busy, destroyed, updates;
    guint64 inventory_generation;
    FlathubListCallback list;
    FlathubChangedCallback changed;
    gpointer data;
};

typedef struct {
    FlathubActions *actions;
    GtkWidget *owner;
    GSubprocess *child;
    GDataInputStream *output;
    JobKind kind;
    guint64 selection;
    gboolean received_result;
    gboolean mutating, installed;
    char *message;
} Job;

static const char *text_member(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : "";
}

static void status(FlathubActions *actions, const char *message)
{
    gtk_label_set_text(GTK_LABEL(actions->status), message);
}

static void install_free(gpointer data)
{
    Install *item = data;
    g_free(item->id);
    g_free(item->name);
    g_free(item->result);
    g_free(item);
}

static gint compare_install(gconstpointer data, gconstpointer id)
{
    return g_strcmp0(((const Install *)data)->id, id);
}

static gboolean install_queued(FlathubActions *actions, const char *id)
{
    return (actions->active_install && g_str_equal(actions->active_install->id, id)) ||
        g_queue_find_custom(&actions->pending, id, compare_install);
}

static void update_controls(FlathubActions *actions)
{
    gboolean selected = actions->loaded && actions->selected;
    gboolean installed = selected && g_hash_table_contains(actions->installed, actions->selected);
    gboolean queued = selected && install_queued(actions, actions->selected);
    gtk_widget_set_visible(actions->install, selected && !installed);
    gtk_button_set_label(GTK_BUTTON(actions->install), queued ? "In queue" : actions->busy ? "Queue install" : "Install");
    gtk_widget_set_sensitive(actions->install, !queued);
    gtk_widget_set_visible(actions->update, installed && actions->updates);
    gtk_widget_set_visible(actions->remove, installed);
    gtk_widget_set_visible(actions->open, installed);
    gtk_widget_set_sensitive(actions->update, !actions->busy);
    gtk_widget_set_sensitive(actions->remove, !actions->busy);
    gtk_widget_set_sensitive(actions->open, !actions->busy);
}

static void show_queue(FlathubActions *actions);

static void remove_queued(GtkButton *button, gpointer data)
{
    FlathubActions *actions = data;
    const char *id = g_object_get_data(G_OBJECT(button), "queued-app");
    GList *element = g_queue_find_custom(&actions->pending, id, compare_install);
    if (!element) return;
    install_free(element->data);
    g_queue_delete_link(&actions->pending, element);
    update_controls(actions);
    show_queue(actions);
}

static void queue_row(FlathubActions *actions, Install *item, const char *message, gboolean removable)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *name = gtk_label_new(item->name);
    GtkWidget *detail = gtk_label_new(message);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_label_set_xalign(GTK_LABEL(detail), 0);
    gtk_label_set_line_wrap(GTK_LABEL(detail), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(detail), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(detail), 32);
    gtk_style_context_add_class(gtk_widget_get_style_context(name), "gallery-app-name");
    gtk_style_context_add_class(gtk_widget_get_style_context(detail), "gallery-app-summary");
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(labels), detail, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), labels, TRUE, TRUE, 0);
    if (removable) {
        GtkWidget *button = gtk_button_new_with_label("Cancel");
        g_object_set_data_full(G_OBJECT(button), "queued-app", g_strdup(item->id), g_free);
        g_signal_connect(button, "clicked", G_CALLBACK(remove_queued), actions);
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(row), button, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(actions->queue_rows), row, FALSE, FALSE, 0);
}

static void show_queue(FlathubActions *actions)
{
    g_autoptr(GList) old = gtk_container_get_children(GTK_CONTAINER(actions->queue_rows));
    for (GList *row = old; row; row = row->next)
        gtk_widget_destroy(GTK_WIDGET(row->data));
    guint count = actions->pending.length + (actions->active_install != NULL);
    g_autofree char *label = count ? g_strdup_printf("Installs · %u", count) : g_strdup("Installs");
    gtk_button_set_label(GTK_BUTTON(actions->queue_button), label);
    if (actions->active_install) queue_row(actions, actions->active_install, "In progress", FALSE);
    for (GList *row = actions->pending.head; row; row = row->next)
        queue_row(actions, row->data, "Waiting", TRUE);
    for (GList *row = actions->recent.head; row; row = row->next) {
        Install *item = row->data;
        queue_row(actions, item, item->result, FALSE);
    }
    if (!count && g_queue_is_empty(&actions->recent)) {
        GtkWidget *empty = gtk_label_new("No installs queued");
        gtk_box_pack_start(GTK_BOX(actions->queue_rows), empty, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(actions->queue_rows);
}

static void start_next_install(FlathubActions *actions);

static void job_exited(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = data;
    FlathubActions *actions = job->actions;
    gboolean exited = g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    if (!actions->destroyed) {
        if (!job->received_result) {
            const char *message = "The Flatpak operation returned no result.";
            if (job->kind == LIST) actions->list(NULL, message, job->selection, actions->data);
            else status(actions, message);
        }
        if (job->kind == ACTION) {
            actions->busy = FALSE;
            gtk_widget_hide(actions->progress);
            if (actions->active_install) {
                Install *item = g_steal_pointer(&actions->active_install);
                if (job->installed && exited && g_subprocess_get_successful(job->child))
                    g_hash_table_add(actions->installed, g_strdup(item->id));
                item->result = g_strdup(job->installed && (!exited || !g_subprocess_get_successful(job->child))
                    ? "The installer exited unexpectedly."
                    : job->message ? job->message : "The installer returned no result.");
                g_queue_push_head(&actions->recent, item);
                while (actions->recent.length > 6) install_free(g_queue_pop_tail(&actions->recent));
            }
            if (job->mutating) {
                flathub_actions_refresh(actions);
                actions->changed(actions->data);
            }
            start_next_install(actions);
        }
    }
    g_free(job->message);
    g_object_unref(job->output);
    g_object_unref(job->child);
    g_object_unref(job->owner);
    g_free(job);
}

static void review(Job *job, JsonObject *object)
{
    FlathubActions *actions = job->actions;
    const char *operation = text_member(object, "action");
    gboolean removing = g_str_equal(operation, "remove");
    const char *verb = removing ? "Remove" : g_str_equal(operation, "update") ? "Update" : "Install";
    GtkWindow *parent = GTK_WINDOW(gtk_widget_get_toplevel(job->owner));
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        removing ? "Remove Flathub app" : "Review Flathub permissions",
        parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL, verb, GTK_RESPONSE_ACCEPT, NULL);
    g_object_ref_sink(dialog);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 510, 345);
    gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER_ON_PARENT);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_set_border_width(GTK_CONTAINER(scroll), 12);
    gtk_box_pack_start(GTK_BOX(content), scroll, TRUE, TRUE, 0);
    GString *body = g_string_new(text_member(object, "app"));
    if (removing) {
        g_string_append(body, "\n\nRemove this app from your Flatpak installation? Its app data will be kept.");
    } else {
        g_string_append_printf(body, "\nSource: Flathub\nCommit: %s\n\n",
                               text_member(object, "commit"));
        JsonArray *permissions = json_object_get_array_member(object, "permissions");
        g_string_append(body, "Requested access\n");
        if (!permissions || json_array_get_length(permissions) == 0)
            g_string_append(body, "No permissions listed in the resolved app metadata.\n");
        else for (guint i = 0; i < json_array_get_length(permissions); ++i)
            g_string_append_printf(body, "%s\n", json_array_get_string_element(permissions, i));
        JsonArray *dependencies = json_object_get_array_member(object, "dependencies");
        if (dependencies && json_array_get_length(dependencies)) {
            g_string_append(body, "\nRuntime changes\n");
            for (guint i = 0; i < json_array_get_length(dependencies); ++i)
                g_string_append_printf(body, "%s\n", json_array_get_string_element(dependencies, i));
        }
        g_autofree char *size = g_format_size(json_object_get_int_member(object, "download_bytes"));
        g_string_append_printf(body, "\nResolved download: %s", size);
    }
    GtkWidget *label = gtk_label_new(body->str);
    g_string_free(body, TRUE);
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_yalign(GTK_LABEL(label), 0);
    gtk_container_add(GTK_CONTAINER(scroll), label);
    gtk_widget_show_all(content);
    int response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    g_object_unref(dialog);
    const char *answer = response == GTK_RESPONSE_ACCEPT && !actions->destroyed ? "accept\n" : "decline\n";
    GOutputStream *input = g_subprocess_get_stdin_pipe(job->child);
    g_output_stream_write_all(input, answer, strlen(answer), NULL, NULL, NULL);
    g_output_stream_close(input, NULL, NULL);
}

static void received_line(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = data;
    FlathubActions *actions = job->actions;
    g_autoptr(GError) error = NULL;
    g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source), result, NULL, &error);
    if (!line) {
        g_subprocess_wait_async(job->child, NULL, job_exited, job);
        return;
    }
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!actions->destroyed && json_parser_load_from_data(parser, line, -1, NULL)) {
        JsonNode *root = json_parser_get_root(parser);
        JsonObject *object = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
        const char *event = object ? text_member(object, "event") : "";
        if (g_str_equal(event, "review") && job->kind == ACTION) {
            review(job, object);
        } else if (g_str_equal(event, "progress") && job->kind == ACTION) {
            gint64 percent = json_object_get_int_member(object, "percent");
            status(actions, text_member(object, "message"));
            if (percent < 0)
                gtk_progress_bar_pulse(GTK_PROGRESS_BAR(actions->progress));
            else
                gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(actions->progress), CLAMP(percent, 0, 100) / 100.0);
        } else if (g_str_equal(event, "list") && job->kind != ACTION) {
            JsonArray *rows = json_object_get_array_member(object, "apps");
            if (rows && job->kind == INVENTORY && job->selection == actions->inventory_generation) {
                g_hash_table_remove_all(actions->installed);
                for (guint i = 0; i < json_array_get_length(rows); ++i) {
                    JsonObject *row = json_array_get_object_element(rows, i);
                    if (row) g_hash_table_add(actions->installed, g_strdup(text_member(row, "id")));
                }
                actions->loaded = TRUE;
                update_controls(actions);
            } else if (rows && job->kind == LIST) {
                actions->list(rows, NULL, job->selection, actions->data);
            }
            job->received_result = TRUE;
        } else if (g_str_equal(event, "done") || g_str_equal(event, "error")) {
            if (job->kind == LIST)
                actions->list(NULL, text_member(object, "message"), job->selection, actions->data);
            else if (job->kind == ACTION || !actions->loaded)
                status(actions, text_member(object, "message"));
            if (job->kind == ACTION) {
                g_free(job->message);
                job->message = g_strdup(text_member(object, "message"));
                JsonNode *changed = json_object_get_member(object, "changed");
                job->installed = g_str_equal(event, "done") && changed &&
                    JSON_NODE_HOLDS_VALUE(changed) && json_node_get_value_type(changed) == G_TYPE_BOOLEAN &&
                    json_node_get_boolean(changed);
            }
            job->received_result = TRUE;
        }
    }
    if (actions->destroyed)
        g_output_stream_close(g_subprocess_get_stdin_pipe(job->child), NULL, NULL);
    g_data_input_stream_read_line_async(job->output, G_PRIORITY_DEFAULT, NULL, received_line, job);
}

static gboolean start_job(FlathubActions *actions, JobKind kind, const char *operation,
                          const char *id, guint64 selection)
{
    const char *helper = g_getenv("BROOK_FLATHUB_OPERATIONS");
    if (!helper || !*helper) {
        const char *message = "Flatpak operations are unavailable.";
        if (kind == LIST) actions->list(NULL, message, selection, actions->data);
        else status(actions, message);
        return FALSE;
    }
    const char *argv[] = {helper, operation, id, NULL};
    g_autoptr(GError) error = NULL;
    GSubprocess *child = g_subprocess_newv(argv,
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error);
    if (!child) {
        if (kind == LIST) actions->list(NULL, error->message, selection, actions->data);
        else status(actions, error->message);
        return FALSE;
    }
    Job *job = g_new0(Job, 1);
    job->actions = actions;
    job->owner = g_object_ref(actions->owner);
    job->child = child;
    job->output = g_data_input_stream_new(g_subprocess_get_stdout_pipe(child));
    job->kind = kind;
    job->mutating = kind == ACTION && !g_str_equal(operation, "open");
    job->selection = selection;
    g_data_input_stream_read_line_async(job->output, G_PRIORITY_DEFAULT, NULL, received_line, job);
    return TRUE;
}

void flathub_actions_refresh(FlathubActions *actions)
{
    start_job(actions, INVENTORY, "installed", NULL, ++actions->inventory_generation);
}

void flathub_actions_list(FlathubActions *actions, const char *view, guint64 selection)
{
    start_job(actions, LIST, view, NULL, selection);
}

void flathub_actions_select(FlathubActions *actions, const char *id, const char *name, gboolean updates)
{
    g_free(actions->selected);
    g_free(actions->selected_name);
    actions->selected = g_strdup(id);
    actions->selected_name = g_strdup(name);
    actions->updates = updates;
    update_controls(actions);
}

static void mark_busy(FlathubActions *actions, const char *message)
{
    actions->busy = TRUE;
    status(actions, message);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(actions->progress), 0);
    gtk_widget_show(actions->progress);
    update_controls(actions);
}

static void start_next_install(FlathubActions *actions)
{
    if (actions->destroyed || actions->busy) return;
    while (!g_queue_is_empty(&actions->pending)) {
        Install *item = g_queue_pop_head(&actions->pending);
        if (start_job(actions, ACTION, "install", item->id, 0)) {
            actions->active_install = item;
            g_autofree char *message = g_strdup_printf("Preparing %s…", item->name);
            mark_busy(actions, message);
            break;
        }
        item->result = g_strdup(gtk_label_get_text(GTK_LABEL(actions->status)));
        g_queue_push_head(&actions->recent, item);
        while (actions->recent.length > 6) install_free(g_queue_pop_tail(&actions->recent));
    }
    update_controls(actions);
    show_queue(actions);
}

static void clicked(GtkButton *button, gpointer data)
{
    FlathubActions *actions = data;
    if (!actions->selected) return;
    const char *operation = g_object_get_data(G_OBJECT(button), "flathub-action");
    if (g_str_equal(operation, "install")) {
        if (install_queued(actions, actions->selected)) return;
        Install *item = g_new0(Install, 1);
        item->id = g_strdup(actions->selected);
        item->name = g_strdup(actions->selected_name && *actions->selected_name
            ? actions->selected_name : actions->selected);
        g_queue_push_tail(&actions->pending, item);
        if (actions->busy) {
            update_controls(actions);
            show_queue(actions);
        } else {
            start_next_install(actions);
        }
    } else if (!actions->busy && start_job(actions, ACTION, operation, actions->selected, 0)) {
        mark_busy(actions, g_str_equal(operation, "open") ? "Opening app…" : "Preparing Flatpak operation…");
    }
}

static GtkWidget *action_button(FlathubActions *actions, GtkWidget *bar, const char *label, const char *operation)
{
    GtkWidget *button = gtk_button_new_with_label(label);
    gtk_widget_set_no_show_all(button, TRUE);
    gtk_box_pack_start(GTK_BOX(bar), button, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(button), "flathub-action", (gpointer)operation);
    g_signal_connect(button, "clicked", G_CALLBACK(clicked), actions);
    return button;
}

static void actions_destroyed(GtkWidget *widget, gpointer data)
{
    (void)widget;
    FlathubActions *actions = data;
    actions->destroyed = TRUE;
}

static void actions_free(gpointer data)
{
    FlathubActions *actions = data;
    g_hash_table_unref(actions->installed);
    g_queue_clear_full(&actions->pending, install_free);
    g_queue_clear_full(&actions->recent, install_free);
    g_clear_pointer(&actions->active_install, install_free);
    g_free(actions->selected);
    g_free(actions->selected_name);
    g_free(actions);
}

FlathubActions *flathub_actions_new(GtkWidget *owner, FlathubListCallback list,
                                    FlathubChangedCallback changed, gpointer data)
{
    FlathubActions *actions = g_new0(FlathubActions, 1);
    actions->owner = owner;
    actions->list = list;
    actions->changed = changed;
    actions->data = data;
    actions->installed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_object_set_data_full(G_OBJECT(owner), "flathub-actions", actions, actions_free);
    g_signal_connect(owner, "destroy", G_CALLBACK(actions_destroyed), actions);
    actions->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(actions->box), bar, FALSE, FALSE, 0);
    actions->install = action_button(actions, bar, "Install", "install");
    gtk_style_context_add_class(gtk_widget_get_style_context(actions->install), "primary");
    actions->open = action_button(actions, bar, "Open", "open");
    actions->update = action_button(actions, bar, "Update", "update");
    actions->remove = action_button(actions, bar, "Remove", "remove");
    actions->status = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(actions->status), 0);
    gtk_label_set_line_wrap(GTK_LABEL(actions->status), TRUE);
    gtk_box_pack_start(GTK_BOX(actions->box), actions->status, FALSE, FALSE, 0);
    actions->progress = gtk_progress_bar_new();
    gtk_widget_set_no_show_all(actions->progress, TRUE);
    gtk_box_pack_start(GTK_BOX(actions->box), actions->progress, FALSE, FALSE, 0);

    actions->queue_button = gtk_menu_button_new();
    GtkWidget *popover = gtk_popover_new(actions->queue_button);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(actions->queue_button), popover);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 300);
    gtk_widget_set_size_request(scroll, 292, 120);
    actions->queue_rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(actions->queue_rows), 12);
    gtk_container_add(GTK_CONTAINER(scroll), actions->queue_rows);
    gtk_container_add(GTK_CONTAINER(popover), scroll);
    gtk_widget_show(scroll);
    show_queue(actions);
    return actions;
}

GtkWidget *flathub_actions_widget(FlathubActions *actions)
{
    return actions->box;
}

GtkWidget *flathub_actions_queue_widget(FlathubActions *actions)
{
    return actions->queue_button;
}
