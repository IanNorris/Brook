#pragma once
#include "brook_feature_control.h"

typedef long (*FeatureCall)(unsigned op, uint64_t index, void *data, size_t size);

typedef struct {
    GtkWidget *page, *rows, *status, *activity, *history;
    GtkWidget *history_text, *older, *newer;
    GtkWidget *glass_status, *glass_reconcile;
    BrookGlassFeatureTransaction glass;
    uint64_t glass_id;
    unsigned glass_poll;
    int64_t glass_error, reconcile_error;
    gboolean glass_trial, glass_supported, glass_confirmation, reconciling, destroyed;
    GtkWidget *highres_status_label, *highres_button;
    BrookFeatureHighresStatus highres;
    uint64_t token, history_index;
    BrookFeatureHighresAdmission highres_admission;
    unsigned poll, highres_poll, highres_index;
    int64_t error;
    gboolean submitted, highres_confirmation, highres_tracking, highres_editable;
    /* The kernel resolves flag names (BROOK_FEATURE_LOOKUP). Edits are then
     * sent by name; an older kernel keeps the index requests. */
    gboolean named;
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
    case EPERM: case EACCES: return "Permission denied for this feature change.";
    case ENOENT: return "The confirmation result is no longer available.";
    default: return "Brook could not apply the feature change.";
    }
}

static void features_reload(FeaturesPage *page);

static void features_glass_render(FeaturesPage *page)
{
    const char *message = "";
    char state[140];
    const unsigned phase = page->glass.receipt.phase;
    if (page->glass_error == -ESTALE)
        message = "This Glass request was superseded.";
    else if (page->glass_error == -EPERM || page->glass_error == -EACCES)
        message = "Permission denied for Glass status.";
    else if (page->glass_error)
        message = "Glass status is unavailable.";
    else if (page->glass.id) {
        switch (phase) {
        case BROOK_GLASS_KEEP_PENDING: message = "Admitted. Waiting for the renderer and storage."; break;
        case BROOK_GLASS_KEEP_KEPT:
            g_snprintf(state, sizeof(state), "Kept for next boot. Current renderer state %s.",
                !page->glass.receipt.applied_known ? "is unverified" :
                page->glass.receipt.enabled ? "is on" : "is off");
            message = state;
            break;
        case BROOK_GLASS_KEEP_REVERTING: message = "Checking restoration of the previous setting."; break;
        case BROOK_GLASS_KEEP_RESTORED: message = "Previous setting restored."; break;
        case BROOK_GLASS_KEEP_UNPUBLISHED: message = "Change was not saved. Current renderer state is unverified."; break;
        case BROOK_GLASS_KEEP_UNKNOWN: message = "Storage outcome unknown."; break;
        case BROOK_GLASS_KEEP_CONFLICT: message = "Saved settings changed during this request."; break;
        default: message = "Glass status is unavailable."; break;
        }
    }
    const char *check = "";
    if (page->reconciling) check = "Checking storage.";
    else if (!page->glass_error && phase == BROOK_GLASS_KEEP_UNKNOWN) {
        if (page->reconcile_error == -EINPROGRESS) check = "Storage still needs checking.";
        else if (page->reconcile_error == -EPERM || page->reconcile_error == -EACCES)
            check = "Permission denied for checking storage.";
        else if (page->reconcile_error) check = "Brook could not check storage.";
    }
    char *label = page->glass_id ?
        g_strdup_printf("Glass change #%" G_GUINT64_FORMAT "\n%s%s%s", page->glass_id,
                        message, *check ? "\n" : "", check) : g_strdup(message);
    gtk_label_set_text(GTK_LABEL(page->glass_status), label);
    g_free(label);
    gtk_widget_set_visible(page->glass_status, page->glass_id != 0);

    const gboolean can_check = !page->glass_error && page->glass_id && page->glass.id == page->glass_id &&
        phase == BROOK_GLASS_KEEP_UNKNOWN;
    gtk_widget_set_visible(page->glass_reconcile, can_check);
    gtk_widget_set_sensitive(page->glass_reconcile, can_check && !page->reconciling && !page->token);
}

