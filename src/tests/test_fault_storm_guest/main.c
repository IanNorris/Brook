// Segfault storm: a process that takes handled SIGSEGVs as fast as it can from
// several threads while a sibling thread unmaps memory (TLB shootdowns at the
// faulting CPUs), then a crash loop of processes that die of unhandled faults.
// A heartbeat thread in the parent measures how late its 1 ms sleeps return.
//
// The kernel used to write a forensic dump to the UART with interrupts off for
// every one of these faults. Driven by scripts/test_fault_storm_qemu.py.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { Faulters = 3, StormMs = 3500, FatalChildren = 60, FatalBatch = 6, HeartbeatLimitMs = 100 };

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void fail(const char *step)
{
    dprintf(STDOUT_FILENO, "STORM_FAIL %s\n", step);
    _exit(99);
}

// ---- heartbeat (parent) ----------------------------------------------------
static atomic_ullong heartbeatMaxNs, heartbeatSamples;
static atomic_int heartbeatStop;

static void *heartbeat(void *unused)
{
    (void)unused;
    uint64_t previous = now_ns();
    while (!atomic_load(&heartbeatStop)) {
        const struct timespec nap = {.tv_nsec = 1000000};
        nanosleep(&nap, NULL);
        const uint64_t t = now_ns(), gap = t - previous;
        previous = t;
        if (gap > atomic_load(&heartbeatMaxNs)) atomic_store(&heartbeatMaxNs, gap);
        atomic_fetch_add(&heartbeatSamples, 1);
    }
    return NULL;
}

// ---- handled storm (child) -------------------------------------------------
static atomic_ullong handledFaults, unmapMaxNs, unmaps;
static uint64_t stormDeadline;

// The JIT / GC write-barrier pattern: open the page and retry the instruction.
static void open_page(int signal, siginfo_t *info, void *context)
{
    (void)signal; (void)context;
    if (mprotect((void *)((uintptr_t)info->si_addr & ~(uintptr_t)4095), 4096, PROT_READ | PROT_WRITE))
        _exit(97);
    atomic_fetch_add(&handledFaults, 1);
}

static void *faulter(void *unused)
{
    (void)unused;
    volatile unsigned char *page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) fail("faulter map");
    while (now_ns() < stormDeadline) {
        page[0] = 1;                                         // SIGSEGV, handled
        if (mprotect((void *)page, 4096, PROT_NONE)) fail("faulter protect"); // shootdown
    }
    return NULL;
}

