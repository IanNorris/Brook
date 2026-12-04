#define _DEFAULT_SOURCE
#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include "brook_gtk_scroll.h"
#include <json-glib/json-glib.h>
#include <wayland-client.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "brook-glass-material-v1.h"
#include "brook_theme.h"

enum { CPU, THREADS, PROCESSES, WAKES, MIX, MEMORY, CONTROL_COUNT };
enum { TOTAL, WAKE_MEDIAN, WAKE_TAIL, SWITCHES, RUNNABLE, IO_BLOCKED, DEPTH, RAIN, FAIRNESS, METRIC_COUNT };
enum { CPU_CHART, MEDIAN_CHART, TAIL_CHART, RAIN_CHART, FAIRNESS_CHART, CHART_COUNT, CORE_BARS = CHART_COUNT };
enum { HISTORY = 60, MAX_CORES = 1024, MAX_WORKERS = 64 * MAX_CORES, MAX_PROCESSES = 256 };
enum { PRESET_COUNT = 4 };
enum { SHARE, P50, P99, WAKE_MAX, GAP_MAX, RUN_RATE, BAND_COLUMNS };
enum { NICE_BANDS = 5, IDLE_BAND = NICE_BANDS, BAND_COUNT, SPAWN_ERROR_COUNT = 24 };
static const unsigned chart_metric[CHART_COUNT] = {TOTAL, WAKE_MEDIAN, WAKE_TAIL, RAIN, FAIRNESS};

static const char *controls[][5] = {
    {"CPU load", "Target across all cores", "%", "--cpu", "cpu_percent"},
    {"Total threads", "Log scale", "", "--threads", "threads"},
    {"Processes", "Distribute threads across subprocesses", "", "--processes", "processes"},
    {"Wakeups", "Per worker, per second", "/s", "--wakeups", "wakes_per_thread_s"},
    {"Mix", "Interactive workers vs batch", "% interactive", "--mix", "interactive_percent"},
    {"Memory", "Fixed per run; ≤ half of available RAM", " MiB", "--memory-mib", "memory_mib"},
};
static const char *metrics[] = {
    "Total CPU", "Wake p50", "Wake p99", "Switches", "Runnable", "I/O blocked",
    "Run queue depth", "Rain intensity", "Fairness",
};
static const char fairness_tooltip[] = "Jain's index of CPU share ÷ expected weight. 1.0 = perfectly fair.";
static const char *units[] = {"%", " µs", " µs", "/s", "", "", "", "%", ""};
static const char *presets[PRESET_COUNT] = {"calm", "busy", "storm", "beyond-limits"};
static const char *preset_labels[PRESET_COUNT] = {"Calm", "Busy desktop", "Storm", "Beyond limits"};

static const char *priority_ids[] = {"equal", "mostly-normal", "wide-spread"};
static const char *priority_labels[] = {"Equal", "Mostly normal", "Wide spread"};
static const int priority_band[NICE_BANDS] = {-10, -5, 0, 10, 19};

struct Band {
    gboolean present;
    unsigned workers, denied;
    double cell[BAND_COLUMNS], expected, probe_gap, service_rate;
};

struct SpawnError {
    gboolean process;
    unsigned error, count;
};

struct Sample {
    double metric[METRIC_COUNT], seconds, wake_max, stop_ms;
    double core[MAX_CORES];
    unsigned core_id[MAX_CORES];
    unsigned core_count, started, reaped, worker_errors, worker_pid, exit_status, worker_signal;
    char reason[40];
    struct Band bands[BAND_COUNT];
    struct SpawnError failures[SPAWN_ERROR_COUNT];
    unsigned process_started, process_reaped, failure_used, idle_denied;
    gboolean caps_reported, cap_reached;
};

struct App {
    GtkWidget *window, *canvas, *frame, *scroller, *content, *metric_grid, *editor, *state, *toggle;
    GtkWidget *scales[CONTROL_COUNT], *priority, *process_hint, *thread_hint, *pool_summary, *pool_errors;
    GtkWidget *band_names[BAND_COUNT], *band_values[BAND_COUNT][BAND_COLUMNS];
    GtkWidget *gap_title, *rate_title, *fallback_note;
    GtkWidget *note, *copy, *chips[PRESET_COUNT], *values[METRIC_COUNT], *chart[CHART_COUNT], *cores;
    GtkStyleContext *ink;
    GtkCssProvider *style;
    BrookThemePalette palette;
    uint64_t selection;
    uint32_t styled_material;
    struct brook_glass_material_v1 *manager;
    struct brook_glass_surface_v1 *body;
    uint32_t material;
    GSubprocess *runner;
    GDataInputStream *input, *errors;
    char error_summary[256];
    struct Sample sample;
    unsigned setup[PRESET_COUNT][CONTROL_COUNT], active[CONTROL_COUNT], cpus, seconds;
    unsigned max_threads, max_processes, active_priority, initial_priority;
    double available_tasks, system_task_cap;
    char task_cap_source[72];
    double series[CHART_COUNT][HISTORY];
    unsigned samples;
    gboolean described, sampled, waited, eof, errors_eof, stopped, closing, success;
    gboolean space_down, replacing, compact;
    gint64 start_us, request_us, revision_us, topology_ready_us;
    double run_seconds;
    guint clock, debounce, key_release;
    unsigned revision, pending;
};

static JsonObject *as_object(JsonNode *node)
{
    return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonNode *member(JsonObject *object, const char *name)
{
    return object ? json_object_get_member(object, name) : NULL;
}

static double signed_number(JsonObject *object, const char *name)
{
    JsonNode *node = member(object, name);
    if (!node || !JSON_NODE_HOLDS_VALUE(node)) return NAN;
    GType type = json_node_get_value_type(node);
    if (type != G_TYPE_DOUBLE && type != G_TYPE_INT64) return NAN;
    double result = json_node_get_double(node);
    return isfinite(result) ? result : NAN;
}

static double number(JsonObject *object, const char *name)
{
    double value = signed_number(object, name);
    return value >= 0. ? value : NAN;
}

static unsigned count(JsonObject *object, const char *name, unsigned limit)
{
    double n = number(object, name);
    return isfinite(n) && n <= limit && floor(n) == n ? (unsigned)n : 0;
}

static const char *string_member(JsonObject *object, const char *name)
{
    JsonNode *node = member(object, name);
    if (node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
        return json_node_get_string(node);
    return NULL;
}

static JsonArray *array_member(JsonObject *object, const char *name)
{
    JsonNode *node = member(object, name);
    return node && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static gboolean truth(JsonObject *object, const char *name)
{
    JsonNode *node = member(object, name);
    return node && JSON_NODE_HOLDS_VALUE(node) &&
           json_node_get_value_type(node) == G_TYPE_BOOLEAN && json_node_get_boolean(node);
}

static int find_priority(const char *name)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(priority_ids); ++i) {
        if (!g_strcmp0(name, priority_ids[i])) return i;
    }
    return -1;
}

static void parse_bands(JsonObject *object, struct Sample *sample)
{
    JsonArray *array = array_member(object, "priority_bands");
    if (!array) return;
    for (unsigned i = 0; i < MIN(json_array_get_length(array), BAND_COUNT); ++i) {
        JsonObject *row = as_object(json_array_get_element(array, i));
        double nice = signed_number(row, "nice");
        gboolean idle = !g_strcmp0(string_member(row, "policy"), "idle");
        unsigned band = 0;
        if (idle) {
            band = IDLE_BAND;
        } else {
            while (band < NICE_BANDS && nice != priority_band[band]) ++band;
            if (band == NICE_BANDS) continue;
        }
        sample->bands[band] = (struct Band){
            .present = TRUE,
            .workers = count(row, "workers_started", MAX_WORKERS),
            .denied = count(row, "priority_fallbacks", MAX_WORKERS),
            .cell = {number(row, "cpu_share_percent"), number(row, "wake_p50_us"),
                     number(row, "wake_p99_us"), number(row, "wake_max_us"),
                     number(row, "max_runnable_gap_us"), number(row, "runs_per_second")},
            .expected = idle ? NAN : number(row, "expected_share_percent"),
            .probe_gap = number(row, "max_runnable_checkpoint_delay_us"),
            .service_rate = number(row, "service_events_per_second"),
        };
    }
}

static void parse_spawn_caps(JsonObject *object, struct Sample *sample)
{
    JsonArray *failures = array_member(object, "spawn_failures");
    sample->caps_reported = failures != NULL;
    sample->cap_reached = truth(object, "spawn_cap_reached");
    sample->process_started = count(object, "processes_started", MAX_PROCESSES);
    sample->process_reaped = count(object, "processes_reaped", MAX_PROCESSES);
    sample->idle_denied = count(object, "idle_admission_failures", MAX_WORKERS);
    if (!failures) return;
    for (unsigned i = 0; i < MIN(json_array_get_length(failures), SPAWN_ERROR_COUNT); ++i) {
        JsonObject *row = as_object(json_array_get_element(failures, i));
        const char *kind = string_member(row, "kind");
        gboolean process = !g_strcmp0(kind, "process");
        unsigned amount = count(row, "count", G_MAXUINT);
        unsigned error = count(row, "errno", G_MAXINT);
        if ((!process && g_strcmp0(kind, "thread")) || !amount || !error) continue;
        sample->failures[sample->failure_used++] = (struct SpawnError){process, error, amount};
    }
}

static gboolean parse_sample(const char *line, struct Sample *sample)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, line, -1, NULL)) return FALSE;
    JsonObject *object = as_object(json_parser_get_root(parser));
    const char *reason = string_member(object, "reason");
    double seconds = number(object, "elapsed_sec");
    if (!reason || !isfinite(seconds)) return FALSE;

    JsonObject *wake = as_object(member(object, "wake_latency_us"));
    JsonObject *error = as_object(member(object, "first_worker_error"));
    double fairness = number(object, "fairness_index");
    *sample = (struct Sample){
        .metric = {
            number(object, "cpu_percent"), number(wake, "p50"), number(wake, "p99"),
            number(object, "context_switches_per_second"), number(object, "runnable"),
            number(object, "tagged_io_blocked"), number(object, "run_queue_depth"),
            100 * number(object, "rain_intensity"), fairness <= 1. ? fairness : NAN,
        },
        .seconds = seconds, .wake_max = number(wake, "max"),
        .stop_ms = number(object, "stop_ms"),
        .started = count(object, "workers_started", MAX_WORKERS),
        .reaped = count(object, "workers_reaped", MAX_WORKERS),
        .worker_errors = count(object, "worker_errors", MAX_WORKERS),
        .worker_pid = count(error, "pid", G_MAXINT),
        .exit_status = count(error, "exit_status", 255),
        .worker_signal = count(error, "signal", 255),
    };
    g_strlcpy(sample->reason, reason, sizeof(sample->reason));
    parse_bands(object, sample);
    parse_spawn_caps(object, sample);
    JsonNode *per_core = member(object, "per_core_cpu_percent");
    if (per_core && JSON_NODE_HOLDS_ARRAY(per_core)) {
        JsonArray *array = json_node_get_array(per_core);
        sample->core_count = MIN(json_array_get_length(array), MAX_CORES);
        for (unsigned i = 0; i < sample->core_count; ++i) {
            JsonObject *core = as_object(json_array_get_element(array, i));
            sample->core_id[i] = count(core, "cpu", G_MAXUINT);
            sample->core[i] = number(core, "percent");
        }
    }
    return TRUE;
}

