#define _GNU_SOURCE
#include "shutdown_inhibit_abi.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct sockaddr_un address = { AF_UNIX, "/tmp/test-shutdown-peer" };

static long inhibit(long operation, long value, const char *reason, pid_t proxy)
{
    return syscall(BROOK_SYS_SHUTDOWN_INHIBIT, operation, value, reason, (long)proxy, 0L, 0L);
}

static void check_error(long result, int expected)
{
    if (result != -1 || errno != expected) {
        fprintf(stderr, "SHUTDOWN_PEER_QEMU_FAIL result=%ld errno=%d expected=%d\n",
                result, errno, expected);
        exit(1);
    }
}

static void proof_message(int control, int proof[2], int send)
{
    char payload = 'P';
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(2 * sizeof(int))];
    } rights = {0};
    struct iovec iov = {.iov_base = &payload, .iov_len = 1};
    struct msghdr message = {
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = rights.bytes, .msg_controllen = sizeof(rights)
    };
    if (send) {
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(2 * sizeof(int));
        memcpy(CMSG_DATA(header), proof, 2 * sizeof(int));
        assert(sendmsg(control, &message, 0) == 1);
    } else {
        assert(recvmsg(control, &message, MSG_CMSG_CLOEXEC) == 1);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        assert(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
        assert(header->cmsg_len == CMSG_LEN(2 * sizeof(int)) && payload == 'P');
        memcpy(proof, CMSG_DATA(header), 2 * sizeof(int));
    }
}

static void wait_ok(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
}

static void sandbox_fixture(void)
{
    int connector = socket(AF_UNIX, SOCK_STREAM, 0);
    char byte;
    assert(getpid() == 1 && connector >= 0);
    assert(!connect(connector, (const struct sockaddr *)&address, sizeof(address)));
    assert(read(connector, &byte, 1) == 0);
    close(connector);
}

static void proxy_fixture(int control)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_MINT_PEER, pair[0], NULL, 0), EPERM);
    close(pair[0]);
    close(pair[1]);

    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listener >= 0);
    unlink(address.sun_path);
    assert(!bind(listener, (const struct sockaddr *)&address, sizeof(address)));
    assert(!listen(listener, 1));

    assert(!unshare(CLONE_NEWPID));
    pid_t app = fork();
    assert(app != -1);
    char byte;
    if (!app) {
        close(listener);
        close(control);
        execl("/data/shutdown-peer", "shutdown-peer", "sandbox", NULL);
        perror("exec sandbox fixture");
        _exit(1);
    }
    int accepted = accept(listener, NULL, NULL);
    assert(accepted >= 0);
    int proof[2];
    for (unsigned i = 0; i < 2; ++i) {
        proof[i] = inhibit(BROOK_SHUTDOWN_INHIBIT_MINT_PEER, accepted, NULL, 0);
        assert(proof[i] >= 0 && fcntl(proof[i], F_GETFD) == FD_CLOEXEC);
    }
    proof_message(control, proof, 1);
    close(proof[0]);
    close(proof[1]);
    assert(read(control, &byte, 1) == 1);
    close(accepted);
    wait_ok(app);
    assert(write(control, "R", 1) == 1);
    assert(read(control, &byte, 1) == 1);
    close(listener);
    close(control);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "sandbox") == 0) {
        sandbox_fixture();
        return 0;
    }
    if (argc == 2) {
        proxy_fixture(atoi(argv[1]));
        return 0;
    }
    int transport[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, transport));
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_MINT_PEER, transport[0], NULL, 0), EPERM);
    pid_t proxy = fork();
    assert(proxy != -1);
    if (!proxy) {
        char fd[16];
        close(transport[0]);
        snprintf(fd, sizeof(fd), "%d", transport[1]);
        execl("/data/xdg-dbus-proxy", "xdg-dbus-proxy", fd, NULL);
        perror("exec proxy fixture");
        _exit(1);
    }
    close(transport[1]);
    int proof[2];
    proof_message(transport[0], proof, 0);
    long legacy = inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE, 0, "direct fixture", 0);
    assert(legacy > 0 && !inhibit(BROOK_SHUTDOWN_INHIBIT_RELEASE, legacy, NULL, 0));
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE, proxy, "proxy without proof", 0), EOPNOTSUPP);
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, transport[0], "nonproof", proxy), EBADF);
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, proof[0], "wrong proxy", getpid()), EPERM);
    int alias = dup(proof[0]);
    assert(alias >= 0);
    long token = inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, proof[0], "fixture hold", proxy);
    if (token <= 0) {
        perror("SHUTDOWN_PEER_QEMU_FAIL acquire");
        return 1;
    }
    close(proof[0]);
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, alias, "replay", proxy), EPERM);
    assert(!inhibit(BROOK_SHUTDOWN_INHIBIT_RELEASE, token, NULL, 0));
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_RELEASE, token, NULL, 0), ENOENT);
    close(alias);
    assert(write(transport[0], "X", 1) == 1);
    char released;
    assert(read(transport[0], &released, 1) == 1 && released == 'R');
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, proof[1], "gone client", proxy), ESRCH);
    assert(write(transport[0], "X", 1) == 1);
    wait_ok(proxy);
    check_error(inhibit(BROOK_SHUTDOWN_INHIBIT_ACQUIRE_PROXIED, proof[1], "gone proxy", proxy), ESRCH);
    close(proof[1]);
    close(transport[0]);
    puts("SHUTDOWN_PEER_QEMU_PASS one-use accepted-stream proof and lifecycle");
    return 0;
}
