// Runs one case of the user memory checks as an ordinary program:
//   datagram   a UDP write whose length no longer fits after adding a header
//   crash      a crash writer entry that is not a user address, then a crash
//   last-page  code that ends exactly at the end of user space
//   last-clone the same for a child process, which inherits the return address
//   files      reads and writes on FAT and procfs, which go through kernel
//              memory, return the right bytes; also prints their speed
//   frame-rsp  programs that loop with a stack pointer IRETQ accepts but the
//              kernel would never use; timer interrupts must resume them
//   frame-ss   the same with their own stack segment, in 64-bit and 32-bit
//              code (needs /etc/ia32-entry-on)
//   frame-flags the same with every flag a program can set for itself
//   frame-exits the other ways into and out of the kernel in that state
//   fault-stack, fault-segment, fault-align
//              a stack fault, a segment that is not present and a misaligned
//              access: the faults with an error code that have a compiler stub
//   fault-other faults without an error code that a program can cause
// A kernel without the fixes stops here instead of printing a result.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USER_END ((uintptr_t)1 << 47) // first address that is not canonical
#define KERNEL_ADDRESS 0xffffffff80000000UL
#define CODE32 0x23 // 32-bit user code segment; not present until 32-bit programs are allowed
enum { PAGE_BYTES = 4096, SYS_BROOK_SET_CRASH_ENTRY = 502 };

static void check(int good, const char *step)
{
    if (good) return;
    dprintf(STDOUT_FILENO, "USER_MEMORY_FAIL %s errno=%d\n", step, errno);
    _exit(99);
}

static void expect_segv(pid_t child, const char *step)
{
    int status = 0;
    check(waitpid(child, &status, 0) == child, "wait");
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, step);
}

static void datagram(void)
{
    const size_t piece = 2u << 20, total = (size_t)1 << 32;
    int file = memfd_create("payload", MFD_CLOEXEC);
    check(file >= 0 && ftruncate(file, piece) == 0, "payload");
    char *base = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    check(base != MAP_FAILED, "reserve");
    for (size_t at = 0; at < total; at += piece)
        check(mmap(base + at, piece, PROT_READ, MAP_SHARED | MAP_FIXED, file, 0) == base + at, "payload map");
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    check(sock >= 0 && connect(sock, (struct sockaddr *)&peer, sizeof(peer)) == 0, "connect");
    // The 8-byte UDP header brings this length to exactly zero in 32 bits.
    errno = 0;
    check(write(sock, base, total - 8) == -1 && errno == EMSGSIZE, "oversized write");
    errno = 0;
    check(sendto(sock, base, 65508, 0, NULL, 0) == -1 && errno == EMSGSIZE, "oversized send");
}

static void crash(void)
{
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        // A kernel that accepts the address goes there after this fault.
        syscall(SYS_BROOK_SET_CRASH_ENTRY, USER_END);
        *(volatile int *)0 = 0;
        _exit(1);
    }
    expect_segv(child, "crash status");
    errno = 0;
    check(syscall(SYS_BROOK_SET_CRASH_ENTRY, USER_END) == -1 && errno == EINVAL, "crash entry accepted");
}