static gboolean describe(struct App *app)
{
    g_autoptr(GSubprocess) proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL,
                                                 STRESS_RUNNER, "--describe", NULL);
    g_autofree gchar *out = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!proc || !g_subprocess_communicate_utf8(proc, NULL, NULL, &out, NULL, NULL) ||
        !g_subprocess_get_successful(proc) || !json_parser_load_from_data(parser, out, -1, NULL))
        return FALSE;
    JsonObject *object = as_object(json_parser_get_root(parser));
    JsonObject *configured = as_object(member(object, "presets"));
    app->cpus = count(object, "cpus", MAX_CORES);
    app->seconds = count(object, "max_duration_sec", 1800);
    app->max_threads = count(object, "max_threads", MAX_WORKERS);
    app->max_processes = count(object, "max_processes", MAX_PROCESSES);
    app->available_tasks = number(object, "available_task_slots");
    app->system_task_cap = number(object, "system_thread_cap");
    const char *source = string_member(object, "system_thread_cap_source");
    if (source) g_strlcpy(app->task_cap_source, source, sizeof(app->task_cap_source));
    if (!app->cpus || !app->seconds || app->max_threads < 2 || app->max_processes < 2)
        return FALSE;
    JsonArray *priorities = array_member(object, "priorities");
    unsigned understood = 0;
    if (!priorities) return FALSE;
    for (unsigned i = 0; i < json_array_get_length(priorities); ++i) {
        JsonNode *node = json_array_get_element(priorities, i);
        if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
            continue;
        int index = find_priority(json_node_get_string(node));
        if (index >= 0) understood |= 1u << index;
    }
    if (understood != (1u << G_N_ELEMENTS(priority_ids)) - 1) return FALSE;
    const unsigned limits[] = {100, app->max_threads, app->max_processes, 10000, 100, 1024};
    for (unsigned i = 0; i < G_N_ELEMENTS(presets); ++i) {
        JsonObject *preset = as_object(member(configured, presets[i]));
        for (unsigned j = 0; j < CONTROL_COUNT; ++j) {
            double value = number(preset, controls[j][4]);
            if (!isfinite(value) || value > limits[j] || floor(value) != value)
                return FALSE;
            app->setup[i][j] = (unsigned)value;
        }
        if (!app->setup[i][THREADS] || !app->setup[i][PROCESSES]) return FALSE;
        int priority = find_priority(string_member(preset, "priority"));
        if (priority < 0) return FALSE;
        if (i == 0) app->initial_priority = (unsigned)priority;
    }
    return TRUE;
}

static gboolean update_theme(gpointer opaque);

static void material_changed(void *opaque, struct brook_glass_surface_v1 *body, uint32_t state)
{
    (void)body;
    struct App *app = opaque;
    app->material = state;
    g_debug("Stress material state %u", state);
    update_theme(app);
    gtk_widget_queue_draw(app->canvas);
}

static const struct brook_glass_surface_v1_listener body_listener = { .state = material_changed };

static void registry_global(void *opaque, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
    (void)version;
    struct App *app = opaque;
    if (!strcmp(interface, brook_glass_material_v1_interface.name))
        app->manager = wl_registry_bind(registry, name, &brook_glass_material_v1_interface, 1);
}

static void registry_remove(void *opaque, struct wl_registry *registry, uint32_t name)
{
    (void)opaque;
    (void)registry;
    (void)name;
}

static void connect_material(struct App *app)
{
    GdkDisplay *display = gtk_widget_get_display(app->window);
    if (!GDK_IS_WAYLAND_DISPLAY(display)) return;
    static const struct wl_registry_listener listener = {
        .global = registry_global, .global_remove = registry_remove,
    };
    struct wl_display *wayland = gdk_wayland_display_get_wl_display(display);
    struct wl_registry *registry = wl_display_get_registry(wayland);
    wl_registry_add_listener(registry, &listener, app);
    wl_display_roundtrip(wayland);
    wl_registry_destroy(registry);
}

static void map_body(GtkWidget *widget, gpointer opaque)
{
    struct App *app = opaque;
    if (!app->manager) return;
    struct wl_surface *surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(widget));
    if (!surface) return;
    if (!app->body) {
        app->body = brook_glass_material_v1_get_surface(app->manager, surface);
        brook_glass_surface_v1_add_listener(app->body, &body_listener, app);
    }
    brook_glass_surface_v1_set_material(app->body, BROOK_GLASS_SURFACE_V1_MATERIAL_GLASS, 1);
    g_debug("Stress requests Glass with rain");
    gtk_widget_queue_draw(app->canvas);
}

static void unmap_body(GtkWidget *widget, gpointer opaque)
{
    (void)widget;
    struct App *app = opaque;
    app->material = BROOK_GLASS_SURFACE_V1_STATE_NONE;
}

static void unrealize_body(GtkWidget *widget, gpointer opaque)
{
    unmap_body(widget, opaque);
    struct App *app = opaque;
    if (app->body) brook_glass_surface_v1_destroy(app->body);
    app->body = NULL;
}

static gboolean dark(struct App *app)
{
    GtkSettings *settings = gtk_widget_get_settings(app->window);
    gboolean prefer_dark = FALSE;
    g_autofree char *theme = NULL;
    g_object_get(settings, "gtk-application-prefer-dark-theme", &prefer_dark,
                 "gtk-theme-name", &theme, NULL);
    const char *override = g_getenv("GTK_THEME");
    if (override && *override) {
        g_autofree char *variant = g_ascii_strdown(override, -1);
        return g_str_has_suffix(variant, ":dark") || g_str_has_suffix(variant, "-dark");
    }
    return prefer_dark || (theme && (g_str_has_suffix(theme, "-dark") || g_str_has_suffix(theme, "-Dark")));
}

static gboolean paint_canvas(GtkWidget *widget, cairo_t *cr, gpointer opaque)
{
    (void)widget;
    struct App *app = opaque;
    gboolean glass = app->material == BROOK_GLASS_SURFACE_V1_STATE_GLASS;
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (glass) {
        /* Glass supplies its own tint. Preserve ink from the foreground widgets. */
        cairo_set_source_rgba(cr, 0, 0, 0, 0);
    } else {
        uint32_t rgb = app->palette.launcher;
        cairo_set_source_rgb(cr, ((rgb >> 16) & 255) / 255.,
                             ((rgb >> 8) & 255) / 255., (rgb & 255) / 255.);
    }
    cairo_paint(cr);
    cairo_restore(cr);
    return FALSE;
}

static void set_text(GtkWidget *widget, const char *text)
{
    gtk_label_set_text(GTK_LABEL(widget), text);
}

static gchar *format_value(double value, const char *unit)
{
    return isfinite(value) ? g_strdup_printf("%.0f%s", value, unit) : g_strdup("—");
}

