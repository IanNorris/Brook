// QEMU guest check of MSG_PEEK and related receive flags (scripts/test_msg_peek_qemu.py).
//
// A peek must copy queued bytes without consuming them. Brook's TCP peek
// used to behave as a read, so {peek, peek, recv} delivered a third of an
// HTTP body and Chromium's one-byte idle-socket peek corrupted WebSockets.
//
// Loopback TCP: peek/peek/recv over a large body, a one-byte peek then a full
// read, MSG_PEEK|MSG_DONTWAIT on an empty socket (EAGAIN), recvmsg with
// MSG_PEEK, poll and EPOLLET readiness after a peek, MSG_PEEK|MSG_WAITALL,
// MSG_WAITALL, TCP MSG_TRUNC and readv. Loopback UDP: MSG_PEEK and MSG_TRUNC.
// Blocking receives: UDP recv woken by a later datagram, a TCP recv idle for
// 40 s then fed (Brook used to fail it with ETIMEDOUT after 30 s), SO_RCVTIMEO
// (EAGAIN after 1 s, both), a signal without SA_RESTART (EINTR, both) and
// shutdown(SHUT_RD) from another thread (EOF, both).
// NIC TCP: the host connects through the user-mode network forward and sends
// a large body in irregular writes; the guest checks it with the same loop.
//
// Prints MSG_PEEK_OK, or MSG_PEEK_FAILED with the failing check.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { BodyBytes = 1 << 20, NicPort = 4212 };

static uint8_t pattern[BodyBytes];
static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { \
    printf("MSG_PEEK_FAILED %s:%d: %s errno=%d ", __func__, __LINE__, #cond, errno); \
    printf(__VA_ARGS__); printf("\n"); fflush(stdout); ++failures; return -1; } } while (0)

static uint8_t PatternByte(size_t i) { return (uint8_t)((i * 17 + i / 4093 + 3) % 251); }

static double Now(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void Sleep(int ms) { struct timespec t = {ms / 1000, (ms % 1000) * 1000000L}; nanosleep(&t, NULL); }

static int SendAll(int fd, const void* data, size_t size)
{
    const uint8_t* p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}

// Read to EOF as {peek, peek, recv} with varying sizes. Every byte must
// arrive exactly once, in order, and each peek must match the next read.
static int PeekPeekRecv(int fd, size_t expected, const char* label)
{
    static const size_t sizes[] = {1, 7, 1460, 4096, 65536, 100000, 3, 16384};
    static uint8_t a[100000], b[100000], c[100000];
    size_t got = 0; unsigned step = 0, peeks = 0;
    for (;;) {
        const size_t want = sizes[step++ % (sizeof(sizes) / sizeof(sizes[0]))];
        ssize_t pa = recv(fd, a, want, MSG_PEEK);
        CHECK(pa >= 0, "%s peek a at %zu", label, got);
        if (pa == 0) break;
        ssize_t pb = recv(fd, b, want, MSG_PEEK);
        CHECK(pb >= pa && !memcmp(a, b, (size_t)pa), "%s peek b %zd vs %zd at %zu", label, pb, pa, got);
        ssize_t pc = recv(fd, c, want, 0);
        CHECK(pc >= pb && !memcmp(b, c, (size_t)pb), "%s recv %zd vs peek %zd at %zu", label, pc, pb, got);
        for (ssize_t i = 0; i < pc; ++i)
            CHECK(c[i] == pattern[got + (size_t)i], "%s byte %zu", label, got + (size_t)i);
        got += (size_t)pc; peeks += 2;
        CHECK(got <= expected, "%s overrun %zu", label, got);
    }
    CHECK(got == expected, "%s got %zu of %zu", label, got, expected);
    CHECK(recv(fd, a, 1, 0) == 0, "%s EOF read", label);
    printf("MSG_PEEK %s peek/peek/recv %zu bytes exact (%u peeks)\n", label, got, peeks);
    return 0;
}

// Receiver half of one check session: before the 'G' handshake the queue is
// empty, then the sender streams the body and closes.
static int ReceiverSession(int fd, size_t body, const char* label)
{
    uint8_t byte = 0, small[8];
    errno = 0;
    CHECK(recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
          "%s empty peek|dontwait", label);
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 0, "%s readable before data", label);
    CHECK(SendAll(fd, "G", 1) == 0, "%s go", label);
    // A blocking one-byte peek waits for data; then the full read still starts at byte 0.
    CHECK(recv(fd, &byte, 1, MSG_PEEK) == 1 && byte == pattern[0], "%s blocking 1-byte peek", label);
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN), "%s readable after peek", label);
    CHECK(recv(fd, &byte, 1, MSG_PEEK) == 1 && byte == pattern[0], "%s repeated 1-byte peek", label);
    // recvmsg honours MSG_PEEK across iovecs.
    struct iovec v[2] = {{small, 3}, {small + 3, 5}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 2};
    double wait = Now();
    while (recv(fd, small, 8, MSG_PEEK | MSG_DONTWAIT) < 8 && Now() - wait < 10) Sleep(5);
    CHECK(recvmsg(fd, &m, MSG_PEEK) == 8 && !memcmp(small, pattern, 8) && m.msg_flags == 0, "%s recvmsg peek", label);
    CHECK(recv(fd, &byte, 1, MSG_PEEK) == 1 && byte == pattern[0], "%s peek after recvmsg peek", label);
    return PeekPeekRecv(fd, body, label);
}

