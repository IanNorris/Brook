// brook-presentbench: present-path benchmark with a frame-number tear detector.
// One JSON line per run on stdout, a human summary on stderr. See README.md.
#include "pb.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

_Atomic uint64_t g_progress;
_Atomic int g_wait;
struct pb_opts g_opt;
const char *g_path_names[PATH_COUNT] = {"x11-putimage", "x11-putimage-atomic", "x11-vk", "wl-shm", "wl-dmabuf",
                                        "wl-vk"};
static const char *wait_names[] = {"none", "buffer_release", "frame_callback", "acquire", "present", "gpu_fence",
                                   "x11_sync", "pacing", "setup"};
static const char *place_names[] = {"same", "vram", "gart", "host", "bar"};
static const char *mode_names[] = {"fifo", "mailbox", "immediate"};
static volatile sig_atomic_t g_stop;
static struct pb_stats *g_cur;
static int g_iter;
static double g_measure_t0, g_last_present, g_pace_t0;
static uint64_t g_pace_n;

double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

void pb_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("presentbench: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void pb_fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("presentbench: FAIL ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

void pb_note(struct pb_stats *st, const char *fmt, ...)
{
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (!g_opt.quiet) pb_log("note: %s", buf);
    const size_t n = strlen(st->note);
    if (n + 3 < sizeof(st->note)) snprintf(st->note + n, sizeof(st->note) - n, "%s%s", n ? "; " : "", buf);
}

/* ---- series ---- */
void series_add(struct pb_series *s, double v)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 1024;
        s->v = realloc(s->v, s->cap * sizeof(double));
    }
    s->v[s->n++] = v;
}
void series_free(struct pb_series *s) { free(s->v); memset(s, 0, sizeof(*s)); }
static int dcmp(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
double series_pct(struct pb_series *s, double pct)
{
    if (!s->n) return 0;
    double *tmp = malloc(s->n * sizeof(double));
    memcpy(tmp, s->v, s->n * sizeof(double));
    qsort(tmp, s->n, sizeof(double), dcmp);
    size_t i = (size_t)ceil(pct / 100.0 * (double)s->n);
    i = i ? i - 1 : 0;
    if (i >= s->n) i = s->n - 1;
    const double v = tmp[i];
    free(tmp);
    return v;
}
double series_sum(const struct pb_series *s)
{
    double t = 0;
    for (size_t i = 0; i < s->n; ++i) t += s->v[i];
    return t;
}
double series_max(const struct pb_series *s)
{
    double m = 0;
    for (size_t i = 0; i < s->n; ++i) if (s->v[i] > m) m = s->v[i];
    return m;
}

/* ---- frame loop helpers ---- */
bool frame_due(const struct pb_opts *o, struct pb_stats *st)
{
    if (g_stop) return false;
    if (o->frames) return st->frames < o->frames;
    if (!st->frames) return true;
    return now_s() - st->t_start < o->duration;
}

void frame_presented(const struct pb_opts *o, struct pb_stats *st)
{
    const double t = now_s();
    if (!st->frames) { st->t_start = t; g_pace_t0 = t; g_pace_n = 0; }
    if (t - st->t_start >= o->warmup && st->frames) {
        if (!g_measure_t0) g_measure_t0 = g_last_present;
        series_add(&st->interval_ms, (t - g_last_present) * 1e3);
        ++st->warm_frames;
    }
    g_last_present = t;
    st->t_end = t;
    ++st->frames;
    atomic_fetch_add_explicit(&g_progress, 1, memory_order_relaxed);
}

void pace(const struct pb_opts *o, struct pb_stats *st)
{
    (void)st;
    if (o->fps <= 0) return;
    ++g_pace_n;
    const double target = g_pace_t0 + (double)g_pace_n / o->fps;
    const double t = now_s();
    if (target <= t) {
        if (t - target > 1.0) { g_pace_t0 = t; g_pace_n = 0; } /* far behind: rebase, don't burst */
        return;
    }
    set_wait(WAIT_PACING);
    struct timespec ts = {.tv_sec = (time_t)target, .tv_nsec = (long)((target - (double)(time_t)target) * 1e9)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !g_stop) {}
    set_wait(WAIT_NONE);
}

void damage_rect(const struct pb_opts *o, uint32_t d[4])
{
    if (o->damage_full) { d[0] = 0; d[1] = 0; d[2] = o->width; d[3] = o->height; return; }
    memcpy(d, o->damage, sizeof(o->damage));
    if (d[0] > o->width) d[0] = o->width;
    if (d[1] > o->height) d[1] = o->height;
    if (d[0] + d[2] > o->width) d[2] = o->width - d[0];
    if (d[1] + d[3] > o->height) d[3] = o->height - d[1];
}

bool content_selfcheck(const struct pb_opts *o, const void *px, size_t stride, uint32_t frame)
{
    int64_t f[2 * MARKER_ROWS];
    if (marker_decode(px, stride, o->width, o->height, o->cell, true, f) == 0) return false;
    for (int i = 0; i < 2 * MARKER_ROWS; ++i)
        if (f[i] >= 0 && f[i] != (int64_t)(frame & 0xffffff)) return false;
    return f[0] == (int64_t)(frame & 0xffffff);
}

/* ---- waylandd status: flatten numeric leaves, diff before/after ---- */
struct kv { char key[96]; double v; };
struct kvset { struct kv *e; size_t n, cap; };

static void kv_add(struct kvset *s, const char *k, double v)
{
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 256; s->e = realloc(s->e, s->cap * sizeof(*s->e)); }
    snprintf(s->e[s->n].key, sizeof(s->e[s->n].key), "%s", k);
    s->e[s->n++].v = v;
}

