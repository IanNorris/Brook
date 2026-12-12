#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "features-page.h"

static BrookFeatureRow rows[] = {
    {.index = 0, .kind = BROOK_FEATURE_SWITCH, .application = BROOK_FEATURE_LIVE,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE | BROOK_FEATURE_APPLIED | BROOK_FEATURE_IMAGE_DEFAULT,
     .name = "gpu-stats", .image_default = "off", .applied = "off"},
    {.index = 1, .kind = BROOK_FEATURE_CHOICE, .application = BROOK_FEATURE_REBOOT,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE | BROOK_FEATURE_REQUESTED | BROOK_FEATURE_IMAGE_DEFAULT,
     .name = "bar-mode", .choices = "pool|legacy", .registry_default = "legacy",
     .rtx_default = "pool", .image_default = "pool", .requested = "pool"},
    {.index = 2, .kind = BROOK_FEATURE_UNSIGNED, .application = BROOK_FEATURE_REBOOT,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE, .name = "limit-mib", .limit = 32},
    {.index = 3, .kind = BROOK_FEATURE_PROGRAMS, .application = BROOK_FEATURE_RESTART,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE, .name = "programs",
     .process = "Fixture service", .limit = 256},
    {.index = 4, .name = "not-for-this-machine"},
    {.index = 5, .kind = BROOK_FEATURE_SWITCH, .application = BROOK_FEATURE_UNAVAILABLE,
     .flags = BROOK_FEATURE_SUPPORTED, .name = "legacy-marker"},
    {.index = 6, .kind = BROOK_FEATURE_SWITCH, .application = BROOK_FEATURE_REBOOT,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE | BROOK_FEATURE_IMAGE_DEFAULT |
              BROOK_FEATURE_GLASS_KEEP_CAPABLE,
     .name = "nv-glass-blur", .image_default = "off"},
    {.index = 7, .kind = BROOK_FEATURE_SWITCH, .application = BROOK_FEATURE_REBOOT,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE, .name = BROOK_FEATURE_HIGHRES_NAME,
     .registry_default = "off"},
    {.index = 8, .kind = BROOK_FEATURE_CHOICE, .application = BROOK_FEATURE_REBOOT,
     .flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_EDITABLE | BROOK_FEATURE_IMAGE_DEFAULT,
     .name = "nv-dp-idle", .choices = "off|5|10|30", .registry_default = "off",
     .rtx_default = "off", .image_default = "off"},
};
static BrookFeatureEdit request;
static uint64_t revision = 1;
static unsigned phase = BROOK_FEATURE_KEPT;
static gboolean runtime_commit;
static long completion = -EINPROGRESS;
static unsigned cancellations;
static BrookGlassFeatureTransaction latest;
static uint64_t admitted, last_lookup, last_reconcile;
static long glass_completion, lookup_error, reconcile_result;
static gboolean old_kernel, wrong_lookup;
static unsigned requests, glass_requests, reconcile_requests;
static unsigned highres_requests;
static long highres_probe_error = -EINVAL;
static BrookFeatureHighresStatus highres_state = {
    .epoch = 5, .participants = 4, .periodic = 4, .can_enable = 1, .can_disable = 1
};
static BrookFeatureHighresRequest highres_request;
static uint64_t highres_admitted_epoch;
/* FALSE: an older kernel without name ops (-EINVAL). TRUE: names resolve. */
static gboolean named_kernel;
static unsigned named_requests;

static long fixture_lookup(const char *name)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(rows); ++i)
        if (!strcmp(rows[i].name, name)) return rows[i].index;
    return -ENOENT;
}

