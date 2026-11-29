#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

extern const unsigned char ia32_probe_start[], ia32_probe_end[], ia32_probe_native[];
extern const unsigned char ia32_fault_start[], ia32_fault_end[];
extern const unsigned char ia32_tls_start[], ia32_tls_end[], ia32_tls_native[];
extern const unsigned char ia32_signal_start[], ia32_signal_end[], ia32_signal_native[];
extern const unsigned char ia32_signal_ud2[];
extern _Noreturn void ia32_sigreturn_from(void *ucontext);
extern void ia32_call_blob(void *entry, void *packet, void *stack);
static volatile sig_atomic_t handled, native_fault_seen;

struct Probe {
    uint32_t pid;
    int32_t unsupported;
    uint32_t cs, ss;
    uint32_t ready, release;
    uint32_t native_entry;
    uint16_t native_cs;
};
_Static_assert(offsetof(struct Probe, native_entry) == 24, "far pointer offset");
_Static_assert(offsetof(struct Probe, native_cs) == 28, "far pointer layout");

static void caught(int number)
{
    (void)number;
    handled++;
}

static void native_fault_handler(int number, siginfo_t *info, void *ucontext)
{
    ucontext_t *context = ucontext;
    uint16_t cs;
    __asm__ volatile("mov %%cs,%0" : "=r"(cs));
    assert(number == SIGILL && info->si_signo == SIGILL);
    assert((uint16_t)context->uc_mcontext.gregs[REG_CSGSFS] == cs);
    context->uc_mcontext.gregs[REG_RIP] += 2;
    native_fault_seen++;
}

static void *map_low(int flags)
{
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_32BIT | MAP_ANONYMOUS | flags, -1, 0);
    assert(p != MAP_FAILED && (uintptr_t)p <= UINT32_MAX - 4096);
    return p;
}

static void *code_blob(const unsigned char *begin, const unsigned char *end)
{
    void *code = map_low(MAP_PRIVATE);
    memcpy(code, begin, (uintptr_t)end - (uintptr_t)begin);
    assert(mprotect(code, 4096, PROT_READ | PROT_EXEC) == 0);
    return code;
}

static int64_t int80_arg(uint32_t number, const void *pointer)
{
    uint64_t result = number;
    __asm__ volatile("int $0x80" : "+a"(result) : "b"((uintptr_t)pointer) : "memory", "cc");
    return (int64_t)result;
}

static int64_t int80(uint32_t number)
{
    return int80_arg(number, NULL);
}

enum { SET_THREAD_AREA = 243, GET_THREAD_AREA = 244, TLS_FLAGS = 0x51, TLS_EMPTY = 0x28 };
enum { SET_GS = 0x1001, GET_FS = 0x1003, GET_GS = 0x1004 };
struct UserDesc { int32_t entry; uint32_t base, limit, flags; };
struct TlsProbe {
    struct UserDesc desc;
    uint32_t fs_word, gs_word;
    int32_t compat_get;
    uint16_t selector;
    uint64_t native_fs;
    uint32_t native_entry;
    uint16_t native_cs;
    uint32_t word, spins;
    int32_t compat_set;
    struct UserDesc clear_ss;
    int32_t compat_clear_ss;
    struct UserDesc stack_desc;
};
_Static_assert(offsetof(struct TlsProbe, selector) == 28, "selector offset");
_Static_assert(offsetof(struct TlsProbe, native_fs) == 32, "native FS offset");
_Static_assert(offsetof(struct TlsProbe, native_entry) == 40, "far pointer offset");
_Static_assert(offsetof(struct TlsProbe, spins) == 52, "compat spin count");
_Static_assert(offsetof(struct TlsProbe, compat_set) == 56, "compat set status");
_Static_assert(offsetof(struct TlsProbe, clear_ss) == 60, "compat SS descriptor");
_Static_assert(offsetof(struct TlsProbe, compat_clear_ss) == 76, "compat SS clear status");

static struct UserDesc tls_read(struct UserDesc *user, int32_t index)
{
    user->entry = index;
    assert(int80_arg(GET_THREAD_AREA, user) == 0);
    return *user;
}

