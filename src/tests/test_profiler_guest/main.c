#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int verify_profile(const char *directory, int frame)
{
    DIR *dir = opendir(directory);
    if (!dir) return 0;
    int complete = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "PROF_", 5) != 0) continue;
        char path[512];
        int n = snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        if (n < 0 || n >= (int)sizeof(path)) continue;
        FILE *file = fopen(path, "r");
        if (!file) continue;
        char line[512];
        unsigned cpus = 0, start_tick = 0, period_ms = 0;
        unsigned events = 0, reported = 0, dropped = 0, samples = 0;
        int high_cpu = 0, end = 0, frame_clock = 0;
        if (fgets(line, sizeof(line), file))
            (void)sscanf(line, "PROF_BEGIN %u %u %u", &cpus, &start_tick, &period_ms);
        while (fgets(line, sizeof(line), file)) {
            unsigned cpu = 0, kind = 0;
            unsigned long long timestamp = 0;
            if (strncmp(line, "FRAME_CLOCK ", 12) == 0) frame_clock = 1;
            if (sscanf(line, "P %*u %*x %u", &cpu) == 1) {
                ++samples;
                ++events;
                if (cpu >= 10 && cpu < cpus) high_cpu = 1;
            } else if (sscanf(line, "CS %*u %u", &cpu) == 1) {
                ++events;
                if (cpu >= 10 && cpu < cpus) high_cpu = 1;
            } else if (sscanf(line, "T %llx %u %u", &timestamp, &cpu, &kind) == 3) {
                ++events;
                if (kind == 4) ++samples;
            }
            if (sscanf(line, "PROF_END %u %u", &reported, &dropped) == 2) end = 1;
        }
        fclose(file);
        if (end && cpus == 12 && period_ms == 1 && samples &&
            events == reported && (frame ? frame_clock : high_cpu)) {
            printf("%s uid=%u cpus=%u events=%u dropped=%u samples=%u period_ms=%u\n",
                   frame ? "PROFILE_FRAME_GUEST_PASS" : "PROFILE_GUEST_PASS",
                   (unsigned)getuid(), cpus, events, dropped, samples, period_ms);
            complete = 1;
            break;
        }
    }
    closedir(dir);
    return complete;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getuid() != 1000 || mkdir("/tmp/prof-proof", 0777) != 0 ||
        mkdir("/tmp/prof-frame", 0777) != 0) return 1;
    int frame_done = 0;
    printf("PROFILE_GUEST_READY tid=%d\n", getpid());
    for (int attempt = 0; attempt < 400; ++attempt) {
        // Keep executing but also allow the profiler and network tasks to run.
        struct timespec start, now, delay = {.tv_nsec = 5000000};
        clock_gettime(CLOCK_MONOTONIC, &start);
        do {
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while ((now.tv_sec - start.tv_sec) * 1000 +
                 (now.tv_nsec - start.tv_nsec) / 1000000 < 20);
        if (!frame_done) frame_done = verify_profile("/tmp/prof-frame", 1);
        if (verify_profile("/tmp/prof-proof", 0)) {
            // Stay alive a little longer for the sample and stale ID controls.
            sleep(4);
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    puts("PROFILE_GUEST_FAIL");
    return 2;
}
