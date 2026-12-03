#define _GNU_SOURCE
#include "xsmp-session.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define XSMP_MARKER "/etc/brook-xsmp"
#define XSMP_LOCK "brook-xsmp.lock"
#define XSMP_SOCKET "brook-xsmp.sock"
#define XSMP_ADDRESS "brook-xsmp.address"
#define XSMP_STAGING "brook-xsmp.address.new"

extern int _IceTransNoListen(const char *);
static volatile sig_atomic_t stopping;

static void signal_received(int signal_number)
{
    if (signal_number == SIGALRM)
        _exit(1); // libICE can be blocked reading a partial local message.
    stopping = 1;
}

static bool owned_mode(int fd, mode_t type, mode_t permissions)
{
    struct stat info;
    return !fstat(fd, &info) && info.st_uid == geteuid() &&
        (info.st_mode & S_IFMT) == type && (info.st_mode & 0777) == permissions;
}

static bool marker_enabled(void)
{
    const int fd = open(XSMP_MARKER, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    struct stat info;
    char flag[3];
    const bool enabled = !fstat(fd, &info) && S_ISREG(info.st_mode) &&
        info.st_uid == 0 && !(info.st_mode & 022) &&
        read(fd, flag, sizeof(flag)) == 2 && flag[0] == '1' && flag[1] == '\n';
    close(fd);
    return enabled;
}

static bool contains_socket(int directory)
{
    struct stat info;
    return !fstatat(directory, XSMP_SOCKET, &info, AT_SYMLINK_NOFOLLOW) &&
        S_ISSOCK(info.st_mode) && info.st_uid == geteuid();
}

static bool address_matches(const char *address, const char *socket_path)
{
    if (strncmp(address, "unix/", 5) != 0)
        return false;
    const char *separator = strchr(address + 5, ':');
    return separator && separator != address + 5 && strcmp(separator + 1, socket_path) == 0;
}

static int print_address(int directory, const char *socket_path)
{
    const int lock = openat(directory, XSMP_LOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (lock < 0)
        return 1;
    // Losing the probe lock means the supervisor's current child owns it.
    const bool live = owned_mode(lock, S_IFREG, 0600) &&
        flock(lock, LOCK_SH | LOCK_NB) < 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
    close(lock);
    if (!live || !contains_socket(directory))
        return 1;
    const int fd = openat(directory, XSMP_ADDRESS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 1;
    char address[256];
    const ssize_t bytes = owned_mode(fd, S_IFREG, 0600) ? read(fd, address, sizeof(address)) : -1;
    close(fd);
    if (bytes <= 0 || (size_t)bytes >= sizeof(address) || memchr(address, 0, (size_t)bytes))
        return 1;
    address[bytes] = 0;
    if (!address_matches(address, socket_path))
        return 1;
    puts(address);
    return 0;
}

static bool publish_address(int directory, const char *address)
{
    unlinkat(directory, XSMP_STAGING, 0);
    const int fd = openat(directory, XSMP_STAGING,
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    const size_t length = strlen(address);
    const bool saved = write(fd, address, length) == (ssize_t)length;
    close(fd);
    return saved && !renameat(directory, XSMP_STAGING, directory, XSMP_ADDRESS);
}

static void run_session(struct xsmp_session *session, IceListenObj listener)
{
    while (!stopping) {
        struct pollfd descriptors[1 + XSMP_CLIENT_LIMIT] = {
            {.fd = IceGetListenConnectionNumber(listener), .events = POLLIN},
        };
        struct xsmp_connection *connections[XSMP_CLIENT_LIMIT];
        unsigned count = 0;
        for (unsigned i = 0; i < XSMP_CLIENT_LIMIT; ++i) {
            struct xsmp_connection *connection = &session->connection[i];
            if (!connection->ice)
                continue;
            connections[count] = connection;
            descriptors[++count] = (struct pollfd){
                .fd = IceConnectionNumber(connection->ice), .events = POLLIN,
            };
        }
        // No steady timer when no session-managed clients exist.
        const int events = poll(descriptors, count + 1, count ? 100 : -1);
        if (events < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            return;
        alarm(2);
        if (descriptors[0].revents & POLLIN)
            xsmp_session_accept(session, listener);
        for (unsigned i = 0; i < count; ++i)
            if (descriptors[i + 1].revents)
                xsmp_session_process(connections[i]);
        xsmp_session_poll_brook(session);
        alarm(0);
    }
}

static int serve(int directory, char *socket_path)
{
    const int lock = openat(directory, XSMP_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0)
        return 1;
    if (!owned_mode(lock, S_IFREG, 0600) || flock(lock, LOCK_EX | LOCK_NB)) {
        close(lock);
        return 1;
    }
    unlinkat(directory, XSMP_ADDRESS, 0);

    struct sigaction action = {.sa_handler = signal_received};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGALRM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    _IceTransNoListen("tcp");
    _IceTransNoListen("inet");
    _IceTransNoListen("inet6");
    _IceTransNoListen("local");
    struct xsmp_session session;
    char error[128] = {0};
    if (!xsmp_session_initialize(&session, geteuid(), error, sizeof(error))) {
        fprintf(stderr, "brook-xsmp: initialization failed: %s\n", error);
        close(lock);
        return 1;
    }
    xsmp_session_enable_brook(&session);

    IceListenObj *listeners = NULL;
    int count = 0, result = 1;
    if (!IceListenForWellKnownConnections(socket_path, &count, &listeners, sizeof(error), error)) {
        fprintf(stderr, "brook-xsmp: listen failed: %s\n", error);
    } else if (count == 1) {
        IceListenObj listener = listeners[0];
        struct sockaddr_un address;
        socklen_t size = sizeof(address);
        if (!getsockname(IceGetListenConnectionNumber(listener), (struct sockaddr *)&address, &size) &&
            address.sun_family == AF_UNIX && contains_socket(directory)) {
            char *name = IceGetListenConnectionString(listener);
            if (name && address_matches(name, socket_path) && publish_address(directory, name)) {
                puts("BROOK_XSMP_LISTENING");
                fflush(stdout);
                run_session(&session, listener);
                result = stopping ? 0 : 1;
            }
            free(name);
        }
    }
    unlinkat(directory, XSMP_ADDRESS, 0);
    unlinkat(directory, XSMP_STAGING, 0);
    xsmp_session_destroy(&session);
    if (listeners)
        IceFreeListenObjs(count, listeners);
    close(lock);
    return result;
}

int main(int argc, char **argv)
{
    const bool query = argc == 2 && strcmp(argv[1], "--print-address") == 0;
    if ((!query && argc != 1) || !marker_enabled())
        return 1;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || runtime[0] != '/')
        return 1;
    char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    const int length = snprintf(socket_path, sizeof(socket_path), "%s/%s", runtime, XSMP_SOCKET);
    if (length <= 0 || (size_t)length >= sizeof(socket_path))
        return 1;
    const int directory = open(runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0)
        return 1;
    int result = 1;
    if (owned_mode(directory, S_IFDIR, 0700))
        result = query ? print_address(directory, socket_path) : serve(directory, socket_path);
    close(directory);
    return result;
}