static void last_page(long number)
{
    unsigned char *page = (unsigned char *)(USER_END - PAGE_BYTES);
    errno = 0;
    void *mapped = mmap(page, PAGE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check(mmap(page - PAGE_BYTES, PAGE_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
          page - PAGE_BYTES, "page below");
    if (mapped == MAP_FAILED) {
        // The page is reserved, so the return address below cannot arise.
        dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE last page refused\n");
        return;
    }
    dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE last page mapped\n");
    memcpy(page + PAGE_BYTES - 2, "\x0f\x05", 2); // SYSCALL; it would return to USER_END
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        __asm__ volatile("jmp *%1" :: "a"(number), "r"(page + PAGE_BYTES - 2), "D"(0L), "S"(0L));
        _exit(1);
    }
    expect_segv(child, "return status");
}

static uint64_t now_us(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000 + (uint64_t)time.tv_nsec / 1000;
}

// PATTERN.BIN holds byte i = (i * 7 + i / 251) mod 256; the runner writes it.
static int pattern(const unsigned char *bytes, size_t length, size_t offset)
{
    for (size_t i = 0; i < length; ++i)
        if (bytes[i] != (unsigned char)((offset + i) * 7 + (offset + i) / 251)) return 0;
    return 1;
}

static void files(void)
{
    enum { FILE_BYTES = (3 << 20) + 123, ROUNDS = 64 };
    unsigned char *buffer = mmap(NULL, FILE_BYTES + PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(buffer != MAP_FAILED, "buffer");
    int file = open("/boot/PATTERN.BIN", O_RDONLY);
    check(file >= 0, "open pattern");
    // More than one stage in a single call, to an address that is not aligned.
    check(read(file, buffer + 1, FILE_BYTES + 100) == FILE_BYTES && pattern(buffer + 1, FILE_BYTES, 0), "large read");
    check(read(file, buffer, 1) == 0, "end of file");
    check(pread(file, buffer, 5000, 65533) == 5000 && pattern(buffer, 5000, 65533), "small read");
    uint64_t start = now_us();
    for (int i = 0; i < ROUNDS; ++i) check(pread(file, buffer, FILE_BYTES, 0) == FILE_BYTES, "timed read");
    const uint64_t large = now_us() - start;
    start = now_us();
    for (int i = 0; i < ROUNDS * 256; ++i) check(pread(file, buffer, PAGE_BYTES, (off_t)(i % 700) * PAGE_BYTES) == PAGE_BYTES, "timed page");
    dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE fat read %d x 3 MiB %llu us, %d x 4 KiB %llu us\n", ROUNDS,
            (unsigned long long)large, ROUNDS * 256, (unsigned long long)(now_us() - start));

    check(pread(file, buffer, FILE_BYTES, 0) == FILE_BYTES, "read back");
    int copy = open("/boot/COPY.BIN", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(copy >= 0 && write(copy, buffer, FILE_BYTES) == FILE_BYTES, "large write");
    memset(buffer, 0, FILE_BYTES);
    check(pread(copy, buffer, FILE_BYTES, 0) == FILE_BYTES && pattern(buffer, FILE_BYTES, 0), "written bytes");

    int proc = open("/proc/self/maps", O_RDONLY);
    const ssize_t maps = read(proc, buffer, FILE_BYTES);
    check(proc >= 0 && maps > 0 && memmem(buffer, (size_t)maps, "[stack]", 7), "maps");
    // Two pages with the second one missing: refused, not a short count.
    check(munmap(buffer + PAGE_BYTES, PAGE_BYTES) == 0, "hole");
    errno = 0;
    check(pread(file, buffer, 2 * PAGE_BYTES, 0) == -1 && errno == EFAULT, "read into a hole");
}

// Counters the looping programs advance, below 4 GiB for the 32-bit one.
enum { LOOPS = 4, LOOP_CHECK_US = 300000 }; // some hundred timer interrupts per check
static volatile uint64_t *counters;

static void expect_loops_run(const pid_t *children, const char *step)
{
    // Twice: a program that is stopped at its first interrupt has already counted.
    for (int round = 0; round < 2; ++round) {
        uint64_t before[LOOPS];
        for (int i = 0; i < LOOPS; ++i) before[i] = counters[i];
        usleep(LOOP_CHECK_US);
        for (int i = 0; i < LOOPS; ++i) check(counters[i] != before[i], step);
    }
    for (int i = 0; i < LOOPS; ++i) {
        int status = 0;
        check(waitpid(children[i], &status, WNOHANG) == 0, step);
        check(kill(children[i], SIGKILL) == 0 && waitpid(children[i], &status, 0) == children[i] &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "end loop");
    }
}

static void map_counters(void)
{
    counters = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    check(counters != MAP_FAILED, "counters");
}

static __attribute__((noreturn)) void loop_with_stack_pointer(uint64_t stack, volatile uint64_t *counter)
{
    __asm__ volatile("mov %0, %%rsp\n1: lock incq (%1)\n jmp 1b" :: "r"(stack), "r"(counter));
    __builtin_unreachable();
}

static void frame_rsp(void)
{
    static const uint64_t stacks[LOOPS] = {USER_END, 0xdeadbeefdeadbeefUL, KERNEL_ADDRESS, 0};
    pid_t children[LOOPS];
    map_counters();
    for (int i = 0; i < LOOPS; ++i) {
        children[i] = fork();
        check(children[i] >= 0, "fork");
        if (!children[i]) loop_with_stack_pointer(stacks[i], &counters[i]);
    }
    expect_loops_run(children, "stack pointer loop");
}

static void frame_flags(void)
{
    // CF PF AF ZF SF IF DF OF NT AC ID, and the bit that is always set.
    static const uint64_t flags[LOOPS] = {0x4202, 0x40202, 0x200602, 0x244ed7};
    pid_t children[LOOPS];
    map_counters();
    for (int i = 0; i < LOOPS; ++i) {
        children[i] = fork();
        check(children[i] >= 0, "fork");
        if (!children[i]) {
            __asm__ volatile("push %0\n popfq\n1: lock incq (%1)\n jmp 1b" :: "r"(flags[i]), "r"(&counters[i]));
            __builtin_unreachable();
        }
    }
    expect_loops_run(children, "flags loop");
}

// A writable data segment of the program's own, as set_thread_area gives it.
static uint16_t own_stack_segment(void)
{
    enum { IA32_SET_THREAD_AREA = 243, FLAGS_32BIT_PAGES_USABLE = 0x51 };
    struct { int32_t entry; uint32_t base, limit, flags; } *area =
        mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    check(area != MAP_FAILED, "segment page");
    area->entry = -1;
    area->limit = 0xfffff;
    area->flags = FLAGS_32BIT_PAGES_USABLE;
    long result = IA32_SET_THREAD_AREA;
    __asm__ volatile("int $0x80" : "+a"(result) : "b"(area) : "memory", "r8", "r9", "r10", "r11");
    check((int)result == 0 && area->entry > 0, "segment");
    return (uint16_t)(area->entry * 8 + 3);
}

static __attribute__((noreturn)) void run_32bit_code(const unsigned char *text, size_t bytes)
{
    // A page for the code and, from its end down, for the stack: both must be below 4 GiB.
    unsigned char *code = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    check(code != MAP_FAILED, "32-bit code");
    memcpy(code, text, bytes);
    __asm__ volatile("mov %2, %%rsp\n push %0\n push %1\n lretq"
                     :: "r"((uint64_t)CODE32), "r"(code), "r"(code + PAGE_BYTES) : "memory");
    __builtin_unreachable();
}

static __attribute__((noreturn)) void loop_in_32bit_code(uint16_t segment, volatile uint64_t *counter)
{
    enum { DATA = 0x2b };
    unsigned char text[] = {
        0xb8, DATA, 0, 0, 0,                   // mov $DATA, %eax
        0x8e, 0xd8,                            // mov %eax, %ds
        0xb8, (unsigned char)segment, 0, 0, 0, // mov $segment, %eax
        0x8e, 0xd0,                            // mov %eax, %ss
        0xbc, 0xf0, 0xff, 0xff, 0xff,          // mov $0xfffffff0, %esp
        0xf0, 0xff, 0x05, 0, 0, 0, 0,          // lock incl counter
        0xeb, 0xf7,                            // jmp to the lock incl
    };
    const uint32_t address = (uint32_t)(uintptr_t)counter;
    memcpy(text + 22, &address, sizeof(address));
    run_32bit_code(text, sizeof(text));
}

static void exit_from_handler(int signal)
{
    (void)signal;
    _exit(7);
}

static void frame_ss(void)
{
    pid_t children[LOOPS];
    map_counters();
    for (int i = 0; i < LOOPS; ++i) {
        children[i] = fork();
        check(children[i] >= 0, "fork");
        if (!children[i]) {
            const uint16_t segment = own_stack_segment();
            if (i == 0) loop_in_32bit_code(segment, &counters[i]);
            __asm__ volatile("mov %0, %%ss" :: "r"(segment));
            // One of them has both: its own segment and a stack pointer that is not canonical.
            if (i == 1) loop_with_stack_pointer(USER_END, &counters[i]);
            for (;;) __atomic_fetch_add(&counters[i], 1, __ATOMIC_RELAXED);
        }
    }
    expect_loops_run(children, "stack segment loop");

    // The exception exit returns to a handler with the same stack segment.
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        const uint16_t segment = own_stack_segment();
        signal(SIGILL, exit_from_handler);
        __asm__ volatile("mov %0, %%ss\n ud2" :: "r"(segment));
        _exit(1);
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7, "handler with segment");
}

static void frame_exits(void)
{
    enum { PUSH, UNDEFINED, NULL_READ, BREAKPOINT, SINGLE_STEP, JUMP_OUT, JUMP_KERNEL, RETURN_OUT, SYSTEM_CALL, STEP_CALL, STEP_CALL_LATE,
           ACTIONS };
    // 0: the program ends itself with status 7, from the handler or after its system call.
    static const int signals[ACTIONS] = {SIGSEGV, SIGSEGV, SIGSEGV, SIGTRAP, SIGTRAP, SIGSEGV, SIGSEGV, 0, 0, SIGTRAP, SIGTRAP};
    for (int action = 0; action < ACTIONS; ++action) {
        pid_t child = fork();
        check(child >= 0, "fork");
        if (!child) {
            // A handler cannot run on this stack pointer, so most of these end the program.
            signal(SIGILL, exit_from_handler);
            signal(SIGSEGV, exit_from_handler);
            const uint64_t stack = USER_END;
            switch (action) {
            case PUSH: __asm__ volatile("mov %0, %%rsp\n push %%rax" :: "r"(stack)); break;
            case UNDEFINED: __asm__ volatile("mov %0, %%rsp\n ud2" :: "r"(stack)); break;
            case NULL_READ: __asm__ volatile("mov %0, %%rsp\n mov (%1), %%rax" :: "r"(stack), "r"(0L)); break;
            case BREAKPOINT: __asm__ volatile("mov %0, %%rsp\n int3" :: "r"(stack)); break;
            case SINGLE_STEP: // popfq with TF, then the trap comes after the next instruction
                __asm__ volatile("push $0x302\n popfq\n mov %0, %%rsp\n nop\n nop" :: "r"(stack)); break;
            case JUMP_OUT: __asm__ volatile("mov %0, %%rsp\n jmp *%0" :: "r"(stack)); break;
            case JUMP_KERNEL: __asm__ volatile("mov %0, %%rsp\n jmp *%1" :: "r"(stack), "r"(KERNEL_ADDRESS)); break;
            case RETURN_OUT: // IRETQ in the program faults there, before it loads the stack pointer
                __asm__ volatile("mov %%ss, %%rax\n push %%rax\n push %0\n pushfq\n mov %%cs, %%rax\n push %%rax\n"
                                 "push %0\n iretq" :: "r"(stack) : "rax"); break;
            case SYSTEM_CALL: // this works: SYSRET does not look at the stack pointer
                __asm__ volatile("mov %0, %%rsp\n mov %1, %%eax\n syscall\n mov %2, %%eax\n mov $7, %%edi\n syscall"
                                 :: "r"(stack), "i"(SYS_getppid), "i"(SYS_exit_group) : "rax", "rcx", "r11", "rdi"); break;
            case STEP_CALL: // the pending single step must reach the program, not the kernel's entry
                __asm__ volatile("push $0x302\n popfq\n syscall\n nop\n nop" :: "a"(SYS_getppid) : "rcx", "r11"); break;
            case STEP_CALL_LATE: // loading SS delays the step past the next instruction
                __asm__ volatile("mov %%ss, %%edx\n push $0x302\n popfq\n mov %%edx, %%ss\n syscall\n nop\n nop"
                                 :: "a"(SYS_getppid) : "rcx", "rdx", "r11"); break;
            }
            _exit(1);
        }
        char step[32];
        snprintf(step, sizeof(step), "exit %d", action);
        int status = 0;
        check(waitpid(child, &status, 0) == child, "wait");
        check(signals[action] ? WIFSIGNALED(status) && WTERMSIG(status) == signals[action]
                              : WIFEXITED(status) && WEXITSTATUS(status) == 7, step);
    }
}

// For the faults whose stubs the compiler writes. Returns how the child ended.
static int fault_in_child(void (*fault)(void))
{
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        fault();
        _exit(0);
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child, "wait");
    return status;
}