static long fixture(unsigned op, uint64_t index, void *data, size_t size)
{
    switch (op) {
    case BROOK_FEATURE_STATUS: {
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureStatus));
        BrookFeatureStatus *status = data;
        *status = (BrookFeatureStatus){.revision = revision, .count = G_N_ELEMENTS(rows),
            .proposal = revision, .phase = phase, .has_history = 1, .runtime_commit = runtime_commit};
        return 0;
    }
    case BROOK_FEATURE_ROW:
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureRow));
        g_assert_cmpuint(index, <, G_N_ELEMENTS(rows));
        rows[index].revision = revision;
        *(BrookFeatureRow *)data = rows[index];
        return 0;
    case BROOK_FEATURE_REQUEST:
    case BROOK_FEATURE_GLASS_KEEP_REQUEST:
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureEdit));
        request = *(BrookFeatureEdit *)data;
        if (request.revision != revision) return -ESTALE;
        if (op == BROOK_FEATURE_GLASS_KEEP_REQUEST) {
            ++glass_requests;
            glass_completion = -EINPROGRESS;
        } else {
            ++requests;
            completion = -EINPROGRESS;
        }
        return 77;
    case BROOK_FEATURE_RESULT:
        g_assert_cmpuint(index, ==, 77);
        return completion;
    case BROOK_FEATURE_GLASS_KEEP_RESULT:
        g_assert_cmpuint(index, ==, 77);
        g_assert_cmpuint(size, ==, sizeof(BrookGlassFeatureAdmission));
        if (!glass_completion) *(BrookGlassFeatureAdmission *)data = (BrookGlassFeatureAdmission){admitted};
        return glass_completion;
    case BROOK_FEATURE_GLASS_KEEP_LOOKUP:
        last_lookup = index;
        g_assert_cmpuint(size, ==, sizeof(BrookGlassFeatureTransaction));
        if (old_kernel) return -EINVAL;
        if (lookup_error) return lookup_error;
        if (index && index != latest.id && !wrong_lookup) return -ESTALE;
        *(BrookGlassFeatureTransaction *)data = latest;
        return 0;
    case BROOK_FEATURE_GLASS_KEEP_RECONCILE:
        g_assert_null(data);
        g_assert_cmpuint(size, ==, 0);
        last_reconcile = index;
        ++reconcile_requests;
        return reconcile_result;
    case BROOK_FEATURE_CANCEL:
        g_assert_true(index == 77 || index == 78);
        ++cancellations;
        return 0;
    case BROOK_FEATURE_HIGHRES_STATUS:
        g_assert_cmpuint(index, ==, 7);
        g_assert_cmpuint(size, ==, sizeof(highres_state));
        if (highres_probe_error) return highres_probe_error;
        *(BrookFeatureHighresStatus *)data = highres_state;
        return 0;
    case BROOK_FEATURE_HIGHRES_REQUEST:
        g_assert_cmpuint(index, ==, 0);
        g_assert_cmpuint(size, ==, sizeof(highres_request));
        highres_request = *(BrookFeatureHighresRequest *)data;
        if (highres_request.expected_epoch != highres_state.epoch) return -ESTALE;
        ++highres_requests;
        completion = -EINPROGRESS;
        return 78;
    case BROOK_FEATURE_HIGHRES_RESULT:
        g_assert_cmpuint(index, ==, 78);
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureHighresAdmission));
        if (completion) return completion;
        *(BrookFeatureHighresAdmission *)data = (BrookFeatureHighresAdmission){highres_admitted_epoch};
        return 0;
    case BROOK_FEATURE_HISTORY: {
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureHistory));
        BrookFeatureHistory *history = data;
        *history = (BrookFeatureHistory){.index = index == UINT64_MAX ? 4 : index, .count = 5,
            .text = "Gen 4 kept\nBy operator\nFrom off\nTo on"};
        return 0;
    }
    case BROOK_FEATURE_LOOKUP:
        g_assert_cmpuint(index, ==, 0);
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureName));
        if (!named_kernel) return -EINVAL;
        return fixture_lookup(((BrookFeatureName *)data)->name);
    case BROOK_FEATURE_REQUEST_NAMED: {
        g_assert_true(named_kernel);
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureNamedEdit));
        g_assert_cmpuint(index, <=, 1);
        const BrookFeatureNamedEdit *named = data;
        const long found = fixture_lookup(named->name);
        if (found < 0) return found;
        BrookFeatureEdit edit = {.revision = named->revision, .index = (uint32_t)found, .reset = named->reset};
        memcpy(edit.value, named->value, sizeof(edit.value));
        ++named_requests;
        return fixture(index ? BROOK_FEATURE_GLASS_KEEP_REQUEST : BROOK_FEATURE_REQUEST, 0, &edit, sizeof(edit));
    }
    default: g_assert_not_reached();
    }
}

