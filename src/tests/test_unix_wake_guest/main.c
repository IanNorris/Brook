// QEMU guest stress for lost wakeups on a unix stream socket used the way a Wayland
// client and compositor use one. Motive: clients found asleep in ppoll(fd, NULL) on their
// Wayland socket while the compositor had nothing left to send (Chromium, 29 Nov; vkcube).
//
// The client sends a request and waits for its reply as libwayland does: non-blocking
// recvmsg, then ppoll for POLLIN when nothing is there. The server is an epoll loop that
// answers with one or two separate sendmsg calls after a short random delay, so replies
// land before, during and after the client's ppoll. A ppoll that times out while the
// reply is already readable is a lost wakeup. Phases: one client thread; a second thread
// polling the same fd (libwayland's multi-thread read protocol has several pollers); and
// the server polling with ppoll instead of epoll.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static uint32_t rng_state = 2080;
static uint32_t rng(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }
static void spin(unsigned iterations) { for (volatile unsigned i = 0; i < iterations; ++i) { } }

struct message { uint64_t sequence; uint32_t part, parts; };

static ssize_t send_one(int fd, const struct message *m)
{
    struct iovec io = {(void *)m, sizeof(*m)}; struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1};
    for (;;) {
        ssize_t n = sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == (ssize_t)sizeof(*m)) return n;
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) { struct pollfd p = {fd, POLLOUT, 0}; poll(&p, 1, 100); continue; }
        return -1;
    }
}
// 1 = a whole message, 0 = nothing there, -1 = error or EOF.
static int recv_one(int fd, struct message *m)
{
    struct iovec io = {m, sizeof(*m)}; struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1};
    ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
    if (n == (ssize_t)sizeof(*m)) return 1;
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    return -1;
}

static void server(int fd, int use_ppoll)
{
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = fd};
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev)) _exit(3);
    for (;;) {
        if (use_ppoll) { struct pollfd p = {fd, POLLIN, 0}; if (ppoll(&p, 1, NULL, NULL) < 0 && errno != EINTR) _exit(4); }
        else { struct epoll_event got; int n = epoll_wait(ep, &got, 1, -1); if (n < 0 && errno != EINTR) _exit(4); }
        for (;;) {
            struct message request; int got = recv_one(fd, &request);
            if (!got) break;
            if (got < 0) _exit(0);                       // the client is done
            const unsigned delay = rng() % 4;            // 0: at once; else a short spin
            if (delay) spin((rng() % 4000) * delay);
            const uint32_t parts = 1 + rng() % 2;        // e.g. wl_buffer.release then wl_callback.done
            for (uint32_t part = 0; part < parts; ++part) {
                struct message reply = {request.sequence, part, parts};
                if (send_one(fd, &reply) < 0) _exit(5);
                if (part + 1 < parts && (rng() & 1)) spin(rng() % 2000);
            }
        }
    }
}

static int g_client_fd;
static volatile int g_stop;
static void *second_poller(void *unused)
{
    (void)unused;
    while (!g_stop) { struct pollfd p = {g_client_fd, POLLIN, 0}; poll(&p, 1, 1); }
    return NULL;
}