static void push_outside(void) // the pushed value would lie outside user space as well
{
    __asm__ volatile("mov %0, %%rsp\n push %%rax" :: "r"(USER_END + 64));
}

static void enter_missing_segment(void)
{
    __asm__ volatile("push %0\n push $0\n lretq" :: "r"((uint64_t)CODE32));
}

static void misaligned_read(void)
{
    static const uint64_t words[2];
    __asm__ volatile("pushfq\n orq $0x40000, (%%rsp)\n popfq\n mov 1(%0), %%rax\n" // AC
                     "pushfq\n andq $~0x40000, (%%rsp)\n popfq" :: "r"(words) : "rax", "memory");
}

static void divide_by_zero(void)
{
    __asm__ volatile("xor %%edx, %%edx\n div %0" :: "r"(0) : "eax", "edx");
}

static void overflow_interrupt(void) { __asm__ volatile("int $4"); }

static void x87_divide_by_zero(void)
{
    const uint16_t control = 0x37b; // the default with divide by zero not masked
    __asm__ volatile("fninit\n fldcw %0\n fld1\n fldz\n fdivrp\n fwait" :: "m"(control));
}

static void sse_divide_by_zero(void)
{
    const uint32_t control = 0x1d80; // the default with divide by zero not masked
    float one = 1.0f;
    __asm__ volatile("ldmxcsr %1\n divss %2, %0" : "+x"(one) : "m"(control), "x"(0.0f));
}

