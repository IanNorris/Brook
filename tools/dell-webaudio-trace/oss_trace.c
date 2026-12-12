/* LD_PRELOAD for the x86-64 guest fixture. Trace only /dev/dsp and report
 * counts rather than recording PCM. Leave the pinned browser and OSS plugin intact. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/soundcard.h>

static _Atomic bool dsp[4096];
static _Atomic unsigned writes[4096];
static _Atomic bool has_signal[4096];

static bool tracked(int fd)
{
    return fd >= 0 && fd < (int)(sizeof(dsp) / sizeof(dsp[0])) && atomic_load(&dsp[fd]);
}

static void record(const char *operation, int fd, long request, long result, int error, long value)
{
    char line[256];
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    int n = snprintf(line, sizeof(line),
        "BROOK_DSP t=%ld.%09ld pid=%ld op=%s fd=%d arg=%ld result=%ld errno=%d value=%ld\n",
        now.tv_sec, now.tv_nsec, (long)getpid(), operation, fd, request, result, error, value);
    if (n > 0 && (size_t)n < sizeof(line)) syscall(SYS_write, STDERR_FILENO, line, (size_t)n);
}

static void opened(const char *path, int flags, int fd, int error)
{
    if (strcmp(path, "/dev/dsp") != 0) return;
    if (fd >= 0 && fd < (int)(sizeof(dsp) / sizeof(dsp[0]))) {
        atomic_store(&writes[fd], 0);
        atomic_store(&has_signal[fd], false);
        atomic_store(&dsp[fd], true);
    }
    record("open", fd, flags, fd, error, 0);
}

static int trace_open(const char *symbol, const char *path, int flags, va_list args)
{
    int (*real_open)(const char *, int, ...) = dlsym(RTLD_NEXT, symbol);
    int result = (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE ?
        real_open(path, flags, va_arg(args, int)) : real_open(path, flags);
    int saved = errno;
    opened(path, flags, result, result < 0 ? saved : 0);
    errno = saved;
    return result;
}

int open(const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int result = trace_open("open", path, flags, args);
    va_end(args);
    return result;
}

int open64(const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int result = trace_open("open64", path, flags, args);
    va_end(args);
    return result;
}

int __open_2(const char *path, int flags)
{
    int (*real_open)(const char *, int) = dlsym(RTLD_NEXT, "__open_2");
    int result = real_open(path, flags);
    int saved = errno;
    opened(path, flags, result, result < 0 ? saved : 0);
    errno = saved;
    return result;
}

/* The variadic ioctl symbol uses the same x86-64 ABI. Pass the third
 * register through unchanged for requests that need no argument. */
int ioctl(int fd, unsigned long request, unsigned long arg)
{
    int (*real_ioctl)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
    bool trace = tracked(fd);
    bool integer = request == SNDCTL_DSP_SETFMT || request == SNDCTL_DSP_CHANNELS ||
        request == SNDCTL_DSP_SPEED || request == SNDCTL_DSP_SETFRAGMENT ||
        request == SNDCTL_DSP_SETTRIGGER || request == SNDCTL_DSP_GETCAPS;
    int result = real_ioctl(fd, request, arg);
    int saved = errno;
    if (trace && (integer || request == SNDCTL_DSP_RESET || result < 0))
        record("ioctl", fd, (long)request, result, result < 0 ? saved : 0,
               integer && result >= 0 && arg ? *(const int *)arg : 0);
    errno = saved;
    return result;
}

ssize_t write(int fd, const void *buf, size_t bytes)
{
    ssize_t (*real_write)(int, const void *, size_t) = dlsym(RTLD_NEXT, "write");
    bool trace = tracked(fd);
    ssize_t result = real_write(fd, buf, bytes);
    int saved = errno;
    if (trace) {
        unsigned n = atomic_fetch_add(&writes[fd], 1);
        bool signal = false;
        if (result > 0) {
            const unsigned char *pcm = buf;
            for (ssize_t i = 0; i < result; ++i) {
                if (pcm[i]) {
                    signal = true;
                    break;
                }
            }
        }
        bool changed = result > 0 && atomic_exchange(&has_signal[fd], signal) != signal;
        if (n < 4 || n % 32 == 0 || changed)
            record("write", fd, (long)bytes, result, result < 0 ? saved : 0, signal);
    }
    errno = saved;
    return result;
}

int close(int fd)
{
    int (*real_close)(int) = dlsym(RTLD_NEXT, "close");
    bool trace = tracked(fd);
    unsigned count = 0;
    if (trace) {
        count = atomic_load(&writes[fd]);
        atomic_store(&dsp[fd], false);
    }
    int result = real_close(fd);
    int saved = errno;
    if (trace) record("close", fd, count, result, result < 0 ? saved : 0, 0);
    errno = saved;
    return result;
}
