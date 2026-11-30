#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Walk from the already-open loader volume. No parent components or
// symlinks, including an intermediate symlink replaced during traversal.
static inline int RtxBrowseOpen(int root, const char* path, int directory)
{
    if (*path == '/') ++path;
    if (!*path) {
        if (directory) return openat(root, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        errno = EISDIR;
        return -1;
    }
    int parent = root;
    for (;;) {
        char component[256];
        size_t bytes = 0;
        while (path[bytes] && path[bytes] != '/') {
            unsigned char c = (unsigned char)path[bytes];
            if (bytes == sizeof(component) - 1 || c < 0x20 || c == 0x7f || c == '\\') break;
            component[bytes++] = (char)c;
        }
        component[bytes] = 0;
        int more = path[bytes] == '/';
        if (!bytes || (path[bytes] && !more) || !strcmp(component, ".") || !strcmp(component, "..")) {
            if (parent != root) close(parent);
            errno = EINVAL;
            return -1;
        }
        path += bytes + more;
        // Permit a final slash only on a directory lookup.
        const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                          (more || directory ? O_DIRECTORY : 0);
        const int next = openat(parent, component, flags);
        const int error = errno;
        if (parent != root) close(parent);
        if (next < 0) { errno = error; return -1; }
        if (!more || !*path) {
            if (more && !directory) { close(next); errno = EISDIR; return -1; }
            return next;
        }
        parent = next;
    }
}

static inline int RtxBrowseWrite(int out, const void* data, size_t bytes, const volatile sig_atomic_t* interrupted)
{
    const char* next = (const char*)data;
    while (bytes) {
        if (*interrupted) { errno = EINTR; return -1; }
        const ssize_t count = write(out, next, bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { if (!count) errno = EIO; return -1; }
        next += count;
        bytes -= (size_t)count;
    }
    return 0;
}

// Both operations consume their input descriptor.
static inline int RtxBrowseFile(int fd, int out, const volatile sig_atomic_t* interrupted)
{
    struct stat st;
    int result = fstat(fd, &st);
    if (!result && !S_ISREG(st.st_mode)) { errno = EINVAL; result = -1; }
    uint8_t buffer[32768];
    while (!result) {
        if (*interrupted) { errno = EINTR; result = -1; break; }
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (!count) break;
        if (count < 0 || RtxBrowseWrite(out, buffer, (size_t)count, interrupted)) result = -1;
    }
    const int error = errno;
    close(fd);
    errno = error;
    return result;
}

static inline int RtxBrowseDirectory(int fd, int out, const volatile sig_atomic_t* interrupted)
{
    DIR* dir = fdopendir(fd);
    if (!dir) { const int error = errno; close(fd); errno = error; return -1; }
    int result = 0;
    for (;;) {
        if (*interrupted) { errno = EINTR; result = -1; break; }
        errno = 0;
        const struct dirent* entry = readdir(dir);
        if (!entry) { if (errno) result = -1; break; }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char name[sizeof(entry->d_name)];
        size_t bytes = 0;
        for (const unsigned char* p = (const unsigned char*)entry->d_name; *p; ++p)
            name[bytes++] = *p < 0x20 || *p == 0x7f ? '?' : (char)*p;
        if (RtxBrowseWrite(out, name, bytes, interrupted) || RtxBrowseWrite(out, "\n", 1, interrupted)) {
            result = -1;
            break;
        }
    }
    const int error = errno;
    closedir(dir);
    errno = error;
    return result;
}