static void bound_range(void)
{
    static const unsigned char text[] = {
        0xb8, 0x2b, 0, 0, 0,    // mov $0x2b, %eax
        0x8e, 0xd8,             // mov %eax, %ds
        0xe8, 0, 0, 0, 0,       // call the next instruction
        0x59,                   // pop %ecx: its address
        0xb8, 0, 0, 0, 0x7f,    // mov $0x7f000000, %eax: above the upper bound
        0x62, 0x41, 9,          // bound %eax, 9(%ecx): the two words below
        1, 0, 0, 0, 2, 0, 0, 0, // from 1 to 2
    };
    run_32bit_code(text, sizeof(text));
}

static void fault_align(void)
{
    int status = fault_in_child(misaligned_read);
    if (status == 0) dprintf(STDOUT_FILENO, "USER_MEMORY_NOTE alignment checks are off\n");
    else check(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS, "alignment status");
}

static void fault_other(void)
{
    static const struct { void (*fault)(void); int signal; const char *step; } faults[] = {
        {divide_by_zero, SIGFPE, "divide status"},
        {overflow_interrupt, SIGSEGV, "overflow status"},
        {x87_divide_by_zero, SIGFPE, "x87 status"},
        {sse_divide_by_zero, SIGFPE, "sse status"},
        {bound_range, SIGSEGV, "bound status"},
    };
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i) {
        int status = fault_in_child(faults[i].fault);
        check(WIFSIGNALED(status) && WTERMSIG(status) == faults[i].signal, faults[i].step);
    }
}

