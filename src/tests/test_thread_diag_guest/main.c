// Guest check for per-thread diagnostics (thread_diag.h): comm via prctl and
// /proc writes, /proc/<pid>/task/<tid>/syscall for running and blocked
// threads, brook_syscalls, and (argument "klog", started with
// `run --strace-klog`) strace records in /dev/klog with the rate limit.
// Prints THREAD_DIAG_OK or THREAD_DIAG_FAIL <reason>.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int g_stop;
static volatile pid_t g_named, g_spin, g_reader;
static int g_pipe[2];
static char g_namedGet[16];
static const char* g_mode = "plain";

#define FAIL(...) do { printf("THREAD_DIAG_FAIL %s: ", g_mode); printf(__VA_ARGS__); printf("\n"); fflush(stdout); exit(1); } while (0)

static pid_t Tid(void) { return (pid_t)syscall(SYS_gettid); }
static void SleepMs(int ms) { struct timespec t = {ms / 1000, (ms % 1000) * 1000000L}; nanosleep(&t, 0); }

static int ReadFile(const char* path, char* buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t n = 0; ssize_t r;
    while (n + 1 < cap && (r = read(fd, buf + n, cap - 1 - n)) > 0) n += (size_t)r;
    buf[n] = 0; close(fd);
    return (int)n;
}
static void TaskFile(pid_t tid, const char* leaf, char* buf, size_t cap)
{
    char path[96]; snprintf(path, sizeof(path), "/proc/self/task/%d/%s", tid, leaf);
    if (ReadFile(path, buf, cap) < 0) FAIL("read %s", path);
}

static void* Named(void* arg)
{
    (void)arg;
    g_named = Tid();
    if (pthread_setname_np(pthread_self(), "diag-named")) FAIL("setname self");
    if (prctl(PR_GET_NAME, g_namedGet, 0, 0, 0)) FAIL("PR_GET_NAME");
    while (!g_stop) SleepMs(20);
    return 0;
}
static void* Spin(void* arg)
{
    (void)arg;
    g_spin = Tid();
    while (!g_stop) sched_yield();
    return 0;
}
static void* Reader(void* arg)
{
    (void)arg;
    g_reader = Tid();
    char c;
    (void)read(g_pipe[0], &c, 1);
    return 0;
}

static void CheckName(pid_t tid, const char* want)
{
    char buf[1024], expect[64];
    TaskFile(tid, "comm", buf, sizeof(buf));
    snprintf(expect, sizeof(expect), "%s\n", want);
    if (strcmp(buf, expect)) FAIL("tid %d comm '%s' want '%s'", tid, buf, want);
    TaskFile(tid, "stat", buf, sizeof(buf));
    snprintf(expect, sizeof(expect), "%d (%s) ", tid, want);
    if (strncmp(buf, expect, strlen(expect))) FAIL("tid %d stat '%.40s'", tid, buf);
    TaskFile(tid, "status", buf, sizeof(buf));
    snprintf(expect, sizeof(expect), "Name:\t%s\n", want);
    if (strncmp(buf, expect, strlen(expect))) FAIL("tid %d status '%.40s'", tid, buf);
    printf("THREAD_DIAG tid=%d comm=%s\n", tid, want);
}

static int KlogCheck(pid_t spin)
{
    static char log[256 * 1024];
    int fd = open("/dev/klog", O_RDONLY | O_CLOEXEC);
    if (fd < 0) FAIL("open /dev/klog %d", errno);
    size_t n = 0; ssize_t r;
    while (n + 1 < sizeof(log) && (r = read(fd, log + n, sizeof(log) - 1 - n)) > 0) n += (size_t)r;
    log[n] = 0; close(fd);
    char want[64]; snprintf(want, sizeof(want), "[strace:%d] sched_yield(", spin);
    char* line = strstr(log, want);
    if (!line) FAIL("no '%s' in %zu bytes of klog", want, n);
    if (!strstr(line, "comm=diag-spin")) FAIL("spin record lacks comm");
    char sup[64]; snprintf(sup, sizeof(sup), "for tgid %d (limit 200/s)", getpid());
    char* s = strstr(log, sup);
    if (!s) FAIL("no suppressed summary");
    while (s > log && s[-1] != '\n') --s;
    char* e = strchr(s, '\n'); if (e) *e = 0;
    printf("THREAD_DIAG klog: %s\n", s);
    return 0;
}

static unsigned long TaskTicks(pid_t tid)
{
    char buf[512];
    TaskFile(tid,"stat",buf,sizeof(buf));
    char* end=strrchr(buf,')');
    if(!end)FAIL("missing stat fields");
    char* state=NULL;
    char* field=strtok_r(end+1," ",&state);
    unsigned long ticks=0;
    for(int number=3;number<=15 && field;++number,field=strtok_r(NULL," ",&state)) {
        if(number==14 || number==15)ticks+=strtoul(field,NULL,10);
        if(number==15)return ticks;
    }
    FAIL("short stat for tid %d",tid);
}

static unsigned long long NowMs(void)
{
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))FAIL("monotonic clock");
    return (unsigned long long)t.tv_sec*1000+t.tv_nsec/1000000;
}

