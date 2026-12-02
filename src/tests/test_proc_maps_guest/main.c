// QEMU guest check for /proc/self/maps (int30p): file-backed mappings are
// listed with path, offset and perms, like Linux, so profiler RIPs can be
// attributed to a shared object. Run by scripts/test_sched_yield_qemu.py.
//
// Maps a file (argv[1], default /proc/self/exe) privately at file offset 4096
// and an anonymous region, then checks /proc/self/maps: the file line carries
// the path, offset 00001000 and r--p; the executable itself is named; a
// [stack] line contains a local; lines are sorted and do not overlap.
// Prints PROC_MAPS_OK or PROC_MAPS_FAILED (<reason>). Linux is the reference.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>

static int Fail(const char* why, const char* line)
{
    printf("PROC_MAPS_FAILED (%s)%s%s\n", why, line ? ": " : "", line ? line : "");
    return 1;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char exe[512] = {0};
    if (readlink("/proc/self/exe", exe, sizeof(exe) - 1) <= 0) strncpy(exe, argv[0], sizeof(exe) - 1);
    const char* path = argc > 1 ? argv[1] : exe;
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return Fail("open", path);
    void* file = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 4096);
    if (file == MAP_FAILED) return Fail("mmap file", path);
    void* anon = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (anon == MAP_FAILED) return Fail("mmap anon", NULL);
    volatile int local = 1;

    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return Fail("fopen /proc/self/maps", NULL);
    char line[4608];
    unsigned long prevEnd = 0;
    int lines = 0, fileOk = 0, exeOk = 0, stackOk = 0, anonOk = 0;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long begin, end, offset, inode;
        char perms[8], dev[16], name[4096] = {0};
        const int fields = sscanf(line, "%lx-%lx %7s %lx %15s %lu %4095[^\n]", &begin, &end, perms, &offset, dev, &inode, name);
        if (fields < 6) return Fail("unparsable line", line);
        ++lines;
        char* n = name;
        while (*n == ' ') ++n;
        if (begin >= end || begin < prevEnd) return Fail("unsorted or overlapping", line);
        prevEnd = end;
        const uintptr_t f = (uintptr_t)file, a = (uintptr_t)anon, l = (uintptr_t)&local;
        if (f >= begin && f < end) {
            // FAT reports its own (upper-case) spelling of the opening path.
            if (strcasecmp(n, path) || offset != 4096 + (f - begin) || strncmp(perms, "r--p", 4))
                return Fail("file mapping line", line);
            fileOk = 1;
        }
        if (a >= begin && a < end && perms[0] == 'r' && perms[1] == 'w') anonOk = 1;
        if (l >= begin && l < end) {
            if (strcmp(n, "[stack]")) return Fail("stack line", line);
            stackOk = 1;
        }
        if (!strcasecmp(n, exe)) exeOk = 1;
    }
    fclose(maps);
    if (!fileOk) return Fail("no line for the file mapping", path);
    if (!exeOk) return Fail("executable not named", exe);
    if (!stackOk) return Fail("no [stack] line containing a local", NULL);
    if (!anonOk) return Fail("anonymous mapping missing", NULL);
    printf("PROC_MAPS_OK lines=%d exe=%s\n", lines, exe);
    return 0;
}