struct Sender { int port; size_t body; int irregular; };

static void* SenderThread(void* arg)
{
    struct Sender* s = arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(s->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (struct sockaddr*)&to, sizeof(to))) { perror("MSG_PEEK sender connect"); return NULL; }
    char go = 0;
    if (recv(fd, &go, 1, 0) != 1 || go != 'G') { close(fd); return NULL; }
    size_t sent = 0; unsigned n = 0;
    while (sent < s->body) {
        size_t chunk = s->irregular ? 1 + (n * 7919u) % 30000 : 65536;
        if (chunk > s->body - sent) chunk = s->body - sent;
        if (SendAll(fd, pattern + sent, chunk)) break;
        sent += chunk;
        if (s->irregular && ++n % 8 == 0) Sleep(1);
    }
    close(fd);
    return NULL;
}

static int Listen(int port, int loopback)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = loopback ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY)};
    if (fd < 0 || bind(fd, (struct sockaddr*)&at, sizeof(at)) || listen(fd, 4)) return -1;
    return fd;
}

// Loopback pair; the peer writes from the calling thread.
static int Pair(int port, int* client, int* server)
{
    int l = Listen(port, 1);
    CHECK(l >= 0, "listen %d", port);
    *client = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(connect(*client, (struct sockaddr*)&to, sizeof(to)) == 0, "connect %d", port);
    *server = accept(l, NULL, NULL);
    close(l);
    CHECK(*server >= 0, "accept %d", port);
    return 0;
}

static int LoopbackStream(int port, size_t body, int irregular, const char* label)
{
    int l = Listen(port, 1);
    CHECK(l >= 0, "listen %d", port);
    struct Sender s = {port, body, irregular};
    pthread_t t;
    pthread_create(&t, NULL, SenderThread, &s);
    int fd = accept(l, NULL, NULL);
    close(l);
    CHECK(fd >= 0, "accept");
    int r = ReceiverSession(fd, body, label);
    close(fd);
    pthread_join(t, NULL);
    return r;
}

static void* DelayedWrite(void* arg)
{
    int fd = *(int*)arg;
    Sleep(300);
    SendAll(fd, "fghij", 5);
    return NULL;
}

static int LoopbackFlags(void)
{
    int c, s;
    if (Pair(4301, &c, &s)) return -1;
    char buf[64];
    // MSG_PEEK|MSG_WAITALL waits for the whole request, as on Linux.
    CHECK(SendAll(c, "abcde", 5) == 0, "send");
    pthread_t t; pthread_create(&t, NULL, DelayedWrite, &c);
    double start = Now();
    ssize_t n = recv(s, buf, 8, MSG_PEEK | MSG_WAITALL);
    double waited = Now() - start;
    pthread_join(t, NULL);
    CHECK(n == 8 && !memcmp(buf, "abcdefgh", 8) && waited > 0.2, "peek|waitall n=%zd waited=%.3f", n, waited);
    // ...but not with MSG_DONTWAIT.
    CHECK(recv(s, buf, 64, MSG_PEEK | MSG_WAITALL | MSG_DONTWAIT) == 10, "peek|waitall|dontwait");
    // TCP MSG_TRUNC discards; the next read follows the skipped bytes.
    memset(buf, 'Z', 3);
    CHECK(recv(s, buf, 3, MSG_TRUNC) == 3 && !memcmp(buf, "ZZZ", 3), "tcp trunc");
    CHECK(recv(s, buf, 64, 0) == 7 && !memcmp(buf, "defghij", 7), "after trunc");
    // EPOLLET: a peek is not a new edge; new bytes are.
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLET, .data.fd = s}, out[2];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev) == 0, "epoll add");
    CHECK(epoll_wait(ep, out, 2, 0) == 0, "no edge before data");
    CHECK(SendAll(c, "xyz", 3) == 0, "send xyz");
    CHECK(epoll_wait(ep, out, 2, 2000) == 1, "edge for xyz");
    // Kernels whose EPOLLET covers only eventfd report sockets level-
    // triggered; there a peek cannot be told from no peek, so only note it.
    const int socketEt = epoll_wait(ep, out, 2, 50) == 0;
    CHECK(recv(s, buf, 1, MSG_PEEK) == 1 && buf[0] == 'x', "peek x");
    if (socketEt) CHECK(epoll_wait(ep, out, 2, 50) == 0, "peek made a new edge");
    else printf("MSG_PEEK note: EPOLLET is level-triggered for sockets here; edge check skipped\n");
    struct pollfd p = {s, POLLIN, 0};
    CHECK(poll(&p, 1, 0) == 1, "poll after peek");
    // MSG_WAITALL collects a request delivered in pieces.
    CHECK(recv(s, buf, 3, 0) == 3 && !memcmp(buf, "xyz", 3), "read xyz");
    pthread_create(&t, NULL, DelayedWrite, &c);
    CHECK(SendAll(c, "12345", 5) == 0, "send 12345");
    n = recv(s, buf, 10, MSG_WAITALL);
    pthread_join(t, NULL);
    CHECK(n == 10 && !memcmp(buf, "12345fghij", 10), "waitall n=%zd", n);
    // readv: one receive over the vector, no block once bytes are held.
    CHECK(SendAll(c, "readv!", 6) == 0, "send readv");
    Sleep(50);
    char r1[4], r2[16];
    struct iovec v[2] = {{r1, 4}, {r2, 16}};
    start = Now();
    n = readv(s, v, 2);
    CHECK(n == 6 && !memcmp(r1, "read", 4) && !memcmp(r2, "v!", 2) && Now() - start < 1, "readv n=%zd", n);
    // EOF: a peek and a read both return 0.
    close(c);
    CHECK(recv(s, buf, 8, MSG_PEEK) == 0 && recv(s, buf, 8, 0) == 0, "eof");
    close(s); close(ep);
    printf("MSG_PEEK loopback flags ok (peek|waitall waited %.3f s)\n", waited);
    return 0;
}