static void *mapper(void *unused)
{
    (void)unused;
    while (now_ns() < stormDeadline) {
        unsigned char *block = mmap(NULL, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (block == MAP_FAILED) fail("mapper map");
        for (int i = 0; i < 16; ++i) block[i * 4096] = 1;
        const uint64_t start = now_ns();
        if (munmap(block, 16 * 4096)) fail("mapper unmap");
        const uint64_t took = now_ns() - start;
        if (took > atomic_load(&unmapMaxNs)) atomic_store(&unmapMaxNs, took);
        atomic_fetch_add(&unmaps, 1);
    }
    return NULL;
}

static void handled_storm(void)
{
    struct sigaction action = {.sa_sigaction = open_page, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) fail("sigaction");
    const uint64_t start = now_ns();
    stormDeadline = start + (uint64_t)StormMs * 1000000u;
    pthread_t threads[Faulters + 1];
    for (int i = 0; i < Faulters; ++i)
        if (pthread_create(&threads[i], NULL, faulter, NULL)) fail("faulter thread");
    if (pthread_create(&threads[Faulters], NULL, mapper, NULL)) fail("mapper thread");
    for (int i = 0; i <= Faulters; ++i) pthread_join(threads[i], NULL);
    dprintf(STDOUT_FILENO, "STORM_HANDLED pid=%d faults=%llu elapsed_ms=%llu unmaps=%llu unmap_max_us=%llu\n",
            getpid(), (unsigned long long)atomic_load(&handledFaults),
            (unsigned long long)((now_ns() - start) / 1000000u), (unsigned long long)atomic_load(&unmaps),
            (unsigned long long)(atomic_load(&unmapMaxNs) / 1000u));
    if (atomic_load(&handledFaults) < 200) fail("too few handled faults");
}

// ---- fatal crash loop ------------------------------------------------------
static void *spin(void *unused)
{
    (void)unused;
    for (;;) {
        void *block = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (block != MAP_FAILED) { *(volatile char *)block = 1; munmap(block, 4096); }
    }
    return NULL;
}

static void wild(void)
{
    __asm__ volatile("movq $8, %%rax; movl $1, (%%rax)" ::: "rax", "memory");
}

static void *wild_write(void *unused)
{
    (void)unused;
    wild();
    return NULL;
}

static void die(int kind)
{
    pthread_t thread;
    switch (kind) {
        case 0: wild(); break;                                 // #PF, no handler
        case 1: __asm__ volatile("ud2"); break;                // #UD
        case 2: __asm__ volatile("int3"); break;               // #BP (legacy exception path)
        default:                                               // a worker faults under sibling churn
            if (pthread_create(&thread, NULL, spin, NULL) || pthread_create(&thread, NULL, wild_write, NULL))
                _exit(96);
            for (;;) pause();
    }
    _exit(98);
}

static int expected_signal(int kind) { return kind == 1 ? SIGILL : kind == 2 ? SIGTRAP : SIGSEGV; }

static void fatal_storm(void)
{
    const uint64_t start = now_ns();
    for (int base = 0; base < FatalChildren; base += FatalBatch) {
        pid_t pids[FatalBatch];
        for (int i = 0; i < FatalBatch; ++i) {
            pids[i] = fork();
            if (pids[i] < 0) fail("fork");
            if (!pids[i]) die((base + i) % 4);
        }
        for (int i = 0; i < FatalBatch; ++i) {
            int status;
            if (waitpid(pids[i], &status, 0) != pids[i]) fail("waitpid");
            if (!WIFSIGNALED(status) || WTERMSIG(status) != expected_signal((base + i) % 4)) fail("fatal status");
            dprintf(STDOUT_FILENO, "STORM_FATAL_CHILD pid=%d sig=%d\n", pids[i], WTERMSIG(status));
        }
    }
    dprintf(STDOUT_FILENO, "STORM_FATAL children=%d elapsed_ms=%llu\n", FatalChildren,
            (unsigned long long)((now_ns() - start) / 1000000u));
}

int main(void)
{
    dprintf(STDOUT_FILENO, "STORM_BEGIN cpus=%ld\n", sysconf(_SC_NPROCESSORS_ONLN));
    pthread_t beat;
    if (pthread_create(&beat, NULL, heartbeat, NULL)) fail("heartbeat thread");

    const pid_t storm = fork();
    if (storm < 0) fail("fork storm");
    if (!storm) { handled_storm(); _exit(0); }
    int status;
    if (waitpid(storm, &status, 0) != storm || !WIFEXITED(status) || WEXITSTATUS(status)) fail("handled storm");

    fatal_storm();

    atomic_store(&heartbeatStop, 1);
    pthread_join(beat, NULL);
    const unsigned long long maxUs = atomic_load(&heartbeatMaxNs) / 1000u;
    dprintf(STDOUT_FILENO, "STORM_HEARTBEAT max_gap_us=%llu samples=%llu limit_ms=%d\n", maxUs,
            (unsigned long long)atomic_load(&heartbeatSamples), HeartbeatLimitMs);
    if (maxUs > (unsigned long long)HeartbeatLimitMs * 1000u) fail("heartbeat gap");
    // Let the kernel's fault-log worker and the deferred serial drain finish.
    sleep(3);
    dprintf(STDOUT_FILENO, "STORM_PASS\n");
    return 0;
}