static void tls_set(struct UserDesc *user, int32_t index, uint32_t base, uint32_t flags)
{
    *user = (struct UserDesc){index, base, base ? 0xfffff : 0, flags};
    assert(int80_arg(SET_THREAD_AREA, user) == 0);
}

static void load_gs(uint16_t selector)
{
    __asm__ volatile("mov %0, %%gs" : : "r"(selector) : "memory");
}

static uint32_t read_gs_word(void)
{
    uint32_t word;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(word) : : "memory");
    return word;
}

static void tls_slot_tests(struct UserDesc *user)
{
    uint32_t base = (uintptr_t)user;
    assert(int80_arg(GET_THREAD_AREA, NULL) == -EFAULT);
    assert(int80_arg(SET_THREAD_AREA, NULL) == -EFAULT);

    for (int index = 12; index <= 14; ++index) {
        struct UserDesc empty = tls_read(user, index);
        assert(empty.flags == TLS_EMPTY && empty.base == 0);
    }

    *user = (struct UserDesc){11, base, 0xfffff, TLS_FLAGS};
    assert(int80_arg(SET_THREAD_AREA, user) == -EINVAL);
    assert(int80_arg(GET_THREAD_AREA, user) == -EINVAL);
    *user = (struct UserDesc){12, base, 0xfffff, 0};
    assert(int80_arg(SET_THREAD_AREA, user) == -EINVAL);
    *user = (struct UserDesc){12, base, 0xfffff, TLS_FLAGS | 0x20};
    assert(int80_arg(SET_THREAD_AREA, user) == -EINVAL);
    *user = (struct UserDesc){12, base, 0xfffff, TLS_FLAGS | 4};
    assert(int80_arg(SET_THREAD_AREA, user) == -EINVAL);

    // A read-only descriptor argument cannot return its allocated index.
    struct UserDesc *readonly = map_low(MAP_PRIVATE);
    *readonly = (struct UserDesc){-1, base, 0xfffff, TLS_FLAGS};
    assert(mprotect(readonly, 4096, PROT_READ) == 0);
    assert(int80_arg(SET_THREAD_AREA, readonly) == -EFAULT);
    assert(munmap(readonly, 4096) == 0);

    for (int index = 12; index <= 14; ++index) {
        tls_set(user, -1, base, TLS_FLAGS);
        assert(user->entry == index);
    }
    *user = (struct UserDesc){-1, base, 0xfffff, TLS_FLAGS};
    assert(int80_arg(SET_THREAD_AREA, user) == -ESRCH);

    tls_set(user, 12, 0, TLS_EMPTY);
    assert(tls_read(user, 12).flags == TLS_EMPTY);
    tls_set(user, -1, base, TLS_FLAGS);
    assert(user->entry == 12);
    for (int index = 12; index <= 14; ++index)
        tls_set(user, index, 0, 0);
}

static void *tls_code;
static uint32_t ready_threads;
enum { TLS_THREADS = 8, TLS_ROUNDS = 32 };