static gboolean draw_chart(GtkWidget *widget, cairo_t *cr, gpointer opaque)
{
    struct App *app = opaque;
    unsigned index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(widget), "series"));
    GtkAllocation box;
    gtk_widget_get_allocation(widget, &box);
    GdkRGBA accent;
    if (!gtk_style_context_lookup_color(app->ink, "stress_accent", &accent))
        gdk_rgba_parse(&accent, "#336dcc");
    gdk_cairo_set_source_rgba(cr, &accent);

    if (index == CORE_BARS) {
        double width = (double)box.width / MAX(1u, app->sample.core_count);
        for (unsigned i = 0; i < app->sample.core_count; ++i) {
            double v = app->sample.core[i];
            if (!isfinite(v)) continue;
            double height = MAX(1., CLAMP(v, 0., 100.) * (box.height - 2) / 100.);
            cairo_rectangle(cr, i * width, box.height - height, MAX(.5, width - 2.), height);
        }
        cairo_fill(cr);
        return FALSE;
    }

    double max = index == CPU_CHART || index == RAIN_CHART ? 100 : 1;
    unsigned shown = MIN(app->samples, HISTORY);
    if (index == MEDIAN_CHART || index == TAIL_CHART) {
        for (unsigned i = 0; i < shown; ++i) {
            double v = app->series[index][(app->samples - shown + i) % HISTORY];
            if (isfinite(v)) max = MAX(max, v);
        }
    }
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    gboolean in_line = FALSE;
    for (unsigned i = 0; i < shown; ++i) {
        double v = app->series[index][(app->samples - shown + i) % HISTORY];
        if (!isfinite(v)) {
            in_line = FALSE;
            continue;
        }
        double x = shown > 1 ? 1 + i * (box.width - 2.) / (shown - 1) : box.width - 2.;
        double y = 1 + (1 - CLAMP(v / max, 0., 1.)) * (box.height - 2.);
        if (in_line) cairo_line_to(cr, x, y);
        else {
            cairo_move_to(cr, x, y);
            cairo_line_to(cr, x + .1, y);
        }
        in_line = TRUE;
    }
    cairo_stroke(cr);
    return FALSE;
}

static gchar *format_duration(double us)
{
    if (!isfinite(us)) return g_strdup("—");
    if (us >= 1000.) return g_strdup_printf("%.1f ms", us / 1000.);
    return g_strdup_printf("%.0f µs", us);
}

static gchar *share_pair(const struct Band *band)
{
    if (!band->present || (!isfinite(band->cell[SHARE]) && !isfinite(band->expected)))
        return g_strdup("—");
    g_autofree gchar *measured = isfinite(band->cell[SHARE]) ?
                                 g_strdup_printf("%.1f", band->cell[SHARE]) : g_strdup("—");
    g_autofree gchar *expected = isfinite(band->expected) ?
                                 g_strdup_printf("%.1f", band->expected) : g_strdup("—");
    return g_strdup_printf("%s / %s", measured, expected);
}

static gchar *spawn_failures(const struct Sample *sample)
{
    g_autoptr(GString) text = g_string_new(NULL);
    for (unsigned i = 0; i < sample->failure_used; ++i) {
        const struct SpawnError *failure = &sample->failures[i];
        g_string_append_printf(text, "%s%s errno %u × %u (%s)",
            i ? " · " : "", failure->process ? "Process" : "Thread",
            failure->error, failure->count, g_strerror((int)failure->error));
    }
    return g_string_free(g_steal_pointer(&text), FALSE);
}

static void show_bands(struct App *app)
{
    const struct Sample *sample = &app->sample;
    gboolean have_gap = FALSE, have_runs = FALSE, have_fallback = FALSE;
    if (app->sampled) {
        for (unsigned i = 0; i < BAND_COUNT; ++i) {
            const struct Band *band = &sample->bands[i];
            if (!band->present) continue;
            have_gap |= isfinite(band->cell[GAP_MAX]);
            have_runs |= isfinite(band->cell[RUN_RATE]);
            if (i < NICE_BANDS && priority_band[i] < 0)
                have_fallback |= band->denied > 0;
        }
    }
    gtk_widget_set_visible(app->fallback_note, have_fallback);
    set_text(app->gap_title, have_gap ? "Gap max" : "Probe gap");
    set_text(app->rate_title, have_runs ? "Runs/s" : "Steps/s");
    gtk_widget_set_tooltip_text(app->gap_title, have_gap ? "Maximum runnable-to-run interval" :
        "Longest runnable checkpoint delay measured by the workload");
    gtk_widget_set_tooltip_text(app->rate_title, have_runs ? "Scheduler runs per second" :
        "Workload service events per second");
    for (unsigned i = 0; i < BAND_COUNT; ++i) {
        const struct Band *band = &sample->bands[i];
        gboolean present = app->sampled && band->present;
        if (i == IDLE_BAND) {
            gtk_widget_set_visible(app->band_names[i], present);
            for (unsigned j = 0; j < BAND_COLUMNS; ++j)
                gtk_widget_set_visible(app->band_values[i][j], present);
        }
        g_autofree gchar *title = i == IDLE_BAND ? g_strdup("Idle") :
            priority_band[i] ? g_strdup_printf("%+d%s", priority_band[i],
                present && priority_band[i] < 0 && band->denied ? " †" : "") : g_strdup("0");
        set_text(app->band_names[i], title);
        g_autofree gchar *hint = band->denied
            ? g_strdup_printf("%u of %u workers were denied the requested nice and used nice 0",
                              band->denied, band->workers)
            : g_strdup_printf("%u workers", band->workers);
        const char *band_hint = present ? hint : "No priority sample yet";
        if (i == IDLE_BAND) band_hint = "SCHED_IDLE workers. No normal-priority weight expectation.";
        gtk_widget_set_tooltip_text(app->band_names[i], band_hint);
        for (unsigned j = 0; j < BAND_COLUMNS; ++j) {
            double value = NAN;
            if (present) {
                value = band->cell[j];
                if (j == GAP_MAX && !have_gap) value = band->probe_gap;
                if (j == RUN_RATE && !have_runs) value = band->service_rate;
            }
            g_autofree gchar *text = j == SHARE && present ? share_pair(band) :
                j >= P50 && j <= GAP_MAX ? format_duration(value) : format_value(value, "");
            set_text(app->band_values[i][j], text);
        }
    }
    gboolean have_pool = app->sampled && sample->caps_reported;
    gtk_widget_set_visible(app->pool_summary, have_pool);
    gtk_widget_set_visible(app->pool_errors, have_pool && sample->failure_used);
    if (!have_pool) return;
    g_autofree gchar *idle = sample->idle_denied ?
        g_strdup_printf(" · Idle refused %u", sample->idle_denied) : g_strdup("");
    unsigned requested = app->active[PROCESSES];
    unsigned effective = MIN(requested, app->active[THREADS]);
    g_autofree gchar *groups = requested > effective ?
        g_strdup_printf(" (%u requested)", requested) : g_strdup("");
    g_autofree gchar *summary = g_strdup_printf("%u/%u threads · %u/%u processes%s%s%s",
        sample->started, app->active[THREADS], sample->process_started, effective, groups,
        sample->cap_reached ? " · limit reached" : "", idle);
    gtk_widget_set_tooltip_text(app->pool_summary, sample->idle_denied ?
        "SCHED_IDLE admission was refused. Those workers used normal nice 0." : NULL);
    set_text(app->pool_summary, summary);
    GtkStyleContext *context = gtk_widget_get_style_context(app->pool_summary);
    if (sample->cap_reached || sample->idle_denied) gtk_style_context_add_class(context, "limit");
    else gtk_style_context_remove_class(context, "limit");
    if (sample->failure_used) {
        g_autofree gchar *errors = spawn_failures(sample);
        set_text(app->pool_errors, errors);
        gtk_widget_set_tooltip_text(app->pool_errors, errors);
    }
}

static void show_sample(struct App *app)
{
    static const char *hints[] = {
        "System CPU busy, across all online CPUs", "Median worker wake lateness in this worker pool",
        "99th-percentile worker wake lateness in this worker pool", "System context switches per second",
        "Runnable processes reported by the kernel", "Tasks in tagged storage waits",
        "Tasks waiting in the scheduler ready queue", "Intensity reported by Glass for presented frames",
        fairness_tooltip,
    };
    for (unsigned i = 0; i < METRIC_COUNT; ++i) {
        double value = app->sampled ? app->sample.metric[i] : NAN;
        g_autofree gchar *label = i == FAIRNESS && isfinite(value) ?
                                  g_strdup_printf("%.3f", value) : format_value(value, units[i]);
        set_text(app->values[i], label);
        const char *hint = hints[i];
        if (!isfinite(value) && i != FAIRNESS)
            hint = i == WAKE_MEDIAN || i == WAKE_TAIL ? "No worker wake samples" : "not exported yet";
        gtk_widget_set_tooltip_text(app->values[i], hint);
    }
    gboolean have_cores = FALSE;
    for (unsigned i = 0; i < app->sample.core_count; ++i)
        have_cores |= isfinite(app->sample.core[i]);
    gtk_widget_set_tooltip_text(app->cores, have_cores ? "CPU busy by core, ordered by CPU ID" : "not exported yet");
    for (unsigned i = 0; i < CHART_COUNT; ++i)
        gtk_widget_queue_draw(app->chart[i]);
    gtk_widget_queue_draw(app->cores);
    show_bands(app);
}

static gboolean update_clock(gpointer opaque)
{
    struct App *app = opaque;
    guint elapsed = (g_get_monotonic_time() - app->start_us) / G_USEC_PER_SEC;
    const char *state = app->replacing ? "Changing workers" : app->stopped ? "Stopping" :
                        app->pending ? "Applying" : "Running";
    g_autofree gchar *label = g_strdup_printf("%s · %u:%02u", state, elapsed / 60, elapsed % 60);
    set_text(app->state, label);
    return G_SOURCE_CONTINUE;
}