static int phase(const char *name, unsigned rounds, int extra_poller, int server_ppoll)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) { fprintf(stderr, "UNIX_WAKE_FAIL phase=%s socketpair errno=%d\n", name, errno); return 1; }
    const pid_t child = fork();
    if (child < 0) { fprintf(stderr, "UNIX_WAKE_FAIL phase=%s fork errno=%d\n", name, errno); return 1; }
    if (!child) { close(pair[0]); server(pair[1], server_ppoll); _exit(0); }
    close(pair[1]);
    const int fd = pair[0];
    g_client_fd = fd; g_stop = 0;
    pthread_t poller; int have_poller = extra_poller && !pthread_create(&poller, NULL, second_poller, NULL);
    unsigned slept = 0, lost = 0, slow = 0; uint64_t worst = 0; int failed = 0;
    for (unsigned round = 1; round <= rounds && !failed; ++round) {
        struct message request = {round, 0, 0};
        if (send_one(fd, &request) < 0) { fprintf(stderr, "UNIX_WAKE_FAIL phase=%s send errno=%d round=%u\n", name, errno, round); failed = 1; break; }
        if (rng() & 1) spin(rng() % 3000);              // sometimes the reply is already there
        uint32_t seen = 0, parts = 1;
        const uint64_t begin = now_ns();
        while (seen < parts && !failed) {
            struct message reply; const int got = recv_one(fd, &reply);
            if (got < 0) { fprintf(stderr, "UNIX_WAKE_FAIL phase=%s recv errno=%d round=%u\n", name, errno, round); failed = 1; break; }
            if (got) {
                if (reply.sequence != round || reply.part != seen) {
                    fprintf(stderr, "UNIX_WAKE_FAIL phase=%s order round=%u got=%llu part=%u\n", name, round, (unsigned long long)reply.sequence, reply.part);
                    failed = 1; break;
                }
                parts = reply.parts; ++seen; continue;
            }
            ++slept;
            struct pollfd p = {fd, POLLIN, 0}; const struct timespec limit = {2, 0};
            const int ready = ppoll(&p, 1, &limit, NULL);
            if (ready < 0 && errno != EINTR) { fprintf(stderr, "UNIX_WAKE_FAIL phase=%s ppoll errno=%d\n", name, errno); failed = 1; break; }
            if (!ready) {
                // Two seconds asleep. Is the reply sitting in the socket?
                struct pollfd again = {fd, POLLIN, 0};
                const int now_ready = poll(&again, 1, 0);
                fprintf(stderr, "UNIX_WAKE_FAIL phase=%s lost_wakeup round=%u part=%u/%u readable_now=%d\n", name, round, seen, parts, now_ready);
                ++lost; failed = 1;
            }
        }
        const uint64_t took = now_ns() - begin;
        if (took > worst) worst = took;
        if (took > 200000000ull) ++slow;
    }
    g_stop = 1; if (have_poller) pthread_join(poller, NULL);
    close(fd);
    int status = 0; waitpid(child, &status, 0);
    if (!failed) fprintf(stderr, "UNIX_WAKE_PHASE phase=%s rounds=%u slept=%u slow_over_200ms=%u worst_us=%llu\n", name, rounds, slept, slow, (unsigned long long)(worst / 1000));

    return failed || slow;
}

// Brook's /proc/<pid>/fdinfo/<fd> reports the bytes queued on an AF_UNIX socket.
static int fdinfo_value(int fd, const char *key)
{
    char path[64], text[256]; snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "r");
    if (!f) return -2;
    const size_t n = fread(text, 1, sizeof(text) - 1, f); fclose(f); text[n] = 0;
    const char *at = strstr(text, key);
    return at ? atoi(at + strlen(key)) : -1;
}
static int fdinfo_check(void)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 1;
    const struct message m = {1, 0, 1};
    if (send_one(pair[0], &m) < 0 || send_one(pair[0], &m) < 0) return 1;
    const int rx = fdinfo_value(pair[1], "rx_queued:"), tx = fdinfo_value(pair[0], "tx_queued:");
    const int idle = fdinfo_value(pair[0], "rx_queued:");
    close(pair[0]); close(pair[1]);
    if (rx == -2) { fprintf(stderr, "UNIX_WAKE_FDINFO skipped (no /proc fdinfo)\n"); return 0; }
    fprintf(stderr, "UNIX_WAKE_FDINFO rx_queued=%d tx_queued=%d idle_rx=%d want=%d\n", rx, tx, idle, (int)(2 * sizeof(m)));
    return !(rx == (int)(2 * sizeof(m)) && tx == rx && idle == 0);
}

int main(void)
{
    
    signal(SIGPIPE, SIG_IGN);
    int bad = fdinfo_check();
    if (bad) fprintf(stderr, "UNIX_WAKE_FAIL fdinfo\n");
    bad |= phase("epoll_server", 150000, 0, 0);
    bad |= phase("two_pollers", 150000, 1, 0);
    bad |= phase("ppoll_server", 150000, 0, 1);
    if (bad) { fprintf(stderr, "UNIX_WAKE_FAIL summary\n"); return 1; }
    fprintf(stderr, "UNIX_WAKE_PASS phases=3\n");
    return 0;
}