static void *tls_thread(void *cookie)
{
    struct TlsProbe *probe = map_low(MAP_PRIVATE);
    void *stack = map_low(MAP_PRIVATE);
    uint32_t base = (uintptr_t)&probe->word;
    probe->word = 0xabcdef00 + (uintptr_t)cookie;
    probe->native_entry = (uintptr_t)tls_code +
                          ((uintptr_t)ia32_tls_native - (uintptr_t)ia32_tls_start);
    probe->native_cs = 0x33;
    assert(syscall(SYS_arch_prctl, GET_FS, &probe->native_fs) == 0);
    tls_set(&probe->desc, -1, base, TLS_FLAGS);
    assert(probe->desc.entry == 12);
    probe->selector = 0x63;
    probe->clear_ss = (struct UserDesc){13, 0, 0, TLS_EMPTY};
    probe->stack_desc = (struct UserDesc){13, 0, 0xfffff, TLS_FLAGS};
    assert(int80_arg(SET_THREAD_AREA, &probe->stack_desc) == 0);
    load_gs(probe->selector);

    __atomic_add_fetch(&ready_threads, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ready_threads, __ATOMIC_ACQUIRE) < TLS_THREADS)
        sched_yield();
    for (int i = 0; i < TLS_ROUNDS; ++i) {
        // Force off-CPU blocking while holding this thread's GS selector.
        usleep(1000);
        assert(read_gs_word() == probe->word);
        probe->spins = i == 0 ? 250000 : 1;
        ia32_call_blob(tls_code, probe, (unsigned char *)stack + 4080);
        assert(probe->compat_set == 0 && probe->compat_get == 0 && probe->desc.entry == 12 &&
               probe->desc.base == base && probe->desc.limit == 0xfffff &&
               probe->desc.flags == TLS_FLAGS);
        assert(probe->fs_word == probe->word && probe->gs_word == probe->word);
        assert(probe->compat_clear_ss == -EINVAL);
    }

    uint32_t *replacement = (uint32_t *)probe + 100;
    *replacement = ~probe->word;
    tls_set(&probe->desc, 12, (uintptr_t)replacement, TLS_FLAGS);
    assert(read_gs_word() == *replacement);
    tls_set(&probe->desc, 12, 0, TLS_EMPTY);
    uint16_t gs;
    __asm__ volatile("mov %%gs,%0" : "=r"(gs));
    assert(gs == 0);
    assert(munmap(probe, 4096) == 0 && munmap(stack, 4096) == 0);
    return NULL;
}

static void tls_inheritance(struct TlsProbe *probe, const char *program)
{
    uint32_t base = (uintptr_t)&probe->word;
    probe->word = 0xb0075a5a;
    tls_set(&probe->desc, 12, base, TLS_FLAGS);
    load_gs(0x63);
    assert(read_gs_word() == probe->word);

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(tls_read(&probe->desc, 12).base == base);
        assert(read_gs_word() == probe->word);
        execl(program, program, "--tls-reset", (char *)0);
        _exit(224);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(tls_read(&probe->desc, 12).base == base && read_gs_word() == probe->word);
    tls_set(&probe->desc, 12, 0, 0);
}


struct SignalProbe {
    uint64_t native_fs, native_gs;
    uint32_t native_entry;
    uint16_t native_cs;
    uint32_t xmm_word, ax_result, fs_word, gs_word, xmm_result, flags;
    uint16_t return_cs, return_ss;
    uint32_t tls_word;
    struct UserDesc tls;
};
_Static_assert(offsetof(struct SignalProbe, native_entry) == 16, "signal far pointer");
_Static_assert(offsetof(struct SignalProbe, xmm_word) == 24, "signal FP input");
_Static_assert(offsetof(struct SignalProbe, return_cs) == 48, "signal returned mode");

enum SignalTrial {
    SIGNAL_RESUME, SIGNAL_NATIVE_DISPATCH, SIGNAL_BAD_CS, SIGNAL_BAD_SS,
    SIGNAL_HIGH_PC, SIGNAL_HIGH_SP,
    SIGNAL_BAD_FS, SIGNAL_BAD_GS, SIGNAL_CHANGED_TLS, SIGNAL_COPIED_FRAME,
    SIGNAL_TRIALS,
};
static enum SignalTrial fault_trial;
static struct SignalProbe *signal_probe;
static uintptr_t fault_pc, altstack_begin, altstack_end;
static volatile sig_atomic_t fault_seen;
static uint32_t native_gs_word = 0x11224488;
static uint32_t native_dispatch_gs_word = 0x13572468;
static ucontext_t copied_ucontext;
static const uint64_t privileged_flags = (3u << 12) | (1u << 14) | (1u << 17) |
                                         (1u << 19) | (1u << 20);

static _Noreturn void native_dispatch(void)
{
    uint16_t cs, ss;
    uint64_t fs;
    __asm__ volatile("mov %%cs,%0; mov %%ss,%1" : "=r"(cs), "=r"(ss));
    assert(cs == 0x33 && ss == 0x2b && fault_seen == 1);
    assert((uintptr_t)&fs >= altstack_begin && (uintptr_t)&fs < altstack_end);
    assert(syscall(SYS_arch_prctl, GET_FS, &fs) == 0 && fs == signal_probe->native_fs);
    assert(read_gs_word() == native_dispatch_gs_word);
    _exit(0);
}