static const char *js_ws(const char *p) { while (*p && isspace((unsigned char)*p)) ++p; return p; }
static const char *js_skip_string(const char *p, char *out, size_t n)
{
    size_t i = 0;
    ++p;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) ++p;
        if (out && i + 1 < n) out[i++] = *p;
        ++p;
    }
    if (out) out[i] = 0;
    return *p ? p + 1 : p;
}
/* Parse one value at p. Numeric leaves of objects (and numeric arrays) are recorded when rec. */
static const char *js_value(const char *p, struct kvset *s, const char *path, bool rec)
{
    p = js_ws(p);
    if (*p == '{') {
        p = js_ws(p + 1);
        while (*p && *p != '}') {
            char key[64], sub[96];
            if (*p != '"') return NULL;
            p = js_skip_string(p, key, sizeof(key));
            p = js_ws(p);
            if (*p != ':') return NULL;
            snprintf(sub, sizeof(sub), "%s%s%s", path, *path ? "." : "", key);
            p = js_value(p + 1, s, sub, rec);
            if (!p) return NULL;
            p = js_ws(p);
            if (*p == ',') p = js_ws(p + 1);
        }
        return *p ? p + 1 : NULL;
    }
    if (*p == '[') {
        p = js_ws(p + 1);
        int i = 0;
        while (*p && *p != ']') {
            char sub[96];
            snprintf(sub, sizeof(sub), "%s[%d]", path, i++);
            /* Arrays of objects (windows, clients) vary in length: not diffed. */
            p = js_value(p, s, sub, rec && *p != '{' && *p != '[');
            if (!p) return NULL;
            p = js_ws(p);
            if (*p == ',') p = js_ws(p + 1);
        }
        return *p ? p + 1 : NULL;
    }
    if (*p == '"') return js_skip_string(p, NULL, 0);
    if (!strncmp(p, "true", 4)) { if (rec) kv_add(s, path, 1); return p + 4; }
    if (!strncmp(p, "false", 5)) { if (rec) kv_add(s, path, 0); return p + 5; }
    if (!strncmp(p, "null", 4)) return p + 4;
    char *end;
    const double v = strtod(p, &end);
    if (end == p) return NULL;
    if (rec) kv_add(s, path, v);
    return end;
}

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536, n = 0;
    char *buf = malloc(cap);
    size_t r;
    while ((r = fread(buf + n, 1, cap - n - 1, f)) > 0) {
        n += r;
        if (n + 1 == cap) buf = realloc(buf, cap *= 2);
    }
    fclose(f);
    buf[n] = 0;
    if (len) *len = n;
    return buf;
}

static const char *status_path(void)
{
    static char path[512];
    if (g_opt.status_file) return g_opt.status_file;
    const char *wd = getenv("WAYLAND_DISPLAY"), *rt = getenv("XDG_RUNTIME_DIR");
    if (wd && *wd) {
        const char *base = strrchr(wd, '/') ? strrchr(wd, '/') + 1 : wd;
        snprintf(path, sizeof(path), "%s/brook-waylandd-%s.json", rt && *rt ? rt : "/tmp", base);
        if (access(path, R_OK) == 0) return path;
    }
    /* Newest brook-waylandd-*.json in the runtime dir or /tmp. */
    const char *dirs[] = {rt && *rt ? rt : "/tmp", "/tmp"};
    time_t best = 0;
    path[0] = 0;
    for (int d = 0; d < 2; ++d) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            const size_t n = strlen(e->d_name);
            if (strncmp(e->d_name, "brook-waylandd-", 15) || n < 20 || strcmp(e->d_name + n - 5, ".json") ||
                strstr(e->d_name, "buffer-trace") || strstr(e->d_name, "stats")) continue;
            char p[512];
            struct stat sb;
            snprintf(p, sizeof(p), "%s/%s", dirs[d], e->d_name);
            if (stat(p, &sb) == 0 && sb.st_mtime > best) { best = sb.st_mtime; snprintf(path, sizeof(path), "%s", p); }
        }
        closedir(dir);
    }
    return path[0] ? path : NULL;
}

static bool status_sample(struct kvset *s, const char *tag)
{
    const char *p = status_path();
    if (!p) return false;
    size_t len;
    char *buf = read_file(p, &len);
    if (!buf) return false;
    s->n = 0;
    const bool ok = js_value(buf, s, "", true) != NULL;
    if (g_opt.out_dir) {
        char out[600];
        snprintf(out, sizeof(out), "%s/waylandd-%s-%s-%d.json", g_opt.out_dir, tag, g_opt.label ? g_opt.label :
                 g_path_names[g_opt.path], g_iter);
        FILE *f = fopen(out, "w");
        if (f) { fwrite(buf, 1, len, f); fclose(f); }
    }
    free(buf);
    return ok;
}

static void status_delta_json(FILE *f, const struct kvset *a, const struct kvset *b)
{
    fputs("{", f);
    bool first = true;
    for (size_t i = 0; i < b->n; ++i) {
        if (!strcmp(b->e[i].key, "now_ms") || !strcmp(b->e[i].key, "pid")) continue;
        double before = 0;
        bool found = false;
        for (size_t j = 0; j < a->n; ++j)
            if (!strcmp(a->e[j].key, b->e[i].key)) { before = a->e[j].v; found = true; break; }
        if (found && before == b->e[i].v) continue;
        fprintf(f, "%s\"%s\":%.17g", first ? "" : ",", b->e[i].key, b->e[i].v - (found ? before : 0));
        first = false;
    }
    fputs("}", f);
}

/* ---- watchdog ---- */
static void dump_threads(FILE *f)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) { fprintf(f, "STALL_THREADS unavailable errno=%d\n", errno); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[320], comm[64] = "", sc[256] = "", wchan[96] = "";
        const char *names[] = {"comm", "syscall", "wchan"};
        char *outs[] = {comm, sc, wchan};
        const size_t sizes[] = {sizeof(comm), sizeof(sc), sizeof(wchan)};
        for (int i = 0; i < 3; ++i) {
            snprintf(p, sizeof(p), "/proc/self/task/%s/%s", e->d_name, names[i]);
            FILE *t = fopen(p, "r");
            if (!t) continue;
            if (fgets(outs[i], (int)sizes[i], t)) outs[i][strcspn(outs[i], "\n")] = 0;
            fclose(t);
        }
        fprintf(f, "STALL_THREAD tid=%s comm=%s syscall=[%s] wchan=%s\n", e->d_name, comm, sc, wchan);
    }
    closedir(d);
}

