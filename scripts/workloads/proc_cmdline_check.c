#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Own-process data only; output never contains argv contents. */
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"CMDLINE_CHECK line=%d checks=%u errno=%d\n",__LINE__,checks,errno); exit(1); } } while (0)
static unsigned checks;
static char executable[1024];
static char expected[65536];
static size_t expected_size;

static size_t pack(char *out,int argc,char **argv) {
    size_t n=0;
    for(int i=0;i<argc;++i) { size_t bytes=strlen(argv[i])+1;CHECK(n+bytes<=65536);memcpy(out+n,argv[i],bytes);n+=bytes; }
    return n;
}
static void expect_fd(int fd,const char *want,size_t bytes) {
    char got[65536];size_t n=0;CHECK(lseek(fd,0,SEEK_SET)==0);
    for (;;) {
        /* Small reads exercise offsets through both strings and NUL bytes. */
        ssize_t r=read(fd,got+n,bytes-n<7?bytes-n+1:7);CHECK(r>=0);
        if(!r)break;
        n+=(size_t)r;CHECK(n<=bytes);
    }
    CHECK(n==bytes && !memcmp(got,want,bytes));++checks;
}
static int open_pid(pid_t pid) {
    char path[96];snprintf(path,sizeof(path),"/proc/%ld/cmdline",(long)pid);
    int fd=open(path,O_RDONLY);CHECK(fd>=0);return fd;
}
static void token_write(int fd,char token) { CHECK(write(fd,&token,1)==1); }
static void token_read(int fd,char token) { char got;CHECK(read(fd,&got,1)==1 && got==token); }
static void *thread_check(void *unused) {
    (void)unused;
    char path[128];snprintf(path,sizeof(path),"/proc/self/task/%ld/cmdline",syscall(SYS_gettid));
    int fd=open(path,O_RDONLY);CHECK(fd>=0);expect_fd(fd,expected,expected_size);close(fd);return NULL;
}
static atomic_uint mapping_operations;
static int mapping_fd;