static void expect_segv_from(void (*fault)(void), const char *step)
{
    int status = fault_in_child(fault);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, step);
}

int main(int argc, char **argv)
{
    const char *name = argc > 1 ? argv[1] : "";
    if (!strcmp(name, "datagram")) datagram();
    else if (!strcmp(name, "crash")) crash();
    else if (!strcmp(name, "last-page")) last_page(SYS_getppid);
    else if (!strcmp(name, "last-clone")) last_page(SYS_fork);
    else if (!strcmp(name, "files")) files();
    else if (!strcmp(name, "frame-rsp")) frame_rsp();
    else if (!strcmp(name, "frame-ss")) frame_ss();
    else if (!strcmp(name, "frame-flags")) frame_flags();
    else if (!strcmp(name, "frame-exits")) frame_exits();
    else if (!strcmp(name, "fault-stack")) expect_segv_from(push_outside, "stack fault status");
    else if (!strcmp(name, "fault-segment")) expect_segv_from(enter_missing_segment, "segment status");
    else if (!strcmp(name, "fault-align")) fault_align();
    else if (!strcmp(name, "fault-other")) fault_other();
    else check(0, "unknown case");
    // The kernel still runs other programs and wakes sleepers.
    usleep(50000);
    dprintf(STDOUT_FILENO, "USER_MEMORY_PASS %s\n", name);
    return 0;
}
