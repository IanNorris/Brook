// Large transfers over an AF_UNIX stream socket, the way an X11 client sends
// a software-presented 4K frame (one PutImage: a writev of a small header and
// a 33 MB body) to Xwayland. Benchmarks MB/s and syscalls per message for a
// blocking pair, the xcb/Xserver pattern (nonblocking + poll), epoll and
// EPOLLET; then checks correctness: rights attached to the right byte,
// MSG_PEEK, a partial nonblocking write, SO_SNDBUF/SO_RCVBUF, FIONREAD,
// fdinfo queue counters (Brook only), EPIPE/SIGPIPE, shutdown, and a blocking
// write ended by a signal. Runs on Linux too (the oracle for the checks).
//
// Output: UNIX_BIGBUF_BENCH lines, UNIX_BIGBUF_CHECK lines, then
// UNIX_BIGBUF_PASS or UNIX_BIGBUF_FAIL. Argument "bench" runs only the
// benchmarks (for the control run on an old kernel).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FRAME (3840u * 2160u * 4u)
#define HEADER 32u
#define MESSAGE (HEADER + FRAME)
#define MESSAGES 8

static int failures;
static void check(int ok, const char *name, const char *detail)
{
    printf("UNIX_BIGBUF_CHECK %s %s%s%s\n", ok ? "pass" : "FAIL", name, detail ? " " : "", detail ? detail : "");
    fflush(stdout);
    if (!ok) ++failures;
}
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void nonblocking(int fd, int on) { int f = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK); }
static unsigned char pattern(uint32_t message, uint64_t at) { return (unsigned char)(at * 2654435761u >> 13) ^ (unsigned char)message; }

enum mode { BLOCKING, POLL, EPOLL, EPOLLET_BOTH };
static const char *mode_name[] = {"blocking", "nonblock-poll", "nonblock-epoll", "epollet"};

struct reader_result { uint64_t reads, waits, bytes, end_ns, bad; };

static void reader(int fd, enum mode mode, int report)
{
    struct reader_result r = {0};
    unsigned char *buffer = malloc(MESSAGE);
    int ep = -1;
    if (mode != BLOCKING) nonblocking(fd, 1);
    if (mode == EPOLL || mode == EPOLLET_BOTH) {
        ep = epoll_create1(0);
        struct epoll_event e = {.events = EPOLLIN | (mode == EPOLLET_BOTH ? EPOLLET : 0), .data.fd = fd};
        epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
    }
    for (uint32_t m = 0; m < MESSAGES; ++m) {
        uint64_t got = 0;
        while (got < MESSAGE) {
            ssize_t n = read(fd, buffer + got, MESSAGE - got);
            ++r.reads;
            if (n > 0) { got += (uint64_t)n; continue; }
            if (n == 0) { r.bad = 1000000; goto done; }
            if (errno == EINTR) continue;
            if (errno != EAGAIN) { r.bad = 2000000; goto done; }
            ++r.waits;
            if (ep >= 0) { struct epoll_event e; if (epoll_wait(ep, &e, 1, 5000) == 0) { r.bad = 3000000; goto done; } }
            else { struct pollfd p = {fd, POLLIN, 0}; if (poll(&p, 1, 5000) == 0) { r.bad = 3000000; goto done; } }
        }
        r.bytes += got;
        // Header carries the message number; sample the body (all of message 0).
        uint32_t header; memcpy(&header, buffer, 4);
        if (header != m) ++r.bad;
        const uint64_t step = m ? 4093 : 1;
        for (uint64_t i = 0; i < FRAME; i += step) if (buffer[HEADER + i] != pattern(m, i)) { ++r.bad; break; }
    }
done:
    r.end_ns = now_ns();
    if (write(report, &r, sizeof(r)) != sizeof(r)) _exit(3);
    _exit(0);
}