static GtkWidget *find_text(GtkWidget *root, const char *text)
{
    if (GTK_IS_LABEL(root) && g_strcmp0(gtk_label_get_text(GTK_LABEL(root)), text) == 0) return root;
    if (GTK_IS_BUTTON(root) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(root)), text) == 0) return root;
    if (!GTK_IS_CONTAINER(root)) return NULL;
    GList *children = gtk_container_get_children(GTK_CONTAINER(root));
    GtkWidget *found = NULL;
    for (GList *item = children; item && !found; item = item->next)
        found = find_text(GTK_WIDGET(item->data), text);
    g_list_free(children);
    return found;
}

static GtkWidget *row_at(FeaturesPage *page, unsigned index)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(page->rows));
    GtkWidget *row = g_list_nth_data(children, index);
    g_list_free(children);
    g_assert_nonnull(row);
    return row;
}

static void finish(FeaturesPage *page, long result)
{
    completion = result;
    g_assert_true(g_source_remove(page->poll));
    g_assert_false(features_poll(page));
}

static void complete_glass(FeaturesPage *page, long result)
{
    glass_completion = result;
    g_assert_true(g_source_remove(page->poll));
    g_assert_false(features_poll(page));
}

static void panel_contains(FeaturesPage *page, const char *text)
{
    g_assert_true(gtk_widget_get_visible(page->glass_status));
    g_assert_nonnull(strstr(gtk_label_get_text(GTK_LABEL(page->glass_status)), text));
}

static void wait_for_check(FeaturesPage *page)
{
    const gint64 deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND * 2;
    while (page->reconciling && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(NULL, FALSE);
        if (page->reconciling) g_usleep(1000);
    }
    g_assert_false(page->reconciling);
}

