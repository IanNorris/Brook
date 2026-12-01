#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static sigjmp_buf resume;
static unsigned char alt[65536];
static volatile sig_atomic_t seen, code, on_alt;
static volatile uintptr_t address;

static void capture(int signal, siginfo_t *info, void *context)
{
    (void)context;
    const uintptr_t stack = (uintptr_t)&info;
    seen = signal;
    code = info->si_code;
    address = (uintptr_t)info->si_addr;
    on_alt = stack >= (uintptr_t)alt && stack - (uintptr_t)alt < sizeof(alt);
    siglongjmp(resume, 1);
}

static void check(bool good, const char *step)
{
    if (!good) {
        dprintf(STDOUT_FILENO, "FAULT_TEST_FAIL %s\n", step);
        _exit(99);
    }
}

static void handled(int signal)
{
    stack_t stack = {.ss_sp = alt, .ss_size = sizeof(alt)};
    check(sigaltstack(&stack, NULL) == 0, "sigaltstack");
    struct sigaction handler = {.sa_sigaction = capture, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&handler.sa_mask);
    check(sigaction(signal, &handler, NULL) == 0, "sigaction");
}

static void caught_segv(void)
{
    handled(SIGSEGV);
    if (!sigsetjmp(resume, 1))
        __asm__ volatile("movq $0x12345000, %%rax; movq (%%rax), %%rax" ::: "rax", "memory");
    check(seen == SIGSEGV && code == SEGV_MAPERR && address == 0x12345000 && on_alt, "SEGV context");
}

static void caught_bus(void)
{
    handled(SIGBUS);
    int fd = open("/boot/FAULT.IP", O_RDONLY|O_CLOEXEC);
    check(fd >= 0, "BUS file");
    unsigned char *map = mmap(NULL, 12288, PROT_READ, MAP_PRIVATE, fd, 0);
    check(map != MAP_FAILED, "BUS map");
    close(fd);
    if (!sigsetjmp(resume, 1)) {
        unsigned char byte = *(volatile unsigned char *)(map + 8192);
        __asm__ volatile("" :: "r"(byte));
    }
    check(seen == SIGBUS && code == BUS_ADRERR && address == (uintptr_t)(map+8192) && on_alt, "BUS context");
}

static void caught_ill(void)
{
    handled(SIGILL);
    int fd = open("/boot/FAULT.IP", O_RDONLY|O_CLOEXEC);
    check(fd >= 0, "ILL file");
    void *map = mmap(NULL, 4096, PROT_READ|PROT_EXEC, MAP_PRIVATE, fd, 4096);
    check(map != MAP_FAILED, "ILL map");
    close(fd);
    if (!sigsetjmp(resume, 1)) {
        void (*entry)(void) = map;
        entry();
    }
    check(seen == SIGILL && address == (uintptr_t)map && on_alt, "ILL context");
}

static void caught_abort(void)
{
    handled(SIGABRT);
    if (!sigsetjmp(resume, 1))
        raise(SIGABRT);
    check(seen == SIGABRT && code == SI_TKILL && on_alt, "ABRT context");
}

static void default_abort(void)
{
    syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGABRT);
    _exit(98);
}

static void trap(void)
{
    __asm__ volatile("int3");
    _exit(98);
}

static void divide(void)
{
    __asm__ volatile("xor %%edx, %%edx; xor %%ecx, %%ecx; div %%ecx" ::: "rax", "rcx", "rdx", "cc");
    _exit(98);
}

static void rate_control(void)
{
    for (size_t i = 0; i < 7; ++i)
        caught_abort();
}

static void sent_segv(void)
{
    handled(SIGSEGV);
    if (!sigsetjmp(resume, 1))
        raise(SIGSEGV);
    check(seen == SIGSEGV && code == SI_TKILL, "asynchronous SEGV");
}

static void child(const char *name, void (*test)(void), int expected)
{
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        test();
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    check(expected ? WIFSIGNALED(status) && WTERMSIG(status) == expected :
        WIFEXITED(status) && WEXITSTATUS(status) == 0, name);
    dprintf(STDOUT_FILENO, "FAULT_TEST_CHILD %s %d\n", name, pid);
}

int main(void)
{
    child("caught-segv", caught_segv, 0);
    child("caught-bus", caught_bus, 0);
    child("caught-ill", caught_ill, 0);
    child("caught-abrt", caught_abort, 0);
    child("default-abrt", default_abort, SIGABRT);
    child("fault-trap", trap, SIGTRAP);
    child("fault-fpe", divide, SIGFPE);
    child("fault-rate", rate_control, 0);
    child("sent-segv", sent_segv, 0);
    usleep(400000);
    puts("FAULT_TEST_PASS");
    return 0;
}
