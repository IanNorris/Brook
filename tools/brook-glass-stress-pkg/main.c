#define _GNU_SOURCE
#include "stress.h"
#include "brook_sched_run_probe.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopped;

static void request_stop(int signal_number)
{
    (void)signal_number;
    stopped = 1;
}

static void json_number(FILE *file, double value)
{
    if (isfinite(value))
        fprintf(file, "%.3f", value);
    else
        fputs("null", file);
}

static void write_config(FILE *file, const struct stress_config *config)
{
    fprintf(file, "{\"cpu_percent\":%u,\"threads\":%u,"
                  "\"wakes_per_thread_s\":%u,\"interactive_percent\":%u,"
                  "\"memory_mib\":%u,\"duration_sec\":%u,\"processes\":%u,\"priority\":\"%s\"}",
            config->cpu_percent, config->workers, config->wakes_per_second,
            config->interactive_percent, config->memory_mib, config->duration_sec,
            config->processes, stress_priority_name(config->priority));
}

struct task_capacity {
    double remaining, ceiling;
    const char *source;
};

static double numeric_file(const char *path)
{
    unsigned long long value;
    FILE *file = fopen(path, "r");
    if (!file)
        return NAN;
    bool valid = fscanf(file, "%llu", &value) == 1;
    fclose(file);
    return valid ? (double)value : NAN;
}

static void cgroup_capacity(struct task_capacity *capacity)
{
    char membership[PATH_MAX], bound[PATH_MAX], usage[PATH_MAX];
    FILE *file = fopen("/proc/self/cgroup", "r");
    if (!file)
        return;
    bool found = false;
    while (fgets(membership, sizeof(membership), file)) {
        if (strncmp(membership, "0::/", 4) == 0) {
            found = true;
            break;
        }
    }
    fclose(file);
    if (!found)
        return;
    char *path = membership + 3;
    path[strcspn(path, "\n")] = 0;
    do {
        int bound_len = snprintf(bound, sizeof(bound), "/sys/fs/cgroup%s/pids.max", path);
        int usage_len = snprintf(usage, sizeof(usage), "/sys/fs/cgroup%s/pids.current", path);
        if (bound_len > 0 && (size_t)bound_len < sizeof(bound) &&
            usage_len > 0 && (size_t)usage_len < sizeof(usage)) {
            double limit = numeric_file(bound), count = numeric_file(usage);
            if (isfinite(limit) && (!isfinite(capacity->ceiling) || limit < capacity->ceiling)) {
                capacity->ceiling = limit;
                capacity->source = "cgroup-pids-max";
            }
            if (isfinite(limit) && isfinite(count)) {
                double remaining = limit > count ? limit - count : 0;
                if (!isfinite(capacity->remaining) || remaining < capacity->remaining)
                    capacity->remaining = remaining;
            }
        }
        char *last = strrchr(path, '/');
        if (!last)
            break;
        *last = 0;
    } while (true);
}

static struct task_capacity describe_task_capacity(void)
{
    struct task_capacity capacity = {NAN, NAN, NULL};
    struct utsname system;
    if (uname(&system) == 0 && !strcmp(system.version, "#1 Brook")) {
        long remaining = syscall(BROOK_SYS_SCHED_RUN_PROBE, (long)BROOK_SCHED_RUN_SLOTS,
                                 0L, 0L, 0L, 0L, 0L);
        if (remaining >= 0) {
            capacity.remaining = (double)remaining;
            capacity.source = "brook-pid-slots";
        }
        return capacity;
    }

    struct rlimit user;
    if (getuid() && getrlimit(RLIMIT_NPROC, &user) == 0 && user.rlim_cur != RLIM_INFINITY) {
        capacity.ceiling = (double)user.rlim_cur;
        capacity.source = "rlimit-nproc";
    }
    cgroup_capacity(&capacity);
    return capacity;
}

