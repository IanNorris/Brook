#include "task_glass.h"

#include <errno.h>
#include <fcntl.h>
#include <json-glib/json-glib.h>
#include <sys/stat.h>
#include <unistd.h>

enum { STATS_CAPACITY = 32768 };

static JsonObject *object_member(JsonObject *object, const char *name)
{
    JsonNode *node = json_object_get_member(object, name);
    return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static gboolean unsigned_member(JsonObject *object, const char *name, guint64 *value)
{
    JsonNode *node = json_object_get_member(object, name);
    if (!node || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
        return FALSE;
    gint64 parsed = json_node_get_int(node);
    if (parsed < 0)
        return FALSE;
    *value = (guint64)parsed;
    return TRUE;
}

gboolean task_glass_parse(const char *data, gsize length, guint64 now,
                          struct TaskGlassSample *sample)
{
    if (!length || length > STATS_CAPACITY)
        return FALSE;

    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, data, length, NULL))
        return FALSE;
    JsonNode *node = json_parser_get_root(parser);
    if (!node || !JSON_NODE_HOLDS_OBJECT(node))
        return FALSE;
    JsonObject *root = json_node_get_object(node);
    JsonNode *schema = json_object_get_member(root, "schema");
    if (!schema || !JSON_NODE_HOLDS_VALUE(schema) || json_node_get_value_type(schema) != G_TYPE_STRING ||
        g_strcmp0(json_node_get_string(schema), "brook-desktop-stats/1"))
        return FALSE;

    struct TaskGlassSample next = {0};
    if (!unsigned_member(root, "pid", &next.pid) || !next.pid ||
        !unsigned_member(root, "started_ns", &next.started) || !next.started ||
        !unsigned_member(root, "seq", &next.seq) || !next.seq ||
        !unsigned_member(root, "monotonic_ns", &next.monotonic) ||
        next.monotonic < next.started || next.monotonic > now ||
        now - next.monotonic > 3000000000ULL)
        return FALSE;

    JsonObject *work = object_member(root, "frame_work");
    JsonObject *waits = object_member(root, "measured_waits");
    if (!work || !waits)
        return FALSE;

    static const char *const names[TASK_GLASS_METRICS] = {
        "cpu_thread", "gpu_timestamp", "pacing_or_idle", "own_fence",
        "client_latch", "present_handoff"
    };
    for (unsigned i = 0; i < TASK_GLASS_METRICS; ++i) {
        JsonObject *duration = object_member(i < TASK_GLASS_PACING ? work : waits, names[i]);
        if (!duration || !unsigned_member(duration, "count", &next.duration[i].count) ||
            !unsigned_member(duration, "sum_ns", &next.duration[i].ns) ||
            (!next.duration[i].count && next.duration[i].ns))
            return FALSE;
    }
    *sample = next;
    return TRUE;
}

gboolean task_glass_read(struct TaskGlassSample *sample)
{
    int fd = open("/tmp/brook-desktop-stats.json", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return FALSE;

    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > STATS_CAPACITY) {
        close(fd);
        return FALSE;
    }

    char data[STATS_CAPACITY];
    gsize length = 0;
    while (length < (gsize)st.st_size) {
        ssize_t read_size = read(fd, data + length, (gsize)st.st_size - length);
        if (read_size <= 0) {
            if (read_size < 0 && errno == EINTR)
                continue;
            break;
        }
        length += (gsize)read_size;
    }
    close(fd);
    return length == (gsize)st.st_size &&
        task_glass_parse(data, length, (guint64)g_get_monotonic_time() * 1000, sample);
}

double task_glass_delta(const struct TaskGlassSample *first,
                        const struct TaskGlassSample *last, enum TaskGlassMetric metric)
{
    if (first->pid != last->pid || first->started != last->started ||
        first->seq >= last->seq || first->monotonic >= last->monotonic)
        return -1;

    struct TaskGlassDuration a = first->duration[metric];
    struct TaskGlassDuration b = last->duration[metric];
    if (b.ns < a.ns || b.count < a.count || (b.count == a.count && b.ns != a.ns))
        return -1;
    if (metric >= TASK_GLASS_PACING)
        return 1000.0 * (b.ns - a.ns) / (last->monotonic - first->monotonic);
    return b.count > a.count ? (b.ns - a.ns) / (1000000.0 * (b.count - a.count)) : -1;
}