static void features_glass_read(FeaturesPage *page)
{
    if (!page->glass_id || page->reconciling) return;
    BrookGlassFeatureTransaction observed = {0};
    long result = page->call(BROOK_FEATURE_GLASS_KEEP_LOOKUP, page->glass_id, &observed, sizeof(observed));
    if (!result && observed.id != page->glass_id) result = -ESTALE;
    page->glass_error = result;
    page->glass = result ? (BrookGlassFeatureTransaction){0} : observed;
    features_glass_render(page);
}

static gboolean features_glass_poll(gpointer data)
{
    FeaturesPage *page = data;
    const unsigned previous = page->glass.receipt.phase;
    features_glass_read(page);
    const unsigned phase = page->glass.receipt.phase;
    if (!page->glass_error && previous != phase &&
        (phase == BROOK_GLASS_KEEP_KEPT || phase == BROOK_GLASS_KEEP_CONFLICT))
        features_reload(page); // Update the saved value in the registry row.
    if (gtk_widget_get_mapped(page->page) && !page->glass_error &&
        (phase == BROOK_GLASS_KEEP_PENDING || phase == BROOK_GLASS_KEEP_REVERTING ||
         phase == BROOK_GLASS_KEEP_UNKNOWN || phase == BROOK_GLASS_KEEP_KEPT))
        return G_SOURCE_CONTINUE;
    page->glass_poll = 0;
    return G_SOURCE_REMOVE;
}

typedef struct { FeatureCall call; uint64_t id; } GlassReconcileRequest;

static void features_glass_check_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    (void)cancel;
    const GlassReconcileRequest *request = data;
    g_task_return_int(task, request->call(BROOK_FEATURE_GLASS_KEEP_RECONCILE, request->id, NULL, 0));
}

static void features_glass_checked(GObject *source, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    FeaturesPage *page = g_object_get_data(source, "features-page");
    if (!page || page->destroyed) return;
    GTask *task = G_TASK(result);
    const GlassReconcileRequest *request = g_task_get_task_data(task);
    page->reconciling = FALSE;
    if (request->id == page->glass_id) {
        page->reconcile_error = g_task_propagate_int(task, NULL);
        features_reload(page);
    }
}

static void features_glass_check(GtkButton *button, gpointer data)
{
    (void)button;
    FeaturesPage *page = data;
    if (page->token || page->reconciling || page->glass_error || !page->glass_id ||
        page->glass.id != page->glass_id || page->glass.receipt.phase != BROOK_GLASS_KEEP_UNKNOWN) return;
    GlassReconcileRequest *request = g_new(GlassReconcileRequest, 1);
    *request = (GlassReconcileRequest){page->call, page->glass_id};
    page->reconciling = TRUE;
    page->reconcile_error = 0;
    features_glass_render(page);
    gtk_widget_set_sensitive(page->rows, FALSE);
    GTask *task = g_task_new(G_OBJECT(page->page), NULL, features_glass_checked, NULL);
    g_task_set_task_data(task, request, g_free);
    g_task_run_in_thread(task, features_glass_check_thread);
    g_object_unref(task);
}

static gboolean features_highres_read(gpointer data)
{
    FeaturesPage *page = data;
    BrookFeatureHighresStatus state = {0};
    if (!page->highres_button) return G_SOURCE_CONTINUE;
    const long result = page->call(BROOK_FEATURE_HIGHRES_STATUS, page->highres_index,
                                  &state, sizeof(state));
    if (result) {
        gtk_label_set_text(GTK_LABEL(page->highres_status_label), "Live timer status unavailable.");
        gtk_widget_set_sensitive(page->highres_button, FALSE);
        return G_SOURCE_CONTINUE;
    }
    page->highres = state;
    const gboolean effective_on = state.participants && state.one_shot == state.participants &&
        !state.pending && !state.clock_fallback && state.can_enable;
    const gboolean effective_off = state.participants && state.periodic == state.participants;
    const char *notice = "";
    if (page->highres_tracking && state.epoch != page->highres_admission.epoch)
        notice = "\nYour live timer change was superseded.";
    else if (state.requested && (state.clock_fallback || !state.can_enable))
        notice = "\nHigh-resolution timer unavailable. Clock admission was lost.";
    else if (!state.requested && !state.can_enable)
        notice = "\nHigh-resolution timer unavailable on this boot.";
    char *text = g_strdup_printf("Live request: %s · Effective: %s%s%s",
        state.requested ? "On" : "Off",
        effective_on ? "On" : effective_off ? "Off" : "Unverified",
        state.pending && !(state.requested && (state.clock_fallback || !state.can_enable)) ?
            " · Pending CPU acknowledgement" : "", notice);
    gtk_label_set_text(GTK_LABEL(page->highres_status_label), text);
    g_free(text);
    gtk_button_set_label(GTK_BUTTON(page->highres_button),
        state.requested ? "Turn off for this boot" : "Turn on for this boot");
    gtk_widget_set_sensitive(page->highres_button, page->highres_editable && !page->token && !page->reconciling &&
        (state.requested ? state.can_disable : state.can_enable && !state.pending));
    return G_SOURCE_CONTINUE;
}