static void bench(enum mode mode)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { check(0, "bench-socketpair", strerror(errno)); return; }
    int report[2]; if (pipe(report) < 0) return;
    unsigned char *body = malloc(FRAME);
    unsigned char header[HEADER];
    pid_t child = fork();
    if (child == 0) { close(sv[0]); close(report[0]); reader(sv[1], mode, report[1]); }
    close(sv[1]); close(report[1]);
    int ep = -1;
    if (mode != BLOCKING) nonblocking(sv[0], 1);
    if (mode == EPOLLET_BOTH) {
        ep = epoll_create1(0);
        struct epoll_event e = {.events = EPOLLOUT | EPOLLET, .data.fd = sv[0]};
        epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &e);
    }
    uint64_t writes = 0, waits = 0, timeouts = 0, fill_ns = 0;
    uint64_t start = now_ns();
    for (uint32_t m = 0; m < MESSAGES; ++m) {
        uint64_t f0 = now_ns();
        for (uint64_t i = 0; i < FRAME; ++i) body[i] = pattern(m, i);
        fill_ns += now_ns() - f0;
        memset(header, 0, sizeof header); memcpy(header, &m, 4);
        uint64_t sent = 0;
        while (sent < MESSAGE) {
            struct iovec io[2]; int count = 0;
            if (sent < HEADER) io[count++] = (struct iovec){header + sent, HEADER - sent};
            const uint64_t body_at = sent < HEADER ? 0 : sent - HEADER;
            io[count++] = (struct iovec){body + body_at, FRAME - body_at};
            ssize_t n = writev(sv[0], io, count);
            ++writes;
            if (n > 0) { sent += (uint64_t)n; continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno != EAGAIN) { check(0, "bench-writev", strerror(errno)); goto out; }
            ++waits;
            if (ep >= 0) { struct epoll_event e; if (epoll_wait(ep, &e, 1, 2000) == 0) ++timeouts; }
            else { struct pollfd p = {sv[0], POLLOUT, 0}; if (poll(&p, 1, 5000) == 0) ++timeouts; }
        }
    }
out:;
    struct reader_result r = {0};
    if (read(report[0], &r, sizeof r) != sizeof r) r.bad = 9;
    waitpid(child, NULL, 0);
    const uint64_t elapsed = (r.end_ns > start ? r.end_ns - start : 1) - fill_ns;
    const double mbs = (double)r.bytes / 1e6 / ((double)elapsed / 1e9);
    printf("UNIX_BIGBUF_BENCH mode=%s messages=%u bytes=%llu ms=%.1f MBps=%.0f writes_per_msg=%.1f writer_waits_per_msg=%.1f "
           "reads_per_msg=%.1f reader_waits_per_msg=%.1f syscalls_per_msg=%.1f wait_timeouts=%llu bad=%llu\n",
           mode_name[mode], MESSAGES, (unsigned long long)r.bytes, elapsed / 1e6, mbs,
           (double)writes / MESSAGES, (double)waits / MESSAGES, (double)r.reads / MESSAGES, (double)r.waits / MESSAGES,
           (double)(writes + waits + r.reads + r.waits) / MESSAGES, (unsigned long long)timeouts, (unsigned long long)r.bad);
    fflush(stdout);
    check(r.bytes == (uint64_t)MESSAGE * MESSAGES && !r.bad && !timeouts, mode_name[mode], NULL);
    free(body); close(sv[0]); close(report[0]); if (ep >= 0) close(ep);
}

// ---- correctness --------------------------------------------------------

static int send_with_fd(int fd, const void *bytes, size_t length, int passed)
{
    struct iovec io = {(void *)bytes, length};
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &passed, sizeof(int));
    return (int)sendmsg(fd, &msg, 0);
}

// Rights interleaved with megabytes of data: each fd must arrive with the
// receive that returns its marker byte, never earlier, and must work.
static void rights_interleaved(void)
{
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    enum { GROUPS = 6 };
    const size_t filler = 1500000;
    uint64_t marker_at[GROUPS];
    pid_t child = fork();
    if (child == 0) {
        close(sv[1]);
        char *fill = malloc(filler); memset(fill, 'f', filler);
        for (int g = 0; g < GROUPS; ++g) {
            size_t done = 0;
            while (done < filler + (size_t)g * 7777) { ssize_t n = write(sv[0], fill, filler + (size_t)g * 7777 - done < filler ? filler + (size_t)g * 7777 - done : filler); if (n <= 0) _exit(2); done += (size_t)n; }
            int p[2]; if (pipe(p) < 0) _exit(2);
            char token = (char)('0' + g); if (write(p[1], &token, 1) != 1) _exit(2); close(p[1]);
            char mark = 'M';
            if (send_with_fd(sv[0], &mark, 1, p[0]) != 1) _exit(2);
            close(p[0]);
        }
        _exit(0);
    }
    close(sv[0]);
    uint64_t at = 0;
    for (int g = 0; g < GROUPS; ++g) { at += filler + (uint64_t)g * 7777; marker_at[g] = at; at += 1; }
    const uint64_t total = at;
    char *buffer = malloc(4u << 20);
    uint64_t offset = 0; int next = 0, ok = 1; char detail[160] = "";
    while (offset < total && ok) {
        char control[CMSG_SPACE(4 * sizeof(int))];
        struct iovec io = {buffer, 4u << 20};
        struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
        ssize_t n = recvmsg(sv[1], &msg, 0);
        if (n <= 0) { ok = 0; snprintf(detail, sizeof detail, "recvmsg=%zd at %llu", n, (unsigned long long)offset); break; }
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_type != SCM_RIGHTS) continue;
            int fds = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < fds; ++i) {
                int received; memcpy(&received, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                char token = 0;
                const int inside = next < GROUPS && marker_at[next] >= offset && marker_at[next] < offset + (uint64_t)n;
                if (!inside || read(received, &token, 1) != 1 || token != '0' + next || buffer[marker_at[next] - offset] != 'M') {
                    ok = 0; snprintf(detail, sizeof detail, "group %d fd outside its byte (recv %llu+%zd)", next, (unsigned long long)offset, n);
                }
                close(received); ++next;
            }
        }
        // A marker inside this receive without its fd means the fd went missing.
        if (next < GROUPS && marker_at[next] < offset + (uint64_t)n) { ok = 0; snprintf(detail, sizeof detail, "group %d marker without fd", next); }
        offset += (uint64_t)n;
    }
    waitpid(child, NULL, 0);
    check(ok && next == GROUPS && offset == total, "scm-rights-interleaved", detail[0] ? detail : NULL);
    free(buffer); close(sv[1]);
}

