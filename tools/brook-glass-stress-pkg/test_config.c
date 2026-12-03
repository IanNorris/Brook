#define _GNU_SOURCE
#include "stress.h"
#include "stress_metrics.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Exercise the same serializer used by streaming and the final CLI report. */
#define main brook_glass_stress_cli_main
#include "main.c"
#undef main

#define MIB UINT64_C(1048576)

static void test_online_cpus(void)
{
    char stat[] =
        "cpu 11 0 0 12\n"
        "cpu0 1 0 0 2\n"
        "cpu5 0 0 0 0\n"
        "cpu19 10 0 0 10\n"
        "cpu19 10 0 0 10\n"
        "cpu11extra 10 0 0 10\n"
        "cpu-1 1 0 0 1\n"
        "cpu7 1 bad 0 1\n"
        "ctxt 0\n";
    FILE *file = fmemopen(stat, sizeof(stat) - 1, "r");
    assert(file);
    assert(stress_count_online_cpus(file, NULL) == 3);
    rewind(file);
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(5, &affinity);
    CPU_SET(19, &affinity);
    CPU_SET(20, &affinity);
    assert(stress_count_online_cpus(file, &affinity) == 2);
    rewind(file);
    CPU_ZERO(&affinity);
    CPU_SET(11, &affinity);
    assert(stress_count_online_cpus(file, &affinity) == 0);
    assert(stress_count_online_cpus(file, &affinity) == -1);
    fclose(file);
}

static void test_proc_stats(void)
{
    struct stress_proc_stats older = {0}, first = {0}, last = {0};
    stress_proc_stats_line(&older, "ctxt 0\n");
    stress_proc_stats_line(&older, "procs_running 1\n");
    stress_proc_stats_line(&older, "procs_blocked 0\n");
    assert(isnan(stress_runnable(older)));
    assert(isnan(stress_tagged_io_blocked(older, true)));

    stress_proc_stats_line(&first, "ctxt 100\n");
    stress_proc_stats_line(&last, "ctxt 104\n");
    stress_proc_stats_line(&last, "procs_running 14\n");
    stress_proc_stats_line(&last, "procs_blocked\t0\n");
    assert(stress_context_switch_rate(first, UINT64_C(1000000000), last, UINT64_C(3000000000)) == 2);
    assert(stress_context_switch_rate(last, UINT64_C(1000000000), last, UINT64_C(3000000000)) == 0);
    assert(isnan(stress_context_switch_rate(last, 1, first, 2)));
    assert(isnan(stress_context_switch_rate(older, 1, last, 2)));
    assert(stress_runnable(last) == 14);
    assert(stress_tagged_io_blocked(last, true) == 0);
    assert(isnan(stress_tagged_io_blocked(last, false)));

    struct stress_proc_stats malformed = {0};
    stress_proc_stats_line(&malformed, "ctxt 18446744073709551616\n");
    stress_proc_stats_line(&malformed, "procs_running 2\n");
    assert(isnan(stress_runnable(malformed)));
    malformed = first;
    stress_proc_stats_line(&malformed, "procs_running -1\n");
    stress_proc_stats_line(&malformed, "procs_blocked 4294967296\n");
    assert(isnan(stress_runnable(malformed)));
    assert(isnan(stress_tagged_io_blocked(malformed, true)));
    malformed = last;
    stress_proc_stats_line(&malformed, "procs_running 4\n");
    assert(isnan(stress_runnable(malformed)));
    malformed = first;
    stress_proc_stats_line(&malformed, "procs_running 0\n");
    stress_proc_stats_line(&malformed, "procs_blocked 7\n");
    assert(stress_runnable(malformed) == 0);
    assert(stress_tagged_io_blocked(malformed, true) == 7);
}

static void replace_desktop_stats(const char *path, const char *temporary,
                                  const char *schema, pid_t pid,
                                  uint64_t sample_ns, const char *fields)
{
    FILE *fp = fopen(temporary, "w");
    assert(fp);
    assert(fprintf(fp, "{\"schema\":\"%s\",\"pid\":%ld,\"seq\":1,"
        "\"started_ns\":1,\"monotonic_ns\":%llu,%s}\n",
        schema, (long)pid, (unsigned long long)sample_ns, fields) > 0);
    assert(fclose(fp) == 0);
    assert(rename(temporary, path) == 0);
}