static unsigned CpuTotals(unsigned long totals[64])
{
    char buf[8192],*lines=NULL;
    unsigned count=0;
    if(ReadFile("/proc/stat",buf,sizeof(buf))<0)FAIL("read /proc/stat");
    for(char* line=strtok_r(buf,"\n",&lines);line;line=strtok_r(NULL,"\n",&lines)) {
        if(strncmp(line,"cpu",3) || line[3]<'0' || line[3]>'9')continue;
        char* field;
        unsigned long index=strtoul(line+3,&field,10);
        if(index!=count || count==64)FAIL("unexpected CPU index %lu",index);
        unsigned long sum=0;
        for(unsigned i=0;i<8;++i) {
            char* next;
            sum+=strtoul(field,&next,10);
            if(next==field)FAIL("short CPU line");
            field=next;
        }
        totals[count++]=sum;
    }
    return count;
}

static void* CpuWakeResponder(void* arg)
{
    const int* pipes=arg;
    char byte;
    while(read(pipes[0],&byte,1)==1)
        if(write(pipes[3],&byte,1)!=1)FAIL("write reply");
    return NULL;
}

static int CheckCpuTotals(void)
{
    int pipes[4];
    pthread_t responder;
    if(pipe(pipes) || pipe(pipes+2) || pthread_create(&responder,NULL,CpuWakeResponder,pipes))
        FAIL("start wake load");
    unsigned long before[64], after[64];
    unsigned cpus=CpuTotals(before), rounds=0;
    if(cpus<2)FAIL("need SMP for wake load");
    const unsigned long long start=NowMs();
    do {
        char byte='x';
        if(write(pipes[1],&byte,1)!=1 || read(pipes[2],&byte,1)!=1)FAIL("wake round trip");
        ++rounds;
    } while(NowMs()-start<1200);
    const unsigned long long elapsed=NowMs()-start;
    if(CpuTotals(after)!=cpus)FAIL("CPU count changed");
    close(pipes[1]);
    if(pthread_join(responder,NULL))FAIL("join responder");
    close(pipes[0]);close(pipes[2]);close(pipes[3]);

    unsigned long lo=~0ul, hi=0;
    for(unsigned cpu=0;cpu<cpus;++cpu) {
        unsigned long delta=after[cpu]-before[cpu];
        if(delta<lo)lo=delta;
        if(delta>hi)hi=delta;
    }
    printf("THREAD_DIAG_ACCOUNT_CPUS rounds=%u cpus=%u wall_ms=%llu min_ticks=%lu max_ticks=%lu\n",
           rounds,cpus,elapsed,lo,hi);
    fflush(stdout);
    return rounds<150 || hi*10>elapsed*115/100+20 || lo*10<elapsed*75/100;
}

static void* NewTaskTicks(void* result)
{
    *(unsigned long*)result=TaskTicks(Tid());
    return NULL;
}

static int Accounting(void)
{
    g_mode="accounting";
    int badCpu=CheckCpuTotals();
    // Give this parent enough time to make inherited ticks distinguishable
    // from the small amount of work completed by each new task.
    volatile unsigned burn=0;
    const unsigned long long start=NowMs();
    do { for(unsigned i=0;i<100000;++i)burn+=i; } while(NowMs()-start<500);
    const unsigned long parent=TaskTicks(Tid());
    if(parent<20)FAIL("parent CPU time too small to check inheritance: %lu",parent);

    pthread_t thread;
    unsigned long threadTicks;
    if(pthread_create(&thread,NULL,NewTaskTicks,&threadTicks) || pthread_join(thread,NULL))
        FAIL("new accounting thread");
    int result[2];
    if(pipe(result))FAIL("new accounting pipe");
    pid_t child=fork();
    if(child<0)FAIL("fork accounting child");
    if(child==0) {
        close(result[0]);
        unsigned long ticks=TaskTicks(Tid());
        _exit(write(result[1],&ticks,sizeof(ticks))!=sizeof(ticks));
    }
    close(result[1]);
    unsigned long forkTicks;
    if(read(result[0],&forkTicks,sizeof(forkTicks))!=sizeof(forkTicks))FAIL("read fork accounting");
    close(result[0]);
    int status;
    if(waitpid(child,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status))
        FAIL("wait for fork accounting");
    printf("THREAD_DIAG_ACCOUNT_TASKS parent_ticks=%lu thread_ticks=%lu fork_ticks=%lu\n",
           parent,threadTicks,forkTicks);
    if(badCpu || threadTicks>=10 || forkTicks>=10)
        FAIL("biased CPU sample or inherited CPU time");
    puts("THREAD_DIAG_OK accounting");
    return 0;
}