static void peek(void)
{
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    const size_t length = 5u << 20;
    char *data = malloc(length), *out = malloc(length);
    for (size_t i = 0; i < length; ++i) data[i] = (char)(i * 31 + 7);
    nonblocking(sv[0], 1);
    size_t sent = 0;
    // Queue what fits without a reader, then peek and read it back.
    for (;;) { ssize_t n = write(sv[0], data + sent, length - sent); if (n <= 0) break; sent += (size_t)n; }
    int ok = sent > 0;
    ssize_t p1 = recv(sv[1], out, 10, MSG_PEEK);
    ok = ok && p1 == 10 && !memcmp(out, data, 10);
    size_t peek_length = sent > (1u << 20) ? (1u << 20) : sent;
    ssize_t p2 = recv(sv[1], out, peek_length, MSG_PEEK | MSG_DONTWAIT);
    ok = ok && p2 == (ssize_t)peek_length && !memcmp(out, data, peek_length);
    size_t got = 0;
    while (got < sent) { ssize_t n = recv(sv[1], out + got, sent - got, MSG_DONTWAIT); if (n <= 0) break; got += (size_t)n; }
    ok = ok && got == sent && !memcmp(out, data, sent);
    char detail[96]; snprintf(detail, sizeof detail, "queued=%zu peek=%zd/%zd read=%zu", sent, p1, p2, got);
    check(ok, "msg-peek", detail);
    free(data); free(out); close(sv[0]); close(sv[1]);
}

static long fdinfo_value(int fd, const char *key)
{
    char path[64]; snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "r"); if (!f) return -1;
    char line[128]; long value = -1; size_t k = strlen(key);
    while (fgets(line, sizeof line, f)) if (!strncmp(line, key, k) && line[k] == ':') value = strtol(line + k + 1, NULL, 10);
    fclose(f); return value;
}

static void partial_nonblocking_and_sizes(void)
{
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    int value = 0; socklen_t size = sizeof value;
    getsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &value, &size);
    char detail[200];
    snprintf(detail, sizeof detail, "default=%d", value);
    check(value >= 200000, "so-sndbuf-default", detail);
    int request = 65536;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &request, sizeof request);
    size = sizeof value; getsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &value, &size);
    snprintf(detail, sizeof detail, "set 65536 got %d", value);
    check(value == 131072, "so-sndbuf-doubled", detail);
    request = 4096; setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &request, sizeof request);
    size = sizeof value; getsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &value, &size);
    snprintf(detail, sizeof detail, "set 4096 got %d", value);
    check(value == 8192, "so-rcvbuf-doubled", detail);

    nonblocking(sv[0], 1);
    const size_t length = 16u << 20;
    char *data = malloc(length); memset(data, 'p', length);
    ssize_t first = write(sv[0], data, length);
    errno = 0;
    ssize_t second = write(sv[0], data, length);
    const int again = second < 0 && errno == EAGAIN;
    snprintf(detail, sizeof detail, "first=%zd second=%zd", first, second);
    check(first > 0 && first <= 2 * 131072 && again, "partial-nonblocking-write", detail);
    int queued = -1; ioctl(sv[1], FIONREAD, &queued);
    snprintf(detail, sizeof detail, "FIONREAD=%d", queued);
    check(queued == first, "fionread", detail);
    const long rx = fdinfo_value(sv[1], "rx_queued"), tx = fdinfo_value(sv[0], "tx_queued");
    if (rx >= 0 || tx >= 0) {
        snprintf(detail, sizeof detail, "rx_queued=%ld tx_queued=%ld", rx, tx);
        check(rx == first && tx == first, "fdinfo-queued", detail);
    }
    struct pollfd p = {sv[0], POLLOUT, 0};
    const int full = poll(&p, 1, 0);
    // Drain it: the writer becomes writable again (Linux frees send space
    // per whole skb, so only a complete drain is portable).
    char *out = malloc((size_t)first);
    ssize_t drained = read(sv[1], out, (size_t)first);
    p.revents = 0;
    const int writable = poll(&p, 1, 1000) == 1 && (p.revents & POLLOUT);
    snprintf(detail, sizeof detail, "full_poll=%d drained=%zd writable=%d", full, drained, writable);
    check(full == 0 && drained == first && writable, "pollout-after-drain", detail);
    free(data); free(out); close(sv[0]); close(sv[1]);
}

