// QEMU guest check that group termination ends every blocking wait
// (scripts/test_fatal_wake_qemu.py).
//
// A SIGKILLed BG3 process stayed a zombie with one thread still blocked in
// recvfrom on a UDP socket, holding the process's files (and its X window):
// the deferred termination was not checked by the socket receive loops.
//
// Each case forks a child whose threads block in a receive (loopback TCP,
// loopback UDP, a Unix stream socketpair), a pipe read or a futex wait, then
// ends the child: SIGKILL from the parent, exit_group from the child's main
// thread, or a fatal default signal (SIGTERM) raised by a sibling thread.
// The child must be reaped within 1 s with the expected status, its files
// closed (a canary pipe reads EOF, the TCP/Unix peers see EOF, the pipe
// writer gets EPIPE, the UDP port can be bound again) and no thread left in
// /proc.
//
// Prints FATAL_WAKE_OK, or FATAL_WAKE_FAILED with the failing check. A Linux
// run of the same binary is the oracle.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { Tcp = 1, Udp = 2, Unix = 4, Pipe = 8, Futex = 16, All = 31 };
enum End { Kill, GroupExit, ThreadFatal };

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { \
    printf("FATAL_WAKE_FAILED %s:%d: %s errno=%d ", name, __LINE__, #cond, errno); \
    printf(__VA_ARGS__); printf("\n"); fflush(stdout); ++failures; return -1; } } while (0)

static double Now(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void Sleep(int ms) { struct timespec t = {ms / 1000, (ms % 1000) * 1000000L}; nanosleep(&t, NULL); }

// Child-side state: what each blocking thread waits on.
static int tcpFd = -1, udpFd = -1, unixFd = -1, pipeFd = -1, readyFd = -1;
static volatile int futexWord;

struct Ready { int tids[5]; int count; uint16_t udpPort; };
static struct Ready ready;
static pthread_mutex_t readyLock = PTHREAD_MUTEX_INITIALIZER;

static void NoteBlocking(void)
{
    pthread_mutex_lock(&readyLock);
    ready.tids[ready.count++] = (int)syscall(SYS_gettid);
    pthread_mutex_unlock(&readyLock);
}

static void* BlockTcp(void* arg) { (void)arg; char b[64]; NoteBlocking(); for (;;) if (recv(tcpFd, b, sizeof(b), 0) > 0) break; return NULL; }
static void* BlockUdp(void* arg)
{
    (void)arg; char b[0x398]; struct sockaddr_in from; socklen_t length = sizeof(from);
    NoteBlocking();
    for (;;) if (recvfrom(udpFd, b, sizeof(b), 0, (struct sockaddr*)&from, &length) > 0) break;
    return NULL;
}
static void* BlockUnix(void* arg) { (void)arg; char b[64]; NoteBlocking(); for (;;) if (recv(unixFd, b, sizeof(b), 0) > 0) break; return NULL; }
static void* BlockPipe(void* arg) { (void)arg; char b[64]; NoteBlocking(); for (;;) if (read(pipeFd, b, sizeof(b)) > 0) break; return NULL; }
static void* BlockFutex(void* arg)
{
    (void)arg; NoteBlocking();
    while (!futexWord) syscall(SYS_futex, &futexWord, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    return NULL;
}

static int ConnectLoopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (struct sockaddr*)&to, sizeof(to))) return -1;
    return fd;
}

// The child: start the blocking threads, report their tids, then end as told.
static void Child(int kinds, enum End end, uint16_t tcpPort, int unixEnd, int pipeEnd)
{
    if (kinds & Tcp) { tcpFd = ConnectLoopback(tcpPort); if (tcpFd < 0) _exit(90); }
    if (kinds & Udp) {
        udpFd = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t length = sizeof(at);
        if (udpFd < 0 || bind(udpFd, (struct sockaddr*)&at, sizeof(at)) ||
            getsockname(udpFd, (struct sockaddr*)&at, &length)) _exit(91);
        ready.udpPort = ntohs(at.sin_port);
    }
    unixFd = unixEnd; pipeFd = pipeEnd;
    void* (*bodies[])(void*) = {BlockTcp, BlockUdp, BlockUnix, BlockPipe, BlockFutex};
    int started = 0;
    for (int i = 0; i < 5; ++i) if (kinds & (1 << i)) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, bodies[i], NULL)) _exit(92);
        ++started;
    }
    for (int spin = 0; spin < 2000; ++spin) {
        pthread_mutex_lock(&readyLock); int count = ready.count; pthread_mutex_unlock(&readyLock);
        if (count == started) break;
        Sleep(1);
    }
    Sleep(300); // let every thread enter its wait
    if (write(readyFd, &ready, sizeof(ready)) != (ssize_t)sizeof(ready)) _exit(93);
    if (end == GroupExit) { Sleep(100); syscall(SYS_exit_group, 7); }
    if (end == ThreadFatal) { Sleep(100); syscall(SYS_tgkill, getpid(), ready.tids[0], SIGTERM); }
    for (;;) pause();
}