int main(int argc, char** argv)
{
    if(argc>1 && !strcmp(argv[1],"accounting"))return Accounting();
    if (argc > 1 && !strcmp(argv[1], "child")) {
        // After exec the inherited comm is replaced by the image name.
        char buf[64];
        if (ReadFile("/proc/self/comm", buf, sizeof(buf)) < 0) return 2;
        printf("THREAD_DIAG exec comm=%s", buf);
        return strcmp(buf, "THRDIAG.ELF\n") ? 3 : 0;
    }
    int klog = argc > 1 && !strcmp(argv[1], "klog");
    if (klog) g_mode = "klog";
    if (pipe(g_pipe)) FAIL("pipe");
    pthread_t a, b, c;
    if (pthread_create(&a, 0, Named, 0) || pthread_create(&b, 0, Spin, 0) || pthread_create(&c, 0, Reader, 0))
        FAIL("pthread_create");
    while (!g_named || !g_spin || !g_reader) SleepMs(5);
    SleepMs(200);
    // Another thread's name: musl writes /proc/self/task/<tid>/comm.
    if (pthread_setname_np(b, "diag-spin")) FAIL("setname other");
    char buf[16384];
    if (strcmp(g_namedGet, "diag-named")) FAIL("PR_GET_NAME '%s'", g_namedGet);
    CheckName(g_named, "diag-named");
    CheckName(g_spin, "diag-spin");
    // Truncation to 15 and a cross-check that a foreign group is refused.
    {
        int fd = open("/proc/self/comm", O_WRONLY | O_TRUNC);
        if (fd < 0 || write(fd, "diag-main-0123456789\n", 21) != 21) FAIL("leader comm write %d", errno);
        close(fd);
        CheckName(getpid(), "diag-main-01234");
        fd = open("/proc/1/comm", O_WRONLY);
        if (fd >= 0) { if (write(fd, "x", 1) != -1 || errno != EINVAL) FAIL("foreign comm write not EINVAL"); close(fd); }
    }
    // Calling thread: inside open (2; openat 257 elsewhere) while its own file is generated.
    {
        char path[96]; snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", Tid());
        int r = ReadFile(path, buf, sizeof(buf));
        if (r < 0 || (strncmp(buf, "2 ", 2) && strncmp(buf, "257 ", 4))) FAIL("self syscall %d '%s'", r, r < 0 ? "" : buf);
        r = ReadFile("/proc/thread-self/syscall", buf, sizeof(buf));
        printf("THREAD_DIAG thread-self syscall: %d %s", r, r < 0 ? "\n" : buf);
    }
    // Blocked reader: "0 <fd> <buf> 0x1 ... sp pc".
    TaskFile(g_reader, "syscall", buf, sizeof(buf));
    { char want[32]; snprintf(want, sizeof(want), "0 0x%x ", g_pipe[0]); if (strncmp(buf, want, strlen(want))) FAIL("reader syscall '%s'", buf); }
    printf("THREAD_DIAG reader syscall: %s", buf);
    TaskFile(g_reader, "brook_syscalls", buf, sizeof(buf));
    if (!strstr(buf, " current 0 for_ms ")) FAIL("reader histogram header '%s'", buf);
    // Spinner: sometimes caught inside sched_yield, otherwise "running".
    int inside = 0, running = 0;
    for (int i = 0; i < 400 && !(inside && running); ++i) {
        TaskFile(g_spin, "syscall", buf, sizeof(buf));
        if (!strncmp(buf, "24 ", 3)) inside++;
        else if (!strcmp(buf, "running\n")) running++;
        else FAIL("spin syscall '%s'", buf);
    }
    if (!inside) FAIL("spinner never seen inside sched_yield");
    printf("THREAD_DIAG spin syscall samples: inside=%d running=%d\n", inside, running);
    TaskFile(g_spin, "brook_syscalls", buf, sizeof(buf));
    char* top = strchr(buf, '\n');
    unsigned long count = 0;
    if (!top || sscanf(top + 1, "24 %lu sched_yield", &count) != 1 || count < 1000) FAIL("spin histogram '%.200s'", buf);
    printf("THREAD_DIAG spin top: 24 %lu sched_yield\n", count);
    {
        char path[96]; snprintf(path, sizeof(path), "/proc/self/task/%d/brook_syscalls", g_spin);
        int fd = open(path, O_WRONLY);
        if (fd < 0 || write(fd, "0\n", 2) != 2) FAIL("reset write %d", errno);
        close(fd);
        TaskFile(g_spin, "brook_syscalls", buf, sizeof(buf));
        unsigned long total = 0, window = 0;
        if (sscanf(buf, "# total %lu window_ms %lu", &total, &window) != 2 || window > 500 || total >= count)
            FAIL("after reset '%.120s'", buf);
    }
    if (klog) { SleepMs(2500); KlogCheck(g_spin); }
    // exec resets the inherited comm.
    prctl(PR_SET_NAME, "diag-forked", 0, 0, 0);
    pid_t child = fork();
    if (child == 0) { execl("/boot/THRDIAG.ELF", "/boot/THRDIAG.ELF", "child", (char*)0); _exit(4); }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        FAIL("exec comm child status 0x%x", status);
    g_stop = 1;
    if (write(g_pipe[1], "x", 1) != 1) FAIL("pipe write");
    pthread_join(a, 0); pthread_join(b, 0); pthread_join(c, 0);
    printf("THREAD_DIAG_OK %s\n", g_mode);
    fflush(stdout);
    return 0;
}