static gboolean features_poll(gpointer data)
{
    FeaturesPage *page = data;
    BrookGlassFeatureAdmission glassAdmission = {0};
    BrookFeatureHighresAdmission highresAdmission = {0};
    const gboolean glass = page->glass_confirmation, highres = page->highres_confirmation;
    long result = glass ? page->call(BROOK_FEATURE_GLASS_KEEP_RESULT, page->token,
                                    &glassAdmission, sizeof(glassAdmission)) :
                  highres ? page->call(BROOK_FEATURE_HIGHRES_RESULT, page->token,
                                       &highresAdmission, sizeof(highresAdmission)) :
                            page->call(BROOK_FEATURE_RESULT, page->token, NULL, 0);
    if (result == -EINPROGRESS) return G_SOURCE_CONTINUE;
    page->poll = 0;
    page->token = 0;
    page->glass_confirmation = page->highres_confirmation = FALSE;
    if (glass && !result) {
        if (!glassAdmission.id) result = -EIO;
        else {
            page->glass_id = glassAdmission.id;
            page->reconcile_error = 0;
        }
    } else if (highres && !result) {
        page->highres_admission = highresAdmission;
        page->highres_tracking = TRUE;
    }
    page->error = result;
    page->submitted = !glass && !highres && result == 0;
    features_reload(page);
    return G_SOURCE_REMOVE;
}

static void feature_highres_submit(GtkButton *button, gpointer data)
{
    (void)button;
    FeatureEditor *editor = data;
    FeaturesPage *page = editor->page;
    if (page->token) return;
    BrookFeatureHighresRequest request = {.expected_epoch = page->highres.epoch,
        .edit = {.revision = editor->state.revision, .index = editor->state.index}};
    g_strlcpy(request.edit.value, page->highres.requested ? "off" : "on",
              sizeof(request.edit.value));
    const long token = page->call(BROOK_FEATURE_HIGHRES_REQUEST, 0, &request, sizeof(request));
    if (token <= 0) {
        page->error = token ? token : -EIO;
        page->submitted = FALSE;
        features_reload(page);
        return;
    }
    page->token = (uint64_t)token;
    page->highres_confirmation = TRUE;
    gtk_label_set_text(GTK_LABEL(page->activity), "Review the Brook confirmation and press Enter or Esc.");
    gtk_widget_set_sensitive(page->rows, FALSE);
    page->poll = g_timeout_add(150, features_poll, page);
}

