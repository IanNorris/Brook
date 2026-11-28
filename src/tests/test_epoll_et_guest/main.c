// Edge-triggered epoll semantics, checked against Linux behaviour.
//
// The regression this guards: Claude Desktop's tokio worker spun at 100% CPU
// because Brook reported EPOLLOUT on every epoll_wait for a connected AF_UNIX
// socket registered EPOLLIN|EPOLLOUT|EPOLLRDHUP|EPOLLET (mio's registration).
// Covers socketpairs (stream, dgram), pipes, TCP loopback (listener and
// stream), timerfd, eventfd, EPOLLONESHOT, MOD re-arming, EPOLLEXCLUSIVE
// validation, level-triggered regressions and an idle mio-style loop.
// Prints EPOLL_ET_OK, or EPOLL_ET_FAIL lines and EPOLL_ET_FAILED.
//
// Runs unchanged on Linux (a useful oracle): cc -O2 main.c -lpthread.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; printf("EPOLL_ET_FAIL %s:%d: %s (errno %d)\n", __func__, __LINE__, #c, errno); fflush(stdout); } } while (0)

static uint64_t now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int add(int ep, int fd, uint32_t events, uint64_t data)
{
    struct epoll_event ev = {.events = events, .data.u64 = data};
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}
static int mod(int ep, int fd, uint32_t events, uint64_t data)
{
    struct epoll_event ev = {.events = events, .data.u64 = data};
    return epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
}
// Returns the event count; *events/*data from the first event.
static int wait1(int ep, int timeout, uint32_t* events, uint64_t* data)
{
    struct epoll_event ev[8];
    int n = epoll_wait(ep, ev, 8, timeout);
    if (n > 0) { if (events) *events = ev[0].events; if (data) *data = ev[0].data.u64; }
    return n;
}
static size_t fill(int fd)
{
    static char buf[65536];
    size_t total = 0; ssize_t n;
    while ((n = write(fd, buf, sizeof buf)) > 0) total += (size_t)n;
    return total;
}
static size_t drain(int fd)
{
    static char buf[65536];
    size_t total = 0; ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) total += (size_t)n;
    return total;
}

// The exact Claude Desktop case plus the buffer-full / peer-read edge.
static void test_stream_pair_out(int type)
{
    int sv[2]; CHECK(socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, sv) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, sv[0], EPOLLOUT | EPOLLET, 1) == 0);
    uint32_t e = 0;
    CHECK(wait1(ep, 100, &e, NULL) == 1 && e == EPOLLOUT);
    uint64_t t0 = now_ms();
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    CHECK(now_ms() - t0 >= 90);
    if (type == SOCK_STREAM) {
        CHECK(fill(sv[0]) > 0 && errno == EAGAIN);
        CHECK(wait1(ep, 100, NULL, NULL) == 0);       // full: nothing
        // Linux wakes AF_UNIX writers once most of the queue is consumed:
        // drain the peer completely.
        CHECK(drain(sv[1]) > 0);
        CHECK(wait1(ep, 100, &e, NULL) == 1 && (e & EPOLLOUT));
        CHECK(wait1(ep, 100, NULL, NULL) == 0);
    }
    // MOD re-arms: reported again while writable.
    CHECK(mod(ep, sv[0], EPOLLOUT | EPOLLET, 2) == 0);
    uint64_t d = 0;
    CHECK(wait1(ep, 100, &e, &d) == 1 && d == 2);
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    close(ep); close(sv[0]); close(sv[1]);
}

static void test_stream_pair_in(int type)
{
    int sv[2]; CHECK(socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, sv) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, sv[0], EPOLLIN | EPOLLRDHUP | EPOLLET, 1) == 0);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    for (int i = 0; i < 3; ++i) {
        uint32_t e = 0;
        CHECK(write(sv[1], "x", 1) == 1);
        CHECK(wait1(ep, 100, &e, NULL) == 1 && e == EPOLLIN);
        CHECK(wait1(ep, 50, NULL, NULL) == 0);        // unread, but no new edge
    }
    char buf[16];
    CHECK(read(sv[0], buf, sizeof buf) == (type == SOCK_STREAM ? 3 : 1));
    if (type != SOCK_STREAM) { CHECK(read(sv[0], buf, 16) == 1); CHECK(read(sv[0], buf, 16) == 1); }
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    // Peer close: one RDHUP edge (Linux: stream/seqpacket only).
    close(sv[1]);
    if (type != SOCK_DGRAM) {
        uint32_t e = 0;
        CHECK(wait1(ep, 100, &e, NULL) == 1 && (e & EPOLLRDHUP) && (e & EPOLLIN));
    }
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    close(ep); close(sv[0]);
}