static void fault_handler(int number, siginfo_t *info, void *ucontext)
{
    uint16_t cs, ss, fs, gs;
    uint64_t native_fs;
    __asm__ volatile("mov %%cs,%0; mov %%ss,%1; mov %%fs,%2; mov %%gs,%3"
                     : "=r"(cs), "=r"(ss), "=r"(fs), "=r"(gs));
    assert(cs == 0x33 && ss == 0x2b && fs == 0 && gs == 0);
    assert(number == SIGILL && info->si_code == ILL_ILLOPN &&
           (uintptr_t)info->si_addr == fault_pc);
    assert((uintptr_t)&native_fs >= altstack_begin && (uintptr_t)&native_fs < altstack_end);
    assert(syscall(SYS_arch_prctl, GET_FS, &native_fs) == 0 &&
           native_fs == signal_probe->native_fs);
    assert(read_gs_word() == native_gs_word);
    assert(errno == EAGAIN);

    ucontext_t *context = ucontext;
    greg_t *regs = context->uc_mcontext.gregs;
    assert((uintptr_t)regs[REG_RIP] == fault_pc);
    assert((uint64_t)regs[REG_CSGSFS] == (0x2bULL << 48 | 0x23));
    assert((uint32_t)regs[REG_RAX] == 0xaa55beef && context->uc_mcontext.fpregs);
    regs[REG_RIP] += 2;             // Skip the two-byte UD2.
    regs[REG_RAX] = 0xd00d2233;
    fault_seen++;

    switch (fault_trial) {
    case SIGNAL_RESUME:
        // A nested native signal return must leave the CS32 record intact.
        assert(kill(getpid(), SIGUSR1) == 0 && handled == 1);
        assert(read_gs_word() == native_gs_word);
        regs[REG_EFL] |= privileged_flags;
        __asm__ volatile("pxor %%xmm0, %%xmm0" ::: "xmm0");
        break;
    case SIGNAL_NATIVE_DISPATCH:
        assert(syscall(SYS_arch_prctl, SET_GS, &native_dispatch_gs_word) == 0);
        regs[REG_CSGSFS] = (0x2bULL << 48) | 0x33;
        regs[REG_RIP] = (uintptr_t)native_dispatch;
        regs[REG_RSP] = altstack_end - 8;
        break;
    case SIGNAL_BAD_CS:
        regs[REG_CSGSFS] = (regs[REG_CSGSFS] & ~0xffffULL) | 0x08;
        break;
    case SIGNAL_BAD_SS:
        regs[REG_CSGSFS] = (regs[REG_CSGSFS] & 0xffffffffffffULL) | (0x10ULL << 48);
        break;
    case SIGNAL_HIGH_PC:
        regs[REG_RIP] |= 1ULL << 32;
        break;
    case SIGNAL_HIGH_SP:
        regs[REG_RSP] |= 1ULL << 32;
        break;
    case SIGNAL_BAD_FS:
        regs[REG_CSGSFS] |= 0x63ULL << 32;
        break;
    case SIGNAL_BAD_GS:
        regs[REG_CSGSFS] |= 0x63ULL << 16;
        break;
    case SIGNAL_CHANGED_TLS:
        tls_set(&signal_probe->tls, 12, 0, 0);
        break;
    case SIGNAL_COPIED_FRAME:
        // The copy has the same user registers, at a different stack address.
        copied_ucontext = *context;
        ia32_sigreturn_from(&copied_ucontext);
    default:
        _exit(225);
    }
}

static void expect_signal(pid_t child, int expected)
{
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == expected);
}