static void print_json(FILE *f, struct pb_stats *st, const struct kvset *before, const struct kvset *after,
                       bool have_status, int stall);

static void *watchdog(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "pb-watchdog");
    uint64_t last = atomic_load(&g_progress);
    double since = now_s();
    for (;;) {
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
        const uint64_t p = atomic_load(&g_progress);
        const double t = now_s();
        if (p != last) { last = p; since = t; continue; }
        const double limit = g_cur && g_cur->frames ? g_opt.stall_s : (g_opt.stall_s > 15 ? g_opt.stall_s : 15);
        if (t - since < limit) continue;
        const int w = atomic_load(&g_wait);
        fprintf(stdout, "STALL path=%s iter=%d frame=%llu waiting=%s for_s=%.1f\n", g_path_names[g_opt.path], g_iter,
                (unsigned long long)(g_cur ? g_cur->frames : 0), wait_names[w], t - since);
        dump_threads(stdout);
        if (g_cur) {
            g_cur->t_end = g_cur->t_end ? g_cur->t_end : t;
            print_json(stdout, g_cur, NULL, NULL, false, 1);
        }
        fflush(stdout);
        fprintf(stderr, "presentbench: STALL %s waiting on %s for %.1f s at frame %llu (iteration %d)\n",
                g_path_names[g_opt.path], wait_names[w], t - since,
                (unsigned long long)(g_cur ? g_cur->frames : 0), g_iter);
        _exit(3);
    }
    return NULL;
}

/* ---- output ---- */
static void series_json(FILE *f, const char *name, struct pb_series *s, bool comma)
{
    if (!s->n) return;
    fprintf(f, "%s\"%s\":{\"n\":%zu,\"mean\":%.3f,\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f}", comma ? "," : "", name,
            s->n, series_sum(s) / (double)s->n, series_pct(s, 50), series_pct(s, 99), series_max(s));
}

static double alternation_pct(const struct pb_series *s, double median)
{
    if (s->n < 3 || median <= 0) return 0;
    size_t alt = 0;
    for (size_t i = 1; i < s->n; ++i) {
        const double a = s->v[i - 1], b = s->v[i];
        if ((a < 0.75 * median && b > 1.25 * median) || (a > 1.25 * median && b < 0.75 * median)) ++alt;
    }
    return 100.0 * (double)alt / (double)(s->n - 1);
}

static const double hist_edges[] = {4, 8, 12, 17, 25, 34, 50, 100, 250};

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; s && *s; ++s) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s);
        else fputc(*s, f);
    }
    fputc('"', f);
}

static char g_device[300] = "none", g_domain[64] = "", g_modifier_used[40] = "";

void pb_set_device(const char *name, const char *driver)
{
    snprintf(g_device, sizeof(g_device), "%s (%s)", name, driver);
}
void pb_set_buffer_info(const char *domain, const char *modifier)
{
    if (domain) snprintf(g_domain, sizeof(g_domain), "%s", domain);
    if (modifier) snprintf(g_modifier_used, sizeof(g_modifier_used), "%s", modifier);
}

