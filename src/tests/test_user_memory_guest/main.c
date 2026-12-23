// Runs one case of the user memory checks as an ordinary program:
//   datagram   a UDP write whose length no longer fits after adding a header
//   crash      a crash writer entry that is not a user address, then a crash
//   last-page  code that ends exactly at the end of user space
//   last-clone the same for a child process, which inherits the return address
//   files      reads and writes on FAT and procfs, which go through kernel
//              memory, return the right bytes; also prints their speed
// A kernel without the fixes stops here instead of printing a result.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USER_END ((uintptr_t)1 << 47) // first address that is not canonical
enum { PAGE_BYTES = 4096, SYS_BROOK_SET_CRASH_ENTRY = 502 };

static void check(int good, const char *step)
{
    if (good) return;
    dprintf(STDOUT_FILENO, "USER_MEMORY_FAIL %s errno=%d\n", step, errno);
    _exit(99);
}

static void expect_segv(pid_t child, const char *step)
{
    int status = 0;
    check(waitpid(child, &status, 0) == child, "wait");
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, step);
}

static void datagram(void)
{
    const size_t piece = 2u << 20, total = (size_t)1 << 32;
    int file = memfd_create("payload", MFD_CLOEXEC);
    check(file >= 0 && ftruncate(file, piece) == 0, "payload");
    char *base = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    check(base != MAP_FAILED, "reserve");
    for (size_t at = 0; at < total; at += piece)
        check(mmap(base + at, piece, PROT_READ, MAP_SHARED | MAP_FIXED, file, 0) == base + at, "payload map");
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    check(sock >= 0 && connect(sock, (struct sockaddr *)&peer, sizeof(peer)) == 0, "connect");
    // The 8-byte UDP header brings this length to exactly zero in 32 bits.
    errno = 0;
    check(write(sock, base, total - 8) == -1 && errno == EMSGSIZE, "oversized write");
    errno = 0;
    check(sendto(sock, base, 65508, 0, NULL, 0) == -1 && errno == EMSGSIZE, "oversized send");
}

static void crash(void)
{
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        // A kernel that accepts the address goes there after this fault.
        syscall(SYS_BROOK_SET_CRASH_ENTRY, USER_END);
        *(volatile int *)0 = 0;
        _exit(1);
    }
    expect_segv(child, "crash status");
    errno = 0;
    check(syscall(SYS_BROOK_SET_CRASH_ENTRY, USER_END) == -1 && errno == EINVAL, "crash entry accepted");
}

static void last_page(long number)
{
    unsigned char *page = (unsigned char *)(USER_END - PAGE_BYTES);
    errno = 0;
    void *mapped = mmap(page, PAGE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check(mmap(page - PAGE_BYTES, PAGE_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
          page - PAGE_BYTES, "page below");
    if (mapped == MAP_FAILED) {
        // The page is reserved, so the return address below cannot arise.
        dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE last page refused\n");
        return;
    }
    dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE last page mapped\n");
    memcpy(page + PAGE_BYTES - 2, "\x0f\x05", 2); // SYSCALL; it would return to USER_END
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        __asm__ volatile("jmp *%1" :: "a"(number), "r"(page + PAGE_BYTES - 2), "D"(0L), "S"(0L));
        _exit(1);
    }
    expect_segv(child, "return status");
}

static uint64_t now_us(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000 + (uint64_t)time.tv_nsec / 1000;
}

// PATTERN.BIN holds byte i = (i * 7 + i / 251) mod 256; the runner writes it.
static int pattern(const unsigned char *bytes, size_t length, size_t offset)
{
    for (size_t i = 0; i < length; ++i)
        if (bytes[i] != (unsigned char)((offset + i) * 7 + (offset + i) / 251)) return 0;
    return 1;
}

static void files(void)
{
    enum { FILE_BYTES = (3 << 20) + 123, ROUNDS = 64 };
    unsigned char *buffer = mmap(NULL, FILE_BYTES + PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(buffer != MAP_FAILED, "buffer");
    int file = open("/boot/PATTERN.BIN", O_RDONLY);
    check(file >= 0, "open pattern");
    // More than one stage in a single call, to an address that is not aligned.
    check(read(file, buffer + 1, FILE_BYTES + 100) == FILE_BYTES && pattern(buffer + 1, FILE_BYTES, 0), "large read");
    check(read(file, buffer, 1) == 0, "end of file");
    check(pread(file, buffer, 5000, 65533) == 5000 && pattern(buffer, 5000, 65533), "small read");
    uint64_t start = now_us();
    for (int i = 0; i < ROUNDS; ++i) check(pread(file, buffer, FILE_BYTES, 0) == FILE_BYTES, "timed read");
    const uint64_t large = now_us() - start;
    start = now_us();
    for (int i = 0; i < ROUNDS * 256; ++i) check(pread(file, buffer, PAGE_BYTES, (off_t)(i % 700) * PAGE_BYTES) == PAGE_BYTES, "timed page");
    dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE fat read %d x 3 MiB %llu us, %d x 4 KiB %llu us\n", ROUNDS,
            (unsigned long long)large, ROUNDS * 256, (unsigned long long)(now_us() - start));

    check(pread(file, buffer, FILE_BYTES, 0) == FILE_BYTES, "read back");
    int copy = open("/boot/COPY.BIN", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(copy >= 0 && write(copy, buffer, FILE_BYTES) == FILE_BYTES, "large write");
    memset(buffer, 0, FILE_BYTES);
    check(pread(copy, buffer, FILE_BYTES, 0) == FILE_BYTES && pattern(buffer, FILE_BYTES, 0), "written bytes");

    int proc = open("/proc/self/maps", O_RDONLY);
    const ssize_t maps = read(proc, buffer, FILE_BYTES);
    check(proc >= 0 && maps > 0 && memmem(buffer, (size_t)maps, "[stack]", 7), "maps");
    // Two pages with the second one missing: refused, not a short count.
    check(munmap(buffer + PAGE_BYTES, PAGE_BYTES) == 0, "hole");
    errno = 0;
    check(pread(file, buffer, 2 * PAGE_BYTES, 0) == -1 && errno == EFAULT, "read into a hole");
}

int main(int argc, char **argv)
{
    const char *name = argc > 1 ? argv[1] : "";
    if (!strcmp(name, "datagram")) datagram();
    else if (!strcmp(name, "crash")) crash();
    else if (!strcmp(name, "last-page")) last_page(SYS_getppid);
    else if (!strcmp(name, "last-clone")) last_page(SYS_fork);
    else if (!strcmp(name, "files")) files();
    else check(0, "unknown case");
    // The kernel still runs other programs and wakes sleepers.
    usleep(50000);
    dprintf(STDOUT_FILENO, "USER_MEMORY_PASS %s\n", name);
    return 0;
}