static void signal_trials(void)
{
    void *code = code_blob(ia32_signal_start, ia32_signal_end);
    fault_pc = (uintptr_t)code + ((uintptr_t)ia32_signal_ud2 - (uintptr_t)ia32_signal_start);
    for (int trial = SIGNAL_RESUME; trial < SIGNAL_TRIALS; ++trial) {
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            fault_trial = trial;
            handled = 0;
            fault_seen = 0;
            struct SignalProbe *probe = map_low(MAP_PRIVATE);
            signal_probe = probe;
            assert(syscall(SYS_arch_prctl, GET_FS, &probe->native_fs) == 0);
            probe->native_gs = (uintptr_t)&native_gs_word;
            assert(syscall(SYS_arch_prctl, SET_GS, probe->native_gs) == 0);
            probe->native_entry = (uintptr_t)code +
                ((uintptr_t)ia32_signal_native - (uintptr_t)ia32_signal_start);
            probe->native_cs = 0x33;
            probe->xmm_word = 0xbada1234;
            probe->tls_word = 0xbeef7456;
            tls_set(&probe->tls, 12, (uintptr_t)&probe->tls_word, TLS_FLAGS);

            size_t alt_bytes = 64 * 1024;
            void *alt = mmap((void *)0x120000000ULL, alt_bytes, PROT_READ | PROT_WRITE,
                             MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            assert(alt != MAP_FAILED && (uintptr_t)alt > UINT32_MAX);
            altstack_begin = (uintptr_t)alt;
            altstack_end = altstack_begin + alt_bytes;
            stack_t signal_stack = {.ss_sp = alt, .ss_size = alt_bytes};
            assert(sigaltstack(&signal_stack, NULL) == 0);
            struct sigaction sa = {.sa_flags = SA_SIGINFO | SA_ONSTACK, .sa_sigaction = fault_handler};
            assert(sigemptyset(&sa.sa_mask) == 0);
            assert(sigaction(SIGILL, &sa, NULL) == 0);
            assert(signal(SIGUSR1, caught) != SIG_ERR);
            void *stack = map_low(MAP_PRIVATE);
            errno = EAGAIN;
            ia32_call_blob(code, probe, (unsigned char *)stack + 4080);
            assert(trial == SIGNAL_RESUME && fault_seen == 1 && handled == 1);
            assert(probe->return_cs == 0x23 && probe->return_ss == 0x2b);
            assert(probe->fs_word == probe->tls_word && probe->gs_word == probe->tls_word);
            assert(probe->ax_result == 0xd00d2233 && probe->xmm_result == probe->xmm_word);
            assert((probe->flags & privileged_flags) == 0 && (probe->flags & 0x202) == 0x202);
            assert(read_gs_word() == native_gs_word);
            _exit(0);
        }
        if (trial == SIGNAL_RESUME || trial == SIGNAL_NATIVE_DISPATCH) {
            int status = 0;
            assert(waitpid(child, &status, 0) == child &&
                   WIFEXITED(status) && WEXITSTATUS(status) == 0);
        } else {
            expect_signal(child, SIGSEGV);
        }
    }
    puts("IA32_SIGNAL SIGILL=native sigreturn=CS32 fp=tls=ok nested-native=ok native-dispatch=high-stack,tls-ok bad-frames=8");
}

