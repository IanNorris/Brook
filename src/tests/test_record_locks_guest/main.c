#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *path;
static volatile sig_atomic_t handled;

static struct flock request(short type)
{
    return (struct flock){.l_type = type, .l_whence = SEEK_SET};
}

static void set(int fd, int command, short type)
{
    struct flock lock = request(type);
    assert(fcntl(fd, command, &lock) == 0);
}

static void conflict(int fd, int command, short type, int pid)
{
    struct flock lock = request(F_WRLCK);
    assert(fcntl(fd, command, &lock) == 0 && lock.l_type == type);
    if (type != F_UNLCK)
        assert(lock.l_pid == pid && lock.l_start == 0 && lock.l_len == 0);
}

static void got_signal(int signal)
{
    (void)signal;
    handled = 1;
}

static void require_blocked(int report)
{
    struct pollfd awaited = {.fd = report, .events = POLLIN};
    assert(poll(&awaited, 1, 80) == 0);
}

// A default SIGCHLD must leave a descriptor wait in progress, while a
// caught SIGCHLD interrupts epoll even when its handler uses SA_RESTART.
static void child_exit_while_polling(int epoll, int caught)
{
    struct sigaction action = {.sa_handler = caught ? got_signal : SIG_DFL,
                               .sa_flags = caught ? SA_RESTART : 0};
    assert(sigemptyset(&action.sa_mask) == 0);
    assert(sigaction(SIGCHLD, &action, NULL) == 0);
    handled = 0;
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        char start;
        assert(close(gate[1]) == 0 && read(gate[0], &start, 1) == 1);
        usleep(20000);
        _exit(0);
    }
    assert(close(gate[0]) == 0 && write(gate[1], "R", 1) == 1);
    struct epoll_event ready;
    int result = epoll_wait(epoll, &ready, 1, 120);
    int error = errno;
    if (caught)
        assert(result == -1 && error == EINTR && handled);
    else
        assert(result == 0 && !handled);
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
    assert(close(gate[1]) == 0);
}

enum outcome { RELEASE, INTERRUPT, RESTART };

static void contenders(int immediate, int blocking, enum outcome outcome)
{
    int owner = open(path, O_RDWR);
    assert(owner >= 0);
    set(owner, immediate, F_WRLCK);
    int report[2];
    assert(pipe(report) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(close(report[0]) == 0);
        // A separate open conflicts even though we inherited the owner's fd.
        int contender = open(path, O_RDONLY | O_NONBLOCK);
        assert(contender >= 0);
        if (outcome != RELEASE) {
            struct sigaction action = {.sa_handler = got_signal,
                                      .sa_flags = outcome == RESTART ? SA_RESTART : 0};
            assert(sigemptyset(&action.sa_mask) == 0);
            assert(sigaction(SIGUSR1, &action, NULL) == 0);
        }
        struct flock lock = request(F_RDLCK);
        assert(fcntl(contender, immediate, &lock) == -1 && errno == EAGAIN);
        // Drop our inherited alias, so closing the owner's fd releases OFD locks.
        assert(close(owner) == 0);
        assert(write(report[1], "R", 1) == 1);
        int result = fcntl(contender, blocking, &lock);
        if (outcome == INTERRUPT)
            assert(result == -1 && errno == EINTR && handled);
        else
            assert(result == 0 && handled == (outcome == RESTART));
        assert(write(report[1], "C", 1) == 1);
        _exit(0);
    }

    assert(close(report[1]) == 0);
    char message;
    assert(read(report[0], &message, 1) == 1 && message == 'R');
    require_blocked(report[0]);
    if (outcome != RELEASE) assert(kill(child, SIGUSR1) == 0);
    if (outcome == RESTART) require_blocked(report[0]);
    if (outcome != INTERRUPT) {
        // A POSIX close on an independent open must release the lock.
        int release_fd = immediate == F_SETLK ? open(path, O_RDWR) : owner;
        assert(release_fd >= 0 && close(release_fd) == 0);
        if (release_fd == owner) owner = -1;
    }
    struct pollfd awaited = {.fd = report[0], .events = POLLIN};
    int ready = poll(&awaited, 1, 5000);
    if (ready != 1) {
        int error = errno, child_status = 0;
        pid_t exited = waitpid(child, &child_status, WNOHANG);
        fprintf(stderr, "lock contention command=%d outcome=%d poll=%d errno=%d child=%d reaped=%d status=%d\n",
                blocking, outcome, ready, error, (int)child, (int)exited, child_status);
    }
    assert(ready == 1);
    assert(read(report[0], &message, 1) == 1 && message == 'C');
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
    assert(close(report[0]) == 0);
    if (owner >= 0) assert(close(owner) == 0);
}

static void ofd_aliases(void)
{
    int owner = open(path, O_RDWR);
    int other = open(path, O_RDWR);
    int alias = dup(owner);
    assert(owner >= 0 && other >= 0 && alias >= 0);
    struct flock bad = request(F_WRLCK);
    bad.l_pid = getpid();
    assert(fcntl(owner, F_OFD_GETLK, &bad) == -1 && errno == EINVAL);
    assert(fcntl(owner, F_OFD_SETLK, &bad) == -1 && errno == EINVAL);
    set(owner, F_OFD_SETLK, F_WRLCK);
    conflict(alias, F_OFD_GETLK, F_UNLCK, 0);
    conflict(owner, F_GETLK, F_WRLCK, -1);
    conflict(other, F_OFD_GETLK, F_WRLCK, -1);
    assert(close(owner) == 0);
    conflict(other, F_GETLK, F_WRLCK, -1);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        conflict(alias, F_OFD_GETLK, F_UNLCK, 0);
        _exit(0);
    }
    assert(close(alias) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
    conflict(other, F_OFD_GETLK, F_UNLCK, 0);
    set(other, F_SETLK, F_WRLCK);
    conflict(other, F_OFD_GETLK, F_WRLCK, getpid());
    assert(close(other) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    path = argv[1];
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && close(fd) == 0);
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    assert(epoll >= 0);
    child_exit_while_polling(epoll, 0);
    child_exit_while_polling(epoll, 1);
    assert(close(epoll) == 0);
    struct sigaction def = {.sa_handler = SIG_DFL};
    assert(sigemptyset(&def.sa_mask) == 0 && sigaction(SIGCHLD, &def, NULL) == 0);
    handled = 0;
    puts("RECORD_LOCKS epoll default and caught SIGCHLD passed");
    ofd_aliases();
    puts("RECORD_LOCKS shared-description and mixed-owner queries passed");
    for (enum outcome outcome = RELEASE; outcome <= RESTART; ++outcome) {
        contenders(F_SETLK, F_SETLKW, outcome);
        contenders(F_OFD_SETLK, F_OFD_SETLKW, outcome);
    }
    puts("RECORD_LOCKS blocking, close, EINTR and SA_RESTART passed");
    assert(unlink(path) == 0);
    puts("RECORD_LOCKS_DONE");
    return 0;
}