static uint64_t monotonic_us(void)
{
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static void *change_mappings(void *unused)
{
    (void)unused;
    const size_t length = 16 * 4096;
    for (;;) {
        char *anon = mmap(NULL, length, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *file = mmap(NULL, length, PROT_READ,
                          MAP_PRIVATE, mapping_fd, 0);
        CHECK(anon != MAP_FAILED && file != MAP_FAILED);
        anon[0] = *(volatile char *)file;
        CHECK(!mprotect(anon, length, PROT_READ));
        CHECK(!munmap(file, length) && !munmap(anon, length));
        atomic_fetch_add(&mapping_operations, 1);
    }
    return NULL;
}

static int mapping_storm(const char *file_path)
{
    int ready[2];
    CHECK(pipe(ready) == 0);
    const pid_t target = fork();
    CHECK(target >= 0);
    if (!target) {
        close(ready[0]);
        CHECK(!prctl(PR_SET_NAME, "proc-map-target", 0, 0, 0));
        mapping_fd = open(file_path, O_RDONLY);
        CHECK(mapping_fd >= 0);
        pthread_t workers[6];
        for (size_t i = 0; i < sizeof(workers) / sizeof(*workers); ++i)
            CHECK(!pthread_create(&workers[i], NULL, change_mappings, NULL));
        while (atomic_load(&mapping_operations) < 20) usleep(1000);
        token_write(ready[1], 'R');
        for (;;) pause();
    }
    close(ready[1]);
    token_read(ready[0], 'R');
    close(ready[0]);
    const char *names[] = {"comm", "cmdline", "stat"};
    unsigned completed[3] = {0}, again = 0;
    uint64_t max_us[3] = {0};
    const uint64_t deadline = monotonic_us() + 2000000;
    do {
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
            char path[96], data[512];
            snprintf(path, sizeof(path), "/proc/%ld/%s", (long)target, names[i]);
            const uint64_t start = monotonic_us();
            int fd = open(path, O_RDONLY);
            CHECK(fd >= 0);
            const ssize_t n = read(fd, data, sizeof(data) - 1);
            const int error = errno;
            CHECK(!close(fd));
            const uint64_t elapsed = monotonic_us() - start;
            if (elapsed > max_us[i]) max_us[i] = elapsed;
            if (i == 1 && n < 0 && error == EAGAIN) {
                ++again;
                continue;
            }
            CHECK(n > 0);
            data[n] = 0;
            if (i == 0) CHECK(!strcmp(data, "proc-map-target\n"));
            if (i == 1) CHECK(memchr(data, 0, n));
            if (i == 2) CHECK(strstr(data, "(proc-map-target)"));
            ++completed[i];
        }
    } while (monotonic_us() < deadline);
    CHECK(kill(target, SIGKILL) == 0 && waitpid(target, NULL, 0) == target);
    CHECK(completed[0] >= 20 && completed[1] >= 20 && completed[2] >= 20);
    printf("PROC_MAPPING_STORM_PASS comm=%u cmdline=%u stat=%u retries=%u max_us=%llu/%llu/%llu\n",
           completed[0], completed[1], completed[2], again, (unsigned long long)max_us[0],
           (unsigned long long)max_us[1], (unsigned long long)max_us[2]);
    return 0;
}

int main(int argc,char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--mapping-storm"))
        return mapping_storm(argc == 3 ? argv[2] : "/proc/self/exe");
    if(argc==4 && !strcmp(argv[1],"--after-exec")) {
        int input=atoi(argv[2]),output=atoi(argv[3]);
        token_write(output,'X');token_read(input,'Q');return 0;
    }
    ssize_t path_size=readlink("/proc/self/exe",executable,sizeof(executable)-1);
    CHECK(path_size>0);executable[path_size]=0;
    if(argc!=5 || strcmp(argv[1],"--main")) {
        char *args[]={"forged argv zero","--main","original-argument","","tail",NULL};
        execv(executable,args);CHECK(0);
    }
    /* Linux exec strings are contiguous in argv order. */
    for(int i=1;i<argc;++i)CHECK(argv[i-1]+strlen(argv[i-1])+1==argv[i]);
    ++checks;
    expected_size=pack(expected,argc,argv);
    int own=open_pid(getpid());struct stat st;
    CHECK(fstat(own,&st)==0 && st.st_size==0);
    expect_fd(own,expected,expected_size);
    char saved=argv[2][0];argv[2][0]='E';expected_size=pack(expected,argc,argv);
    expect_fd(own,expected,expected_size); /* same open file, live bytes */
    uintptr_t page=(uintptr_t)argv[2]&~(uintptr_t)4095;
    CHECK(mprotect((void*)page,4096,PROT_NONE)==0);
    expect_fd(own,"",0); /* Linux does not force access to PROT_NONE arguments */
    CHECK(mprotect((void*)page,4096,PROT_READ|PROT_WRITE)==0);
    pthread_t worker;CHECK(pthread_create(&worker,NULL,thread_check,NULL)==0);
    CHECK(pthread_join(worker,NULL)==0);
    int to_child[2],from_child[2];CHECK(pipe(to_child)==0 && pipe(from_child)==0);
    pid_t child=fork();CHECK(child>=0);
    if(!child) {
        close(to_child[1]);close(from_child[0]);
        argv[2][0]='C';token_write(from_child[1],'C');token_read(to_child[0],'E');
        char input[24],output[24];snprintf(input,sizeof(input),"%d",to_child[0]);snprintf(output,sizeof(output),"%d",from_child[1]);
        char *args[]={"postexec-zero","--after-exec",input,output,NULL};
        execv(executable,args);_exit(90);
    }
    close(to_child[0]);close(from_child[1]);token_read(from_child[0],'C');
    int foreign=open_pid(child);char child_expected[65536];
    memcpy(child_expected,expected,expected_size);
    size_t argument_offset=strlen(argv[0])+1+strlen(argv[1])+1;
    child_expected[argument_offset]='C';expect_fd(foreign,child_expected,expected_size);
    expect_fd(own,expected,expected_size); /* child edit must remain CoW-private */
    token_write(to_child[1],'E');token_read(from_child[0],'X');
    char input[24],output[24];snprintf(input,sizeof(input),"%d",to_child[0]);snprintf(output,sizeof(output),"%d",from_child[1]);
    char *after[]={"postexec-zero","--after-exec",input,output};
    size_t after_size=pack(child_expected,4,after);
    expect_fd(foreign,child_expected,after_size); /* same FD follows exec's new AS */
    token_write(to_child[1],'Q');siginfo_t info;
    CHECK(waitid(P_PID,child,&info,WEXITED|WNOWAIT)==0);
    expect_fd(foreign,"",0); /* zombie */
    int status;CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    CHECK(lseek(foreign,0,SEEK_SET)==0);char byte;errno=0;
    CHECK(read(foreign,&byte,1)==-1 && errno==ESRCH);++checks;
    close(foreign);close(to_child[1]);close(from_child[0]);
    argv[2][0]=saved;expected_size=pack(expected,argc,argv);expect_fd(own,expected,expected_size);close(own);
    printf("PROC_CMDLINE_PASS checks=%u live/empty/offsets/protection/thread/fork/COW/exec/zombie/departed\n",checks);
    return 0;
}
