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
};
static BrookFeatureEdit request;
static uint64_t revision = 1;
static unsigned phase = BROOK_FEATURE_KEPT;
static gboolean runtime_commit;
static long completion = -EINPROGRESS;
static unsigned cancellations;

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
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureEdit));
        request = *(BrookFeatureEdit *)data;
        if (request.revision != revision) return -ESTALE;
        completion = -EINPROGRESS;
        return 77;
    case BROOK_FEATURE_RESULT:
        g_assert_cmpuint(index, ==, 77);
        return completion;
    case BROOK_FEATURE_CANCEL:
        g_assert_cmpuint(index, ==, 77);
        ++cancellations;
        return 0;
    case BROOK_FEATURE_HISTORY: {
        g_assert_cmpuint(size, ==, sizeof(BrookFeatureHistory));
        BrookFeatureHistory *history = data;
        *history = (BrookFeatureHistory){.index = index == UINT64_MAX ? 4 : index, .count = 5,
            .text = "Gen 4 kept\nBy operator\nFrom off\nTo on"};
        return 0;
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

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    FeaturesPage *page = features_page_new(fixture);
    gtk_widget_show_all(page->page);
    GObject *owner = G_OBJECT(g_object_ref_sink(page->page));
    features_reload(page);
    g_assert_nonnull(find_text(page->page, "Live"));
    g_assert_nonnull(find_text(page->page, "Needs reboot"));
    g_assert_nonnull(find_text(page->page, "Restarts Fixture service"));
    g_assert_nonnull(find_text(page->page, "Unavailable"));
    g_assert_null(find_text(page->page, "not-for-this-machine"));
    g_assert_false(gtk_widget_is_sensitive(find_text(row_at(page, 4), "Apply")));
    g_assert_null(find_text(row_at(page, 1), "Custom override"));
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
    g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(page->status)), "Saved and applied live"));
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
    gtk_button_clicked(GTK_BUTTON(find_text(row_at(page, 0), "Apply")));
    g_assert_cmpuint(page->token, ==, 77);
    g_object_unref(owner);
    g_assert_cmpuint(cancellations, ==, 1);
    puts("Features page request, refusal, confirmed live, reboot and history fixture passed");
    return 0;
}
