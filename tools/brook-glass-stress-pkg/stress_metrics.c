#define _GNU_SOURCE
#include "stress_metrics.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { STATS_CAPACITY = 32768, JSON_MAX_DEPTH = 32 };
static const uint64_t stats_max_age_ns = UINT64_C(3000000000);

static bool digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool uint_at(const char *begin, const char *end, uint64_t *value)
{
    if (begin == end)
        return false;
    uint64_t n = 0;
    for (const char *p = begin; p != end; ++p) {
        if (!digit(*p) || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
            return false;
        n = n * 10 + (unsigned)(*p - '0');
    }
    *value = n;
    return true;
}

void stress_proc_stats_line(struct stress_proc_stats *stats, const char *line)
{
    const char *name_end = line + strcspn(line, " \t\r\n");
    const size_t name_length = (size_t)(name_end - line);
    static const char *const names[] = {"ctxt", "procs_running", "procs_blocked"};
    struct stress_counter *const counters[] = {&stats->switches, &stats->runnable, &stats->blocked};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strlen(names[i]) != name_length || memcmp(line, names[i], name_length))
            continue;
        struct stress_counter *counter = counters[i];
        const char *begin = name_end + strspn(name_end, " \t");
        const char *end = begin + strspn(begin, "0123456789");
        counter->valid = !counter->seen && !end[strspn(end, " \t\r\n")] &&
            uint_at(begin, end, &counter->value) &&
            (counter == &stats->switches || counter->value <= UINT32_MAX);
        counter->seen = true;
        return;
    }
}

/* Old Brook emits ctxt=0, procs_running=1 and procs_blocked=0 as placeholders.
 * The measured implementation exports all three together. Sampling from a
 * running task in a measured boot will already have a positive switch count. */
static bool measured(struct stress_proc_stats stats)
{
    return stats.switches.valid && stats.switches.value != 0;
}

double stress_context_switch_rate(struct stress_proc_stats first, uint64_t first_ns,
                                  struct stress_proc_stats last, uint64_t last_ns)
{
    if (!measured(first) || !measured(last) || !first_ns || last_ns <= first_ns ||
        last.switches.value < first.switches.value)
        return NAN;
    return (double)(last.switches.value - first.switches.value) * 1e9 /
        (double)(last_ns - first_ns);
}

double stress_runnable(struct stress_proc_stats stats)
{
    return measured(stats) && stats.runnable.valid ? (double)stats.runnable.value : NAN;
}

double stress_tagged_io_blocked(struct stress_proc_stats stats, bool brook)
{
    return brook && measured(stats) && stats.blocked.valid ? (double)stats.blocked.value : NAN;
}

/* The desktop stats publisher atomically renames a complete JSON document.
 * Walk values with a bounded nesting depth, then match only direct members
 * of the root and its rain object. This also bounds processing of other stats
 * without extracting titles, paths or any other unrelated values. */
struct json_cursor { const char *p, *end; };
struct json_span { const char *begin, *end; };

static void space(struct json_cursor *cursor)
{
    while (cursor->p != cursor->end && strchr(" \t\r\n", *cursor->p) && *cursor->p)
        ++cursor->p;
}

static bool take(struct json_cursor *cursor, char want)
{
    if (cursor->p == cursor->end || *cursor->p != want)
        return false;
    ++cursor->p;
    return true;
}

static bool json_utf8_tail(struct json_cursor *cursor, unsigned char lead)
{
    if (cursor->p == cursor->end || lead < 0xc2 || lead > 0xf4)
        return false;
    const unsigned char first = (unsigned char)*cursor->p;
    if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first >= 0xa0) ||
        (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first >= 0x90))
        return false;
    const unsigned tails = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    for (unsigned i = 0; i < tails; ++i) {
        if (cursor->p == cursor->end || ((unsigned char)*cursor->p & 0xc0) != 0x80)
            return false;
        ++cursor->p;
    }
    return true;
}

static bool json_string(struct json_cursor *cursor)
{
    if (!take(cursor, '"'))
        return false;
    while (cursor->p != cursor->end) {
        unsigned char c = (unsigned char)*cursor->p++;
        if (c == '"')
            return true;
        if (c < 0x20 || (c >= 0x80 && !json_utf8_tail(cursor, c)))
            return false;
        if (c != '\\')
            continue;
        if (cursor->p == cursor->end)
            return false;
        c = (unsigned char)*cursor->p++;
        if (c == 'u') {
            for (unsigned i = 0; i < 4; ++i)
                if (cursor->p == cursor->end || !*cursor->p ||
                    !strchr("0123456789abcdefABCDEF", *cursor->p++))
                    return false;
        } else if (!c || !strchr("\"\\/bfnrt", c)) {
            return false;
        }
    }
    return false;
}

static bool json_number(struct json_cursor *cursor)
{
    (void)take(cursor, '-');
    if (cursor->p == cursor->end || !digit(*cursor->p))
        return false;
    if (!take(cursor, '0'))
        while (cursor->p != cursor->end && digit(*cursor->p))
            ++cursor->p;
    if (take(cursor, '.')) {
        if (cursor->p == cursor->end || !digit(*cursor->p))
            return false;
        while (cursor->p != cursor->end && digit(*cursor->p))
            ++cursor->p;
    }
    if (take(cursor, 'e') || take(cursor, 'E')) {
        if (!take(cursor, '+'))
            (void)take(cursor, '-');
        if (cursor->p == cursor->end || !digit(*cursor->p))
            return false;
        while (cursor->p != cursor->end && digit(*cursor->p))
            ++cursor->p;
    }
    return true;
}

