#pragma once
#include "brook_feature_control.h"

typedef long (*FeatureCall)(unsigned op, uint64_t index, void *data, size_t size);

typedef struct {
    GtkWidget *page, *rows, *status, *activity, *history;
    GtkWidget *history_text, *older, *newer;
    uint64_t token, history_index;
    unsigned poll;
    int64_t error;
    gboolean submitted;
    FeatureCall call;
} FeaturesPage;

typedef struct {
    FeaturesPage *page;
    BrookFeatureRow state;
    GtkWidget *editor;
} FeatureEditor;

static long feature_syscall(unsigned op, uint64_t index, void *data, size_t size)
{
    const long result = syscall(BROOK_SYS_FEATURE_CONTROL, (long)op,
        (long)BROOK_FEATURE_CONTROL_VERSION, index, data, size, 0L);
    return result == -1 ? -errno : result;
}

static GtkWidget *feature_label(const char *text, const char *style)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    if (style) gtk_style_context_add_class(gtk_widget_get_style_context(label), style);
    return label;
}

static const char *feature_value(const char *value)
{
    return *value ? value : "(empty)";
}

static const char *feature_error(long result)
{
    switch (-result) {
    case EBUSY: return "A feature change is already awaiting approval.";
    case ESTALE: return "The feature list changed. Review the current value and try again.";
    case ECANCELED: return "The feature change was cancelled.";
    case ENOTSUP: return "This setting cannot be changed on this boot.";
    case EINVAL: return "Enter a valid value for this setting.";
    default: return "Brook could not apply the feature change.";
    }
}

static void features_reload(FeaturesPage *page);

static gboolean features_poll(gpointer data)
{
    FeaturesPage *page = data;
    long result = page->call(BROOK_FEATURE_RESULT, page->token, NULL, 0);
    if (result == -EINPROGRESS) return G_SOURCE_CONTINUE;
    page->poll = 0;
    page->token = 0;
    page->error = result;
    page->submitted = result == 0;
    features_reload(page);
    return G_SOURCE_REMOVE;
}

static void feature_submit(GtkButton *button, gpointer data)
{
    FeatureEditor *editor = data;
    FeaturesPage *page = editor->page;
    const BrookFeatureRow *state = &editor->state;
    BrookFeatureEdit request = { .revision = state->revision, .index = state->index };
    request.reset = g_object_get_data(G_OBJECT(button), "feature-reset") != NULL;
    if (!request.reset) {
        if (state->kind == BROOK_FEATURE_UNSIGNED) {
            g_snprintf(request.value, sizeof(request.value), "%d",
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(editor->editor)));
        } else {
            const char *value = state->kind == BROOK_FEATURE_SWITCH ?
                (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(editor->editor)) ? "on" : "off") :
                state->kind == BROOK_FEATURE_CHOICE ? gtk_combo_box_get_active_id(GTK_COMBO_BOX(editor->editor)) :
                gtk_entry_get_text(GTK_ENTRY(editor->editor));
            if (!value) return;
            g_strlcpy(request.value, value, sizeof(request.value));
        }
    }
    long token = page->call(BROOK_FEATURE_REQUEST, 0, &request, sizeof(request));
    if (token <= 0) {
        page->error = token;
        page->submitted = FALSE;
        features_reload(page);
        return;
    }
    page->token = (uint64_t)token;
    gtk_label_set_text(GTK_LABEL(page->activity), "Review the Brook confirmation and press Enter or Esc.");
    gtk_widget_set_sensitive(page->rows, FALSE);
    page->poll = g_timeout_add(150, features_poll, page);
}

static const char *feature_badge(const BrookFeatureRow *state, char label[64])
{
    switch (state->application) {
    case BROOK_FEATURE_LIVE: return "Live";
    case BROOK_FEATURE_RESTART:
        g_snprintf(label, 64, "Restarts %s", state->process);
        return label;
    case BROOK_FEATURE_REBOOT: return "Needs reboot";
    default: return "Unavailable";
    }
}

