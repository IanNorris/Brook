#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include "gpu_window_source_abi.h"

#define CHECK(c) do { if (!(c)) { printf("NV_SOURCE_AUTH_FAIL line=%d errno=%d\n",__LINE__,errno);return 1; } } while (0)
static long auth(long fd,long extra) {
    errno=0;
    return syscall(BROOK_SYS_GPU_WINDOW_PEER_RECOVERY,fd,
        (long)BROOK_GPU_WINDOW_PEER_AUTH,0L,extra,0L,0L);
}
int main(void) {
    CHECK(getuid()==1000);
    CHECK(auth(-1,0)==-1 && errno==EINVAL);
    CHECK(auth(999,0)==-1 && errno==EBADF);
    int regular=open("/dev/null",O_RDONLY);CHECK(regular>=0);
    CHECK(auth(regular,0)==-1 && errno==EBADF);
    CHECK(!close(regular));
    int pair[2];CHECK(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair));
    CHECK(auth(pair[0],1)==-1 && errno==EINVAL);
    /* No NVIDIA renderer has attached. Neither connected peer is an owner. */
    CHECK(auth(pair[0],0)==-1 && (errno==ENODEV || errno==EPERM));
    CHECK(auth(pair[1],0)==-1 && (errno==ENODEV || errno==EPERM));
    CHECK(!close(pair[0]) && !close(pair[1]));
    puts("NV_SOURCE_AUTH_PASS uid=1000 malformed_fd=denied regular_fd=denied ordinary_peers=denied");
    return 0;
}