static int describe(void)
{
    unsigned cpus = stress_cpu_count();
    printf("{\"cpus\":%u,\"max_duration_sec\":%u,\"max_threads\":%u,\"max_processes\":%u,\"priorities\":[",
           cpus, STRESS_MAX_DURATION, STRESS_MAX_THREADS_PER_CPU * cpus, STRESS_MAX_PROCESSES);
    for (unsigned priority = 0; priority < STRESS_PRIORITY_COUNT; ++priority)
        printf("%s\"%s\"", priority ? "," : "", stress_priority_name((enum stress_priority)priority));
    const struct task_capacity capacity = describe_task_capacity();
    fputs("],\"available_task_slots\":", stdout);
    if (isfinite(capacity.remaining))
        printf("%.0f", capacity.remaining);
    else
        fputs("null", stdout);
    fputs(",\"system_thread_cap\":", stdout);
    if (isfinite(capacity.ceiling))
        printf("%.0f", capacity.ceiling);
    else
        fputs("null", stdout);
    fputs(",\"system_thread_cap_source\":", stdout);
    if (capacity.source)
        printf("\"%s\"", capacity.source);
    else
        fputs("null", stdout);
    fputs(",\"presets\":{", stdout);
    const char *names[] = {"calm", "busy", "storm", "beyond-limits"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        struct stress_config config;
        if (stress_preset(names[i], cpus, &config))
            return 1;
        printf("%s\"%s\":", i ? "," : "", names[i]);
        write_config(stdout, &config);
    }
    puts("}}");
    return fflush(stdout) == EOF;
}

static void json_metric(FILE *file, const char *name, double value)
{
    fprintf(file, ",\"%s\":", name);
    json_number(file, value);
}

static void write_bands(FILE *file, const struct stress_sample *sample)
{
    fputs(",\"priority_bands\":[", file);
    for (unsigned i = 0; i < STRESS_PRIORITY_BANDS; ++i) {
        const struct stress_priority_band *band = &sample->priority_bands[i];
        if (i == STRESS_NICE_BANDS) {
            if (!band->workers_started)
                break;
            fputs(",{\"policy\":\"idle\",\"nice\":null", file);
        } else {
            fprintf(file, "%s{\"policy\":\"normal\",\"nice\":%d", i ? "," : "", stress_band_nice(i));
        }
        fprintf(file, ",\"workers_started\":%u,\"priority_fallbacks\":%u,\"measured_wakes\":%llu",
                band->workers_started, band->priority_fallbacks, (unsigned long long)band->wake_count);
        json_metric(file, "cpu_share_percent", band->cpu_share_percent);
        json_metric(file, "expected_share_percent", band->expected_share_percent);
        json_metric(file, "runs_per_second", band->runs_per_second);
        json_metric(file, "max_runnable_gap_us", band->max_runnable_gap_us);
        json_metric(file, "service_events_per_second", band->service_events_per_second);
        json_metric(file, "max_runnable_checkpoint_delay_us", band->max_runnable_checkpoint_delay_us);
        if (band->wake_count) {
            fprintf(file, ",\"wake_p50_us\":%llu,\"wake_p99_us\":%llu,\"wake_max_us\":%llu",
                    (unsigned long long)band->wake_p50_us, (unsigned long long)band->wake_p99_us,
                    (unsigned long long)band->wake_max_us);
        } else {
            fputs(",\"wake_p50_us\":null,\"wake_p99_us\":null,\"wake_max_us\":null", file);
        }
        if (strcmp(sample->reason, "running")) {
            /* Sparse [inclusive upper bound in us, count]. null is the terminal overflow bucket. */
            fputs(",\"wake_histogram\":[", file);
            bool comma = false;
            for (unsigned bucket = 0; bucket < STRESS_WAKE_BUCKETS; ++bucket) {
                uint64_t count = band->wake_histogram[bucket];
                if (!count)
                    continue;
                if (bucket == STRESS_WAKE_BUCKETS - 1)
                    fprintf(file, "%s[null,%llu]", comma ? "," : "", (unsigned long long)count);
                else
                    fprintf(file, "%s[%llu,%llu]", comma ? "," : "",
                            (unsigned long long)stress_wake_bucket_upper(bucket), (unsigned long long)count);
                comma = true;
            }
            fputc(']', file);
        }
        fputc('}', file);
    }
    fputc(']', file);
}

static void write_spawn_failures(FILE *file, const struct stress_config *config,
                                 const struct stress_sample *sample)
{
    fprintf(file, ",\"processes_started\":%u,\"processes_reaped\":%u,\"workers_unstarted\":%u,"
                  "\"idle_admission_failures\":%u,\"spawn_cap_reached\":%s,\"spawn_failures\":[",
            sample->processes_started, sample->processes_reaped, config->workers - sample->workers_started,
            sample->idle_admission_failures, sample->spawn_cap_reached ? "true" : "false");
    bool comma = false;
    for (unsigned error = 0; error < STRESS_ERRNO_COUNT; ++error) {
        if (sample->process_spawn_failures[error]) {
            fprintf(file, "%s{\"kind\":\"process\",\"errno\":%u,\"count\":%u}", comma ? "," : "",
                    error, sample->process_spawn_failures[error]);
            comma = true;
        }
        if (sample->thread_spawn_failures[error]) {
            fprintf(file, "%s{\"kind\":\"thread\",\"errno\":%u,\"count\":%u}", comma ? "," : "",
                    error, sample->thread_spawn_failures[error]);
            comma = true;
        }
    }
    fputc(']', file);
}