static void feature_submit(GtkButton *button, gpointer data)
{
    FeatureEditor *editor = data;
    FeaturesPage *page = editor->page;
    const BrookFeatureRow *state = &editor->state;
    if (page->token || page->reconciling) return;
    const gboolean glass = g_object_get_data(G_OBJECT(button), "feature-live") != NULL;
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
    long token;
    if (page->named) {
        BrookFeatureNamedEdit named = {.revision = request.revision, .reset = request.reset};
        g_strlcpy(named.name, state->name, sizeof(named.name));
        memcpy(named.value, request.value, sizeof(named.value));
        token = page->call(BROOK_FEATURE_REQUEST_NAMED, glass ? 1 : 0, &named, sizeof(named));
    } else {
        token = page->call(glass ? BROOK_FEATURE_GLASS_KEEP_REQUEST : BROOK_FEATURE_REQUEST,
                           0, &request, sizeof(request));
    }
    if (token <= 0) {
        page->error = token;
        page->submitted = FALSE;
        features_reload(page);
        return;
    }
    page->token = (uint64_t)token;
    page->glass_confirmation = glass;
    features_glass_render(page);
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
    BrookFeatureHighresStatus live = {0};
    const gboolean has_live = !strcmp(state->name, BROOK_FEATURE_HIGHRES_NAME) &&
        page->call(BROOK_FEATURE_HIGHRES_STATUS, state->index, &live, sizeof(live)) == 0;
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
    char *details = g_strdup_printf(has_live ?
        "Default %s\nBoot request: %s · Applied at boot: %s" :
        "Default %s\nRequested %s · Applied %s",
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
    const gboolean glass_capable = page->glass_trial && page->glass_supported &&
        (state->flags & BROOK_FEATURE_GLASS_KEEP_CAPABLE);
    GtkWidget *reset = gtk_button_new_with_label("Reset");
    GtkWidget *apply = gtk_button_new_with_label((glass_capable || has_live) ? "Apply after reboot" : "Apply");
    if (glass_capable) {
        GtkWidget *live = gtk_button_new_with_label("Apply live (trial)");
        gtk_box_pack_end(GTK_BOX(actions), live, FALSE, FALSE, 0);
        g_object_set_data(G_OBJECT(live), "feature-live", GINT_TO_POINTER(1));
        g_signal_connect(live, "clicked", G_CALLBACK(feature_submit), editor);
    }
    gtk_box_pack_end(GTK_BOX(actions), apply, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(actions), reset, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(reset), "feature-reset", GINT_TO_POINTER(1));
    g_signal_connect(apply, "clicked", G_CALLBACK(feature_submit), editor);
    g_signal_connect(reset, "clicked", G_CALLBACK(feature_submit), editor);
    gtk_widget_set_sensitive(actions, (state->flags & BROOK_FEATURE_EDITABLE) != 0);
    gtk_widget_set_sensitive(reset, requested);
    if (has_live) {
        page->highres_index = state->index;
        page->highres_editable = (state->flags & BROOK_FEATURE_EDITABLE) != 0;
        page->highres_status_label = feature_label("", "muted");
        page->highres_button = gtk_button_new_with_label("");
        g_signal_connect(page->highres_button, "clicked", G_CALLBACK(feature_highres_submit), editor);
        gtk_box_pack_start(GTK_BOX(entry), page->highres_status_label, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(entry), page->highres_button, FALSE, FALSE, 0);
        features_highres_read(page);
    }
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
    page->highres_status_label = page->highres_button = NULL;
    GList *children = gtk_container_get_children(GTK_CONTAINER(page->rows));
    for (GList *item = children; item; item = item->next) gtk_widget_destroy(item->data);
    g_list_free(children);
    BrookFeatureStatus status = {0};
    long result = page->call(BROOK_FEATURE_STATUS, 0, &status, sizeof(status));
    gtk_widget_set_sensitive(page->history, result == 0 && status.has_history);
    /* No fixed flag ceiling: rows carry their names. The bound only stops a
     * corrupt count from looping. */
    if (result || status.count > 4096) {
        gtk_label_set_text(GTK_LABEL(page->status), "Feature controls need a matching Brook kernel.");
        return;
    }
    static const char *const phases[] = {"Image defaults", "Pending reboot", "Provisional boot", "Kept", "Reverted"};
    const char *phase = status.phase < G_N_ELEMENTS(phases) ? phases[status.phase] : "Unknown state";
    if (status.safe) phase = "Safe mode · image defaults";
    else if (status.runtime_commit && status.phase == BROOK_FEATURE_KEPT) phase = "Settings saved";
    char *summary = status.proposal ? g_strdup_printf("%s · Gen %" G_GUINT64_FORMAT " · %s",
        phase, status.proposal, status.actor[0] ? status.actor : "unknown actor") : g_strdup(phase);
    gtk_label_set_text(GTK_LABEL(page->status), summary);
    g_free(summary);
    gtk_label_set_text(GTK_LABEL(page->activity), page->token ? "Awaiting local approval." :
        page->error ? feature_error(page->error) : page->submitted ? "Change saved." : "");
    if (page->glass_trial && !page->glass_id && !page->token) {
        BrookGlassFeatureTransaction latest = {0};
        page->glass_supported = !page->call(BROOK_FEATURE_GLASS_KEEP_LOOKUP, 0, &latest, sizeof(latest));
        // On reopening, surface an unresolved receipt separately from this
        // page's confirmation. Once tracking an ID, never adopt a newer one.
        if (page->glass_supported && latest.id && latest.receipt.phase == BROOK_GLASS_KEEP_UNKNOWN)
            page->glass_id = latest.id;
    }
    features_glass_read(page);
    if (page->glass_id && !page->glass_error && !page->glass_poll && gtk_widget_get_mapped(page->page))
        page->glass_poll = g_timeout_add_seconds(1, features_glass_poll, page);
    for (unsigned index = 0; index < status.count; ++index) {
        BrookFeatureRow row = {0};
        result = page->call(BROOK_FEATURE_ROW, index, &row, sizeof(row));
        if (result || row.revision != status.revision) {
            gtk_label_set_text(GTK_LABEL(page->activity), "Feature list changed. Refresh to see the latest values.");
            gtk_widget_set_sensitive(page->rows, FALSE);
            return;
        }
        if (index == 0) {
            BrookFeatureName name = {{0}};
            g_strlcpy(name.name, row.name, sizeof(name.name));
            page->named = page->call(BROOK_FEATURE_LOOKUP, 0, &name, sizeof(name)) == (long)row.index;
        }
        if (row.flags & BROOK_FEATURE_SUPPORTED) feature_add_row(page, &row);
    }
    gtk_widget_set_sensitive(page->rows, !page->token && !page->reconciling);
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
    if (page->glass_poll) g_source_remove(page->glass_poll);
    if (page->highres_poll) g_source_remove(page->highres_poll);
    if (page->token) page->call(BROOK_FEATURE_CANCEL, page->token, NULL, 0);
    g_free(page);
}

static void features_highres_map(GtkWidget *widget, gpointer data)
{
    (void)widget;
    FeaturesPage *page = data;
    if (!page->highres_poll) page->highres_poll = g_timeout_add(250, features_highres_read, page);
}

static void features_highres_unmap(GtkWidget *widget, gpointer data)
{
    (void)widget;
    FeaturesPage *page = data;
    if (page->highres_poll) g_source_remove(page->highres_poll);
    page->highres_poll = 0;
}

static void features_page_destroyed(GtkWidget *widget, gpointer data)
{
    (void)widget;
    FeaturesPage *page = data;
    page->destroyed = TRUE;
    if (page->poll) g_source_remove(page->poll);
    if (page->glass_poll) g_source_remove(page->glass_poll);
    if (page->highres_poll) g_source_remove(page->highres_poll);
    page->poll = page->glass_poll = page->highres_poll = 0;
    if (page->token) page->call(BROOK_FEATURE_CANCEL, page->token, NULL, 0);
    page->token = 0;
}

static FeaturesPage *features_page_new(FeatureCall call, gboolean glass_trial)
{
    FeaturesPage *page = g_new0(FeaturesPage, 1);
    page->call = call;
    page->glass_trial = glass_trial;
    page->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data_full(G_OBJECT(page->page), "features-page", page, features_page_free);
    g_signal_connect(page->page, "destroy", G_CALLBACK(features_page_destroyed), page);
    g_signal_connect(page->page, "map", G_CALLBACK(features_highres_map), page);
    g_signal_connect(page->page, "unmap", G_CALLBACK(features_highres_unmap), page);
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
    page->glass_status = feature_label("", "muted");
    gtk_box_pack_start(GTK_BOX(body), page->glass_status, FALSE, FALSE, 0);
    gtk_widget_set_no_show_all(page->glass_status, TRUE);
    page->glass_reconcile = gtk_button_new_with_label("Check saved change");
    gtk_widget_set_no_show_all(page->glass_reconcile, TRUE);
    gtk_box_pack_start(GTK_BOX(body), page->glass_reconcile, FALSE, FALSE, 0);
    g_signal_connect(page->glass_reconcile, "clicked", G_CALLBACK(features_glass_check), page);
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
