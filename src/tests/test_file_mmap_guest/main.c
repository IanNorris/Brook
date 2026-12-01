#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { max_workers = 8, page_size = 4096, other_files = 32 };
static const uint64_t file_size = 16ULL << 30;
static pthread_barrier_t start;
static atomic_uint finished;
static int file, touch, mixed_protect;
static unsigned iterations, workers, max_pages;
static struct worker {
    atomic_int tid;
    char wchan[64];
    unsigned slot;
    uint64_t total_ns[4], slow[4];
} work[max_workers];

static void fail(const char *step) {
    printf("MMAP_FAIL %s errno=%d\n", step, errno);
    fflush(stdout);
    _Exit(1);
}

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) fail("clock_gettime");
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static unsigned char expected(uint64_t page) {
    return page == 0 ? 'M' : page == (12ULL << 18) ? 'D' : 0;
}

static void *run_worker(void *arg) {
    struct worker *worker = arg;
    int tid = gettid();
    snprintf(worker->wchan, sizeof(worker->wchan), "/proc/%d/wchan", tid);
    atomic_store(&worker->tid, tid);
    pthread_barrier_wait(&start);
    uint32_t random = worker->slot + 12345;
    for (unsigned i = 0; i < iterations; ++i) {
        if (worker->slot == 0 && i && i % 25000 == 0) {
            printf("MMAP_PROGRESS first_worker=%u\n", i);
            fflush(stdout);
        }
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        const unsigned pages = max_pages == 1 ? 1 : 2 + (random >> 20) % (max_pages - 1);
        const uint64_t page = random % (file_size / page_size - pages + 1);
        const size_t length = pages * page_size;
        const int anonymous = mixed_protect && (i & 1);
        const int prot = anonymous ? PROT_READ | PROT_WRITE : PROT_READ;
        const int flags = MAP_PRIVATE | (anonymous ? MAP_ANONYMOUS : 0);
        uint64_t begin = now();
        volatile unsigned char *data = mmap(NULL, length, prot, flags,
                                            anonymous ? -1 : file, anonymous ? 0 : page * page_size);
        if (data == MAP_FAILED) fail("mmap");
        uint64_t mapped = now();
        if (mixed_protect && (mprotect((void *)data, length, PROT_NONE) ||
                              mprotect((void *)data, length, prot))) fail("mprotect");
        uint64_t protected = now();
        if (touch) {
            if (anonymous) {
                if (*data || data[length - 1]) fail("anonymous zero fill");
                data[length - 1] = 7;
                if (data[length - 1] != 7) fail("anonymous writable");
            } else if (*data != expected(page) || data[length - page_size] != expected(page + pages - 1))
                fail("data");
        }
        uint64_t accessed = now();
        if (munmap((void *)data, length)) fail("munmap");
        const uint64_t phases[] = {mapped - begin, accessed - protected, now() - accessed, protected - mapped};
        for (unsigned j = 0; j < sizeof(phases) / sizeof(*phases); ++j) {
            worker->total_ns[j] += phases[j];
            worker->slow[j] += phases[j] >= 1000000;
        }
    }
    atomic_store(&worker->tid, 0);
    atomic_fetch_add(&finished, 1);
    return NULL;
}

struct remap_probe {
    volatile unsigned char *data;
    atomic_uint phase;
};

static void wait_phase(struct remap_probe *probe, unsigned phase) {
    while (atomic_load(&probe->phase) != phase) __asm__ volatile("pause");
}

static void *check_remap(void *arg) {
    struct remap_probe *probe = arg;
    for (unsigned cycle = 0; cycle < 64; ++cycle) {
        const unsigned phase = 4 * cycle;
        wait_phase(probe, phase);
        if (*probe->data != 'M') fail("remap_before");
        atomic_store(&probe->phase, phase + 1);
        wait_phase(probe, phase + 2);
        if (*probe->data != 'D') fail("remap_stale_tlb");
        atomic_store(&probe->phase, phase + 3);
    }
    return NULL;
}

static void verify_remap(void) {
    struct remap_probe probe = {0};
    probe.data = mmap(NULL, page_size, PROT_READ, MAP_PRIVATE, file, 0);
    if (probe.data == MAP_FAILED) fail("remap_initial");
    pthread_t reader;
    if (pthread_create(&reader, NULL, check_remap, &probe)) fail("remap_thread");
    for (unsigned cycle = 0; cycle < 64; ++cycle) {
        const unsigned phase = 4 * cycle;
        wait_phase(&probe, phase + 1);
        if (munmap((void *)probe.data, page_size)) fail("remap_unmap");
        if (mmap((void *)probe.data, page_size, PROT_READ, MAP_PRIVATE | MAP_FIXED,
                 file, 12ULL << 30) != probe.data) fail("remap_deep");
        atomic_store(&probe.phase, phase + 2);
        wait_phase(&probe, phase + 3);
        if (mmap((void *)probe.data, page_size, PROT_READ, MAP_PRIVATE | MAP_FIXED,
                 file, 0) != probe.data) fail("remap_first");
        atomic_store(&probe.phase, phase + 4);
    }
    pthread_join(reader, NULL);
    if (munmap((void *)probe.data, page_size)) fail("remap_cleanup");
    puts("MMAP_REMAP_PASS cycles=64");
}

