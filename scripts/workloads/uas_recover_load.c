// Sustained capture-style write plus concurrent verifying reads on the USB
// system filesystem, for scripts/test_usb_uas_recover_qemu.py.
//   UASLOAD.ELF <dir> <assets MiB> <capture MiB>
// Every byte is a function of (file seed, offset), so both the guest readers
// and the host check verify content exactly.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { MiB = 1 << 20, SyncEveryMiB = 256, Readers = 2 };
static const uint64_t AssetsSeed = 0x41535345545321ull, CaptureSeed = 0x434150545552ull;
static uint64_t assets_bytes, capture_bytes;
static atomic_int writer_done;
static atomic_ullong read_bytes, read_requests;

static void require(int ok, const char *operation)
{
    if (ok) return;
    perror(operation);
    printf("UAS_LOAD_FAIL %s\n", operation);
    exit(1);
}

static double seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

static uint64_t word(uint64_t seed, uint64_t index)
{
    uint64_t x = seed ^ (index * 0x9e3779b97f4a7c15ull);
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static void fill(uint64_t *out, uint64_t seed, uint64_t offset, size_t bytes)
{
    for (size_t i = 0; i < bytes / 8; ++i) out[i] = word(seed, offset / 8 + i);
}

static void counters(const char *prefix)
{
    FILE *f = fopen("/proc/diskstats", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) printf("%s %s", prefix, line);
    fclose(f);
}

static void write_file(const char *path, uint64_t seed, uint64_t bytes, int report)
{
    uint64_t *chunk = malloc(MiB);
    require(chunk != NULL, "allocate write chunk");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    require(fd >= 0, "create file");
    double started = seconds();
    for (uint64_t at = 0; at < bytes; at += MiB) {
        fill(chunk, seed, at, MiB);
        require(write(fd, chunk, MiB) == MiB, "write chunk");
        if ((at / MiB + 1) % SyncEveryMiB == 0) {
            require(fsync(fd) == 0, "periodic fsync");
            if (report)
                printf("UAS_LOAD progress=%llu MiB seconds=%.1f reads=%llu MiB\n",
                       (unsigned long long)((at + MiB) / MiB), seconds() - started,
                       (unsigned long long)(atomic_load(&read_bytes) / MiB));
        }
    }
    require(fsync(fd) == 0 && close(fd) == 0, "final fsync");
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    require(dir >= 0 && fsync(dir) == 0 && close(dir) == 0, "fsync directory");
    free(chunk);
}

static int verify_range(int fd, uint64_t seed, uint64_t offset, uint64_t *got, uint64_t *want, size_t bytes)
{
    if (pread(fd, got, bytes, offset) != (ssize_t)bytes) return 0;
    fill(want, seed, offset, bytes);
    return memcmp(got, want, bytes) == 0;
}

static void *reader(void *arg)
{
    const uintptr_t id = (uintptr_t)arg;
    uint64_t *got = malloc(MiB), *want = malloc(MiB);
    require(got && want, "allocate reader buffers");
    int fd = open("assets.bin", O_RDONLY);
    require(fd >= 0, "open assets");
    uint64_t state = 0x1234567ull + id, sweep = id * (assets_bytes / Readers);
    while (!atomic_load(&writer_done)) {
        // Alternate a sequential sweep (scene load) with scattered 4 KiB-1 MiB reads.
        state = word(state, 1);
        uint64_t offset;
        size_t bytes;
        if (state & 1) {
            offset = sweep;
            bytes = MiB;
            sweep = (sweep + MiB) % assets_bytes;
        } else {
            bytes = (size_t)4096 << (state >> 8) % 9;
            offset = ((state >> 16) % (assets_bytes / 4096)) * 4096;
            if (offset + bytes > assets_bytes) offset = assets_bytes - bytes;
        }
        require(verify_range(fd, AssetsSeed, offset, got, want, bytes), "reader verification");
        atomic_fetch_add(&read_bytes, bytes);
        atomic_fetch_add(&read_requests, 1);
    }
    close(fd);
    free(got);
    free(want);
    return NULL;
}

// Host oracle: UASLOAD.ELF --verify assets|capture <bytes> < file
static int verify_stream(const char *which, uint64_t bytes)
{
    const uint64_t seed = !strcmp(which, "assets") ? AssetsSeed : CaptureSeed;
    uint64_t *got = malloc(MiB), *want = malloc(MiB);
    require(got && want, "allocate verify buffers");
    for (uint64_t at = 0; at < bytes;) {
        size_t have = 0;
        while (have < MiB) {
            ssize_t n = read(0, (char *)got + have, MiB - have);
            if (n <= 0) break;
            have += (size_t)n;
        }
        if (have != MiB) { printf("VERIFY_SHORT at=%llu\n", (unsigned long long)at); return 1; }
        fill(want, seed, at, MiB);
        if (memcmp(got, want, MiB)) { printf("VERIFY_MISMATCH at=%llu\n", (unsigned long long)at); return 1; }
        at += MiB;
    }
    char extra;
    if (read(0, &extra, 1) != 0) { puts("VERIFY_LONG"); return 1; }
    printf("VERIFY_OK %s bytes=%llu\n", which, (unsigned long long)bytes);
    return 0;
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc == 4 && !strcmp(argv[1], "--verify")) return verify_stream(argv[2], strtoull(argv[3], NULL, 10));
    require(argc == 4 && chdir(argv[1]) == 0, "load directory");
    assets_bytes = strtoull(argv[2], NULL, 10) * MiB;
    capture_bytes = strtoull(argv[3], NULL, 10) * MiB;
    require(assets_bytes >= 64ull * MiB && capture_bytes >= MiB, "sizes");
    counters("UAS_LOAD_DISKSTATS_START");
    double started = seconds();
    write_file("assets.bin", AssetsSeed, assets_bytes, 0);
    printf("UAS_LOAD assets_written MiB=%llu seconds=%.1f\n",
           (unsigned long long)(assets_bytes / MiB), seconds() - started);
    counters("UAS_LOAD_DISKSTATS_ASSETS");
    pthread_t threads[Readers];
    for (uintptr_t i = 0; i < Readers; ++i)
        require(pthread_create(&threads[i], NULL, reader, (void *)i) == 0, "start reader");
    started = seconds();
    write_file("capture.bin", CaptureSeed, capture_bytes, 1);
    const double elapsed = seconds() - started;
    atomic_store(&writer_done, 1);
    for (unsigned i = 0; i < Readers; ++i) pthread_join(threads[i], NULL);
    counters("UAS_LOAD_DISKSTATS_END");
    // Re-verify a spread of the capture through the filesystem.
    uint64_t *got = malloc(MiB), *want = malloc(MiB);
    int fd = open("capture.bin", O_RDONLY);
    require(fd >= 0 && got && want, "open capture");
    for (uint64_t at = 0; at < capture_bytes; at += 61 * MiB)
        require(verify_range(fd, CaptureSeed, at, got, want, MiB), "capture readback");
    close(fd);
    printf("UAS_LOAD_DONE capture_mib=%llu write_seconds=%.1f write_MiB_s=%.1f read_mib=%llu read_requests=%llu\n",
           (unsigned long long)(capture_bytes / MiB), elapsed, capture_bytes / (MiB * elapsed),
           (unsigned long long)(atomic_load(&read_bytes) / MiB), (unsigned long long)atomic_load(&read_requests));
    for (;;) sleep(60);
}