static int UdpPeek(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(4302), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(a >= 0 && b >= 0 && bind(a, (struct sockaddr*)&at, sizeof(at)) == 0, "udp bind");
    CHECK(sendto(b, "hello world", 11, 0, (struct sockaddr*)&at, sizeof(at)) == 11, "udp send 1");
    CHECK(sendto(b, "2nd", 3, 0, (struct sockaddr*)&at, sizeof(at)) == 3, "udp send 2");
    struct pollfd p = {a, POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 1, "udp readable");
    char buf[32];
    for (int pass = 0; pass < 2; ++pass)
        CHECK(recv(a, buf, 4, MSG_PEEK) == 4 && !memcmp(buf, "hell", 4), "udp peek %d", pass);
    CHECK(recv(a, buf, 4, MSG_PEEK | MSG_TRUNC) == 11, "udp peek|trunc length");
    struct iovec v = {buf, 2};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    CHECK(recvmsg(a, &m, MSG_PEEK) == 2 && (m.msg_flags & MSG_TRUNC), "udp recvmsg peek flags=%x", m.msg_flags);
    CHECK(poll(&p, 1, 0) == 1, "udp readable after peek");
    CHECK(recv(a, buf, 2, MSG_TRUNC) == 11 && !memcmp(buf, "he", 2), "udp trunc read");
    CHECK(recv(a, buf, sizeof(buf), MSG_PEEK) == 3 && !memcmp(buf, "2nd", 3), "udp second peek");
    CHECK(recv(a, buf, sizeof(buf), 0) == 3, "udp second read");
    errno = 0;
    CHECK(recv(a, buf, sizeof(buf), MSG_PEEK | MSG_DONTWAIT) == -1 && errno == EAGAIN, "udp empty peek");
    close(a); close(b);
    printf("MSG_PEEK udp peek/trunc ok\n");
    return 0;
}

struct Later { int fd; int ms; const void* data; size_t size; const struct sockaddr_in* to; int shut; pthread_t target; int sig; };

static void* LaterThread(void* arg)
{
    struct Later* l = arg;
    Sleep(l->ms);
    if (l->sig) pthread_kill(l->target, l->sig);
    else if (l->shut) shutdown(l->fd, SHUT_RD);
    else if (l->to) sendto(l->fd, l->data, l->size, 0, (const struct sockaddr*)l->to, sizeof(*l->to));
    else SendAll(l->fd, l->data, l->size);
    return NULL;
}

static void OnSignal(int sig) { (void)sig; }

// Run recv on fd while a helper thread acts after ms; returns recv's result.
static ssize_t RecvWith(int fd, char* buf, size_t size, struct Later* later, double* waited)
{
    later->target = pthread_self();
    pthread_t t;
    double start = Now();
    pthread_create(&t, NULL, LaterThread, later);
    ssize_t n = recv(fd, buf, size, 0);
    int saved = errno;
    *waited = Now() - start;
    pthread_join(t, NULL);
    errno = saved;
    return n;
}