int main(int argc, char **argv) {
    if (argc != 6 && argc != 7) fail("usage");
    workers = strtoul(argv[1], NULL, 10);
    iterations = strtoul(argv[2], NULL, 10);
    touch = atoi(argv[3]);
    max_pages = strtoul(argv[4], NULL, 10);
    mixed_protect = argc == 7 && atoi(argv[6]);
    if (!workers || workers > max_workers || !iterations || !max_pages || max_pages > 32)
        fail("arguments");
    file = open("/mmapdata/ASSET.PAK", O_RDONLY);
    struct stat st;
    if (file < 0 || fstat(file, &st) || (uint64_t)st.st_size != file_size) fail("fixture");
    volatile unsigned char *first = mmap(NULL, page_size, PROT_READ, MAP_PRIVATE | MAP_POPULATE, file, 0);
    if (first == MAP_FAILED || *first != 'M' || munmap((void *)first, page_size)) fail("populate");
    volatile unsigned char *deep = mmap(NULL, page_size, PROT_READ, MAP_PRIVATE, file, 12ULL << 30);
    if (deep == MAP_FAILED || *deep != 'D' || munmap((void *)deep, page_size)) fail("deep_offset");
    if (atoi(argv[5])) verify_remap();
    void *other[other_files];
    if (mixed_protect) for (unsigned i = 0; i < other_files; ++i) {
        char path[48];
        snprintf(path, sizeof(path), "/mmapdata/OTHER-%02u.PAK", i);
        int fd = open(path, O_RDONLY);
        if (fd < 0) fail("open unrelated file");
        other[i] = mmap(NULL, page_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (other[i] == MAP_FAILED) fail("map unrelated file");
        close(fd);
    }
    printf("MMAP_START workers=%u iterations=%u touch=%d max_pages=%u\n", workers, iterations, touch, max_pages);
    fflush(stdout);
    pthread_t threads[max_workers];
    if (pthread_barrier_init(&start, NULL, workers + 1)) fail("barrier");
    for (unsigned i = 0; i < workers; ++i) {
        work[i].slot = i;
        if (pthread_create(&threads[i], NULL, run_worker, &work[i])) fail("pthread_create");
    }
    uint64_t samples = 0, blocked = 0, unlisted = 0;
    struct wait_site { char text[128]; uint64_t count; } waits[16] = {0};
    uint64_t began = now();
    pthread_barrier_wait(&start);
    while (atomic_load(&finished) < workers) {
        static const struct timespec interval = {.tv_nsec = 10000000};
        for (unsigned i = 0; i < workers; ++i) {
            if (!atomic_load(&work[i].tid)) continue;
            char line[128];
            int fd = open(work[i].wchan, O_RDONLY);
            if (fd < 0) continue;
            ssize_t count = read(fd, line, sizeof(line) - 1);
            close(fd);
            if (count <= 0) continue;
            line[count] = 0;
            ++samples;
            if (line[0] != '0') {
                ++blocked;
                unsigned j = 0;
                while (j < sizeof(waits) / sizeof(*waits) && waits[j].count &&
                       strcmp(waits[j].text, line) != 0) ++j;
                if (j == sizeof(waits) / sizeof(*waits)) ++unlisted;
                else {
                    if (!waits[j].count) memcpy(waits[j].text, line, count + 1);
                    ++waits[j].count;
                }
            }
        }
        nanosleep(&interval, NULL);
    }
    for (unsigned i = 0; i < workers; ++i) pthread_join(threads[i], NULL);
    uint64_t elapsed = now() - began;
    uint64_t total_ns[4] = {0}, slow[4] = {0};
    for (unsigned i = 0; i < workers; ++i)
        for (unsigned phase = 0; phase < 4; ++phase) {
            total_ns[phase] += work[i].total_ns[phase];
            slow[phase] += work[i].slow[phase];
        }
    uint64_t ops = (uint64_t)workers * iterations;
    printf("MMAP_RESULT ops=%" PRIu64 " elapsed_ms=%" PRIu64 " ops_per_s=%" PRIu64
           " wchan_samples=%" PRIu64 " blocked_samples=%" PRIu64 "\n",
           ops, elapsed / 1000000, ops * 1000000000 / elapsed, samples, blocked);
    printf("MMAP_PHASE mean_ns_map=%" PRIu64 " mean_ns_touch=%" PRIu64 " mean_ns_unmap=%" PRIu64
           " map_ge_1ms=%" PRIu64 " touch_ge_1ms=%" PRIu64 " unmap_ge_1ms=%" PRIu64 "\n",
           total_ns[0] / ops, total_ns[1] / ops, total_ns[2] / ops, slow[0], slow[1], slow[2]);
    for (unsigned i = 0; i < sizeof(waits) / sizeof(*waits) && waits[i].count; ++i)
        printf("MMAP_WAIT samples=%" PRIu64 " site=%s\n", waits[i].count, waits[i].text);
    if (unlisted) printf("MMAP_WAIT unlisted=%" PRIu64 "\n", unlisted);
    if (mixed_protect) {
        printf("MMAP_PROTECT mean_ns_pair=%" PRIu64 " pair_ge_1ms=%" PRIu64 " unrelated_files=%u\n",
               total_ns[3] / ops, slow[3], other_files);
        for (unsigned i = 0; i < other_files; ++i)
            if (munmap(other[i], page_size)) fail("unmap unrelated file");
    }
    puts("MMAP_QEMU_PASS");
    fflush(stdout);
    return 0;
}