static void test_pipe(void)
{
    int p[2]; CHECK(pipe2(p, O_NONBLOCK) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, p[0], EPOLLIN | EPOLLET, 10) == 0);
    CHECK(add(ep, p[1], EPOLLOUT | EPOLLET, 11) == 0);
    uint64_t d = 0;
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 11);
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    CHECK(write(p[1], "ab", 2) == 2);
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 10);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    CHECK(write(p[1], "c", 1) == 1);
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 10);
    CHECK(drain(p[0]) == 3);
    // Linux pipe_read wakes writers only when the pipe was full (or drains a
    // slot), so do not insist on a writer edge here; fill and drain does.
    struct epoll_event evs[4]; epoll_wait(ep, evs, 4, 0);
    CHECK(fill(p[1]) > 0);
    int n = wait1(ep, 100, NULL, &d); CHECK(n == 1 && d == 10);
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    char buf[8192]; CHECK(read(p[0], buf, sizeof buf) > 0);
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 11);
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    close(ep); close(p[0]); close(p[1]);
}

static void test_oneshot_and_flags(void)
{
    int p[2]; CHECK(pipe2(p, O_NONBLOCK) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, p[0], EPOLLIN | EPOLLONESHOT, 1) == 0);
    CHECK(write(p[1], "a", 1) == 1);
    CHECK(wait1(ep, 100, NULL, NULL) == 1);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);            // level, but disabled
    CHECK(write(p[1], "b", 1) == 1);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    CHECK(mod(ep, p[0], EPOLLIN | EPOLLONESHOT, 2) == 0);
    uint64_t d = 0;
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 2);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    CHECK(mod(ep, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT, 3) == 0);
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 3);
    CHECK(write(p[1], "c", 1) == 1);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    // EPOLLEXCLUSIVE: ADD only, not with ONESHOT, never MOD.
    int e2 = eventfd(0, EFD_NONBLOCK);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLEXCLUSIVE | EPOLLONESHOT};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, e2, &ev) == -1 && errno == EINVAL);
    ev.events = EPOLLIN | EPOLLEXCLUSIVE;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, e2, &ev) == 0);
    ev.events = EPOLLIN;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, e2, &ev) == -1 && errno == EINVAL);
    close(e2); close(ep); close(p[0]); close(p[1]);
}

static void test_level_regression(void)
{
    int sv[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
    int p[2]; CHECK(pipe2(p, O_NONBLOCK) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, sv[0], EPOLLOUT, 1) == 0);
    for (int i = 0; i < 5; ++i) CHECK(wait1(ep, 100, NULL, NULL) == 1);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, sv[0], NULL) == 0);
    CHECK(add(ep, p[0], EPOLLIN, 2) == 0);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    CHECK(write(p[1], "z", 1) == 1);
    for (int i = 0; i < 5; ++i) CHECK(wait1(ep, 100, NULL, NULL) == 1);
    char c; CHECK(read(p[0], &c, 1) == 1);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    close(ep); close(sv[0]); close(sv[1]); close(p[0]); close(p[1]);
}