static int BlockingReceives(void)
{
    struct sigaction sa = {.sa_handler = OnSignal}; // no SA_RESTART: EINTR
    sigaction(SIGUSR1, &sa, NULL);
    char buf[64]; double waited = 0; ssize_t n;
    // UDP: a blocking recv waits for the datagram sent 0.5 s later.
    int u = socket(AF_INET, SOCK_DGRAM, 0), v = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(4304), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(u >= 0 && v >= 0 && bind(u, (struct sockaddr*)&at, sizeof(at)) == 0, "udp bind");
    struct Later later = {.fd = v, .ms = 500, .data = "late", .size = 4, .to = &at};
    n = RecvWith(u, buf, sizeof(buf), &later, &waited);
    CHECK(n == 4 && !memcmp(buf, "late", 4) && waited > 0.4, "udp blocking recv n=%zd waited=%.3f", n, waited);
    struct timeval tv = {1, 0}, back = {0, 0};
    socklen_t backLen = sizeof(back);
    CHECK(setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
          getsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &back, &backLen) == 0 && back.tv_sec == 1 && back.tv_usec == 0,
          "udp SO_RCVTIMEO set/get");
    double start = Now();
    errno = 0;
    n = recv(u, buf, sizeof(buf), 0);
    waited = Now() - start;
    CHECK(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK) && waited > 0.9 && waited < 5, "udp timeout n=%zd waited=%.3f", n, waited);
    struct timeval forever = {0, 0};
    setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &forever, sizeof(forever));
    later = (struct Later){.ms = 300, .sig = SIGUSR1};
    errno = 0;
    n = RecvWith(u, buf, sizeof(buf), &later, &waited);
    CHECK(n == -1 && errno == EINTR, "udp signal n=%zd", n);
    later = (struct Later){.fd = u, .ms = 300, .shut = 1};
    n = RecvWith(u, buf, sizeof(buf), &later, &waited);
    CHECK(n == 0 && waited > 0.2, "udp shutdown n=%zd waited=%.3f", n, waited);
    close(u); close(v);
    // TCP: idle for 40 s (past the old 30 s ETIMEDOUT), then data arrives.
    int c, s;
    if (Pair(4305, &c, &s)) return -1;
    later = (struct Later){.fd = c, .ms = 40000, .data = "idle", .size = 4};
    n = RecvWith(s, buf, sizeof(buf), &later, &waited);
    CHECK(n == 4 && !memcmp(buf, "idle", 4) && waited > 39, "tcp idle recv n=%zd waited=%.3f", n, waited);
    backLen = sizeof(back);
    CHECK(setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
          getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &back, &backLen) == 0 && back.tv_sec == 1, "tcp SO_RCVTIMEO set/get");
    start = Now();
    errno = 0;
    n = recv(s, buf, sizeof(buf), 0);
    waited = Now() - start;
    CHECK(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK) && waited > 0.9 && waited < 5, "tcp timeout n=%zd waited=%.3f", n, waited);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &forever, sizeof(forever));
    later = (struct Later){.ms = 300, .sig = SIGUSR1};
    errno = 0;
    n = RecvWith(s, buf, sizeof(buf), &later, &waited);
    CHECK(n == -1 && errno == EINTR, "tcp signal n=%zd", n);
    later = (struct Later){.fd = s, .ms = 300, .shut = 1};
    n = RecvWith(s, buf, sizeof(buf), &later, &waited);
    CHECK(n == 0 && waited > 0.2, "tcp shutdown n=%zd waited=%.3f", n, waited);
    close(c); close(s);
    printf("MSG_PEEK blocking receives ok (udp wake, tcp 40 s idle, SO_RCVTIMEO, EINTR, SHUT_RD)\n");
    return 0;
}

static int NicStream(void)
{
    int l = Listen(NicPort, 0);
    CHECK(l >= 0, "nic listen");
    printf("MSG_PEEK_LISTEN %d\n", NicPort); fflush(stdout);
    int fd = accept(l, NULL, NULL);
    close(l);
    CHECK(fd >= 0, "nic accept");
    int r = ReceiverSession(fd, BodyBytes, "nic");
    if (!r) SendAll(fd, "+", 1);
    close(fd);
    return r;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (size_t i = 0; i < sizeof(pattern); ++i) pattern[i] = PatternByte(i);
    int nic = argc > 1 && !strcmp(argv[1], "nic");
    LoopbackStream(4300, BodyBytes, 1, "loopback-irregular");
    LoopbackStream(4303, 15348, 0, "loopback-15k");
    LoopbackFlags();
    UdpPeek();
    BlockingReceives();
    if (nic) NicStream();
    printf(failures ? "MSG_PEEK_FAILED %d\n" : "MSG_PEEK_OK\n", failures);
    return failures != 0;
}