static bool json_value(struct json_cursor *cursor, unsigned depth);

static bool json_aggregate(struct json_cursor *cursor, unsigned depth, bool object)
{
    const char close = object ? '}' : ']';
    ++cursor->p;
    space(cursor);
    if (take(cursor, close))
        return true;
    for (;;) {
        if (object) {
            if (!json_string(cursor))
                return false;
            space(cursor);
            if (!take(cursor, ':'))
                return false;
        }
        if (!json_value(cursor, depth + 1))
            return false;
        space(cursor);
        if (take(cursor, close))
            return true;
        if (!take(cursor, ','))
            return false;
        space(cursor);
    }
}

static bool json_value(struct json_cursor *cursor, unsigned depth)
{
    space(cursor);
    if (depth > JSON_MAX_DEPTH || cursor->p == cursor->end)
        return false;
    switch (*cursor->p) {
    case '{':
        return json_aggregate(cursor, depth, true);
    case '[':
        return json_aggregate(cursor, depth, false);
    case '"':
        return json_string(cursor);
    default:
        break;
    }
    const char *literal = *cursor->p == 'n' ? "null" : *cursor->p == 't' ? "true" :
                          *cursor->p == 'f' ? "false" : NULL;
    if (!literal)
        return json_number(cursor);
    const size_t size = strlen(literal);
    if ((size_t)(cursor->end - cursor->p) < size || memcmp(cursor->p, literal, size))
        return false;
    cursor->p += size;
    return true;
}

static bool span_equals(struct json_span span, const char *value)
{
    return span.begin && (size_t)(span.end - span.begin) == strlen(value) &&
        !memcmp(span.begin, value, (size_t)(span.end - span.begin));
}

static struct json_span member(struct json_span object, const char *name)
{
    struct json_span result = {0};
    struct json_cursor cursor = {object.begin, object.end};
    if (!take(&cursor, '{'))
        return result;
    for (;;) {
        space(&cursor);
        const char *begin = cursor.p;
        if (!json_string(&cursor))
            break;
        const struct json_span key = {begin, cursor.p};
        space(&cursor);
        if (!take(&cursor, ':'))
            break;
        space(&cursor);
        begin = cursor.p;
        if (!json_value(&cursor, 0))
            break;
        if (span_equals(key, name)) {
            if (result.begin)
                return (struct json_span){0};
            result = (struct json_span){begin, cursor.p};
        }
        space(&cursor);
        if (!take(&cursor, ','))
            break;
    }
    return result;
}

static bool uint_member(struct json_span parent, const char *name, uint64_t *number)
{
    struct json_span value = member(parent, name);
    return value.begin && uint_at(value.begin, value.end, number);
}

static double applied_rain(const char *data, size_t length, uint64_t now)
{
    struct json_cursor cursor = {data, data + length};
    space(&cursor);
    const struct json_span root = {cursor.p, cursor.end};
    if (!json_value(&cursor, 0))
        return NAN;
    space(&cursor);
    if (cursor.p != cursor.end ||
        !span_equals(member(root, "\"schema\""), "\"brook-desktop-stats/1\""))
        return NAN;

    uint64_t pid, seq, started, snapshot;
    if (!uint_member(root, "\"pid\"", &pid) || !pid || pid > INT_MAX ||
        !uint_member(root, "\"seq\"", &seq) || !seq ||
        !uint_member(root, "\"started_ns\"", &started) || !started ||
        !uint_member(root, "\"monotonic_ns\"", &snapshot) || snapshot < started ||
        snapshot > now || now - snapshot > stats_max_age_ns)
        return NAN;

    const struct json_span rain = member(member(root, "\"rain\""), "\"intensity\"");
    if (!rain.begin || *rain.begin == 'n' || *rain.begin == '"' ||
        (size_t)(rain.end - rain.begin) >= 32)
        return NAN;
    char number[32];
    size_t size = (size_t)(rain.end - rain.begin);
    memcpy(number, rain.begin, size);
    number[size] = 0;
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!numeric)
        return NAN;
    char *end;
    errno = 0;
    double value = strtod_l(number, &end, numeric);
    bool out_of_range = errno == ERANGE;
    freelocale(numeric);
    if (end == number || *end || out_of_range || !isfinite(value) || value < 0 || value > 1)
        return NAN;

    /* Signal zero probes existence and sends no signal. The renderer can
     * belong to another user when an agent runs the headless benchmark. */
    if (kill((pid_t)pid, 0) && errno != EPERM)
        return NAN;
    return value;
}

double stress_rain_intensity(const char *path, uint64_t now_ns)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NAN;
    struct stat before, after;
    char data[STATS_CAPACITY + 1];
    size_t length = 0;
    bool ok = fstat(fd, &before) == 0 && S_ISREG(before.st_mode) &&
        before.st_size > 0 && before.st_size <= STATS_CAPACITY;
    while (ok && length <= (size_t)before.st_size) {
        ssize_t bytes = read(fd, data + length, (size_t)before.st_size + 1 - length);
        if (bytes == 0)
            break;
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes < 0)
            ok = false;
        else
            length += (size_t)bytes;
    }
    ok = ok && length == (size_t)before.st_size && fstat(fd, &after) == 0 &&
        before.st_size == after.st_size &&
        before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
        before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
        before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
        before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    close(fd);
    return ok ? applied_rain(data, length, now_ns) : NAN;
}