static void write_sample(FILE *file, const struct stress_config *config,
                         const struct stress_sample *sample)
{
    fputs("{\"settings\":", file);
    write_config(file, config);
    fputc(',', file);
    fprintf(file, "\"reason\":\"%s\",\"elapsed_sec\":%.3f,\"cpu_percent\":",
            sample->reason, sample->elapsed_sec);
    json_number(file, sample->cpu_percent);
    fputs(",\"per_core_cpu_percent\":[", file);
    for (unsigned i = 0; i < sample->core_count; ++i) {
        fprintf(file, "%s{\"cpu\":%u,\"percent\":", i ? "," : "", sample->cores[i].id);
        json_number(file, sample->cores[i].busy_percent);
        fputc('}', file);
    }
    fprintf(file, "],\"workers_started\":%u,\"workers_reaped\":%u,\"worker_errors\":%u,"
                  "\"memory_touched_bytes\":%llu,\"measured_wakes\":%llu,\"wake_latency_us\":",
            sample->workers_started, sample->workers_reaped, sample->worker_errors,
            (unsigned long long)sample->memory_touched_bytes, (unsigned long long)sample->wakes);
    if (sample->wakes) {
        fprintf(file, "{\"p50\":%llu,\"p99\":%llu,\"max\":%llu}",
                (unsigned long long)sample->wake_p50_us,
                (unsigned long long)sample->wake_p99_us,
                (unsigned long long)sample->wake_max_us);
    } else {
        fputs("null", file);
    }
    fputs(",\"first_worker_error\":", file);
    if (sample->worker_errors) {
        fprintf(file, "{\"pid\":%d,\"exit_status\":%d,\"signal\":%d}",
                sample->first_worker_error_pid, sample->first_worker_exit_status,
                sample->first_worker_signal);
    } else {
        fputs("null", file);
    }
    fputs(",\"stop_ms\":", file);
    json_number(file, sample->stop_ms);
    fputs(",\"context_switches_per_second\":", file);
    json_number(file, sample->context_switches_per_second);
    fputs(",\"runnable\":", file);
    json_number(file, sample->runnable);
    fputs(",\"tagged_io_blocked\":", file);
    json_number(file, sample->tagged_io_blocked);
    fputs(",\"run_queue_depth\":", file);
    json_number(file, sample->run_queue_depth);
    fputs(",\"rain_intensity\":", file);
    json_number(file, sample->rain_intensity);
    write_spawn_failures(file, config, sample);
    json_metric(file, "fairness_index", sample->fairness_index);
    write_bands(file, sample);
    fputs("}\n", file);
}

struct cli_state {
    struct stress_config *config;
    char command[96];
    unsigned used, revision;
    bool controlled, discard, output_blocked;
};

static void output_failed(struct cli_state *cli)
{
    cli->output_blocked = true;
    stopped = 1;
}