static void test_tcp_loopback(void)
{
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int one = 1; setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(l, (struct sockaddr*)&a, sizeof a) || listen(l, 8)) { printf("EPOLL_ET_NOTE tcp loopback unavailable errno %d\n", errno); close(l); return; }
    socklen_t al = sizeof a; getsockname(l, (struct sockaddr*)&a, &al);
    int ep = epoll_create1(0);
    CHECK(add(ep, l, EPOLLIN | EPOLLET, 100) == 0);
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = connect(c, (struct sockaddr*)&a, sizeof a);
    CHECK(r == 0 || errno == EINPROGRESS);
    CHECK(add(ep, c, EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, 200) == 0);
    // Expect one listener edge and one client writable edge, then silence.
    int sawListen = 0, sawOut = 0;
    uint64_t end = now_ms() + 2000;
    while (now_ms() < end && !(sawListen && sawOut)) {
        struct epoll_event ev[8]; int n = epoll_wait(ep, ev, 8, 200);
        for (int i = 0; i < n; ++i) {
            if (ev[i].data.u64 == 100) ++sawListen;
            if (ev[i].data.u64 == 200 && (ev[i].events & EPOLLOUT)) ++sawOut;
        }
    }
    CHECK(sawListen == 1 && sawOut == 1);
    int s = accept4(l, NULL, NULL, SOCK_NONBLOCK);
    CHECK(s >= 0);
    CHECK(wait1(ep, 100, NULL, NULL) == 0);           // the established client stays quiet
    CHECK(add(ep, s, EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, 300) == 0);
    uint64_t d = 0;
    CHECK(wait1(ep, 100, NULL, &d) == 1 && d == 300); // server writable once
    CHECK(wait1(ep, 100, NULL, NULL) == 0);
    CHECK(write(s, "hello", 5) == 5);
    // The client's data edge. (Brook may add an ACK-driven writable edge
    // for the server, which Linux does not; tolerated, bounded by traffic.)
    int sawIn = 0; end = now_ms() + 1000;
    while (now_ms() < end && !sawIn) {
        struct epoll_event ev[8]; int n = epoll_wait(ep, ev, 8, 200);
        for (int i = 0; i < n; ++i) if (ev[i].data.u64 == 200 && (ev[i].events & EPOLLIN)) sawIn = 1;
    }
    CHECK(sawIn);
    int quiet = 1;
    for (int i = 0; i < 2; ++i) {                     // at most an ACK-driven extra edge
        struct epoll_event ev[8]; int n = epoll_wait(ep, ev, 8, 100);
        if (n == 0) break;
        if (i == 1) quiet = 0;
    }
    CHECK(quiet);
    char buf[16]; CHECK(read(c, buf, sizeof buf) == 5);
    close(s);
    int sawHup = 0; end = now_ms() + 1000;
    while (now_ms() < end && !sawHup) {
        struct epoll_event ev[8]; int n = epoll_wait(ep, ev, 8, 200);
        for (int i = 0; i < n; ++i) if (ev[i].data.u64 == 200 && (ev[i].events & (EPOLLRDHUP | EPOLLHUP))) sawHup = 1;
    }
    CHECK(sawHup);
    close(ep); close(c); close(l);
}

static void test_timer_eventfd(void)
{
    int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec its = {.it_value = {0, 50000000}, .it_interval = {0, 50000000}};
    CHECK(timerfd_settime(t, 0, &its, NULL) == 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, t, EPOLLIN | EPOLLET, 1) == 0);
    // Linux re-arms a periodic timerfd only when it is read: unread, it
    // reports one edge; each read lets the next expiry report again.
    int reports = 0; uint64_t end = now_ms() + 400;
    while (now_ms() < end) { if (wait1(ep, 200, NULL, NULL) == 1) ++reports; }
    printf("EPOLL_ET_TIMER unread_reports=%d\n", reports);
    CHECK(reports == 1);
    uint64_t ticks; CHECK(read(t, &ticks, 8) == 8 && ticks >= 4);
    reports = 0; end = now_ms() + 400;
    while (now_ms() < end) {
        if (wait1(ep, 200, NULL, NULL) == 1) { ++reports; CHECK(read(t, &ticks, 8) == 8); }
    }
    printf("EPOLL_ET_TIMER read_reports=%d\n", reports);
    CHECK(reports >= 4 && reports <= 10);
    close(t);
    int e = eventfd(0, EFD_NONBLOCK);
    CHECK(add(ep, e, EPOLLIN | EPOLLOUT | EPOLLET, 2) == 0);
    uint32_t ev = 0;
    CHECK(wait1(ep, 100, &ev, NULL) == 1 && ev == EPOLLOUT);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    uint64_t one = 1; CHECK(write(e, &one, 8) == 8);
    CHECK(wait1(ep, 100, &ev, NULL) == 1 && ev == (EPOLLIN | EPOLLOUT));
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    close(e); close(ep);
}