static void print_json(FILE *f, struct pb_stats *st, const struct kvset *before, const struct kvset *after,
                       bool have_status, int stall)
{
    const struct pb_opts *o = &g_opt;
    const double secs = st->warm_frames && g_last_present > g_measure_t0 ? g_last_present - g_measure_t0 : 0;
    const double pps = secs > 0 ? (double)st->warm_frames / secs : 0;
    fprintf(f, "{\"schema\":\"brook-presentbench/1\",\"label\":");
    json_str(f, o->label ? o->label : "");
    fprintf(f, ",\"path\":\"%s\",\"size\":\"%ux%u\",\"buffers\":%u,\"mode\":\"%s\",\"render\":\"%s\","
               "\"render_mem\":\"%s\",\"placement\":\"%s\",\"modifier\":", g_path_names[o->path], o->width, o->height,
            o->buffers, mode_names[o->mode], o->render == RENDER_GPU ? "gpu" : "cpu", place_names[o->render_mem],
            place_names[o->placement]);
    json_str(f, g_modifier_used[0] ? g_modifier_used : o->modifier);
    fprintf(f, ",\"domain\":");
    json_str(f, g_domain);
    if (o->damage_full) fprintf(f, ",\"damage\":\"full\"");
    else fprintf(f, ",\"damage\":\"%u,%u,%u,%u\"", o->damage[0], o->damage[1], o->damage[2], o->damage[3]);
    fprintf(f, ",\"fps_target\":%.2f,\"large_va\":%d,\"chunk_rows\":%u,\"chunk_delay_us\":%u,\"x11_sync\":%d,"
               "\"shm_import\":%d,\"gpu_work\":%u,\"device\":", o->fps, o->large_va, o->chunk_rows, o->chunk_delay_us,
            o->x11_sync, o->shm_import, o->gpu_work);
    json_str(f, g_device);
    fprintf(f, ",\"mono_start_s\":%.3f,\"mono_end_s\":%.3f", st->t_start, st->t_end);
    fprintf(f, ",\"iter\":%d,\"stall\":%d,\"frames\":%llu,\"measured_frames\":%llu,\"seconds\":%.3f,"
               "\"presents_per_s\":%.2f", g_iter, stall, (unsigned long long)st->frames,
            (unsigned long long)st->warm_frames, secs, pps);
    if (st->interval_ms.n) {
        const double p50 = series_pct(&st->interval_ms, 50);
        fprintf(f, ",\"interval_ms\":{\"n\":%zu,\"mean\":%.3f,\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,"
                   "\"alt_pct\":%.1f,\"hist_edges\":[", st->interval_ms.n,
                series_sum(&st->interval_ms) / (double)st->interval_ms.n, p50, series_pct(&st->interval_ms, 95),
                series_pct(&st->interval_ms, 99), series_max(&st->interval_ms),
                alternation_pct(&st->interval_ms, p50));
        const size_t ne = sizeof(hist_edges) / sizeof(hist_edges[0]);
        for (size_t i = 0; i < ne; ++i) fprintf(f, "%s%g", i ? "," : "", hist_edges[i]);
        fputs("],\"hist\":[", f);
        size_t counts[16] = {0};
        for (size_t i = 0; i < st->interval_ms.n; ++i) {
            size_t b = 0;
            while (b < ne && st->interval_ms.v[i] >= hist_edges[b]) ++b;
            ++counts[b];
        }
        for (size_t i = 0; i <= ne; ++i) fprintf(f, "%s%zu", i ? "," : "", counts[i]);
        fputs("]}", f);
    }
    const double frames = st->frames ? (double)st->frames : 1;
    fprintf(f, ",\"cpu_ms_per_frame\":{\"process\":%.3f,\"main_thread\":%.3f,\"monitor\":%.3f}",
            (st->cpu_proc_s - st->cpu_monitor_s) * 1e3 / frames, st->cpu_main_s * 1e3 / frames,
            st->cpu_monitor_s * 1e3 / frames);
    series_json(f, "wait_buffer_ms", &st->wait_buffer_ms, true);
    series_json(f, "wait_callback_ms", &st->wait_cb_ms, true);
    series_json(f, "present_ms", &st->present_ms, true);
    series_json(f, "gpu_wait_ms", &st->gpu_ms, true);
    series_json(f, "cpu_copy_ms", &st->cpu_copy_ms, true);
    series_json(f, "x11_sync_ms", &st->sync_ms, true);
    series_json(f, "gpu_render_us", &st->gpu_render_us, true);
    series_json(f, "gpu_copy_us", &st->gpu_copy_us, true);
    series_json(f, "callback_latency_ms", &st->cb_latency_ms, true);
    series_json(f, "release_latency_ms", &st->release_ms, true);
    const double total = st->t_end > st->t_start ? st->t_end - st->t_start : 0;
    fprintf(f, ",\"chunks_per_frame\":%.2f,\"mb_per_s\":%.1f,\"content_bad\":%llu", (double)st->chunks / frames,
            total > 0 ? (double)st->bytes / total / 1e6 : 0, (unsigned long long)st->content_bad);
    const uint64_t ts = atomic_load(&st->tear_samples), tt = atomic_load(&st->tear_torn);
    fprintf(f, ",\"tear\":{\"samples\":%llu,\"torn\":%llu,\"torn_pct\":%.2f,\"unreadable\":%llu,\"stale\":%llu,"
               "\"examples\":", (unsigned long long)ts, (unsigned long long)tt,
            ts ? 100.0 * (double)tt / (double)ts : 0, (unsigned long long)atomic_load(&st->tear_unreadable),
            (unsigned long long)atomic_load(&st->tear_stale));
    json_str(f, st->tear_examples);
    fputs("},\"note\":", f);
    json_str(f, st->note);
    if (have_status && before && after) {
        fputs(",\"waylandd_delta\":", f);
        status_delta_json(f, before, after);
    } else {
        fputs(",\"waylandd_delta\":null", f);
    }
    fputs("}\n", f);
}

static void print_summary(struct pb_stats *st)
{
    const struct pb_opts *o = &g_opt;
    const double secs = st->warm_frames && g_last_present > g_measure_t0 ? g_last_present - g_measure_t0 : 0;
    const double frames = st->frames ? (double)st->frames : 1;
    fprintf(stderr, "presentbench %s %ux%u buf=%u %s render=%s/%s place=%s: %.1f presents/s", g_path_names[o->path],
            o->width, o->height, o->buffers, mode_names[o->mode], o->render == RENDER_GPU ? "gpu" : "cpu",
            place_names[o->render_mem], place_names[o->placement], secs > 0 ? (double)st->warm_frames / secs : 0);
    if (st->interval_ms.n) {
        const double p50 = series_pct(&st->interval_ms, 50);
        fprintf(stderr, ", interval p50 %.1f p95 %.1f p99 %.1f max %.1f ms (alt %.0f%%)", p50,
                series_pct(&st->interval_ms, 95), series_pct(&st->interval_ms, 99), series_max(&st->interval_ms),
                alternation_pct(&st->interval_ms, p50));
    }
    fprintf(stderr, ", cpu %.2f ms/frame", (st->cpu_proc_s - st->cpu_monitor_s) * 1e3 / frames);
    if (st->present_ms.n) fprintf(stderr, ", present %.2f ms", series_sum(&st->present_ms) / st->present_ms.n);
    if (st->wait_buffer_ms.n)
        fprintf(stderr, ", buffer wait %.2f ms", series_sum(&st->wait_buffer_ms) / st->wait_buffer_ms.n);
    if (st->wait_cb_ms.n) fprintf(stderr, ", callback wait %.2f ms", series_sum(&st->wait_cb_ms) / st->wait_cb_ms.n);
    if (st->gpu_ms.n) fprintf(stderr, ", gpu wait %.2f ms", series_sum(&st->gpu_ms) / st->gpu_ms.n);
    if (st->cpu_copy_ms.n) fprintf(stderr, ", cpu copy %.2f ms", series_sum(&st->cpu_copy_ms) / st->cpu_copy_ms.n);
    if (st->gpu_copy_us.n)
        fprintf(stderr, ", gpu render/copy %.0f/%.0f us", series_sum(&st->gpu_render_us) / st->gpu_render_us.n,
                series_sum(&st->gpu_copy_us) / st->gpu_copy_us.n);
    if (st->chunks) fprintf(stderr, ", %.1f chunks/frame", (double)st->chunks / frames);
    const uint64_t ts = atomic_load(&st->tear_samples);
    if (ts)
        fprintf(stderr, ", torn %llu/%llu (%.1f%%)", (unsigned long long)atomic_load(&st->tear_torn),
                (unsigned long long)ts, 100.0 * (double)atomic_load(&st->tear_torn) / (double)ts);
    if (st->content_bad) fprintf(stderr, ", CONTENT_BAD %llu", (unsigned long long)st->content_bad);
    fputc('\n', stderr);
}