static int RunCase(const char* name, int kinds, enum End end)
{
    // Parent-side peers: a TCP listener, a socketpair end, a pipe write end.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(at);
    CHECK(listener >= 0 && !bind(listener, (struct sockaddr*)&at, sizeof(at)) && !listen(listener, 2) &&
          !getsockname(listener, (struct sockaddr*)&at, &length), "listener");
    int pair[2], data[2], canary[2], report[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !pipe(data) && !pipe(canary) && !pipe(report), "fds");
    const pid_t child = fork();
    CHECK(child >= 0, "fork");
    if (!child) {
        close(listener); close(pair[0]); close(data[1]); close(canary[0]); close(report[0]);
        readyFd = report[1];
        Child(kinds, end, ntohs(at.sin_port), pair[1], data[0]);
    }
    close(pair[1]); close(data[0]); close(canary[1]); close(report[1]);
    int accepted = -1;
    if (kinds & Tcp) {
        struct pollfd wait = {listener, POLLIN, 0};
        CHECK(poll(&wait, 1, 5000) == 1, "accept poll");
        accepted = accept(listener, NULL, NULL);
        CHECK(accepted >= 0, "accept");
    }
    struct Ready got;
    struct pollfd wait = {report[0], POLLIN, 0};
    CHECK(poll(&wait, 1, 10000) == 1 && read(report[0], &got, sizeof(got)) == (ssize_t)sizeof(got),
          "child never became ready");
    close(report[0]);
    const pid_t pid = child;
    const double start = Now();
    if (end == Kill) CHECK(!kill(child, SIGKILL), "kill");
    // Reaped within 1 s (the exit_group and tgkill children start ending 100 ms
    // after their report).
    const double limit = end == Kill ? 1.0 : 1.1;
    int status = 0; pid_t reaped = 0;
    while (!(reaped = waitpid(child, &status, WNOHANG)) && Now() - start < limit) Sleep(5);
    const double ms = (Now() - start) * 1000;
    if (reaped != child) {
        char path[64]; snprintf(path, sizeof(path), "/proc/%d/task/%d", pid, got.tids[0]);
        kill(child, SIGKILL);
        CHECK(0, "not reaped after %.0f ms (thread %s %s)", ms, path, access(path, F_OK) ? "gone" : "alive");
    }
    const int wantSignal = end == Kill ? SIGKILL : end == ThreadFatal ? SIGTERM : 0;
    if (wantSignal) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == wantSignal, "status 0x%x", status);
    else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7, "status 0x%x", status);
    // Every file is closed: the canary write end was only in the child.
    char byte;
    wait = (struct pollfd){canary[0], POLLIN, 0};
    CHECK(poll(&wait, 1, 1000) == 1 && read(canary[0], &byte, 1) == 0, "canary pipe not at EOF");
    close(canary[0]);
    for (int i = 0; i < got.count; ++i) {
        char path[64]; snprintf(path, sizeof(path), "/proc/%d", got.tids[i]);
        CHECK(access(path, F_OK) && errno == ENOENT, "thread %d still in /proc", got.tids[i]);
    }
    if (kinds & Tcp) {
        wait = (struct pollfd){accepted, POLLIN, 0};
        CHECK(poll(&wait, 1, 1000) == 1, "TCP peer saw no close");
        const ssize_t n = recv(accepted, &byte, 1, MSG_DONTWAIT);
        CHECK(n == 0 || (n < 0 && errno == ECONNRESET), "TCP peer recv %zd", n);
        close(accepted);
    }
    if (kinds & Unix) {
        wait = (struct pollfd){pair[0], POLLIN, 0};
        CHECK(poll(&wait, 1, 1000) == 1 && recv(pair[0], &byte, 1, MSG_DONTWAIT) == 0, "Unix peer saw no EOF");
    }
    if (kinds & Pipe) CHECK(write(data[1], "x", 1) < 0 && errno == EPIPE, "pipe still has a reader");
    if (kinds & Udp) {
        int again = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in port = {.sin_family = AF_INET, .sin_port = htons(got.udpPort),
                                   .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        CHECK(again >= 0 && !bind(again, (struct sockaddr*)&port, sizeof(port)), "UDP port %u still bound", got.udpPort);
        close(again);
    }
    close(pair[0]); close(data[1]); close(listener);
    printf("FATAL_WAKE case=%s reaped_ms=%.0f threads=%d ok\n", name, ms, got.count);
    fflush(stdout);
    return 0;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    const double start = Now();
    RunCase("kill-tcp", Tcp, Kill);
    RunCase("kill-udp", Udp, Kill);
    RunCase("kill-unix", Unix, Kill);
    RunCase("kill-pipe", Pipe, Kill);
    RunCase("kill-futex", Futex, Kill);
    RunCase("kill-all", All, Kill);
    RunCase("exit-group-tcp-udp", Tcp | Udp, GroupExit);
    RunCase("exit-group-all", All, GroupExit);
    RunCase("thread-sigterm-all", All, ThreadFatal);
    printf("%s (%d failures, %.1f s)\n", failures ? "FATAL_WAKE_FAILED" : "FATAL_WAKE_OK", failures, Now() - start);
    return failures != 0;
}
