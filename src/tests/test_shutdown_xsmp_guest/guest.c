#define _GNU_SOURCE
#include "shutdown_inhibit_abi.h"
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const struct sockaddr_un endpoint = { AF_UNIX, "/tmp/test-brook-xsmp" };
static const char veto_id[] = "b1010101010101010101010101010101";
static const char agree_id[] = "b2020202020202020202020202020202";

static long xsmp(long operation, unsigned long value, const char *id)
{
    return syscall(BROOK_SYS_SHUTDOWN_INHIBIT, operation, value, id, 0L, 0L, 0L);
}

static void report(const char *event)
{
    puts(event);
    fflush(stdout);
}

static void test_app(void)
{
    struct brook_shutdown_xsmp_request request;
    assert(xsmp(BROOK_SHUTDOWN_XSMP_POLL, (unsigned long)&request, NULL) == -1 && errno == EPERM);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    int connected = -1;
    for (unsigned i = 0; i < 500 && connected; ++i) {
        connected = connect(fd, (const struct sockaddr *)&endpoint, sizeof(endpoint));
        if (connected)
            usleep(10000);
    }
    assert(!connected);
    char byte;
    assert(read(fd, &byte, 1) == 0);
    close(fd);
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc == 2) {
        test_app();
        return 0;
    }

    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(xsmp(BROOK_SHUTDOWN_XSMP_REGISTER, pair[0], NULL) == -1 && errno == EPERM);
    close(pair[0]);
    close(pair[1]);
    unlink(endpoint.sun_path);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0);
    assert(!bind(listener, (const struct sockaddr *)&endpoint, sizeof(endpoint)));
    assert(!listen(listener, 1));
    int accepted = accept(listener, NULL, NULL);
    assert(accepted >= 0);
    long token = xsmp(BROOK_SHUTDOWN_XSMP_REGISTER, accepted, NULL);
    assert(token > 0);
    report("SHUTDOWN_XSMP_READY");
    bool vetoed = false, prepared = false;
    for (unsigned wait = 0; wait < 1200; ++wait) {
        struct brook_shutdown_xsmp_request request = {0};
        assert(!xsmp(BROOK_SHUTDOWN_XSMP_POLL, (unsigned long)&request, NULL));
        if (request.action == BROOK_SHUTDOWN_XSMP_PREPARE && !strcmp(request.id, veto_id)) {
            assert(!vetoed && !request.restart);
            assert(xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_PREPARED, agree_id) == -1 &&
                   errno == ENOENT);
            assert(!xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_VETO, request.id));
            vetoed = true;
            report("SHUTDOWN_XSMP_VETO");
        } else if (request.action == BROOK_SHUTDOWN_XSMP_PREPARE && !strcmp(request.id, agree_id)) {
            assert(vetoed && !prepared && !request.restart);
            assert(xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_PREPARED, veto_id) == -1 &&
                   errno == ENOENT);
            assert(!xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_PREPARED, request.id));
            prepared = true;
        } else if (request.action == BROOK_SHUTDOWN_XSMP_COMMIT) {
            assert(prepared && !strcmp(request.id, agree_id));
            assert(xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_DELIVERED, request.id) == -1 &&
                   errno == EINVAL);
            assert(!xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT, request.id));
            assert(!xsmp(BROOK_SHUTDOWN_XSMP_REPLY, BROOK_SHUTDOWN_XSMP_DELIVERED, request.id));
            assert(!xsmp(BROOK_SHUTDOWN_XSMP_UNREGISTER, token, NULL));
            close(accepted);
            close(listener);
            report("SHUTDOWN_XSMP_QEMU_PASS");
            return 0;
        }
        usleep(50000);
    }
    assert(!"missing checked shutdown operation");
}