static gboolean launch_runner(struct App *app);
static gboolean apply_effort(gpointer opaque);

static void notice(struct App *app, const char *message)
{
    set_text(app->note, message ? message : "");
    gtk_widget_set_visible(app->note, message != NULL);
}

static void queue_effort(struct App *app)
{
    if (app->runner && !app->debounce && !app->stopped && !app->pending)
        app->debounce = g_timeout_add(55, apply_effort, app);
}

static unsigned selected_value(struct App *app, unsigned index)
{
    double value = gtk_range_get_value(GTK_RANGE(app->scales[index]));
    return index == THREADS ? CLAMP((unsigned)lround(exp2(value)), 1u, MAX(app->max_threads, 2u))
                            : (unsigned)lround(value);
}

static unsigned selected_priority(struct App *app)
{
    return (unsigned)MAX(gtk_combo_box_get_active(GTK_COMBO_BOX(app->priority)), 0);
}

static void finish_if_ready(struct App *app)
{
    if (!app->waited || !app->eof || !app->errors_eof) return;
    if (app->clock) g_source_remove(app->clock);
    app->clock = 0;
    gboolean final = app->sampled && strcmp(app->sample.reason, "running");
    gboolean good = app->success && final && app->sample.started == app->sample.reaped &&
                    app->sample.process_started == app->sample.process_reaped;
    double request_ms = app->request_us ? (g_get_monotonic_time() - app->request_us) / 1000. : NAN;
    g_autofree gchar *status = NULL;
    if (app->sample.worker_errors) {
        const struct Sample *sample = &app->sample;
        status = g_strdup_printf("%u worker error(s). First: PID %u, %s %u. %u/%u reaped.",
                                 sample->worker_errors, sample->worker_pid,
                                 sample->worker_signal ? "signal" : "exit",
                                 sample->worker_signal ? sample->worker_signal : sample->exit_status,
                                 sample->reaped, sample->started);
    } else if (!good) {
        status = app->error_summary[0] ? g_strdup(app->error_summary)
                 : final ? g_strdup_printf("Run ended with %s. %u/%u workers reaped.",
                                          app->sample.reason, app->sample.reaped, app->sample.started)
                       : g_strdup("Runner did not return a final result. Check available memory and the session log.");
    } else if (!strcmp(app->sample.reason, "time-cap")) {
        status = g_strdup("Stopped at the 30-minute limit. All workers reaped.");
    } else if (isfinite(app->sample.stop_ms)) {
        status = g_strdup_printf("All %u threads and %u processes reaped in %.1f ms.",
                                 app->sample.reaped, app->sample.process_reaped, app->sample.stop_ms);
    } else {
        status = g_strdup("Run finished.");
    }
    g_debug("Stress runner exited success=%d workers=%u/%u stop_ms=%.3f request_ms=%.3f close=%d processes=%u/%u",
            good, app->sample.reaped, app->sample.started, app->sample.stop_ms, request_ms, app->closing,
            app->sample.process_reaped, app->sample.process_started);
    g_clear_object(&app->input);
    g_clear_object(&app->errors);
    g_clear_object(&app->runner);
    app->pending = 0;
    app->run_seconds = (g_get_monotonic_time() - app->start_us) / 1000000.;
    if (app->closing) {
        gtk_widget_destroy(app->window);
        return;
    }
    if (app->replacing && good) {
        app->replacing = FALSE;
        launch_runner(app);
        return;
    }
    app->replacing = FALSE;
    set_text(app->state, good ? "Stopped" : "Run ended");
    gtk_widget_set_tooltip_text(app->state, status);
    notice(app, good ? NULL : status);
    gtk_button_set_label(GTK_BUTTON(app->toggle), "Start");
    gtk_widget_set_sensitive(app->toggle, TRUE);
    gtk_widget_set_sensitive(app->scales[MEMORY], TRUE);
    gtk_widget_set_sensitive(app->copy, app->sampled);
}

static void accept_effort(struct App *app, const char *line)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, line, -1, NULL)) return;
    JsonObject *object = as_object(json_parser_get_root(parser));
    const char *kind = string_member(object, "control");
    if (kind && !strcmp(kind, "invalid")) {
        app->pending = 0;
        notice(app, "The runner rejected this effort change.");
        update_clock(app);
        return;
    }
    if (!app->pending || g_strcmp0(kind, "applied") ||
        count(object, "id", G_MAXUINT) != app->pending)
        return;
    app->active[CPU] = count(object, "cpu_percent", 100);
    app->active[WAKES] = count(object, "wakes_per_thread_s", 10000);
    app->active[MIX] = count(object, "interactive_percent", 100);
    g_debug("Stress applied effort id=%u cpu=%u wakes=%u mix=%u elapsed_ms=%.3f",
            app->pending, app->active[CPU], app->active[WAKES], app->active[MIX],
            (g_get_monotonic_time() - app->revision_us) / 1000.);
    app->pending = 0;
    if (!app->stopped) {
        notice(app, NULL);
        update_clock(app);
        queue_effort(app);
    }
}

static void got_line(GObject *source, GAsyncResult *result, gpointer opaque)
{
    struct App *app = opaque;
    g_autoptr(GError) error = NULL;
    g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                                result, NULL, &error);
    if (!line) {
        if (error) g_warning("Stress runner output: %s", error->message);
        app->eof = TRUE;
        finish_if_ready(app);
        return;
    }
    struct Sample sample;
    if (parse_sample(line, &sample)) {
        app->sample = sample;
        app->sampled = TRUE;
        if (!strcmp(sample.reason, "running")) {
            for (unsigned i = 0; i < CHART_COUNT; ++i)
                app->series[i][app->samples % HISTORY] = sample.metric[chart_metric[i]];
            ++app->samples;
        }
        show_sample(app);
    } else {
        accept_effort(app, line);
    }
    g_data_input_stream_read_line_async(app->input, G_PRIORITY_DEFAULT, NULL, got_line, app);
}

static void got_error(GObject *source, GAsyncResult *result, gpointer opaque)
{
    struct App *app = opaque;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source),
                                                                     result, NULL, NULL);
    if (!line) {
        app->errors_eof = TRUE;
        finish_if_ready(app);
        return;
    }
    g_debug("Stress runner: %s", line);
    if (!app->error_summary[0]) {
        const char *prefix = "brook-glass-stress: ";
        const char *message = g_str_has_prefix(line, prefix) ? line + strlen(prefix) : line;
        g_strlcpy(app->error_summary, message, sizeof(app->error_summary));
    }
    g_data_input_stream_read_line_async(app->errors, G_PRIORITY_DEFAULT, NULL, got_error, app);
}

static void runner_exited(GObject *source, GAsyncResult *result, gpointer opaque)
{
    struct App *app = opaque;
    GSubprocess *proc = G_SUBPROCESS(source);
    app->success = g_subprocess_wait_finish(proc, result, NULL) && g_subprocess_get_successful(proc);
    app->waited = TRUE;
    finish_if_ready(app);
}

static void stop(struct App *app)
{
    if (app->stopped || app->waited) return;
    app->stopped = TRUE;
    if (app->debounce) g_source_remove(app->debounce);
    app->debounce = 0;
    app->request_us = g_get_monotonic_time();
    gtk_widget_set_sensitive(app->toggle, FALSE);
    update_clock(app);
    g_subprocess_send_signal(app->runner, SIGTERM);
}

static gboolean apply_effort(gpointer opaque)
{
    struct App *app = opaque;
    app->debounce = 0;
    if (!app->runner || app->stopped || app->pending) return G_SOURCE_REMOVE;

    unsigned threads = selected_value(app, THREADS);
    if (threads != app->active[THREADS] || selected_value(app, PROCESSES) != app->active[PROCESSES] ||
        selected_priority(app) != app->active_priority) {
        gint64 until = app->topology_ready_us - g_get_monotonic_time();
        if (until > 0) {
            app->debounce = g_timeout_add((until + 999) / 1000, apply_effort, app);
            return G_SOURCE_REMOVE;
        }
        app->replacing = TRUE;
        stop(app);
        return G_SOURCE_REMOVE;
    }
    unsigned cpu = selected_value(app, CPU), wakes = selected_value(app, WAKES);
    unsigned mix = selected_value(app, MIX);
    if (cpu == app->active[CPU] && wakes == app->active[WAKES] && mix == app->active[MIX])
        return G_SOURCE_REMOVE;

    char command[80];
    unsigned id = ++app->revision;
    gint size = g_snprintf(command, sizeof(command), "SET %u %u %u %u\n", id, cpu, wakes, mix);
    GOutputStream *channel = g_subprocess_get_stdin_pipe(app->runner);
    g_autoptr(GError) error = NULL;
    /* Exactly one command can be outstanding on a private pipe. */
    app->revision_us = g_get_monotonic_time();
    if (!g_output_stream_write_all(channel, command, size, NULL, NULL, &error)) {
        notice(app, error->message);
        return G_SOURCE_REMOVE;
    }
    app->pending = id;
    update_clock(app);
    return G_SOURCE_REMOVE;
}