// inotify: one edge per queued record (skipped where inotify is absent).
static void test_inotify(void)
{
    int in = inotify_init1(IN_NONBLOCK);
    char dir[] = "/tmp/epollet.XXXXXX";
    if (in < 0 || !mkdtemp(dir)) { printf("EPOLL_ET_NOTE inotify skipped errno %d\n", errno); if (in >= 0) close(in); return; }
    CHECK(inotify_add_watch(in, dir, IN_CREATE) > 0);
    int ep = epoll_create1(0);
    CHECK(add(ep, in, EPOLLIN | EPOLLET, 1) == 0);
    CHECK(wait1(ep, 50, NULL, NULL) == 0);
    char path[64];
    for (int i = 0; i < 2; ++i) {
        snprintf(path, sizeof path, "%s/f%d", dir, i);
        int fd = open(path, O_CREAT | O_WRONLY, 0600); CHECK(fd >= 0); close(fd);
        CHECK(wait1(ep, 200, NULL, NULL) == 1);
        CHECK(wait1(ep, 50, NULL, NULL) == 0);          // unread: no new edge
    }
    for (int i = 0; i < 2; ++i) { snprintf(path, sizeof path, "%s/f%d", dir, i); unlink(path); }
    rmdir(dir);
    close(ep); close(in);
}

// mio/tokio-shaped idle loop: one worker blocked in epoll_wait(-1) on a
// connected unix socket registered IN|OUT|RDHUP|ET. It must report once,
// then sleep (no spin) until the peer writes or closes.
static atomic_int loops;
static atomic_int stop_loop;
static int mio_ep, mio_sock;
static void* mio_worker(void* arg)
{
    (void)arg;
    struct epoll_event ev[1024];
    while (!atomic_load(&stop_loop)) {
        int n = epoll_wait(mio_ep, ev, 1024, -1);
        atomic_fetch_add(&loops, 1);
        for (int i = 0; i < n; ++i) if (ev[i].events & EPOLLIN) drain(mio_sock);
    }
    return NULL;
}
static double cpu_seconds(void)
{
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}
static void test_mio_idle(void)
{
    int sv[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    mio_sock = sv[0];
    mio_ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(add(mio_ep, sv[0], EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, 7) == 0);
    pthread_t th; pthread_create(&th, NULL, mio_worker, NULL);
    usleep(100000);
    const int start = atomic_load(&loops);
    const double cpu0 = cpu_seconds();
    const uint64_t t0 = now_ms();
    usleep(2000000);
    const int idle = atomic_load(&loops) - start;
    const double cpu = cpu_seconds() - cpu0;
    const double wall = (now_ms() - t0) / 1000.0;
    printf("EPOLL_ET_MIO idle_loops=%d cpu=%.3fs wall=%.3fs cpu_pct=%.1f\n", idle, cpu, wall, 100.0 * cpu / wall);
    CHECK(start <= 2);                                 // the initial EPOLLOUT edge
    CHECK(idle == 0);
    CHECK(cpu < 0.2 * wall);
    CHECK(write(sv[1], "ping", 4) == 4);               // a wake-up is not lost
    usleep(200000);
    CHECK(atomic_load(&loops) - start - idle >= 1 && atomic_load(&loops) - start - idle <= 2);
    atomic_store(&stop_loop, 1);
    close(sv[1]);                                     // RDHUP edge ends the loop
    pthread_join(th, NULL);
    close(mio_ep); close(sv[0]);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_stream_pair_out(SOCK_STREAM);
    test_stream_pair_out(SOCK_DGRAM);
    test_stream_pair_out(SOCK_SEQPACKET);
    test_stream_pair_in(SOCK_STREAM);
    test_stream_pair_in(SOCK_SEQPACKET);
    test_pipe();
    test_oneshot_and_flags();
    test_level_regression();
    test_timer_eventfd();
    test_tcp_loopback();
    test_inotify();
    test_mio_idle();
    if (failures) { printf("EPOLL_ET_FAILED %d\n", failures); return 1; }
    printf("EPOLL_ET_OK\n");
    return 0;
}
