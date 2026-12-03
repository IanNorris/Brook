#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>

struct proc_stat {
    uint64_t switches;
    unsigned runnable;
    unsigned blocked;
};

static struct proc_stat sample(void)
{
    struct proc_stat stats = {0};
    unsigned found = 0;
    char line[512];
    FILE *file = fopen("/proc/stat", "r");
    assert(file);
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "ctxt %" SCNu64, &stats.switches) == 1) found |= 1;
        if (sscanf(line, "procs_running %u", &stats.runnable) == 1) found |= 2;
        if (sscanf(line, "procs_blocked %u", &stats.blocked) == 1) found |= 4;
    }
    assert(fclose(file) == 0);
    assert(found == 7 && stats.runnable > 0);
    return stats;
}

static void print_stats(const char *phase, struct proc_stat stats)
{
    printf("PROC_STAT %s ctxt=%" PRIu64 " runnable=%u blocked=%u\n", phase,
           stats.switches, stats.runnable, stats.blocked);
}

enum { workers = 6 };
static atomic_int blocking;
static int ready[2];
static int wake[2];

static void *worker(void *arg)
{
    (void)arg;
    assert(write(ready[1], "r", 1) == 1);
    while (!atomic_load_explicit(&blocking, memory_order_acquire))
        __asm__ volatile("pause");
    assert(write(ready[1], "s", 1) == 1);
    char received;
    assert(read(wake[0], &received, 1) == 1 && received == 'w');
    return NULL;
}

static void await_workers(char expected)
{
    for (unsigned i = 0; i < workers; ++i) {
        char value;
        assert(read(ready[0], &value, 1) == 1 && value == expected);
    }
}

static void run_cycle(void)
{
    const struct timespec settle = {0, 300000000};
    nanosleep(&settle, NULL);
    atomic_store_explicit(&blocking, 0, memory_order_release);
    struct proc_stat initial = sample();
    print_stats("initial", initial);
    assert(initial.blocked == 0); // RAM-only guest, no AHCI wait source.
    assert(pipe(ready) == 0 && pipe(wake) == 0);
    pthread_t threads[workers];
    for (unsigned i = 0; i < workers; ++i)
        assert(pthread_create(&threads[i], NULL, worker, NULL) == 0);
    await_workers('r');

    struct proc_stat busy = sample();
    print_stats("busy", busy);
    // Allow one background runnable task to come or go between samples.
    assert(busy.runnable >= workers + 1);
    assert(busy.runnable >= initial.runnable + workers - 1);
    assert(busy.switches > initial.switches && busy.blocked == 0);

    atomic_store_explicit(&blocking, 1, memory_order_release);
    await_workers('s');
    struct proc_stat sleeping = sample();
    for (unsigned i = 0; sleeping.runnable > busy.runnable - workers + 1 && i < 100; ++i) {
        const struct timespec nap = {0, 10000000};
        nanosleep(&nap, NULL);
        sleeping = sample();
    }
    print_stats("pipe-wait", sleeping);
    assert(sleeping.runnable <= busy.runnable - workers + 1);
    assert(sleeping.switches > busy.switches && sleeping.blocked == 0);

    assert(write(wake[1], "wwwwww", workers) == workers);
    for (unsigned i = 0; i < workers; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    struct proc_stat finished = sample();
    print_stats("finished", finished);
    assert(finished.switches > sleeping.switches && finished.blocked == 0);
    assert(close(ready[0]) == 0 && close(ready[1]) == 0);
    assert(close(wake[0]) == 0 && close(wake[1]) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    run_cycle();
    run_cycle();
    puts("PROC_STAT_PASS");
    return 0;
}