static void launch_failed(struct App *app, const char *message)
{
    notice(app, message);
    gtk_button_set_label(GTK_BUTTON(app->toggle), "Start");
    gtk_widget_set_sensitive(app->toggle, TRUE);
    gtk_widget_set_sensitive(app->scales[MEMORY], TRUE);
    gtk_widget_set_sensitive(app->copy, app->sampled);
    set_text(app->state, "Idle");
}

static gboolean launch_runner(struct App *app)
{
    gint64 now = g_get_monotonic_time();
    gint64 spent = (now - app->start_us + G_USEC_PER_SEC - 1) / G_USEC_PER_SEC;
    gint64 remaining = app->seconds - (app->sampled ? spent : 0);
    g_autoptr(GError) error = NULL;
    if (remaining < 1) {
        launch_failed(app, "Stopped at the 30-minute limit.");
        return FALSE;
    }
    const char *argv[2 * CONTROL_COUNT + 9] = {
        STRESS_RUNNER, "--headless", "--stream", "--control", "--duration",
    };
    g_autofree gchar *duration = g_strdup_printf("%lld", (long long)remaining);
    argv[5] = duration;
    g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
    for (unsigned i = 0; i < CONTROL_COUNT; ++i) {
        if (i != MEMORY || !app->sampled) app->active[i] = selected_value(app, i);
        argv[6 + i * 2] = controls[i][3];
        argv[7 + i * 2] = g_strdup_printf("%u", app->active[i]);
        g_ptr_array_add(values, (gpointer)argv[7 + i * 2]);
    }
    unsigned priority = selected_priority(app);
    argv[6 + CONTROL_COUNT * 2] = "--priority";
    argv[7 + CONTROL_COUNT * 2] = priority_ids[priority];
    app->runner = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    if (!app->runner) {
        launch_failed(app, error->message);
        return FALSE;
    }
    app->active_priority = priority;
    g_debug("Stress started runner (workers=%u) processes=%u priority=%s",
            app->active[THREADS], app->active[PROCESSES], priority_ids[priority]);
    app->request_us = 0;
    app->topology_ready_us = 0;
    app->pending = app->revision = 0;
    app->stopped = app->waited = app->eof = app->errors_eof = FALSE;
    app->error_summary[0] = 0;
    app->input = g_data_input_stream_new(g_subprocess_get_stdout_pipe(app->runner));
    app->errors = g_data_input_stream_new(g_subprocess_get_stderr_pipe(app->runner));
    g_data_input_stream_read_line_async(app->errors, G_PRIORITY_DEFAULT, NULL, got_error, app);
    g_data_input_stream_read_line_async(app->input, G_PRIORITY_DEFAULT, NULL, got_line, app);
    g_subprocess_wait_async(app->runner, NULL, runner_exited, app);
    gtk_button_set_label(GTK_BUTTON(app->toggle), "Stop");
    gtk_widget_set_sensitive(app->toggle, TRUE);
    gtk_widget_set_sensitive(app->scales[MEMORY], FALSE);
    gtk_widget_set_sensitive(app->copy, FALSE);
    notice(app, NULL);
    show_sample(app);
    update_clock(app);
    app->clock = g_timeout_add_seconds(1, update_clock, app);
    return TRUE;
}

static void toggle(GtkButton *button, gpointer opaque)
{
    (void)button;
    struct App *app = opaque;
    if (app->runner) {
        app->replacing = FALSE;
        stop(app);
        return;
    }
    if (!app->described) return;
    app->start_us = g_get_monotonic_time();
    app->sampled = FALSE;
    app->samples = 0;
    app->sample = (struct Sample){0};
    launch_runner(app);
}

static gboolean close_window(GtkWidget *widget, GdkEvent *event, gpointer opaque)
{
    (void)widget;
    (void)event;
    struct App *app = opaque;
    if (!app->runner) return FALSE;
    app->closing = TRUE;
    app->replacing = FALSE;
    stop(app);
    return TRUE;
}

static gboolean release_space(gpointer opaque)
{
    struct App *app = opaque;
    app->key_release = 0;
    app->space_down = FALSE;
    if (gtk_widget_get_sensitive(app->toggle)) toggle(NULL, app);
    return G_SOURCE_REMOVE;
}

static void cancel_space_release(struct App *app)
{
    if (app->key_release) g_source_remove(app->key_release);
    app->key_release = 0;
}

static gboolean shortcut(GtkWidget *widget, GdkEventKey *event, gpointer opaque)
{
    (void)widget;
    struct App *app = opaque;
    if (event->keyval != GDK_KEY_space) return FALSE;
    if (event->type == GDK_KEY_PRESS) {
        if (event->state & gtk_accelerator_get_default_mod_mask()) return FALSE;
        cancel_space_release(app);
        app->space_down = TRUE;
        return TRUE;
    }
    if (!app->space_down) return FALSE;
    /* X11 can send a release/press pair for autorepeat. Wait briefly
     * for the paired press before committing a single shortcut action. */
    if (!app->key_release) app->key_release = g_timeout_add(35, release_space, app);
    return TRUE;
}

static gboolean forget_space(GtkWidget *widget, GdkEventFocus *event, gpointer opaque)
{
    (void)widget;
    (void)event;
    struct App *app = opaque;
    cancel_space_release(app);
    app->space_down = FALSE;
    return FALSE;
}

static void copy_results(GtkButton *button, gpointer opaque)
{
    (void)button;
    struct App *app = opaque;
    if (!app->sampled) return;
    const struct Sample *sample = &app->sample;
    g_autoptr(GString) result = g_string_new("Brook Stress\n");
    for (unsigned i = 0; i < CONTROL_COUNT; ++i)
        g_string_append_printf(result, "%s: %u%s\n", controls[i][0], app->active[i], controls[i][2]);
    g_string_append_printf(result, "Priority: %s\nDuration: %.2f s\n",
                           priority_labels[app->active_priority], app->run_seconds);
    for (unsigned i = TOTAL; i <= SWITCHES; ++i) {
        g_autofree gchar *value = format_value(sample->metric[i], units[i]);
        g_string_append_printf(result, "%s: %s\n", metrics[i], value);
    }
    g_autofree gchar *max = format_value(sample->wake_max, " µs");
    g_string_append_printf(result, "Wake max: %s\n", max);
    if (isfinite(sample->metric[FAIRNESS]))
        g_string_append_printf(result, "Fairness: %.3f\n", sample->metric[FAIRNESS]);
    if (sample->caps_reported) {
        g_string_append_printf(result, "Reaped %u/%u threads, %u/%u processes%s\n",
            sample->reaped, sample->started, sample->process_reaped, sample->process_started,
            sample->cap_reached ? " (limit reached)" : "");
        if (sample->idle_denied)
            g_string_append_printf(result, "SCHED_IDLE refused: %u\n", sample->idle_denied);
        if (sample->failure_used) {
            g_autofree gchar *failures = spawn_failures(sample);
            g_string_append_printf(result, "%s\n", failures);
        }
    }
    for (unsigned i = 0; i < BAND_COUNT; ++i) {
        const struct Band *band = &sample->bands[i];
        if (!band->present || !band->workers) continue;
        g_autofree gchar *name = i == IDLE_BAND ? g_strdup("Idle") : g_strdup_printf("Nice %+d", priority_band[i]);
        g_autofree gchar *share = share_pair(band);
        g_autofree gchar *median = format_duration(band->cell[P50]);
        g_autofree gchar *tail = format_duration(band->cell[P99]);
        g_autofree gchar *peak = format_duration(band->cell[WAKE_MAX]);
        gboolean exact_gap = isfinite(band->cell[GAP_MAX]), exact_runs = isfinite(band->cell[RUN_RATE]);
        g_autofree gchar *gap = format_duration(exact_gap ? band->cell[GAP_MAX] : band->probe_gap);
        g_autofree gchar *rate = format_value(exact_runs ? band->cell[RUN_RATE] : band->service_rate, "");
        g_string_append_printf(result, "%s · CPU %%/expected %s · wake %s / %s / %s · %s %s · %s %s\n",
            name, share, median, tail, peak, exact_gap ? "gap max" : "probe gap", gap,
            exact_runs ? "runs/s" : "steps/s", rate);
    }
    GtkClipboard *clipboard = gtk_widget_get_clipboard(app->window, GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(clipboard, result->str, -1);
    gtk_clipboard_store(clipboard);
    set_text(app->state, "Copied");
}

static gboolean update_theme(gpointer opaque)
{
    struct App *app = opaque;
    long raw = syscall(0xB02L, (long)BROOK_THEME_OP_MATERIAL_QUERY, 0L);
    uint64_t selection = raw >= 0 && brook_selection_valid((uint64_t)raw) ? (uint64_t)raw :
        brook_selection_make(BROOK_THEME_OPAQUE, dark(app) ? BROOK_MODE_DARK : BROOK_MODE_LIGHT,
                             BROOK_HUE_BLUE, 0);
    if (app->selection == selection && app->styled_material == app->material)
        return G_SOURCE_CONTINUE;
    app->selection = selection;
    app->styled_material = app->material;
    BrookHueTokens hue;
    brook_hue_derive_selection(selection, &hue);
    unsigned material = app->material == BROOK_GLASS_SURFACE_V1_STATE_GLASS
        ? BROOK_THEME_GLASS : BROOK_THEME_OPAQUE;
    BrookThemePalette *p = &app->palette;
    brook_theme_build_palette(&hue, material,
                              brook_theme_chrome_dark(brook_selection_mode(selection)), p);
    g_autofree gchar *css = g_strdup_printf(
        "@define-color stress_accent #%06x; @define-color stress_ink #%06x;"
        "@define-color stress_muted #%06x; @define-color stress_on_accent #%06x;"
        "@define-color stress_warning #%06x;"
        ".stress, .stress viewport, .stress scrolledwindow { background: transparent; }"
        ".stress label { color: @stress_ink; }"
        ".stress .muted, .stress .muted label { color: @stress_muted; }"
        ".stress label.limit { color: @stress_warning; }"
        ".stress scale.limit highlight, .stress scale.limit slider { background: @stress_warning; }"
        ".stress.compact button.chip { padding: 3px 7px; }"
        ".stress .band-heading { color: @stress_muted; font-size: 11px; }"
        ".stress .band-row { font-size: 12px; }"
        ".stress .title { font-size: 25px; font-weight: 700; }"
        ".stress .section { font-size: 12px; font-weight: 700; }"
        ".stress .measure { font-feature-settings: \"tnum\"; font-weight: 600; }"
        ".stress .pill { background: alpha(@stress_ink,.07); border-radius: 14px; padding: 5px 10px; }"
        ".stress button { min-height: 18px; padding: 4px 11px; background: transparent;"
        "  border: 1px solid alpha(@stress_ink,.19); border-radius: 7px; box-shadow: none; }"
        ".stress button.chip { border-radius: 14px; }"
        ".stress button.chip.selected { border-color: @stress_accent; background: alpha(@stress_accent,.18); }"
        ".stress button.chip.selected label { font-weight: 700; }"
        ".stress button:hover { background: alpha(@stress_accent,.13); }"
        ".stress button.primary { background: @stress_accent; border-color: @stress_accent; }"
        ".stress button.primary label { color: @stress_on_accent; font-weight: 700; }"
        ".stress button:disabled label, .stress label:disabled { opacity: .55; }"
        ".stress scale.horizontal { padding: 5px 8px; }"
        ".stress.compact scale.horizontal { padding: 2px 8px; }"
        ".stress scale.horizontal trough, .stress scale.horizontal highlight {"
        "  min-height: 4px; border: 0; border-radius: 2px; }"
        ".stress scale.horizontal trough { background: alpha(@stress_ink,.2); }"
        ".stress scale.horizontal highlight { background: @stress_accent; }"
        ".stress scale slider { min-width: 16px; min-height: 16px; border-radius: 50%%;"
        "  border: 0; background: @stress_accent; box-shadow: 0 1px 3px alpha(black,.4); }"
        ".stress scale:disabled slider, .stress scale:disabled highlight {"
        "  background: alpha(@stress_ink,.34); box-shadow: none; }"
        ".stress .metrics { border: 1px solid alpha(@stress_ink,.18); border-radius: 12px; }",
        p->accent, p->text, p->secondaryText, p->onAccent, p->warm);
    gtk_css_provider_load_from_data(app->style, css, -1, NULL);
    gtk_widget_queue_draw(app->canvas);
    return G_SOURCE_CONTINUE;
}

static void add_class(GtkWidget *widget, const char *class_name)
{
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), class_name);
}