/* ---- decode mode: markers in captured frames ---- */
/* Minimal PNG reader for bridge screenshots: 8-bit RGB/RGBA, not interlaced. */
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint8_t *load_png(const uint8_t *buf, size_t len, uint32_t *w, uint32_t *h)
{
    if (len < 33 || memcmp(buf, "\x89PNG\r\n\x1a\n", 8)) return NULL;
    size_t pos = 8, zcap = 1 << 20, zn = 0;
    uint8_t *z = malloc(zcap);
    unsigned depth = 0, ctype = 0, inter = 0;
    while (pos + 12 <= len) {
        const uint32_t n = be32(buf + pos);
        const uint8_t *type = buf + pos + 4, *d = buf + pos + 8;
        if (pos + 12 + n > len) break;
        if (!memcmp(type, "IHDR", 4)) { *w = be32(d); *h = be32(d + 4); depth = d[8]; ctype = d[9]; inter = d[12]; }
        else if (!memcmp(type, "IDAT", 4)) {
            while (zn + n > zcap) z = realloc(z, zcap *= 2);
            memcpy(z + zn, d, n);
            zn += n;
        } else if (!memcmp(type, "IEND", 4)) break;
        pos += 12 + n;
    }
    const unsigned bpp = ctype == 2 ? 3 : ctype == 6 ? 4 : 0;
    if (depth != 8 || !bpp || inter || !*w || !*h) { free(z); pb_log("unsupported PNG (depth %u type %u)", depth, ctype); return NULL; }
    const size_t row = (size_t)*w * bpp, raw_len = (row + 1) * *h;
    uint8_t *raw = malloc(raw_len);
    uLongf out_len = raw_len;
    const int zr = uncompress(raw, &out_len, z, zn);
    free(z);
    if (zr != Z_OK || out_len != raw_len) { free(raw); pb_log("PNG inflate failed (%d)", zr); return NULL; }
    uint8_t *img = malloc((size_t)*w * *h * 4), *prev = calloc(row, 1), *cur = malloc(row);
    for (uint32_t y = 0; y < *h; ++y) {
        const uint8_t f = raw[y * (row + 1)];
        const uint8_t *s = raw + y * (row + 1) + 1;
        for (size_t i = 0; i < row; ++i) {
            const int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
            int v = s[i];
            switch (f) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: { const int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                      v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c; break; }
            default: break;
            }
            cur[i] = (uint8_t)v;
        }
        for (uint32_t x = 0; x < *w; ++x) {
            uint8_t *o = img + ((size_t)y * *w + x) * 4;
            o[0] = cur[x * bpp + 2]; o[1] = cur[x * bpp + 1]; o[2] = cur[x * bpp]; o[3] = 0xff;
        }
        uint8_t *t = prev; prev = cur; cur = t;
    }
    free(prev); free(cur); free(raw);
    return img;
}

static uint8_t *load_image(const char *path, uint32_t *w, uint32_t *h, const char *raw)
{
    size_t len;
    char *buf = read_file(path, &len);
    if (!buf) { pb_log("cannot read %s", path); return NULL; }
    uint8_t *out = NULL;
    if (raw) { /* raw BGRX/XRGB8888 */
        if (sscanf(raw, "%ux%u", w, h) != 2 || (size_t)*w * *h * 4 > len) { free(buf); return NULL; }
        out = malloc((size_t)*w * *h * 4);
        memcpy(out, buf, (size_t)*w * *h * 4);
    } else if (buf[0] == 'P' && buf[1] == '6') {
        const char *p = buf + 2;
        unsigned vals[3], got = 0;
        while (got < 3) {
            while (isspace((unsigned char)*p)) ++p;
            if (*p == '#') { while (*p && *p != '\n') ++p; continue; }
            vals[got++] = (unsigned)strtoul(p, (char **)&p, 10);
        }
        ++p;
        *w = vals[0];
        *h = vals[1];
        if (vals[2] != 255 || (size_t)(p - buf) + (size_t)*w * *h * 3 > len) { free(buf); return NULL; }
        out = malloc((size_t)*w * *h * 4);
        const uint8_t *s = (const uint8_t *)p;
        for (size_t i = 0; i < (size_t)*w * *h; ++i) {
            out[i * 4 + 0] = s[i * 3 + 2];
            out[i * 4 + 1] = s[i * 3 + 1];
            out[i * 4 + 2] = s[i * 3 + 0];
            out[i * 4 + 3] = 0xff;
        }
    } else if ((unsigned char)buf[0] == 0x89 && buf[1] == 'P') {
        out = load_png((const uint8_t *)buf, len, w, h);
    } else {
        pb_log("%s: only PNG, binary PPM (P6) or --decode-raw WxH are supported", path);
    }
    free(buf);
    return out;
}

