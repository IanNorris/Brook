#define syscall test_syscall
#include "login1.c"
#undef syscall

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

/* The host exercises the actual D-Bus and pipe-FD logic. Record the intended
 * kernel calls because the Brook syscall cannot run on a Linux host. */
long test_syscall(long number, ...)
{
    if (number != BROOK_SYS_SHUTDOWN_INHIBIT)
        abort();
    va_list args;
    va_start(args, number);
    const unsigned op = va_arg(args, unsigned);
    FILE *log = fopen(getenv("BROOK_LOGIN1_TEST_LOG"), "a");
    if (!log)
        abort();
    if (op == BROOK_SHUTDOWN_INHIBIT_ACQUIRE) {
        const unsigned long pid = va_arg(args, unsigned long);
        const char *reason = va_arg(args, const char *);
        fprintf(log, "acquire %lu %s\n", pid, reason);
    } else {
        fprintf(log, "release %lu\n", (unsigned long)va_arg(args, uint64_t));
    }
    fclose(log);
    va_end(args);
    return op == BROOK_SHUTDOWN_INHIBIT_ACQUIRE ? 1 : 0;
}