static void test_rain_stats(void)
{
    char dir[] = "/tmp/brook-glass-stress-metrics.XXXXXX";
    assert(mkdtemp(dir));
    char path[128], temporary[128], link[128], fifo[128];
    snprintf(path, sizeof(path), "%s/stats", dir);
    snprintf(temporary, sizeof(temporary), "%s/next", dir);
    snprintf(link, sizeof(link), "%s/link", dir);
    snprintf(fifo, sizeof(fifo), "%s/fifo", dir);
    const char *schema = "brook-desktop-stats/1";
    const uint64_t now = UINT64_C(9000000000);
    assert(isnan(stress_rain_intensity(path, now)));

    const struct {
        const char *fields;
        double expected;
    } cases[] = {
        {"\"rain\":{\"intensity\":0.625,\"desired\":0.9,\"override\":\"forced\"}", .625},
        {"\"rain\":{\"intensity\":0,\"status\":\"fullscreen-paused\"}", 0},
        {"\"rain\":{\"intensity\":1}", 1},
        {"\"nested\":{\"rain\":{\"intensity\":1}},\"rain\":{\"intensity\":6.25e-1},\"rows\":[null,true,false]", .625},
        {"\"rain_intensity\":0.5,\"override\":0.8", NAN},
        {"\"rain\":{\"desired\":0.8,\"override\":0.8}", NAN},
        {"\"rain\":{\"intensity\":null,\"desired\":0.8}", NAN},
        {"\"rain\":{\"intensity\":\"0.625\"}", NAN},
        {"\"rain\":{\"intensity\":-0.2}", NAN},
        {"\"rain\":{\"intensity\":1.01}", NAN},
        {"\"rain\":{\"intensity\":1e-999}", NAN},
        {"\"rain\":{\"intensity\":true}", NAN},
        {"\"rain\":{\"intensity\":0.7,\"intensity\":0.2}", NAN},
        {"\"rain\":{\"intensity\":0.7},\"rain\":{\"intensity\":0.6}", NAN},
        {"\"other\":{\"rain\":{\"intensity\":0.75}}", NAN},
        {"\"rain\":{\"intensity\":0.7,}", NAN},
        {"\"rain\":{\"intensity\":0.7},\"foo\":\"bad\\q\"", NAN},
        {"\"rain\":{\"intensity\":0.5},\"name\":\"\xf0\x9f\x8c\xa7\"", .5},
        {"\"rain\":{\"intensity\":0.7},\"name\":\"\xc0\x80\"", NAN},
        {"\"rain\":{\"intensity\":01}", NAN},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        replace_desktop_stats(path, temporary, schema, getpid(), now - 1, cases[i].fields);
        double value = stress_rain_intensity(path, now);
        assert(isnan(cases[i].expected) ? isnan(value) : value == cases[i].expected);
    }
    const char *rain = "\"rain\":{\"intensity\":0.625}";
    replace_desktop_stats(path, temporary, schema, getpid(), now + 1, rain);
    assert(isnan(stress_rain_intensity(path, now)));
    replace_desktop_stats(path, temporary, schema, getpid(), now - UINT64_C(3000000000), rain);
    assert(stress_rain_intensity(path, now) == .625);
    assert(isnan(stress_rain_intensity(path, now + 1)));
    replace_desktop_stats(path, temporary, "brook-desktop-stats/0", getpid(), now, rain);
    assert(isnan(stress_rain_intensity(path, now)));

    pid_t renderer = fork();
    assert(renderer >= 0);
    if (!renderer)
        _exit(0);
    assert(waitpid(renderer, NULL, 0) == renderer);
    replace_desktop_stats(path, temporary, schema, renderer, now, rain);
    assert(isnan(stress_rain_intensity(path, now)));

    replace_desktop_stats(path, temporary, schema, getpid(), now, rain);
    assert(symlink(path, link) == 0 && isnan(stress_rain_intensity(link, now)));
    assert(mkfifo(fifo, 0600) == 0 && isnan(stress_rain_intensity(fifo, now)));
    assert(isnan(stress_rain_intensity(dir, now)));

    struct stress_proc_stats counters = {0};
    stress_proc_stats_line(&counters, "ctxt 104\n");
    stress_proc_stats_line(&counters, "procs_running 9\n");
    stress_proc_stats_line(&counters, "procs_blocked 0\n");
    struct stress_sample sample = {
        .context_switches_per_second = NAN,
        .runnable = stress_runnable(counters),
        .tagged_io_blocked = stress_tagged_io_blocked(counters, true),
        .run_queue_depth = NAN,
        .rain_intensity = stress_rain_intensity(path, now),
        .reason = "running",
    };
    const struct stress_config config = {.processes = 1};
    char *output = NULL;
    size_t length = 0;
    FILE *record = open_memstream(&output, &length);
    assert(record);
    write_sample(record, &config, &sample);
    assert(fclose(record) == 0 && length > 0);
    assert(strstr(output, "\"context_switches_per_second\":null"));
    assert(strstr(output, "\"runnable\":9.000,\"tagged_io_blocked\":0.000"));
    assert(strstr(output, "\"run_queue_depth\":null,\"rain_intensity\":0.625"));
    free(output);

    FILE *fp = fopen(path, "a");
    assert(fp && fputs("trailing junk", fp) >= 0 && fclose(fp) == 0);
    assert(isnan(stress_rain_intensity(path, now)));
    assert(truncate(path, 32769) == 0);
    assert(isnan(stress_rain_intensity(path, now)));
    assert(unlink(path) == 0 && unlink(link) == 0 && unlink(fifo) == 0 && rmdir(dir) == 0);
}