static GtkWidget *label(const char *text, float alignment, const char *class_name)
{
    GtkWidget *widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), alignment);
    if (class_name) add_class(widget, class_name);
    return widget;
}

static void margins(GtkWidget *widget, unsigned horizontal, unsigned vertical)
{
    gtk_widget_set_margin_start(widget, horizontal);
    gtk_widget_set_margin_end(widget, horizontal);
    gtk_widget_set_margin_top(widget, vertical);
    gtk_widget_set_margin_bottom(widget, vertical);
}

static void update_presets(struct App *app)
{
    for (unsigned p = 0; p < G_N_ELEMENTS(presets); ++p) {
        gboolean selected = app->described;
        for (unsigned i = 0; i < CONTROL_COUNT; ++i) {
            if (selected_value(app, i) != app->setup[p][i])
                selected = FALSE;
        }
        GtkStyleContext *context = gtk_widget_get_style_context(app->chips[p]);
        if (selected) gtk_style_context_add_class(context, "selected");
        else gtk_style_context_remove_class(context, "selected");
    }
}

static double threads_within_capacity(double tasks, unsigned groups)
{
    return tasks >= 2. * groups ? floor(tasks - groups) : floor(tasks / 2.);
}

static double thread_capacity(struct App *app)
{
    if (!app->scales[PROCESSES]) return NAN;
    return threads_within_capacity(fmin(app->available_tasks, app->system_task_cap),
                                   selected_value(app, PROCESSES));
}

static void update_thread_hint(struct App *app)
{
    if (!app->thread_hint) return;
    double limit = thread_capacity(app);
    gboolean beyond = selected_value(app, THREADS) > limit;
    set_text(app->thread_hint, beyond ? "Beyond limits" : "Log scale");
    GtkStyleContext *hint = gtk_widget_get_style_context(app->thread_hint);
    GtkStyleContext *scale = gtk_widget_get_style_context(app->scales[THREADS]);
    if (beyond) {
        gtk_style_context_add_class(hint, "limit");
        gtk_style_context_add_class(scale, "limit");
    } else {
        gtk_style_context_remove_class(hint, "limit");
        gtk_style_context_remove_class(scale, "limit");
    }
    gboolean from_slots = isfinite(app->available_tasks) &&
                          (!isfinite(app->system_task_cap) || app->available_tasks <= app->system_task_cap);
    const char *source = from_slots ? "available task slots" :
                         app->task_cap_source[0] ? app->task_cap_source : "reported task ceiling";
    g_autofree gchar *tip = isfinite(limit) ?
        g_strdup_printf("About %.0f threads fit with the selected groups, based on %s.", limit, source) :
        g_strdup("The engine did not report a system thread cap.");
    gtk_widget_set_tooltip_text(app->scales[THREADS], tip);
    gtk_widget_set_tooltip_text(app->thread_hint, tip);
    gtk_widget_queue_draw(app->scales[THREADS]);
}

static gboolean draw_thread_threshold(GtkWidget *scale, cairo_t *cr, gpointer opaque)
{
    struct App *app = opaque;
    double limit = thread_capacity(app);
    if (app->max_threads < 2 || !isfinite(limit) || limit > app->max_threads) return FALSE;
    GdkRectangle track;
    gtk_range_get_range_rect(GTK_RANGE(scale), &track);
    gint thumb_left, thumb_right;
    gtk_range_get_slider_range(GTK_RANGE(scale), &thumb_left, &thumb_right);
    double half_thumb = (thumb_right - thumb_left) / 2.;
    double fraction = log2(MAX(1., limit)) / log2(app->max_threads);
    double x = track.x + half_thumb + fraction * MAX(0., track.width - 2 * half_thumb);
    double y = track.y + track.height / 2.;
    uint32_t rgb = app->palette.warm;
    cairo_save(cr);
    cairo_set_source_rgb(cr, ((rgb >> 16) & 255) / 255.,
                         ((rgb >> 8) & 255) / 255., (rgb & 255) / 255.);
    cairo_set_line_width(cr, 2.);
    cairo_move_to(cr, x, y - 4.);
    cairo_line_to(cr, x, y + 4.);
    cairo_stroke(cr);
    cairo_restore(cr);
    return FALSE;
}

static void update_process_hint(struct App *app)
{
    if (!app->process_hint) return;
    unsigned threads = selected_value(app, THREADS);
    unsigned groups = selected_value(app, PROCESSES);
    g_autofree gchar *hint = groups > threads ?
        g_strdup_printf("Effective cap: %u (%u requested)", threads, groups) :
        g_strdup(controls[PROCESSES][1]);
    set_text(app->process_hint, hint);
    gtk_widget_set_tooltip_text(app->process_hint, groups > threads ?
        "Every subprocess group needs at least one thread. The thread count limits the number of groups." :
        controls[PROCESSES][1]);
}

static void scale_changed(GtkRange *range, gpointer opaque)
{
    struct App *app = opaque;
    unsigned index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(range), "index"));
    GtkWidget *label = g_object_get_data(G_OBJECT(range), "value-label");
    unsigned count = selected_value(app, index);
    g_autofree gchar *value = format_value(count, controls[index][2]);
    set_text(label, value);
    if (index == THREADS || index == PROCESSES) {
        update_process_hint(app);
        update_thread_hint(app);
    }
    if (app->scales[MEMORY]) {
        if (app->runner && (index == THREADS || index == PROCESSES))
            app->topology_ready_us = g_get_monotonic_time() + 180000;
        update_presets(app);
        queue_effort(app);
    }
}

static void select_preset(GtkButton *button, gpointer opaque)
{
    struct App *app = opaque;
    unsigned index = button ? GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "preset")) : 0;
    if (!app->described) return;
    for (unsigned i = 0; i < CONTROL_COUNT; ++i) {
        if (i != MEMORY || !app->runner)
            gtk_range_set_value(GTK_RANGE(app->scales[i]),
                                i == THREADS ? log2(app->setup[index][i]) : app->setup[index][i]);
    }
    update_presets(app);
}

static void priority_changed(GtkComboBox *box, gpointer opaque)
{
    (void)box;
    queue_effort(opaque);
}