static void flush_output(struct cli_state *cli)
{
    if (fflush(stdout) == EOF || ferror(stdout))
        output_failed(cli);
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void send_record(struct cli_state *cli, const char *record, size_t size)
{
    if (cli->output_blocked)
        return;
    /* A reader may be healthy even though a terminal JSON record is larger
       than the whole pipe. Keep ownership of the record until it drains or
       this one absolute deadline expires, including signals and short writes. */
    int64_t start = monotonic_ms();
    int64_t deadline = start + 50;
    while (size && start >= 0) {
        ssize_t sent = write(STDOUT_FILENO, record, size);
        const int error = sent < 0 ? errno : 0;
        if (sent > 0) {
            size -= (size_t)sent;
            record += sent;
            if (!size)
                return;
        } else if (!sent || (error != EINTR && error != EAGAIN && error != EWOULDBLOCK)) {
            break;
        }
        int64_t now = monotonic_ms();
        if (now < 0 || now >= deadline)
            break;
        if (sent < 0 && error != EINTR) {
            struct pollfd channel = {.fd = STDOUT_FILENO, .events = POLLOUT};
            int ready = poll(&channel, 1, (int)(deadline - now));
            if (ready == 0 || (ready < 0 && errno != EINTR) ||
                (channel.revents & (POLLERR | POLLHUP | POLLNVAL)))
                break;
        }
    }
    if (size)
        output_failed(cli);
}

static void stream_sample(const struct stress_sample *sample, void *context)
{
    struct cli_state *cli = context;
    if (cli->output_blocked)
        return;
    if (!cli->controlled) {
        write_sample(stdout, cli->config, sample);
        flush_output(cli);
        return;
    }
    char *record = NULL;
    size_t size = 0;
    FILE *buffer = open_memstream(&record, &size);
    if (buffer) {
        write_sample(buffer, cli->config, sample);
        bool failed = ferror(buffer);
        if (fclose(buffer) == 0 && !failed)
            send_record(cli, record, size);
        else
            output_failed(cli);
    } else {
        output_failed(cli);
    }
    free(record);
}

static int usage(FILE *file, int exit_code)
{
    fputs("Usage: brook-glass-stress --describe\n"
          "       brook-glass-stress --headless [--preset calm|busy|storm|beyond-limits]\n"
          "       [--duration seconds] [--json path|-] [--stream [--control]]\n"
          "       [--cpu percent] [--threads total] [--processes count] [--wakeups count]\n"
          "       [--mix percent] [--memory-mib count] [--priority equal|mostly-normal|wide-spread]\n", file);
    return exit_code;
}

static int parse_number(const char *value, unsigned *result)
{
    if (*value < '0' || *value > '9')
        return -1;
    errno = 0;
    char *end;
    unsigned long number = strtoul(value, &end, 10);
    if (errno || *end || number > 1000000)
        return -1;
    *result = (unsigned)number;
    return 0;
}

static bool parse_update(const char *line, unsigned revision, struct stress_live_update *update)
{
    if (strncmp(line, "SET ", 4) != 0) return false;
    line += 4;
    unsigned fields[4];
    const unsigned limits[] = {UINT_MAX, 100, 10000, 100};
    for (unsigned i = 0; i < 4; ++i) {
        if (*line < '0' || *line > '9') return false;
        char *end;
        errno = 0;
        unsigned long n = strtoul(line, &end, 10);
        if (errno || n > limits[i] || *end != (i == 3 ? '\0' : ' ')) return false;
        fields[i] = (unsigned)n;
        if (i < 3) line = end + 1;
    }
    if (fields[0] <= revision) return false;
    *update = (struct stress_live_update){fields[0], fields[1], fields[2], fields[3]};
    return true;
}

static int take_update(void *opaque, struct stress_live_update *update)
{
    struct cli_state *cli = opaque;
    /* Bound work per pass even if a broken controller never sends a newline. */
    for (unsigned i = 0; i < sizeof(cli->command); ++i) {
        char ch;
        ssize_t got = read(STDIN_FILENO, &ch, 1);
        if (got < 0 && (errno == EAGAIN || errno == EINTR))
            return 0;
        if (got <= 0)
            return -1;
        if (ch == '\n') {
            cli->command[cli->used] = '\0';
            bool valid = !cli->discard && parse_update(cli->command, cli->revision, update);
            cli->used = 0;
            cli->discard = false;
            if (valid) {
                cli->revision = update->id;
                return 1;
            }
            const char invalid[] = "{\"control\":\"invalid\"}\n";
            send_record(cli, invalid, sizeof(invalid) - 1);
            return 0;
        }
        if (ch == '\0' || cli->used == sizeof(cli->command) - 1)
            cli->discard = true;
        if (!cli->discard)
            cli->command[cli->used++] = ch;
    }
    return 0;
}

static bool controller_closed(void *opaque)
{
    (void)opaque;
    struct pollfd channel = {.fd = STDIN_FILENO, .events = POLLIN};
    return poll(&channel, 1, 0) > 0 && (channel.revents & (POLLHUP | POLLERR | POLLNVAL));
}

static void update_applied(void *opaque, const struct stress_live_update *update)
{
    struct cli_state *cli = opaque;
    char record[160];
    int length = snprintf(record, sizeof(record), "{\"control\":\"applied\",\"id\":%u,\"cpu_percent\":%u,"
                          "\"wakes_per_thread_s\":%u,\"interactive_percent\":%u}\n",
                          update->id, update->cpu_percent, update->wakes_per_second, update->interactive_percent);
    if (length > 0 && (size_t)length < sizeof(record))
        send_record(cli, record, (size_t)length);
    else
        output_failed(cli);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0)
        return usage(stdout, 0);
    if (argc == 2 && strcmp(argv[1], "--describe") == 0)
        return describe();
    if (argc < 2 || strcmp(argv[1], "--headless") != 0)
        return usage(stderr, 2);

    unsigned cpus = stress_cpu_count();
    const char *preset = "calm", *json = "-", *priority = NULL;
    bool stream = false, controlled = false;
    struct stress_config override = {0};
    const char *flags[] = {"--cpu", "--threads", "--wakeups", "--mix", "--memory-mib", "--duration", "--processes"};
    unsigned *values[] = {&override.cpu_percent, &override.workers, &override.wakes_per_second,
                          &override.interactive_percent, &override.memory_mib, &override.duration_sec,
                          &override.processes};
    unsigned present = 0;
    for (int i = 2; i < argc; ++i) {
        const char *flag = argv[i];
        if (strcmp(flag, "--stream") == 0) {
            stream = true;
            continue;
        }
        if (strcmp(flag, "--control") == 0) {
            controlled = true;
            continue;
        }
        if (++i >= argc)
            return usage(stderr, 2);
        if (strcmp(flag, "--preset") == 0)
            preset = argv[i];
        else if (strcmp(flag, "--json") == 0)
            json = argv[i];
        else if (strcmp(flag, "--priority") == 0)
            priority = argv[i];
        else {
            unsigned j = 0;
            while (j < sizeof(values) / sizeof(*values) && strcmp(flag, flags[j]) != 0)
                ++j;
            if (j == sizeof(values) / sizeof(*values) || parse_number(argv[i], values[j]))
                return usage(stderr, 2);
            present |= 1u << j;
        }
    }
    if (controlled && !stream)
        return usage(stderr, 2);
    struct stress_config config;
    if (stress_preset(preset, cpus, &config) || (priority && stress_priority_parse(priority, &config.priority)))
        return usage(stderr, 2);
    unsigned *settings[] = {&config.cpu_percent, &config.workers, &config.wakes_per_second,
                            &config.interactive_percent, &config.memory_mib, &config.duration_sec, &config.processes};
    for (unsigned i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        if (present & (1u << i))
            *settings[i] = *values[i];
    }
    char error[128];
    if (stress_validate(&config, cpus, stress_available_memory(), error, sizeof(error))) {
        fprintf(stderr, "brook-glass-stress: %s\n", error);
        return 2;
    }

    struct sigaction action = {.sa_handler = request_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL)) {
        perror("brook-glass-stress: signal handling");
        return 1;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("brook-glass-stress: signal handling");
        return 1;
    }
    if (controlled) {
        const int channels[] = { STDIN_FILENO, STDOUT_FILENO };
        for (unsigned i = 0; i < sizeof(channels) / sizeof(*channels); ++i) {
            int fd = channels[i], flags = fcntl(fd, F_GETFL);
            if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                perror("brook-glass-stress: control pipe");
                return 1;
            }
        }
    }
    FILE *file = strcmp(json, "-") == 0 ? stdout : fopen(json, "w");
    if (!file) {
        perror(json);
        return 1;
    }
    struct stress_sample sample;
    const struct stress_control control = {
        .take = take_update, .applied = update_applied, .closed = controller_closed,
    };
    struct cli_state cli = {.config = &config, .controlled = controlled};
    int status = stress_run_controlled(&config, &stopped, stream ? stream_sample : NULL,
                                       &cli, &sample, controlled ? &control : NULL);
    if (status < 0)
        perror("brook-glass-stress");
    if (controlled && cli.output_blocked) {
        sample.reason = "output-backpressure";
        fprintf(stderr, "brook-glass-stress: controller did not drain output; workers stopped\n");
        if (!status) status = 1;
    }
    if ((!stream || file != stdout || status < 0) && (file != stdout || !cli.output_blocked))
        write_sample(file, &config, &sample);
    bool write_error = ferror(file);
    if (file == stdout) {
        if (fflush(file) == EOF)
            write_error = true;
    } else if (fclose(file) != 0) {
        write_error = true;
    }
    if (write_error)
        fprintf(stderr, "brook-glass-stress: could not write results\n");
    return status != 0 || write_error;
}
