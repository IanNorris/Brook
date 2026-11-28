#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int verify_profile(void)
{
    DIR *dir = opendir("/tmp/prof-proof");
    if (!dir) return 0;
    int complete = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "PROF_", 5) != 0) continue;
        char path[512];
        int n = snprintf(path, sizeof(path), "/tmp/prof-proof/%s", entry->d_name);
        if (n < 0 || n >= (int)sizeof(path)) continue;
        FILE *file = fopen(path, "r");
        if (!file) continue;
        char line[512];
        unsigned cpus = 0, events = 0, reported = 0, dropped = 0;
        int high_cpu = 0, end = 0;
        if (fgets(line, sizeof(line), file)) (void)sscanf(line, "PROF_BEGIN %u", &cpus);
        while (fgets(line, sizeof(line), file)) {
            unsigned cpu = 0;
            if (sscanf(line, "P %*u %*x %u", &cpu) == 1 ||
                sscanf(line, "CS %*u %u", &cpu) == 1) {
                ++events;
                if (cpu >= 10 && cpu < cpus) high_cpu = 1;
            }
            if (sscanf(line, "PROF_END %u %u", &reported, &dropped) == 2) end = 1;
        }
        fclose(file);
        if (end && cpus == 12 && events && events == reported && high_cpu) {
            printf("PROFILE_GUEST_PASS uid=%u cpus=%u events=%u dropped=%u\n",
                   (unsigned)getuid(), cpus, events, dropped);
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
    if (getuid() != 1000 || mkdir("/tmp/prof-proof", 0777) != 0) return 1;
    printf("PROFILE_GUEST_READY tid=%d\n", getpid());
    for (int attempt = 0; attempt < 400; ++attempt) {
        // Keep executing but also allow the profiler and network tasks to run.
        struct timespec start, now, delay = {.tv_nsec = 5000000};
        clock_gettime(CLOCK_MONOTONIC, &start);
        do {
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while ((now.tv_sec - start.tv_sec) * 1000 +
                 (now.tv_nsec - start.tv_nsec) / 1000000 < 20);
        if (verify_profile()) {
            // Stay alive a little longer for the sample and stale ID controls.
            sleep(4);
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    puts("PROFILE_GUEST_FAIL");
    return 2;
}