static void test_glass(void)
{
    old_kernel = TRUE;
    FeaturesPage *page = features_page_new(fixture, TRUE);
    GObject *owner = G_OBJECT(g_object_ref_sink(page->page));
    gtk_widget_show_all(page->page);
    features_reload(page);
    g_assert_null(find_text(page->page, "Apply live (trial)"));
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 5), "Apply")));
    g_assert_cmpuint(request.index, ==, 6);
    g_assert_cmpuint(glass_requests, ==, 0);
    finish(page, 0);

    old_kernel = FALSE;
    features_reload(page);
    const unsigned generic_count = requests;
    gtk_button_clicked(GTK_BUTTON(find_text(page->page, "Apply live (trial)")));
    g_assert_cmpuint(glass_requests, ==, 1);
    g_assert_cmpuint(request.index, ==, 6);
    g_assert_true(features_poll(page));
    g_assert_cmpuint(page->glass_id, ==, 0);
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));
    gtk_button_clicked(GTK_BUTTON(find_text(page->page, "Apply live (trial)")));
    g_assert_cmpuint(glass_requests, ==, 1);

    latest = (BrookGlassFeatureTransaction){.id = 40, .receipt = {.phase = BROOK_GLASS_KEEP_PENDING}};
    features_reload(page); // A remote request cannot stand in for local approval.
    g_assert_cmpuint(page->glass_id, ==, 0);
    complete_glass(page, -ECANCELED);
    g_assert_cmpuint(page->glass_id, ==, 0);
    g_assert_nonnull(find_text(page->page, "The feature change was cancelled."));
    g_assert_cmpuint(requests, ==, generic_count);

    gtk_button_clicked(GTK_BUTTON(find_text(page->page, "Apply live (trial)")));
    complete_glass(page, -EPERM);
    g_assert_cmpuint(page->glass_id, ==, 0);
    g_assert_nonnull(find_text(page->page, "Permission denied for this feature change."));

    gtk_button_clicked(GTK_BUTTON(find_text(page->page, "Apply live (trial)")));
    admitted = 41;
    latest = (BrookGlassFeatureTransaction){.id = admitted,
        .receipt = {.index = 6, .phase = BROOK_GLASS_KEEP_PENDING, .enabled = 1}};
    complete_glass(page, 0);
    g_assert_cmpuint(last_lookup, ==, 41);
    panel_contains(page, "Admitted. Waiting for the renderer and storage.");
    g_assert_null(find_text(page->page, "Change saved."));
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));

    latest.receipt.phase = BROOK_GLASS_KEEP_KEPT;
    latest.receipt.applied_known = 1;
    features_glass_read(page);
    panel_contains(page, "Kept for next boot. Current renderer state is on.");
    latest.receipt.applied_known = 0;
    features_glass_read(page);
    panel_contains(page, "Kept for next boot. Current renderer state is unverified.");
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));

    latest.receipt.phase = BROOK_GLASS_KEEP_UNKNOWN;
    features_glass_read(page);
    panel_contains(page, "Storage outcome unknown.");
    g_assert_true(gtk_widget_get_visible(page->glass_reconcile));
    reconcile_result = -EPERM;
    gtk_button_clicked(GTK_BUTTON(page->glass_reconcile));
    wait_for_check(page);
    g_assert_cmpuint(last_reconcile, ==, 41);
    panel_contains(page, "Permission denied for checking storage.");
    reconcile_result = -EINPROGRESS;
    gtk_button_clicked(GTK_BUTTON(page->glass_reconcile));
    wait_for_check(page);
    panel_contains(page, "Storage still needs checking.");
    reconcile_result = 0;
    gtk_button_clicked(GTK_BUTTON(page->glass_reconcile));
    latest.receipt.phase = BROOK_GLASS_KEEP_KEPT;
    wait_for_check(page);
    panel_contains(page, "Kept for next boot. Current renderer state is unverified.");
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));

    latest.receipt.phase = BROOK_GLASS_KEEP_CONFLICT;
    features_glass_read(page);
    panel_contains(page, "Saved settings changed during this request.");
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));

    latest.receipt.phase = BROOK_GLASS_KEEP_UNKNOWN;
    features_glass_read(page);
    gtk_button_clicked(GTK_BUTTON(page->glass_reconcile));
    // Before the async result is observed, a different publisher is current.
    latest.id = 42;
    wait_for_check(page);
    g_assert_cmpuint(last_reconcile, ==, 41);
    g_assert_cmpuint(last_lookup, ==, 41);
    panel_contains(page, "This Glass request was superseded.");
    g_assert_false(gtk_widget_get_visible(page->glass_reconcile));
    gtk_button_clicked(GTK_BUTTON(page->glass_reconcile));
    g_assert_cmpuint(reconcile_requests, ==, 4);

    wrong_lookup = TRUE;
    features_glass_read(page);
    panel_contains(page, "This Glass request was superseded.");
    wrong_lookup = FALSE;
    lookup_error = -EPERM;
    features_glass_read(page);
    panel_contains(page, "Permission denied for Glass status.");
    lookup_error = 0;

    gtk_button_clicked(GTK_BUTTON(find_text(page->page, "Apply after reboot")));
    g_assert_cmpuint(requests, ==, generic_count + 1);
    finish(page, 0);
    g_object_unref(owner);

    // A new Settings window can recover a known Unknown without treating
    // it as its own confirmed change. Discovery is followed by keyed lookup.
    page = features_page_new(fixture, TRUE);
    owner = G_OBJECT(g_object_ref_sink(page->page));
    features_reload(page);
    g_assert_cmpuint(page->glass_id, ==, 42);
    g_assert_cmpuint(last_lookup, ==, 42);
    g_assert_true(gtk_widget_get_visible(page->glass_reconcile));
    g_object_unref(owner);
}