static pid_t start_probe(void *code, struct Probe *packet, void *stack)
{
    packet->ready = 0;
    packet->release = 0;
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(signal(SIGUSR1, caught) != SIG_ERR);
        ia32_call_blob(code, packet, stack);
        // A forced native syscall observes deferred native signal delivery.
        assert(syscall(SYS_getpid) == packet->pid);
        assert(handled == 1);
        _exit(0);
    }
    while (!__atomic_load_n(&packet->ready, __ATOMIC_ACQUIRE)) {
        int status = 0;
        assert(waitpid(child, &status, WNOHANG) == 0);
        usleep(1000);
    }
    assert(packet->pid == (uint32_t)child && packet->unsupported == -ENOSYS);
    assert(packet->cs == 0x23 && packet->ss == 0x2b);
    return child;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (strcmp(argv[1], "--tls-reset") == 0) {
        uint16_t gs;
        __asm__ volatile("mov %%gs,%0" : "=r"(gs));
        assert(gs == 0);
        struct UserDesc *user = map_low(MAP_PRIVATE);
        assert(tls_read(user, 12).flags == TLS_EMPTY);
        return 0;
    }
    int compat = strcmp(argv[1], "--native") != 0;
    uint16_t cs, ss;
    long pid = syscall(SYS_getpid);
    __asm__ volatile("mov %%cs,%0; mov %%ss,%1" : "=r"(cs), "=r"(ss));
    assert(cs == (compat ? 0x33 : 0x2b) && ss == (compat ? 0x2b : 0x23));
    assert(pid == getpid());
    assert(signal(SIGUSR1, caught) != SIG_ERR);
    assert(kill(getpid(), SIGUSR1) == 0 && handled == 1);
    struct sigaction native_ill = {.sa_flags = SA_SIGINFO, .sa_sigaction = native_fault_handler};
    assert(sigemptyset(&native_ill.sa_mask) == 0);
    assert(sigaction(SIGILL, &native_ill, NULL) == 0);
    __asm__ volatile("ud2" ::: "memory");
    assert(native_fault_seen == 1 && signal(SIGILL, SIG_DFL) != SIG_ERR);
    printf("IA32_NATIVE cs=%#x ss=%#x syscall-and-signals=ok\n", cs, ss);
    fflush(stdout);

    if (!compat) {
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            (void)int80(20);
            _exit(222);
        }
        expect_signal(child, SIGSEGV);
        puts("IA32_CHECKPOINT_OK native-control int80-disabled");
        return 0;
    }

    assert(int80(20) == pid && int80(224) == -ENOSYS);
    pid_t filtered = fork();
    assert(filtered >= 0);
    if (filtered == 0) {
        // The native filter denies getpid only. int80 cannot route around it
        // because this checkpoint has no i386 seccomp architecture contract.
        struct sock_filter instructions[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpid, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
        struct sock_fprog filter = {
            .len = sizeof(instructions) / sizeof(instructions[0]),
            .filter = instructions,
        };
        assert(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
        assert(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter, 0, 0) == 0);
        assert(syscall(SYS_getpid) == -1 && errno == EPERM);
        assert(int80(20) == -ENOSYS);
        assert(int80(SET_THREAD_AREA) == -ENOSYS && int80(GET_THREAD_AREA) == -ENOSYS);
        _exit(0);
    }
    int filtered_status = 0;
    assert(waitpid(filtered, &filtered_status, 0) == filtered &&
           WIFEXITED(filtered_status) && WEXITSTATUS(filtered_status) == 0);
    puts("IA32_NATIVE int80-seccomp-closed");
    void *code = code_blob(ia32_probe_start, ia32_probe_end);
    void *stack = (unsigned char *)map_low(MAP_PRIVATE) + 4080;
    struct Probe *packet = map_low(MAP_SHARED);
    packet->native_entry = (uintptr_t)code + ((uintptr_t)ia32_probe_native - (uintptr_t)ia32_probe_start);
    packet->native_cs = 0x33;
    handled = 0;
    pid_t child = start_probe(code, packet, stack);
    assert(kill(child, SIGUSR1) == 0);
    usleep(40000);
    __atomic_store_n(&packet->release, 1, __ATOMIC_RELEASE);
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("IA32_MIXED cs=0x23 ss=0x2b getpid=ok enosys=ok caught-signal-deferred");

    child = start_probe(code, packet, stack);
    assert(kill(child, SIGKILL) == 0);
    expect_signal(child, SIGKILL);
    puts("IA32_MIXED SIGKILL=ok");

    void *fault = code_blob(ia32_fault_start, ia32_fault_end);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        ia32_call_blob(fault, NULL, stack);
        _exit(223);
    }
    expect_signal(child, SIGILL);
    struct TlsProbe *tls = map_low(MAP_PRIVATE);
    tls_slot_tests(&tls->desc);
    tls_code = code_blob(ia32_tls_start, ia32_tls_end);
    pthread_t threads[TLS_THREADS];
    for (uintptr_t i = 0; i < TLS_THREADS; ++i)
        assert(pthread_create(&threads[i], NULL, tls_thread, (void *)i) == 0);
    for (int i = 0; i < TLS_THREADS; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    tls_inheritance(tls, argv[0]);
    assert(munmap(tls, 4096) == 0);
    puts("IA32_TLS slots=12-14 compat-fs-gs=ok stack-guard=ok switches=256 fork=inherit exec=clear");
    signal_trials();
    puts("IA32_CHECKPOINT_OK mixed-mode compat-fault-fatal");
    return 0;
}
