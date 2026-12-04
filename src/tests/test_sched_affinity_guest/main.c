// Run in a disposable x86-64 guest with RDTSCP/TSC_AUX CPU indices enabled.
// Usage: SCHAFF.ELF <online CPUs>. The guest owner supplies the external timeout.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(int pass, const char *what, int line)
{
    if (pass) return;
    fprintf(stderr, "SCHED_AFFINITY_FAIL line=%d check=%s errno=%d\n", line, what, errno);
    _Exit(1);
}
#define CHECK(test) check(!!(test), #test, __LINE__)

static unsigned cpu_now(void)
{
    unsigned low, high, aux;
    __asm__ volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(aux) :: "memory");
    return aux;
}

static long get_affinity(pid_t tid, uint64_t bytes, void *mask)
{
    return syscall(SYS_sched_getaffinity, tid, bytes, mask);
}

static long set_affinity(pid_t tid, uint64_t bytes, const void *mask)
{
    return syscall(SYS_sched_setaffinity, tid, bytes, mask);
}

static uint64_t task_mask(pid_t tid)
{
    uint64_t mask = 0;
    CHECK(get_affinity(tid, sizeof(mask), &mask) == sizeof(mask));
    return mask;
}

static uint64_t cpu_bit(unsigned cpu)
{
    CHECK(cpu < 64);
    return UINT64_C(1) << cpu;
}

static void pin(unsigned cpu)
{
    const uint64_t mask = cpu_bit(cpu);
    CHECK(set_affinity(0, sizeof(mask), &mask) == 0);
    // Before making any subsequent syscall, check where the affinity syscall
    // returned. In particular, block/wake cannot accidentally fix this verdict.
    const unsigned observed = cpu_now();
    CHECK(observed == cpu);
    CHECK(task_mask(0) == mask);
}

static void send_byte(int fd)
{
    CHECK(write(fd, "x", 1) == 1);
}

static void recv_byte(int fd)
{
    char byte;
    CHECK(read(fd, &byte, 1) == 1 && byte == 'x');
}

static void wait_success(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

struct worker {
    unsigned high_cpu;
    unsigned next_cpu;
    const char *elf_path;
    int ready[2];
    int wake[2];
    int tid;
    atomic_bool spinning;
    atomic_bool moved;
};

static void *worker_main(void *parameter)
{
    struct worker *worker = parameter;
    // Creation runs on the parent's then-allowed CPU and inherits its mask.
    unsigned inherited_cpu = cpu_now();
    CHECK(inherited_cpu == 0 && task_mask(0) == 1);
    worker->tid = (int)syscall(SYS_gettid);
    pin(worker->high_cpu);
    send_byte(worker->ready[1]);

    // The parent changes our mask while we are entering or sleeping in read.
    recv_byte(worker->wake[0]);
    unsigned resumed = cpu_now();
    CHECK(resumed == worker->next_cpu && task_mask(0) == cpu_bit(worker->next_cpu));

    pin(worker->high_cpu);
    atomic_store_explicit(&worker->spinning, 1, memory_order_release);
    // No syscall/yield during this loop. Only a preemptible IRQ can make us
    // migrate. The single-CPU arm already exercised the blocked-wake path.
    while (worker->high_cpu != worker->next_cpu && cpu_now() != worker->next_cpu)
        __asm__ volatile("pause");
    atomic_store_explicit(&worker->moved, 1, memory_order_release);
    const uint64_t expected = cpu_bit(worker->next_cpu);
    CHECK(task_mask(0) == expected);
    for (unsigned i = 0; i < 100; ++i) {
        CHECK(sched_yield() == 0);
        CHECK(cpu_now() == worker->next_cpu);
    }

    // Fork from a sibling whose mask is different from the group's leader.
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        unsigned child_cpu = cpu_now();
        CHECK(child_cpu == worker->next_cpu && task_mask(0) == expected);
        char cpu_arg[4];
        CHECK(snprintf(cpu_arg, sizeof(cpu_arg), "%u", worker->next_cpu) > 0);
        execl(worker->elf_path, worker->elf_path, "exec-check", cpu_arg, (char *)0);
        CHECK(0 && "exec failed");
    }
    wait_success(child);
    return 0;
}