static int decode_files(int argc, char **argv, int first, const char *origin, const char *raw)
{
    int torn = 0, unread = 0, ok = 0;
    for (int i = first; i < argc; ++i) {
        uint32_t w, h;
        uint8_t *img = load_image(argv[i], &w, &h, raw);
        if (!img) { ++unread; continue; }
        long ox = -1, oy = -1;
        if (origin) sscanf(origin, "%ld,%ld", &ox, &oy);
        const uint32_t cell = g_opt.cell;
        if (ox < 0) { /* search: first top-left marker block in scan order */
            int64_t f;
            for (uint32_t y = 0; y + cell <= h && ox < 0; ++y)
                for (uint32_t x = 0; x + 32 * cell <= w; ++x) {
                    const uint8_t *p = img + ((size_t)(y + cell / 2) * w + x + cell / 2) * 4;
                    if (!(p[1] < 40 || p[1] > 215)) continue;
                    int64_t fr[2 * MARKER_ROWS];
                    (void)f;
                    /* decode at (x, y) as if it were the window's top-left marker */
                    if (x < cell) continue;
                    const uint8_t *base = img + ((size_t)y * w + (x - cell)) * 4;
                    if (marker_decode(base, (size_t)w * 4, w - (x - cell), h - y, cell, false, fr) && fr[0] >= 0) {
                        ox = x - cell;
                        oy = y;
                        break;
                    }
                }
        }
        if (ox < 0) {
            printf("DECODE file=%s size=%ux%u verdict=no_markers\n", argv[i], w, h);
            ++unread;
            free(img);
            continue;
        }
        const uint32_t fw = g_opt.width && (uint32_t)ox + g_opt.width <= w ? g_opt.width : w - (uint32_t)ox;
        const uint32_t fh = g_opt.height && (uint32_t)oy + g_opt.height <= h ? g_opt.height : h - (uint32_t)oy;
        int64_t fr[2 * MARKER_ROWS], lo, hi;
        marker_decode(img + ((size_t)oy * w + (size_t)ox) * 4, (size_t)w * 4, fw, fh, cell, true, fr);
        const int c = marker_classify(fr, 2 * MARKER_ROWS, &lo, &hi);
        printf("DECODE file=%s origin=%ld,%ld frame=%ux%u verdict=%s markers=", argv[i], ox, oy, fw, fh,
               c == 0 ? "consistent" : c == 1 ? "torn" : "unreadable");
        for (int k = 0; k < 2 * MARKER_ROWS; ++k) printf("%s%lld", k ? "," : "", (long long)fr[k]);
        printf(" lo=%lld hi=%lld\n", (long long)lo, (long long)hi);
        torn += c == 1;
        unread += c == 2;
        ok += c == 0;
        free(img);
    }
    printf("DECODE_SUMMARY consistent=%d torn=%d unreadable=%d\n", ok, torn, unread);
    return torn ? 1 : 0;
}