static GtkWidget *make_effort(struct App *app)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    GtkWidget *chips = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    for (unsigned i = 0; i < G_N_ELEMENTS(presets); ++i) {
        GtkWidget *button = gtk_button_new_with_label(preset_labels[i]);
        add_class(button, "chip");
        app->chips[i] = button;
        g_object_set_data(G_OBJECT(button), "preset", GUINT_TO_POINTER(i));
        g_signal_connect(button, "clicked", G_CALLBACK(select_preset), app);
        gtk_box_pack_start(GTK_BOX(chips), button, FALSE, FALSE, 0);
    }
    app->priority = gtk_combo_box_text_new();
    for (unsigned i = 0; i < G_N_ELEMENTS(priority_ids); ++i)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(app->priority), priority_ids[i], priority_labels[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(app->priority), app->initial_priority);
    atk_object_set_name(gtk_widget_get_accessible(app->priority), "Priority distribution");
    gtk_widget_set_tooltip_text(app->priority, "Changing priority during a run replaces the worker pool.");
    gtk_box_pack_end(GTK_BOX(chips), app->priority, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(chips), label("Priority", 1, "muted"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), chips, FALSE, FALSE, 0);
    g_signal_connect(app->priority, "changed", G_CALLBACK(priority_changed), app);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 9);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 1);
    double max[] = {100, log2(MAX(app->max_threads, 2u)), MAX(app->max_processes, 2u), 10000, 100, 1024};
    for (unsigned i = 0; i < CONTROL_COUNT; ++i) {
        GtkWidget *name = label(controls[i][0], 0, NULL);
        GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
                                                  i == PROCESSES ? 1 : 0, max[i], i == THREADS ? .04 : 1);
        if (i == THREADS)
            g_signal_connect_after(scale, "draw", G_CALLBACK(draw_thread_threshold), app);
        gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
        gtk_widget_set_hexpand(scale, TRUE);
        gtk_widget_set_size_request(scale, 80, 25);
        atk_object_set_name(gtk_widget_get_accessible(scale), controls[i][0]);
        app->scales[i] = scale;
        GtkWidget *value = label("—", 1, "measure");
        GtkWidget *hint = label(controls[i][1], 0, "muted");
        if (i == THREADS) app->thread_hint = hint;
        if (i == PROCESSES) app->process_hint = hint;
        gtk_label_set_ellipsize(GTK_LABEL(hint), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(hint), 34);
        const char *description = controls[i][1];
        if (i == MEMORY) description = "Set before starting a run. Limited to half of available RAM.";
        gtk_widget_set_tooltip_text(scale, description);
        g_object_set_data(G_OBJECT(scale), "index", GUINT_TO_POINTER(i));
        g_object_set_data(G_OBJECT(scale), "value-label", value);
        g_signal_connect(scale, "value-changed", G_CALLBACK(scale_changed), app);
        scale_changed(GTK_RANGE(scale), app);
        gtk_grid_attach(GTK_GRID(grid), name, 0, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), scale, 1, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), value, 2, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), hint, 3, i, 1, 1);
    }
    gtk_grid_attach(GTK_GRID(grid), label("GPU", 0, "muted"), 0, CONTROL_COUNT, 1, 1);
    GtkWidget *gpu = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(gpu), FALSE);
    gtk_widget_set_sensitive(gpu, FALSE);
    gtk_grid_attach(GTK_GRID(grid), gpu, 1, CONTROL_COUNT, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), label("Later", 1, "muted"), 2, CONTROL_COUNT, 1, 1);
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);
    update_thread_hint(app);
    return box;
}

static GtkWidget *chart(struct App *app, unsigned index)
{
    GtkWidget *widget = gtk_drawing_area_new();
    gtk_widget_set_size_request(widget, 92, 19);
    g_object_set_data(G_OBJECT(widget), "series", GUINT_TO_POINTER(index));
    g_signal_connect(widget, "draw", G_CALLBACK(draw_chart), app);
    return widget;
}

static void chart_allocation(GtkWidget *widget, GtkAllocation *allocation, gpointer opaque)
{
    (void)widget;
    struct App *app = opaque;
    gboolean compact = allocation->height < 460;
    if (compact != app->compact) {
        app->compact = compact;
        if (compact) add_class(app->window, "compact");
        else gtk_style_context_remove_class(app->ink, "compact");
        margins(app->frame, 20, compact ? 8 : 13);
        gtk_box_set_spacing(GTK_BOX(app->content), compact ? 6 : 10);
        gtk_grid_set_row_spacing(GTK_GRID(app->metric_grid), compact ? 2 : 4);
        gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(app->scroller), !compact);
        for (unsigned i = 0; i < CONTROL_COUNT; ++i)
            gtk_widget_set_size_request(app->scales[i], 80, compact ? 20 : 25);
    }
    int width = CLAMP(92 + (allocation->width - 560) * 108 / 160, 92, 220);
    for (unsigned i = 0; i < CHART_COUNT; ++i) {
        int current;
        gtk_widget_get_size_request(app->chart[i], &current, NULL);
        if (current != width) gtk_widget_set_size_request(app->chart[i], width, 19);
    }
}

static GtkWidget *make_metrics(struct App *app)
{
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    add_class(card, "metrics");
    GtkWidget *grid = gtk_grid_new();
    app->metric_grid = grid;
    margins(grid, 12, 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_grid_attach(GTK_GRID(grid), label("Live readout", 0, "section"), 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), label("Up to 60 s", 0, "muted"), 1, 0, 1, 1);

    const unsigned rows[] = {1, 3, 4, 1, 2, 3, 4, 5, 6};
    for (unsigned i = 0; i < METRIC_COUNT; ++i) {
        gboolean left = i <= WAKE_TAIL || i >= RAIN;
        unsigned col = left ? 0 : 3;
        GtkWidget *name = label(metrics[i], 0, "muted");
        if (i == FAIRNESS) gtk_widget_set_tooltip_text(name, fairness_tooltip);
        app->values[i] = label("—", 1, "measure");
        gtk_label_set_width_chars(GTK_LABEL(app->values[i]), left ? 8 : 10);
        gtk_widget_set_hexpand(app->values[i], !left);
        gtk_grid_attach(GTK_GRID(grid), name, col, rows[i], 1, 1);
        gtk_grid_attach(GTK_GRID(grid), app->values[i], left ? 2 : 4, rows[i], 1, 1);
    }
    for (unsigned i = 0; i < CHART_COUNT; ++i) {
        app->chart[i] = chart(app, i);
        gtk_grid_attach(GTK_GRID(grid), app->chart[i], 1, rows[chart_metric[i]], 1, 1);
    }
    gtk_grid_attach(GTK_GRID(grid), label("Per core", 0, "muted"), 0, 2, 1, 1);
    app->cores = chart(app, CORE_BARS);
    gtk_grid_attach(GTK_GRID(grid), app->cores, 1, 2, 2, 1);
    g_signal_connect(app->window, "size-allocate", G_CALLBACK(chart_allocation), app);
    return card;
}

static GtkWidget *make_bands(struct App *app)
{
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    add_class(card, "metrics");
    GtkWidget *grid = gtk_grid_new();
    margins(grid, 12, 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 3);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);

    GtkWidget *title = label("Priority bands", 0, "section");
    gtk_grid_attach(GTK_GRID(grid), title, 0, 0, 2, 1);
    const char *heading[] = {"CPU % / exp.", "Wake p50", "Wake p99", "Wake max", "Probe gap", "Steps/s"};
    const char *hints[] = {
        "Measured CPU share and expected weight share",
        "Median worker wake lateness", "99th-percentile worker wake lateness",
        "Maximum worker wake lateness in the current pool",
        "Longest delay between runnable checkpoints", "Workload service events per second",
    };
    gtk_grid_attach(GTK_GRID(grid), label("Nice", 0, "band-heading"), 0, 1, 1, 1);
    for (unsigned column = 0; column < BAND_COLUMNS; ++column) {
        GtkWidget *item = label(heading[column], 1, "band-heading");
        gtk_widget_set_tooltip_text(item, hints[column]);
        gtk_widget_set_hexpand(item, TRUE);
        gtk_grid_attach(GTK_GRID(grid), item, column + 1, 1, 1, 1);
        if (column == GAP_MAX) app->gap_title = item;
        if (column == RUN_RATE) app->rate_title = item;
    }
    for (unsigned band = 0; band < BAND_COUNT; ++band) {
        app->band_names[band] = label("—", 0, "band-row");
        if (band == IDLE_BAND) gtk_widget_set_no_show_all(app->band_names[band], TRUE);
        gtk_label_set_width_chars(GTK_LABEL(app->band_names[band]), 8);
        gtk_grid_attach(GTK_GRID(grid), app->band_names[band], 0, band + 2, 1, 1);
        for (unsigned column = 0; column < BAND_COLUMNS; ++column) {
            GtkWidget *value = label("—", 1, "measure");
            add_class(value, "band-row");
            if (band == IDLE_BAND) gtk_widget_set_no_show_all(value, TRUE);
            app->band_values[band][column] = value;
            gtk_grid_attach(GTK_GRID(grid), value, column + 1, band + 2, 1, 1);
        }
    }
    app->fallback_note = label("† Elevated priority was not permitted. Those workers ran at nice 0.",
                               0, "muted");
    margins(app->fallback_note, 12, 4);
    gtk_widget_set_no_show_all(app->fallback_note, TRUE);
    gtk_box_pack_start(GTK_BOX(card), app->fallback_note, FALSE, FALSE, 0);
    return card;
}