int main(int argc, char **argv)
{
    // Sample before doing stdio or any check that may implicitly reschedule.
    unsigned entry_cpu = cpu_now();
    if (argc == 3 && argv[1][0] == 'e') {
        unsigned expected = (unsigned)strtoul(argv[2], 0, 10);
        CHECK(entry_cpu == expected && task_mask(0) == cpu_bit(expected));
        return 0;
    }
    CHECK(argc == 2);
    const unsigned cpus = (unsigned)strtoul(argv[1], 0, 10);
    CHECK(cpus >= 1 && cpus <= 64);
    const unsigned high = cpus - 1;
    const uint64_t online = high == 63 ? UINT64_MAX : (cpu_bit(cpus) - 1);
    CHECK(task_mask(0) == online);

    uint64_t wide[2] = {0, UINT64_C(0xdeadbeefcafebabe)};
    CHECK(get_affinity(0, sizeof(wide), wide) == 8 && wide[0] == online);
    CHECK(wide[1] == UINT64_C(0xdeadbeefcafebabe));
    CHECK(get_affinity(0, 7, wide) == -1 && errno == EINVAL);
    CHECK(get_affinity(0, 9, wide) == -1 && errno == EINVAL);
    CHECK(get_affinity(0, 8, (void *)1) == -1 && errno == EFAULT);
    CHECK(get_affinity(-1, 8, wide) == -1 && errno == ESRCH);
    CHECK(set_affinity(0, 0, (void *)1) == -1 && errno == EINVAL);
    CHECK(set_affinity(0, 1, (void *)1) == -1 && errno == EFAULT);
    CHECK(set_affinity(-1, 8, wide) == -1 && errno == ESRCH);
    uint64_t empty = 0;
    CHECK(set_affinity(0, 8, &empty) == -1 && errno == EINVAL);
    if (high < 63) {
        const uint64_t offline = cpu_bit(63);
        CHECK(set_affinity(0, 8, &offline) == -1 && errno == EINVAL);
        const uint64_t mixed = offline | 1;
        CHECK(set_affinity(0, sizeof(wide), &mixed) == 0);
        CHECK(task_mask(0) == 1 && cpu_now() == 0);
    }
    const unsigned char one_byte = 1;
    CHECK(set_affinity(0, (UINT64_C(1) << 32) | 1, &one_byte) == 0);
    CHECK(task_mask(0) == 1 && cpu_now() == 0);
    pin(high);
    pin(0);

    struct worker worker = {
        .high_cpu = high,
        .next_cpu = cpus > 2 ? high - 1 : 0,
        .elf_path = argv[0],
    };
    CHECK(pipe(worker.ready) == 0 && pipe(worker.wake) == 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, 0, worker_main, &worker) == 0);
    recv_byte(worker.ready[0]);
    CHECK(task_mask(worker.tid) == cpu_bit(high));
    const uint64_t next_mask = cpu_bit(worker.next_cpu);
    CHECK(set_affinity(worker.tid, sizeof(next_mask), &next_mask) == 0);
    CHECK(task_mask(0) == 1 && task_mask(worker.tid) == next_mask);
    send_byte(worker.wake[1]);

    while (!atomic_load_explicit(&worker.spinning, memory_order_acquire))
        CHECK(sched_yield() == 0);
    CHECK(set_affinity(worker.tid, sizeof(next_mask), &next_mask) == 0);
    while (!atomic_load_explicit(&worker.moved, memory_order_acquire))
        CHECK(sched_yield() == 0);
    CHECK(pthread_join(thread, 0) == 0);
    CHECK(get_affinity(worker.tid, 8, wide) == -1 && errno == ESRCH);
    CHECK(set_affinity(worker.tid, 8, &online) == -1 && errno == ESRCH);

    CHECK(set_affinity(0, sizeof(online), &online) == 0 && task_mask(0) == online);
    printf("SCHED_AFFINITY_OK cpus=%u mask=%016llx highest_cpu=%u remote_cpu=%u\n",
           cpus, (unsigned long long)online, high, worker.next_cpu);
    return 0;
}