/* ---- options ---- */
static void usage(void)
{
    fputs(
"usage: brook-presentbench --path PATH [options]\n"
"  paths: x11-putimage x11-putimage-atomic x11-vk wl-shm wl-dmabuf wl-vk\n"
"  -s, --size WxH            frame size (3840x2160)\n"
"  --buffers N               wl buffers / swapchain images (3)\n"
"  --mode fifo|mailbox|immediate   vk present mode; wl: fifo waits for frame callbacks (fifo)\n"
"  --render gpu|cpu          content renderer (gpu)\n"
"  --render-mem same|vram|gart|host|bar  where the shader writes; same = straight into the present buffer\n"
"                            (default vram, as a game renders off-screen and the WSI copies)\n"
"  --placement vram|gart|host|bar  dmabuf placement, or the CPU paths' staging (host: cached, as Mesa sw WSI)\n"
"  --modifier linear|implicit|auto|0xMOD  wl-dmabuf modifier (linear)\n"
"  --shm-import              wl-shm: import the shm buffers into Vulkan (no client memcpy)\n"
"  --large-va 0|1            set NVK_BROOK_LARGE_VA (64K/2M VA alignment, Brook NVK pages ICD)\n"
"  --damage full|X,Y,W,H     damage per frame (markers are always redrawn) (full)\n"
"  --fps F                   pace to F presents/s (0 = as fast as possible)\n"
"  --duration S / --frames N / --warmup S   run length (10 s), excluded start (1 s)\n"
"  --stall-s S               watchdog: no present for S seconds = STALL, exit 3 (2)\n"
"  --loop N                  repeat the run N times (stall repro harness)\n"
"  --chunk-rows N            x11: rows per PutImage (default: maximum request length)\n"
"  --chunk-delay-us N        x11: flush and sleep between chunks (forces tears)\n"
"  --x11-sync                x11: round trip after each frame (Brook's present-wait patch)\n"
"  --putimage-rows           x11 partial damage: one request per row, as Mesa's sw WSI\n"
"  --tear-hz F               x11: GetImage tear monitor on a second connection (10; 0 = off)\n"
"  --fullscreen              wl: xdg_toplevel.set_fullscreen\n"
"  --no-fence-wait           wl-dmabuf: commit before the GPU finishes (implicit sync)\n"
"  --device N --gpu-work N --cell PX --no-timestamps --wsi-debug STR|none (none = unset)\n"
"  --label L --json-out FILE --status-file FILE --out-dir DIR --hook-before CMD --hook-after CMD -v -q\n"
"  --list                    print devices and capabilities\n"
"  --decode FILE...          decode markers in captured frames (PNG, P6 PPM; --decode-raw WxH for BGRX)\n"
"                            --decode-origin X,Y (window origin; default: search), -s WxH frame size\n", stderr);
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int parse_enum(const char *v, const char *const *names, int n, const char *what)
{
    for (int i = 0; i < n; ++i) if (!strcmp(v, names[i])) return i;
    pb_fail("unknown %s '%s'", what, v);
}

int main(int argc, char **argv)
{
    struct pb_opts *o = &g_opt;
    memset(o, 0, sizeof(*o));
    o->path = PATH_COUNT;
    o->width = 3840; o->height = 2160; o->buffers = 3; o->mode = MODE_FIFO;
    o->render_mem = PLACE_VRAM; o->placement = PLACE_HOST; o->render = RENDER_GPU; o->large_va = -1;
    o->damage_full = true; o->duration = 10; o->warmup = 1; o->stall_s = 2; o->loop = 1; o->tear_hz = 10;
    o->modifier = "linear"; o->device_index = -1; o->cell = 8; o->timestamps = true;
    bool placement_set = false, list = false, decode = false;
    const char *decode_origin = NULL, *decode_raw = NULL;
    enum { O_PATH = 256, O_BUFFERS, O_MODE, O_RENDER, O_RMEM, O_PLACE, O_MOD, O_SHMIMP, O_LVA, O_DAMAGE, O_FPS,
           O_DUR, O_FRAMES, O_WARM, O_STALL, O_LOOP, O_CROWS, O_CDELAY, O_XSYNC, O_PROWS, O_TEAR, O_FULL, O_NOFENCE,
           O_DEV, O_WORK, O_CELL, O_NOTS, O_WSI, O_LABEL, O_JSON, O_STATUS, O_OUTDIR, O_HB, O_HA, O_LIST, O_DECODE,
           O_DORIGIN, O_DRAW };
    static const struct option lo[] = {
        {"path", 1, 0, O_PATH}, {"size", 1, 0, 's'}, {"buffers", 1, 0, O_BUFFERS}, {"mode", 1, 0, O_MODE},
        {"render", 1, 0, O_RENDER}, {"render-mem", 1, 0, O_RMEM}, {"placement", 1, 0, O_PLACE},
        {"modifier", 1, 0, O_MOD}, {"shm-import", 0, 0, O_SHMIMP}, {"large-va", 1, 0, O_LVA},
        {"damage", 1, 0, O_DAMAGE}, {"fps", 1, 0, O_FPS}, {"duration", 1, 0, O_DUR}, {"frames", 1, 0, O_FRAMES},
        {"warmup", 1, 0, O_WARM}, {"stall-s", 1, 0, O_STALL}, {"loop", 1, 0, O_LOOP},
        {"chunk-rows", 1, 0, O_CROWS}, {"chunk-delay-us", 1, 0, O_CDELAY}, {"x11-sync", 0, 0, O_XSYNC},
        {"putimage-rows", 0, 0, O_PROWS}, {"tear-hz", 1, 0, O_TEAR}, {"fullscreen", 0, 0, O_FULL},
        {"no-fence-wait", 0, 0, O_NOFENCE}, {"device", 1, 0, O_DEV}, {"gpu-work", 1, 0, O_WORK},
        {"cell", 1, 0, O_CELL}, {"no-timestamps", 0, 0, O_NOTS}, {"wsi-debug", 1, 0, O_WSI},
        {"label", 1, 0, O_LABEL}, {"json-out", 1, 0, O_JSON}, {"status-file", 1, 0, O_STATUS},
        {"out-dir", 1, 0, O_OUTDIR}, {"hook-before", 1, 0, O_HB}, {"hook-after", 1, 0, O_HA},
        {"list", 0, 0, O_LIST}, {"decode", 0, 0, O_DECODE}, {"decode-origin", 1, 0, O_DORIGIN},
        {"decode-raw", 1, 0, O_DRAW}, {"verbose", 0, 0, 'v'}, {"quiet", 0, 0, 'q'}, {"help", 0, 0, 'h'}, {0}};
    int c;
    while ((c = getopt_long(argc, argv, "s:vqh", lo, NULL)) != -1) {
        switch (c) {
        case O_PATH: o->path = parse_enum(optarg, g_path_names, PATH_COUNT, "path"); break;
        case 's': if (sscanf(optarg, "%ux%u", &o->width, &o->height) != 2) pb_fail("bad size %s", optarg); break;
        case O_BUFFERS: o->buffers = (uint32_t)atoi(optarg); break;
        case O_MODE: o->mode = parse_enum(optarg, mode_names, 3, "mode"); break;
        case O_RENDER: o->render = !strcmp(optarg, "cpu") ? RENDER_CPU : RENDER_GPU; break;
        case O_RMEM: o->render_mem = parse_enum(optarg, place_names, 5, "render-mem"); break;
        case O_PLACE: o->placement = parse_enum(optarg, place_names, 5, "placement"); placement_set = true; break;
        case O_MOD: o->modifier = optarg; break;
        case O_SHMIMP: o->shm_import = true; break;
        case O_LVA: o->large_va = atoi(optarg); break;
        case O_DAMAGE:
            if (!strcmp(optarg, "full")) o->damage_full = true;
            else if (sscanf(optarg, "%u,%u,%u,%u", &o->damage[0], &o->damage[1], &o->damage[2], &o->damage[3]) == 4)
                o->damage_full = false;
            else pb_fail("bad damage %s", optarg);
            break;
        case O_FPS: o->fps = atof(optarg); break;
        case O_DUR: o->duration = atof(optarg); break;
        case O_FRAMES: o->frames = strtoull(optarg, NULL, 10); break;
        case O_WARM: o->warmup = atof(optarg); break;
        case O_STALL: o->stall_s = atof(optarg); break;
        case O_LOOP: o->loop = atoi(optarg); break;
        case O_CROWS: o->chunk_rows = (uint32_t)atoi(optarg); break;
        case O_CDELAY: o->chunk_delay_us = (uint32_t)atoi(optarg); break;
        case O_XSYNC: o->x11_sync = true; break;
        case O_PROWS: o->putimage_rows = true; break;
        case O_TEAR: o->tear_hz = atof(optarg); break;
        case O_FULL: o->fullscreen = true; break;
        case O_NOFENCE: o->no_fence_wait = true; break;
        case O_DEV: o->device_index = atoi(optarg); break;
        case O_WORK: o->gpu_work = (uint32_t)atoi(optarg); break;
        case O_CELL: o->cell = (uint32_t)atoi(optarg); break;
        case O_NOTS: o->timestamps = false; break;
        case O_WSI: o->wsi_debug = optarg; break;
        case O_LABEL: o->label = optarg; break;
        case O_JSON: o->json_out = optarg; break;
        case O_STATUS: o->status_file = optarg; break;
        case O_OUTDIR: o->out_dir = optarg; break;
        case O_HB: o->hook_before = optarg; break;
        case O_HA: o->hook_after = optarg; break;
        case O_LIST: list = true; break;
        case O_DECODE: decode = true; break;
        case O_DORIGIN: decode_origin = optarg; break;
        case O_DRAW: decode_raw = optarg; break;
        case 'v': o->verbose = true; break;
        case 'q': o->quiet = true; break;
        default: usage(); return c == 'h' ? 0 : 2;
        }
    }
    if (o->cell < 2) o->cell = 2;
    if (decode) return decode_files(argc, argv, optind, decode_origin, decode_raw);
    if (o->large_va >= 0) setenv("NVK_BROOK_LARGE_VA", o->large_va ? "1" : "0", 1);
    if (list) {
        o->verbose = true;
        struct pb_vk *vk = vk_create(o, false, false);
        if (!vk) return 1;
        printf("device=%s driver=%s dmabuf=%d modifiers=%d host_import=%d\n", vk_device_name(vk), vk_driver_name(vk),
               vk_has_dmabuf(vk), vk_has_modifiers(vk), vk_has_host_import(vk));
        for (int p = PLACE_VRAM; p <= PLACE_BAR; ++p) {
            struct pb_target t;
            char d[64];
            if (vk_target_alloc(vk, &t, 1 << 20, 4096, (enum pb_place)p, false)) {
                printf("placement %s -> %s\n", place_names[p], vk_mem_desc(vk, t.mtype, d, sizeof(d)));
                vk_target_free(vk, &t);
            }
        }
        vk_destroy(vk);
        return 0;
    }
    if (o->path == PATH_COUNT) { usage(); return 2; }
    if (o->width < 70 * o->cell || o->height < 8 * o->cell) pb_fail("frame too small for %u px marker cells", o->cell);
    if (o->path == PATH_WL_DMABUF && !placement_set) o->placement = PLACE_GART;
    if (o->buffers < 1) o->buffers = 1;
    if (o->buffers > 16) o->buffers = 16;
    if (o->path == PATH_X11_VK || o->path == PATH_WL_VK) {
        if (o->render == RENDER_CPU) pb_fail("the *-vk paths need --render gpu");
        if (o->wsi_debug && !strcmp(o->wsi_debug, "none")) unsetenv("MESA_VK_WSI_DEBUG");
        else if (o->wsi_debug) setenv("MESA_VK_WSI_DEBUG", o->wsi_debug, 1);
    }
    if (o->out_dir) mkdir(o->out_dir, 0755);
    struct sigaction sa = {.sa_handler = SIG_IGN};
    sigaction(SIGPIPE, &sa, NULL);
    struct sigaction si = {.sa_handler = on_signal};
    sigaction(SIGINT, &si, NULL);
    sigaction(SIGTERM, &si, NULL);
    pthread_t wd;
    pthread_create(&wd, NULL, watchdog, NULL);
    int rc = 0;
    for (g_iter = 1; g_iter <= o->loop; ++g_iter) {
        struct pb_stats *st = calloc(1, sizeof(*st));
        struct kvset before = {0}, after = {0};
        g_measure_t0 = g_last_present = 0;
        if (o->hook_before && system(o->hook_before) != 0) pb_log("hook-before returned non-zero");
        const bool have_before = status_sample(&before, "before");
        set_wait(WAIT_SETUP);
        g_cur = st;
        atomic_fetch_add(&g_progress, 1);
        struct rusage r0, r1;
        struct timespec m0, m1;
        getrusage(RUSAGE_SELF, &r0);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &m0);
        const bool x11 = o->path <= PATH_X11_VK;
        int prc = x11 ? run_x11(o, st) : run_wl(o, st);
        getrusage(RUSAGE_SELF, &r1);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &m1);
        set_wait(WAIT_NONE);
        st->cpu_proc_s = (double)(r1.ru_utime.tv_sec - r0.ru_utime.tv_sec + r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) +
                         (double)(r1.ru_utime.tv_usec - r0.ru_utime.tv_usec + r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) * 1e-6;
        st->cpu_main_s = (double)(m1.tv_sec - m0.tv_sec) + (double)(m1.tv_nsec - m0.tv_nsec) * 1e-9;
        g_cur = NULL;
        /* Let waylandd publish its status (200 ms cadence with clients). */
        if (have_before) { struct timespec ts = {0, 450 * 1000 * 1000}; nanosleep(&ts, NULL); }
        const bool have_after = have_before && status_sample(&after, "after");
        if (o->hook_after && system(o->hook_after) != 0) pb_log("hook-after returned non-zero");
        if (prc) pb_note(st, "path returned %d", prc);
        print_json(stdout, st, &before, &after, have_after, 0);
        fflush(stdout);
        if (o->json_out) {
            FILE *f = fopen(o->json_out, "a");
            if (f) { print_json(f, st, &before, &after, have_after, 0); fclose(f); }
        }
        if (!o->quiet) print_summary(st);
        if (prc) rc = prc;
        if (st->content_bad || atomic_load(&st->tear_torn)) rc = rc ? rc : 1;
        free(before.e);
        free(after.e);
        series_free(&st->interval_ms); series_free(&st->wait_buffer_ms); series_free(&st->wait_cb_ms);
        series_free(&st->present_ms); series_free(&st->gpu_ms); series_free(&st->cpu_copy_ms);
        series_free(&st->sync_ms); series_free(&st->gpu_render_us); series_free(&st->gpu_copy_us);
        series_free(&st->cb_latency_ms); series_free(&st->release_ms);
        free(st);
        if (prc >= 2) break;
    }
    if (o->loop > 1) printf("LOOP_DONE iterations=%d rc=%d\n", g_iter - 1, rc);
    fflush(stdout);
    return rc;
}