static void feature_add_row(FeaturesPage *page, const BrookFeatureRow *state)
{
    GtkWidget *entry = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_box_pack_start(GTK_BOX(page->rows), entry, FALSE, FALSE, 0);
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(entry), header, FALSE, FALSE, 0);
    char badge[64];
    GtkWidget *name = feature_label(state->name, "rain-subheading");
    GtkWidget *apply_kind = feature_label(feature_badge(state, badge), "muted");
    gtk_box_pack_start(GTK_BOX(header), name, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(header), apply_kind, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(entry), feature_label(state->description, NULL), FALSE, FALSE, 0);

    const gboolean requested = (state->flags & BROOK_FEATURE_REQUESTED) != 0;
    const gboolean applied = (state->flags & BROOK_FEATURE_APPLIED) != 0;
    const gboolean image_known = (state->flags & BROOK_FEATURE_IMAGE_DEFAULT) != 0;
    const char *value = requested ? state->requested : applied ? state->applied :
                        image_known ? state->image_default : state->registry_default;
    char *details = g_strdup_printf("Default %s\nRequested %s · Applied %s",
        image_known ? feature_value(state->image_default) : "unreported",
        requested ? feature_value(state->requested) : "image default",
        applied ? feature_value(state->applied) : "unreported");
    gtk_box_pack_start(GTK_BOX(entry), feature_label(details, "muted"), FALSE, FALSE, 0);
    g_free(details);
    if (state->flags & BROOK_FEATURE_CHANGED)
        gtk_box_pack_start(GTK_BOX(entry), feature_label("Custom override", "muted"), FALSE, FALSE, 0);
    else if (requested && !image_known)
        gtk_box_pack_start(GTK_BOX(entry), feature_label("Override set · image default unreported", "muted"), FALSE, FALSE, 0);
    if (!image_known) {
        char *reference = strcmp(state->registry_default, state->rtx_default)
            ? g_strdup_printf("Registry %s · RTX reference %s",
                              feature_value(state->registry_default), feature_value(state->rtx_default))
            : g_strdup_printf("Registry reference %s", feature_value(state->registry_default));
        gtk_widget_set_tooltip_text(entry, reference);
        g_free(reference);
    }

    FeatureEditor *editor = g_new0(FeatureEditor, 1);
    editor->page = page;
    editor->state = *state;
    g_object_set_data_full(G_OBJECT(entry), "feature-editor", editor, g_free);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(entry), actions, FALSE, FALSE, 0);
    switch (state->kind) {
    case BROOK_FEATURE_SWITCH:
        editor->editor = gtk_check_button_new_with_label("Enabled");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(editor->editor), strcmp(value, "on") == 0);
        break;
    case BROOK_FEATURE_CHOICE: {
        editor->editor = gtk_combo_box_text_new();
        char **choices = g_strsplit(state->choices, "|", -1);
        for (char **choice = choices; *choice; ++choice)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(editor->editor), *choice, *choice);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(editor->editor), value);
        g_strfreev(choices);
        break;
    }
    case BROOK_FEATURE_UNSIGNED:
        editor->editor = gtk_spin_button_new_with_range(0, state->limit, 1);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(editor->editor), g_ascii_strtoull(value, NULL, 10));
        break;
    case BROOK_FEATURE_PROGRAMS:
        editor->editor = gtk_entry_new();
        gtk_entry_set_max_length(GTK_ENTRY(editor->editor), state->limit);
        gtk_entry_set_placeholder_text(GTK_ENTRY(editor->editor), "Comma-separated program names");
        gtk_entry_set_text(GTK_ENTRY(editor->editor), value);
        break;
    }
    if (!editor->editor) return;
    atk_object_set_name(gtk_widget_get_accessible(editor->editor), state->name);
    gtk_box_pack_start(GTK_BOX(actions), editor->editor, TRUE, TRUE, 0);
    GtkWidget *reset = gtk_button_new_with_label("Reset");
    GtkWidget *apply = gtk_button_new_with_label("Apply");
    gtk_box_pack_end(GTK_BOX(actions), apply, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(actions), reset, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(reset), "feature-reset", GINT_TO_POINTER(1));
    g_signal_connect(apply, "clicked", G_CALLBACK(feature_submit), editor);
    g_signal_connect(reset, "clicked", G_CALLBACK(feature_submit), editor);
    gtk_widget_set_sensitive(actions, (state->flags & BROOK_FEATURE_EDITABLE) != 0);
    gtk_widget_set_sensitive(reset, requested);
    gtk_box_pack_start(GTK_BOX(entry), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 5);
}

static void features_history(FeaturesPage *page, uint64_t index)
{
    BrookFeatureHistory history = {0};
    long result = page->call(BROOK_FEATURE_HISTORY, index, &history, sizeof(history));
    if (result && !history.text[0]) g_strlcpy(history.text, "Feature history unavailable.", sizeof(history.text));
    gtk_label_set_text(GTK_LABEL(page->history_text), history.text);
    page->history_index = history.index;
    gtk_widget_set_sensitive(page->older, history.count && history.index > 0);
    gtk_widget_set_sensitive(page->newer, history.count && history.index < history.count - 1);
}

static void features_history_open(GtkButton *button, gpointer data)
{
    FeaturesPage *page = data;
    const uint64_t index = GTK_WIDGET(button) == page->older ? page->history_index - 1 :
                           GTK_WIDGET(button) == page->newer ? page->history_index + 1 : UINT64_MAX;
    features_history(page, index);
}