static void test_highres(FeaturesPage *page)
{
    GtkWidget *row = row_at(page, 6);
    g_assert_nonnull(find_text(row, "Apply"));
    g_assert_null(page->highres_button);
    highres_probe_error = 0;
    features_reload(page);
    row = row_at(page, 6);
    g_assert_nonnull(find_text(row, "Apply after reboot"));
    g_assert_nonnull(find_text(row, "Live request: Off · Effective: Off"));

    const unsigned boot_requests = requests;
    gtk_button_clicked(GTK_BUTTON(page->highres_button));
    g_assert_cmpuint(page->token, ==, 78);
    g_assert_cmpuint(highres_request.expected_epoch, ==, 5);
    g_assert_cmpuint(highres_request.edit.revision, ==, revision);
    g_assert_cmpstr(highres_request.edit.value, ==, "on");
    g_assert_true(features_poll(page));
    finish(page, -ECANCELED);
    g_assert_null(find_text(page->page, "Change saved."));
    g_assert_nonnull(find_text(page->page, "The feature change was cancelled."));

    gtk_button_clicked(GTK_BUTTON(page->highres_button));
    highres_state.epoch = highres_admitted_epoch = 6;
    highres_state.requested = 1;
    highres_state.periodic = 0;
    highres_state.pending = 4;
    finish(page, 0);
    row = row_at(page, 6);
    g_assert_nonnull(find_text(row, "Live request: On · Effective: Unverified · Pending CPU acknowledgement"));
    g_assert_null(find_text(page->page, "Change saved."));
    g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(page->highres_button)), ==,
                    "Turn off for this boot");
    highres_state.pending = 0;
    highres_state.one_shot = 4;
    features_highres_read(page);
    g_assert_nonnull(find_text(row, "Live request: On · Effective: On"));

    highres_state.can_enable = 0;
    highres_state.pending = highres_state.periodic = highres_state.clock_fallback = 4;
    highres_state.one_shot = 0;
    features_highres_read(page);
    g_assert_nonnull(find_text(row, "Live request: On · Effective: Off\nHigh-resolution timer unavailable. Clock admission was lost."));
    g_assert_true(gtk_widget_is_sensitive(page->highres_button));

    ++highres_state.epoch;
    highres_state.requested = highres_state.pending = highres_state.clock_fallback = 0;
    gtk_button_clicked(GTK_BUTTON(page->highres_button));
    g_assert_cmpuint(page->token, ==, 0); /* remote epoch beat local click */
    row = row_at(page, 6);
    g_assert_nonnull(find_text(row, "Live request: Off · Effective: Off\nYour live timer change was superseded."));
    g_assert_false(gtk_widget_is_sensitive(page->highres_button));
    g_assert_cmpuint(highres_requests, ==, 2);
    g_assert_cmpuint(requests, ==, boot_requests);
    gtk_button_clicked(GTK_BUTTON(find_text(row, "Apply after reboot")));
    g_assert_cmpuint(requests, ==, boot_requests + 1);
    g_assert_cmpuint(request.index, ==, 7);
    finish(page, -ECANCELED);

    /* A later successful request can turn a remotely enabled timer off. */
    ++highres_state.epoch;
    highres_state.can_enable = 1;
    highres_state.requested = 1;
    highres_state.periodic = 0;
    highres_state.one_shot = 4;
    features_highres_read(page);
    gtk_button_clicked(GTK_BUTTON(page->highres_button));
    g_assert_cmpstr(highres_request.edit.value, ==, "off");
    g_assert_cmpuint(highres_request.expected_epoch, ==, highres_state.epoch);
    highres_admitted_epoch = ++highres_state.epoch;
    highres_state.requested = highres_state.one_shot = 0;
    highres_state.pending = 4;
    finish(page, 0);
    g_assert_nonnull(find_text(row_at(page, 6),
        "Live request: Off · Effective: Unverified · Pending CPU acknowledgement"));
    highres_state.pending = 0;
    highres_state.periodic = 4;
    features_highres_read(page);
    g_assert_nonnull(find_text(row_at(page, 6), "Live request: Off · Effective: Off"));

    highres_probe_error = -ENOTSUP;
    features_highres_read(page);
    g_assert_nonnull(find_text(row_at(page, 6), "Live timer status unavailable."));
    g_assert_false(gtk_widget_is_sensitive(page->highres_button));
    /* Old kernels keep the ordinary reboot control. */
    highres_probe_error = -ENOSYS;
    features_reload(page);
    g_assert_null(page->highres_button);
    g_assert_nonnull(find_text(row_at(page, 6), "Apply"));
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    FeaturesPage *page = features_page_new(fixture, FALSE);
    gtk_widget_show_all(page->page);
    GObject *owner = G_OBJECT(g_object_ref_sink(page->page));
    features_reload(page);
    g_assert_nonnull(find_text(page->page, "Live"));
    g_assert_nonnull(find_text(page->page, "Needs reboot"));
    g_assert_null(find_text(page->page, "Apply live (trial)"));
    g_assert_nonnull(find_text(page->page, "Restarts Fixture service"));
    g_assert_nonnull(find_text(page->page, "Unavailable"));
    g_assert_null(find_text(page->page, "not-for-this-machine"));
    g_assert_false(gtk_widget_is_sensitive(find_text(row_at(page, 4), "Apply")));
    g_assert_null(find_text(row_at(page, 1), "Custom override"));
    GtkWidget *idle = row_at(page, 7);
    FeatureEditor *idle_editor = g_object_get_data(G_OBJECT(idle), "feature-editor");
    GtkComboBox *idle_choice = GTK_COMBO_BOX(idle_editor->editor);
    g_assert_nonnull(find_text(idle, "Needs reboot"));
    g_assert_cmpstr(gtk_combo_box_get_active_id(idle_choice), ==, "off");
    g_assert_true(gtk_combo_box_set_active_id(idle_choice, "5"));
    g_assert_true(gtk_combo_box_set_active_id(idle_choice, "10"));
    g_assert_true(gtk_combo_box_set_active_id(idle_choice, "30"));
    g_assert_false(gtk_combo_box_set_active_id(idle_choice, "60"));
    gtk_button_clicked(GTK_BUTTON(find_text(idle, "Apply")));
    g_assert_cmpuint(request.index, ==, 8);
    g_assert_cmpstr(request.value, ==, "30");
    finish(page, -ECANCELED);
    ++revision;
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    g_assert_cmpuint(page->token, ==, 0);
    g_assert_nonnull(find_text(page->page, "The feature list changed. Review the current value and try again."));
    FeatureEditor *editor = g_object_get_data(G_OBJECT(row_at(page, 0)), "feature-editor");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(editor->editor), TRUE);
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    g_assert_cmpstr(request.value, ==, "on");
    g_assert_true(features_poll(page));
    g_assert_false(gtk_widget_is_sensitive(page->rows));
    finish(page, -EIO);
    g_assert_nonnull(find_text(page->page, "Brook could not apply the feature change."));
    editor = g_object_get_data(G_OBJECT(row_at(page, 0)), "feature-editor");
    g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(editor->editor)));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(editor->editor), TRUE);
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    rows[0].flags |= BROOK_FEATURE_REQUESTED | BROOK_FEATURE_CHANGED;
    strcpy(rows[0].requested, "on");
    strcpy(rows[0].applied, "on");
    ++revision;
    runtime_commit = TRUE;
    finish(page, 0);
    g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(page->status)), "Settings saved"));
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Reset")));
    g_assert_cmpuint(request.reset, ==, 1);
    g_assert_cmpstr(request.value, ==, "");
    finish(page, -ECANCELED);
    editor = g_object_get_data(G_OBJECT(row_at(page, 1)), "feature-editor");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(editor->editor), "legacy");
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 1), "Apply")));
    g_assert_cmpstr(request.value, ==, "legacy");
    strcpy(rows[1].requested, "legacy");
    rows[1].flags = BROOK_FEATURE_SUPPORTED | BROOK_FEATURE_REQUESTED |
        BROOK_FEATURE_APPLIED | BROOK_FEATURE_IMAGE_DEFAULT | BROOK_FEATURE_CHANGED;
    strcpy(rows[1].applied, "pool");
    ++revision;
    phase = BROOK_FEATURE_PENDING;
    runtime_commit = FALSE;
    finish(page, 0);
    g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(page->status)), "Pending reboot"));
    g_assert_nonnull(find_text(row_at(page, 1), "Default pool\nRequested legacy · Applied pool"));
    gtk_button_clicked(GTK_BUTTON(page->history));
    g_assert_nonnull(find_text(page->page, "Gen 4 kept\nBy operator\nFrom off\nTo on"));
    gtk_button_clicked(GTK_BUTTON(page->older));
    g_assert_cmpuint(page->history_index, ==, 3);
    phase = BROOK_FEATURE_KEPT;
    ++revision;
    features_reload(page);

    /* The package also compiles the actual stack entry points used on Brook. */
    (void)feature_syscall;
    (void)features_selected;
    test_highres(page);
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    g_assert_cmpuint(page->token, ==, 77);
    g_object_unref(owner);
    g_assert_cmpuint(cancellations, ==, 1);
    test_glass();

    /* A kernel that resolves names: edits go by name, and the index the
     * kernel uses comes from the name, not from this build's row order. */
    named_kernel = TRUE;
    page = features_page_new(fixture, FALSE);
    owner = G_OBJECT(g_object_ref_sink(page->page));
    features_reload(page);
    g_assert_true(page->named);
    const unsigned before = requests;
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    g_assert_cmpuint(named_requests, ==, 1);
    g_assert_cmpuint(requests, ==, before + 1);
    g_assert_cmpuint(request.index, ==, 0);
    finish(page, 0);
    g_object_unref(owner);
    puts("FEATURES_PAGE_NAMED_PASS edits by flag name");
    puts("FEATURES_PAGE_PASS reboot and runtime edits, guarded Glass identity, supersession and reconciliation");
    return 0;
}