static void test_wake_histogram_boundaries(void)
{
    uint64_t low = 0;
    for (unsigned bucket = 0; bucket < STRESS_WAKE_BUCKETS - 1; ++bucket) {
        uint64_t high = stress_wake_bucket_upper(bucket);
        assert(high >= low);
        if (bucket < 32)
            assert(high == low && high == bucket);
        else
            assert((high - low + 1) * 16 <= low);
        assert(stress_wake_bucket_index(low) == bucket);
        assert(stress_wake_bucket_index(high) == bucket);
        assert(stress_wake_bucket_index(high + 1) == bucket + 1);
        low = high + 1;
    }
    assert(stress_wake_bucket_index(UINT64_MAX) == STRESS_WAKE_BUCKETS - 1);
    assert(stress_wake_bucket_upper(STRESS_WAKE_BUCKETS - 1) == UINT64_MAX);
}

static void test_control_output(bool draining)
{
    int ends[2];
    assert(pipe(ends) == 0);
    assert(fcntl(ends[1], F_SETFL, O_NONBLOCK) == 0);
    assert(fcntl(ends[1], F_SETPIPE_SZ, 4096) == 4096);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(ends[0]);
        assert(dup2(ends[1], STDOUT_FILENO) == STDOUT_FILENO);
        close(ends[1]);
        struct stress_config config;
        assert(stress_preset("storm", 2, &config) == 0);
        struct stress_sample sample = {.reason="stopped", .core_count=320};
        for (unsigned i = 0; i < sample.core_count; ++i)
            sample.cores[i] = (struct stress_core){i, 10.5};
        struct cli_state cli = {.config=&config, .controlled=true};
        stream_sample(&sample, &cli);
        _exit(cli.output_blocked || stopped ? 1 : 0);
    }
    assert(close(ends[1]) == 0);
    if (draining) {
        const struct timespec pause = {0, 12000000L};
        nanosleep(&pause, NULL);
        char line[32768];
        size_t filled = 0;
        for (;;) {
            assert(filled < sizeof(line));
            ssize_t got = read(ends[0], line + filled, sizeof(line) - filled);
            assert(got >= 0);
            if (!got)
                break;
            filled += (size_t)got;
        }
        assert(filled > 4096 && filled < sizeof(line));
        line[filled] = '\0';
        assert(!strncmp(line, "{\"settings\":", 12));
        assert(strstr(line, "\"reason\":\"stopped\"") && strstr(line, "\"cpu\":319"));
        assert(strchr(line, '\n') == line + filled - 1 && line[filled - 2] == '}');
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
    assert(WEXITSTATUS(status) == (draining ? 0 : 1));
    assert(close(ends[0]) == 0);
}

int main(void)
{
    test_online_cpus();
    test_proc_stats();
    test_rain_stats();
    test_wake_histogram_boundaries();
    test_control_output(true);
    test_control_output(false);
    struct stress_config config;
    char error[128];
    assert(stress_preset("storm", 12, &config) == 0);
    assert(config.cpu_percent == 100 && config.workers == 48 && config.wakes_per_second == 10000);
    assert(config.processes == 8);
    struct stress_config beyond;
    assert(stress_preset("beyond-limits", 12, &beyond) == 0);
    assert(beyond.workers == 64 * 12 && beyond.processes == 256);
    assert(stress_preset("storm", 1, &beyond) == 0 && beyond.workers == 4 && beyond.processes == 4);
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == 0);
    config.memory_mib = 1024;
    assert(stress_validate(&config, 12, 2048 * MIB, error, sizeof(error)) == 0);
    assert(stress_validate(&config, 12, 2048 * MIB - 1, error, sizeof(error)) == -1);
    assert(strstr(error, "half of MemAvailable"));
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    config.memory_mib = 1025;
    assert(stress_validate(&config, 12, UINT64_MAX, error, sizeof(error)) == -1);
    config.memory_mib = 0;
    config.workers = 64 * 12;
    config.processes = 256;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == 0);
    ++config.workers;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    --config.workers;
    ++config.processes;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    config.processes = 1;
    assert(stress_priority_parse("wide-spread", &config.priority) == 0);
    assert(config.priority == STRESS_PRIORITY_WIDE_SPREAD);
    assert(stress_priority_parse("unknown", &config.priority) == -1);
    config.duration_sec = STRESS_MAX_DURATION;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == 0);
    ++config.duration_sec;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    assert(stress_preset("unknown", 12, &config) == -1);
}