static void window_destroyed(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    gtk_main_quit();
}

static int self_test(void)
{
    struct App app = {0};
    g_assert_true(describe(&app));
    g_assert_cmpuint(app.seconds, ==, 1800);
    g_assert_cmpuint(app.setup[0][CPU], ==, 20);
    g_assert_cmpuint(app.setup[1][CPU], ==, 55);
    g_assert_cmpuint(app.max_threads, ==, app.cpus * 64);
    g_assert_cmpuint(app.max_processes, ==, MAX_PROCESSES);
    g_assert_cmpuint(app.setup[2][THREADS], >=, 4 * app.cpus);
    g_assert_cmpuint(app.setup[2][PROCESSES], ==, MIN(8u, app.setup[2][THREADS]));
    g_assert_cmpuint(app.setup[3][THREADS], ==, app.max_threads);
    g_assert_cmpfloat(threads_within_capacity(8., 3), ==, 5.);
    g_assert_cmpfloat(threads_within_capacity(5., 4), ==, 2.);
    g_assert_true(isnan(threads_within_capacity(NAN, 4)));
    struct Sample sample;
    g_assert_true(parse_sample("{\"reason\":\"stopped\",\"elapsed_sec\":1.25,"
        "\"cpu_percent\":4.5,\"rain_intensity\":0.7,\"run_queue_depth\":null,"
        "\"runnable\":3,\"tagged_io_blocked\":\"unavailable\","
        "\"per_core_cpu_percent\":[{\"cpu\":2,\"percent\":13},{\"cpu\":5,\"percent\":null}],"
        "\"wake_latency_us\":{\"p50\":10,\"p99\":30,\"max\":40},"
        "\"workers_started\":2,\"workers_reaped\":2,\"stop_ms\":10}", &sample));
    g_assert_cmpfloat_with_epsilon(sample.metric[RAIN], 70, 0.001);
    g_assert_cmpfloat(sample.metric[RUNNABLE], ==, 3);
    g_assert_true(isnan(sample.metric[DEPTH]));
    g_assert_true(isnan(sample.metric[IO_BLOCKED]));
    g_assert_cmpuint(sample.core_count, ==, 2);
    g_assert_cmpuint(sample.core_id[0], ==, 2);
    g_assert_cmpfloat(sample.core[0], ==, 13);
    g_assert_true(isnan(sample.core[1]));
    g_assert_cmpfloat(sample.metric[WAKE_TAIL], ==, 30);
    g_assert_cmpuint(sample.reaped, ==, sample.started);
    g_assert_cmpfloat(sample.stop_ms, ==, 10);
    g_assert_false(parse_sample("{\"reason\":2,\"elapsed_sec\":0}", &sample));
    g_assert_true(parse_sample("{\"reason\":\"running\",\"elapsed_sec\":2,"
        "\"fairness_index\":0.987,\"processes_started\":2,\"idle_admission_failures\":3,"
        "\"spawn_cap_reached\":true,\"spawn_failures\":[{\"kind\":\"thread\",\"errno\":11,\"count\":4}],"
        "\"priority_bands\":[{\"nice\":-10,\"policy\":\"normal\",\"workers_started\":2,"
        "\"priority_fallbacks\":2,\"cpu_share_percent\":19.6,\"max_runnable_gap_us\":null,"
        "\"max_runnable_checkpoint_delay_us\":42,\"service_events_per_second\":17},"
        "{\"nice\":null,\"policy\":\"idle\",\"workers_started\":1,\"expected_share_percent\":50}]}",
        &sample));
    g_assert_cmpfloat_with_epsilon(sample.metric[FAIRNESS], 0.987, 0.001);
    g_assert_true(sample.bands[0].present && sample.bands[IDLE_BAND].present);
    g_assert_cmpuint(sample.bands[0].denied, ==, 2);
    g_assert_true(isnan(sample.bands[0].cell[GAP_MAX]));
    g_assert_cmpfloat(sample.bands[0].probe_gap, ==, 42);
    g_assert_cmpfloat(sample.bands[0].service_rate, ==, 17);
    g_assert_true(isnan(sample.bands[IDLE_BAND].expected));
    g_assert_true(sample.cap_reached);
    g_assert_cmpuint(sample.failures[0].count, ==, 4);
    g_assert_cmpuint(sample.process_started, ==, 2);
    g_assert_cmpuint(sample.idle_denied, ==, 3);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    g_set_prgname("org.brook.GlassStress");
    gtk_init(&argc, &argv);
    brook_gtk_wheel_scrolls_page(); /* the wheel scrolls the page over unfocused sliders and combos */
    signal(SIGPIPE, SIG_IGN);
    struct App app = { .selection = G_MAXUINT64, .available_tasks = NAN, .system_task_cap = NAN };
    app.described = describe(&app);
    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "Stress");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 760, 750);
    GdkGeometry minimum = {.min_width = 560, .min_height = 420};
    gtk_window_set_geometry_hints(GTK_WINDOW(app.window), NULL, &minimum, GDK_HINT_MIN_SIZE);
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(app.window));
    if (rgba) gtk_widget_set_visual(app.window, rgba);
    gtk_widget_set_app_paintable(app.window, TRUE);
    add_class(app.window, "stress");
    app.style = gtk_css_provider_new();
    app.ink = gtk_widget_get_style_context(app.window);
    gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(app.window),
        GTK_STYLE_PROVIDER(app.style), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(app.window), overlay);
    app.canvas = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(overlay), app.canvas);
    g_signal_connect(app.canvas, "draw", G_CALLBACK(paint_canvas), &app);
    app.frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    margins(app.frame, 20, 13);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), app.frame);
    GtkWidget *scroller = gtk_scrolled_window_new(NULL, NULL);
    app.scroller = scroller;
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    app.content = content;
    gtk_container_add(GTK_CONTAINER(scroller), content);
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(header), label("Stress", 0, "title"), TRUE, TRUE, 0);
    app.state = label("Idle", .5, "pill");
    gtk_box_pack_start(GTK_BOX(header), app.state, FALSE, FALSE, 0);
    app.toggle = gtk_button_new_with_label("Start");
    add_class(app.toggle, "primary");
    gtk_widget_set_tooltip_text(app.toggle, "Start or stop a run (Space)");
    gtk_box_pack_start(GTK_BOX(header), app.toggle, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.frame), header, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.frame), scroller, TRUE, TRUE, 0);

    app.editor = make_effort(&app);
    gtk_box_pack_start(GTK_BOX(content), app.editor, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), make_metrics(&app), FALSE, FALSE, 0);
    app.pool_summary = label("", 0, "muted");
    app.pool_errors = label("", 0, "muted");
    gtk_widget_set_no_show_all(app.pool_summary, TRUE);
    gtk_widget_set_no_show_all(app.pool_errors, TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(app.pool_errors), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(content), app.pool_summary, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), app.pool_errors, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), make_bands(&app), FALSE, FALSE, 0);
    app.note = label("", 0, "muted");
    gtk_widget_set_no_show_all(app.note, TRUE);
    notice(&app, app.described ? NULL : "Could not read the Stress runner settings.");
    gtk_label_set_ellipsize(GTK_LABEL(app.note), PANGO_ELLIPSIZE_END);
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *footer_text = label("Rain follows load · /tmp/brook-glass-rain overrides", 0, "muted");
    gtk_label_set_ellipsize(GTK_LABEL(footer_text), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(footer), footer_text, TRUE, TRUE, 0);
    app.copy = gtk_button_new_with_label("Copy results");
    gtk_box_pack_start(GTK_BOX(footer), app.copy, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), app.note, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(app.frame), footer, FALSE, FALSE, 0);
    gtk_widget_set_sensitive(app.copy, FALSE);
    gtk_widget_set_sensitive(app.toggle, app.described);
    gtk_widget_set_sensitive(app.editor, app.described);
    select_preset(NULL, &app);
    show_sample(&app);

    if (rgba) connect_material(&app);
    g_signal_connect(app.window, "map", G_CALLBACK(map_body), &app);
    g_signal_connect(app.window, "unmap", G_CALLBACK(unmap_body), &app);
    g_signal_connect(app.window, "unrealize", G_CALLBACK(unrealize_body), &app);
    g_signal_connect(app.window, "delete-event", G_CALLBACK(close_window), &app);
    g_signal_connect(app.window, "destroy", G_CALLBACK(window_destroyed), &app);
    g_signal_connect(app.window, "key-press-event", G_CALLBACK(shortcut), &app);
    g_signal_connect(app.window, "key-release-event", G_CALLBACK(shortcut), &app);
    g_signal_connect(app.window, "focus-out-event", G_CALLBACK(forget_space), &app);
    g_signal_connect(app.toggle, "clicked", G_CALLBACK(toggle), &app);
    g_signal_connect(app.copy, "clicked", G_CALLBACK(copy_results), &app);
    update_theme(&app);
    guint theme_clock = g_timeout_add_seconds(1, update_theme, &app);
    gtk_widget_show_all(app.window);
    gtk_main();
    cancel_space_release(&app);
    g_source_remove(theme_clock);
    if (app.manager) brook_glass_material_v1_destroy(app.manager);
    g_object_unref(app.style);
    return 0;
}