static void features_reload(FeaturesPage *page)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(page->rows));
    for (GList *item = children; item; item = item->next) gtk_widget_destroy(item->data);
    g_list_free(children);
    BrookFeatureStatus status = {0};
    long result = page->call(BROOK_FEATURE_STATUS, 0, &status, sizeof(status));
    gtk_widget_set_sensitive(page->history, result == 0 && status.has_history);
    if (result || status.count > 64) {
        gtk_label_set_text(GTK_LABEL(page->status), "Feature controls need a matching Brook kernel.");
        return;
    }
    static const char *const phases[] = {"Image defaults", "Pending reboot", "Provisional boot", "Kept", "Reverted"};
    const char *phase = status.phase < G_N_ELEMENTS(phases) ? phases[status.phase] : "Unknown state";
    if (status.safe) phase = "Safe mode · image defaults";
    else if (status.runtime_commit && status.phase == BROOK_FEATURE_KEPT) phase = "Saved and applied live";
    char *summary = status.proposal ? g_strdup_printf("%s · Gen %" G_GUINT64_FORMAT " · %s",
        phase, status.proposal, status.actor[0] ? status.actor : "unknown actor") : g_strdup(phase);
    gtk_label_set_text(GTK_LABEL(page->status), summary);
    g_free(summary);
    gtk_label_set_text(GTK_LABEL(page->activity), page->token ? "Awaiting local approval." :
        page->error ? feature_error(page->error) : page->submitted ? "Change saved." : "");
    for (unsigned index = 0; index < status.count; ++index) {
        BrookFeatureRow row = {0};
        result = page->call(BROOK_FEATURE_ROW, index, &row, sizeof(row));
        if (result || row.revision != status.revision) {
            gtk_label_set_text(GTK_LABEL(page->activity), "Feature list changed. Refresh to see the latest values.");
            gtk_widget_set_sensitive(page->rows, FALSE);
            return;
        }
        if (row.flags & BROOK_FEATURE_SUPPORTED) feature_add_row(page, &row);
    }
    gtk_widget_set_sensitive(page->rows, !page->token);
    gtk_widget_show_all(page->rows);
}

static void features_refresh(GtkButton *button, gpointer data)
{
    (void)button;
    features_reload(data);
}

static void features_page_free(gpointer data)
{
    FeaturesPage *page = data;
    if (page->poll) g_source_remove(page->poll);
    if (page->token) page->call(BROOK_FEATURE_CANCEL, page->token, NULL, 0);
    g_free(page);
}

static FeaturesPage *features_page_new(FeatureCall call)
{
    FeaturesPage *page = g_new0(FeaturesPage, 1);
    page->call = call;
    page->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data_full(G_OBJECT(page->page), "features-page", page, features_page_free);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(page->page), scroll, TRUE, TRUE, 0);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(body), 20);
    gtk_container_add(GTK_CONTAINER(scroll), body);
    page->status = feature_label("", NULL);
    page->activity = feature_label("", "muted");
    gtk_box_pack_start(GTK_BOX(body), page->status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), page->activity, FALSE, FALSE, 0);
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(body), toolbar, FALSE, FALSE, 0);
    GtkWidget *refresh = gtk_button_new_with_label("Refresh");
    page->history = gtk_button_new_with_label("Show latest history");
    gtk_box_pack_start(GTK_BOX(toolbar), refresh, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(toolbar), page->history, FALSE, FALSE, 0);
    g_signal_connect(refresh, "clicked", G_CALLBACK(features_refresh), page);
    g_signal_connect(page->history, "clicked", G_CALLBACK(features_history_open), page);
    page->history_text = feature_label("", "muted");
    gtk_box_pack_start(GTK_BOX(body), page->history_text, FALSE, FALSE, 0);
    GtkWidget *history_tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(body), history_tools, FALSE, FALSE, 0);
    page->older = gtk_button_new_with_label("Older");
    page->newer = gtk_button_new_with_label("Newer");
    gtk_box_pack_start(GTK_BOX(history_tools), page->older, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(history_tools), page->newer, FALSE, FALSE, 0);
    gtk_widget_set_sensitive(page->older, FALSE);
    gtk_widget_set_sensitive(page->newer, FALSE);
    g_signal_connect(page->older, "clicked", G_CALLBACK(features_history_open), page);
    g_signal_connect(page->newer, "clicked", G_CALLBACK(features_history_open), page);
    page->rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_box_pack_start(GTK_BOX(body), page->rows, FALSE, FALSE, 0);
    return page;
}

static void features_selected(GObject *stack, GParamSpec *property, gpointer data)
{
    (void)property;
    if (g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(stack)), "features") == 0)
        features_reload(data);
}
