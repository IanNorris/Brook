#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pid_t worker_tid;
static bool finished;
static unsigned failures;

static void check(bool passed, const char *description)
{
    if (!passed) {
        fprintf(stderr, "PROC_TASK_FAIL %s (errno=%d)\n", description, errno);
        ++failures;
    }
}

static void *worker(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock);
    worker_tid = gettid();
    pthread_cond_signal(&ready);
    while (!finished)
        pthread_cond_wait(&ready, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

struct identity {
    unsigned pid;
    unsigned tgid;
    unsigned long incarnation;
};

static struct identity read_status(const char *path)
{
    struct identity identity = {0};
    FILE *file = fopen(path, "r");
    if (!file) {
        check(false, path);
        return identity;
    }
    char line[256];
    while (fgets(line, sizeof(line), file)) {
        unsigned value;
        unsigned long incarnation;
        if (sscanf(line, "Pid: %u", &value) == 1)
            identity.pid = value;
        else if (sscanf(line, "Tgid: %u", &value) == 1)
            identity.tgid = value;
        else if (sscanf(line, "BrookIncarnation: %lu", &incarnation) == 1)
            identity.incarnation = incarnation;
    }
    fclose(file);
    return identity;
}

int main(int argc, char **argv)
{
    const bool linux_control = argc > 1 && strcmp(argv[1], "--linux-control") == 0;
    int barrier[2];
    if (pipe(barrier) != 0) {
        check(false, "foreign-process barrier");
        return 1;
    }
    pid_t child = fork();
    if (child == 0) {
        char byte;
        close(barrier[1]);
        const ssize_t consumed = read(barrier[0], &byte, sizeof(byte));
        _exit(consumed == 0 ? 0 : 1);
    }
    if (child < 0) {
        check(false, "fork foreign process");
        return 1;
    }
    close(barrier[0]);

    pthread_t thread;
    const int create = pthread_create(&thread, NULL, worker, NULL);
    if (create != 0) {
        errno = create;
        check(false, "create live group member");
        close(barrier[1]);
        waitpid(child, NULL, 0);
        return 1;
    }
    pthread_mutex_lock(&lock);
    while (!worker_tid)
        pthread_cond_wait(&ready, &lock);
    pthread_mutex_unlock(&lock);

    const pid_t leader = getpid();
    char path[96];
    struct stat st;
    snprintf(path, sizeof(path), "/proc/%d/task/%d", leader, worker_tid);
    check(stat(path, &st) == 0 && S_ISDIR(st.st_mode), "member resolves under its leader");
    snprintf(path, sizeof(path), "/proc/%d/task/%d", child, worker_tid);
    check(stat(path, &st) < 0 && errno == ENOENT, "foreign leader rejects task path");
    snprintf(path, sizeof(path), "/proc/%d/task", child);
    int tasks = open(path, O_RDONLY | O_DIRECTORY);
    if (tasks >= 0) {
        snprintf(path, sizeof(path), "%d/status", worker_tid);
        const int fd = openat(tasks, path, O_RDONLY);
        check(fd < 0 && errno == ENOENT, "foreign task directory rejects relative lookup");
        if (fd >= 0)
            close(fd);
        close(tasks);
    } else {
        check(false, "open live foreign task directory");
    }

    unsigned leader_entries = 0, aliases = 0;
    DIR *root = opendir("/proc");
    if (root) {
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(root);
            if (!entry) {
                check(errno == 0, "enumerate /proc");
                break;
            }
            char *end;
            const long pid = strtol(entry->d_name, &end, 10);
            if (*end || pid <= 0)
                continue;
            snprintf(path, sizeof(path), "/proc/%ld/task/%d", pid, worker_tid);
            if (stat(path, &st) == 0) {
                if (pid == leader)
                    ++leader_entries;
                else
                    ++aliases;
            }
        }
        closedir(root);
    } else {
        check(false, "open /proc");
    }
    printf("PROC_TASK_ENUM leader_entries=%u duplicate_group_aliases=%u\n", leader_entries, aliases);
    check(leader_entries == 1 && aliases == 0, "proc root lists the thread group once");

    const struct identity self = read_status("/proc/self/status");
    const struct identity thread_self = read_status("/proc/thread-self/status");
    snprintf(path, sizeof(path), "/proc/%d/task/%d/status", leader, worker_tid);
    const struct identity member = read_status(path);
    snprintf(path, sizeof(path), "/proc/%d/status", worker_tid);
    const struct identity direct = read_status(path);
    check(self.pid == (unsigned)leader && self.tgid == (unsigned)leader, "leader status");
    check(thread_self.pid == self.pid && thread_self.tgid == self.tgid, "thread-self status alias");
    check(member.pid == (unsigned)worker_tid && member.tgid == (unsigned)leader, "task status");
    check(direct.pid == member.pid && direct.tgid == member.tgid, "direct TID status alias");
    if (!linux_control) {
        check(self.incarnation && member.incarnation && self.incarnation != member.incarnation,
              "each task reports a distinct nonzero incarnation");
        check(self.incarnation == thread_self.incarnation && member.incarnation == direct.incarnation,
              "aliases agree on incarnation");
    }

    pthread_mutex_lock(&lock);
    finished = true;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
    check(pthread_join(thread, NULL) == 0, "join worker");
    close(barrier[1]);
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "reap unrelated child");
    puts(failures ? "PROC_TASK_IDENTITY_ERROR" : "PROC_TASK_IDENTITY_PASS");
    return failures ? 1 : 0;
}