// writev of header + 33 MB body on a blocking socket is one call.
static void x11_blocking_writev(void)
{
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid_t child = fork();
    if (child == 0) {
        close(sv[0]);
        char *buffer = malloc(1u << 20); uint64_t total = 0; ssize_t n;
        while ((n = read(sv[1], buffer, 1u << 20)) > 0) total += (uint64_t)n;
        _exit(total == MESSAGE ? 0 : 1);
    }
    close(sv[1]);
    unsigned char header[HEADER] = {1}; unsigned char *body = calloc(1, FRAME);
    struct iovec io[2] = {{header, HEADER}, {body, FRAME}};
    ssize_t n = writev(sv[0], io, 2);
    close(sv[0]);
    int status = 0; waitpid(child, &status, 0);
    char detail[96]; snprintf(detail, sizeof detail, "writev=%zd of %u reader_ok=%d", n, MESSAGE, WIFEXITED(status) && !WEXITSTATUS(status));
    check(n == (ssize_t)MESSAGE && WIFEXITED(status) && !WEXITSTATUS(status), "x11-writev-one-call", detail);
    free(body);
}

static volatile sig_atomic_t pipes, alarms;
static void on_pipe(int s) { (void)s; ++pipes; }
static void on_alarm(int s) { (void)s; ++alarms; }

static void epipe_shutdown_signal(void)
{
    signal(SIGPIPE, on_pipe);
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    close(sv[1]);
    errno = 0; ssize_t a = send(sv[0], "x", 1, MSG_NOSIGNAL); int ea = errno;
    errno = 0; ssize_t b = write(sv[0], "x", 1); int eb = errno;
    char detail[96]; snprintf(detail, sizeof detail, "nosignal=%zd/%d write=%zd/%d sigpipe=%d", a, ea, b, eb, (int)pipes);
    check(a < 0 && ea == EPIPE && b < 0 && eb == EPIPE && pipes == 1, "epipe-sigpipe", detail);
    close(sv[0]);
    signal(SIGPIPE, SIG_DFL);

    // shutdown(SHUT_WR) after a big write: the reader gets every byte, then EOF.
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid_t child = fork();
    if (child == 0) {
        close(sv[1]);
        char *data = malloc(20u << 20); memset(data, 's', 20u << 20);
        if (write(sv[0], data, 20u << 20) != (ssize_t)(20u << 20)) _exit(2);
        shutdown(sv[0], SHUT_WR);
        pause(); _exit(0);
    }
    close(sv[0]);
    char *buffer = malloc(1u << 20); uint64_t total = 0; ssize_t n;
    while ((n = read(sv[1], buffer, 1u << 20)) > 0) total += (uint64_t)n;
    kill(child, SIGKILL); waitpid(child, NULL, 0);
    snprintf(detail, sizeof detail, "total=%llu last=%zd", (unsigned long long)total, n);
    check(total == (20u << 20) && n == 0, "shutdown-wr-eof", detail);
    close(sv[1]); free(buffer);

    // A blocking write that cannot finish returns the bytes it queued when a
    // signal (no SA_RESTART) arrives.
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    struct sigaction sa = {0}; sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, NULL);
    struct itimerval timer = {{0, 0}, {0, 200000}}; setitimer(ITIMER_REAL, &timer, NULL);
    char *data = malloc(64u << 20); memset(data, 'i', 64u << 20);
    errno = 0; ssize_t w = write(sv[0], data, 64u << 20); int ew = errno;
    snprintf(detail, sizeof detail, "write=%zd errno=%d alarms=%d", w, ew, (int)alarms);
    check(w > 0 && w < (ssize_t)(64u << 20) && alarms == 1, "blocking-write-signal-partial", detail);
    free(data); close(sv[0]); close(sv[1]);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const int bench_only = argc > 1 && !strcmp(argv[1], "bench");
    for (int m = BLOCKING; m <= EPOLLET_BOTH; ++m) bench((enum mode)m);
    if (!bench_only) {
        rights_interleaved();
        peek();
        partial_nonblocking_and_sizes();
        x11_blocking_writev();
        epipe_shutdown_signal();
    }
    printf("%s failures=%d\n", failures ? "UNIX_BIGBUF_FAIL" : "UNIX_BIGBUF_PASS", failures);
    return failures ? 1 : 0;
}
