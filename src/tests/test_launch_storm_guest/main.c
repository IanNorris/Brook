#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 7
#define BURSTS 6
#define RELOADS 8
#define ROUNDS 32
#define FIXTURE "/boot/BLSTORM.ELF"
#define PERIOD_NS 16666667ull
#define SPINNER_SAMPLES 180
#define COPY_BYTES (256 * 1024)

static void need(int ok, const char *step)
{
    if (ok) return;
    dprintf(2,"BL_STORM_FAIL %s errno=%d\n",step,errno);
    _exit(1);
}

static uint64_t nanoseconds(void)
{
    struct timespec now;
    need(clock_gettime(CLOCK_MONOTONIC, &now) == 0, "clock");
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

struct latency {
    uint64_t deadline, worst_ns;
    unsigned samples, missed;
    unsigned bins[6];
};
static char frame_src[COPY_BYTES], frame_dst[COPY_BYTES];
static volatile char used_frame_byte;

static void frame(struct latency *stats)
{
    stats->deadline += PERIOD_NS;
    const struct timespec until = {
        .tv_sec = (time_t)(stats->deadline / 1000000000ull),
        .tv_nsec = (long)(stats->deadline % 1000000000ull),
    };
    int err;
    do {
        err = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
    } while (err == EINTR);
    need(err == 0, "clock_nanosleep");
    const uint64_t now = nanoseconds();
    const uint64_t late = now > stats->deadline ? now - stats->deadline : 0;
    const unsigned bin = late < 1000000 ? 0 : late < 2000000 ? 1 :
        late < 4000000 ? 2 : late < 8000000 ? 3 : late < PERIOD_NS ? 4 : 5;
    ++stats->bins[bin];
    ++stats->samples;
    if (late > stats->worst_ns) stats->worst_ns = late;
    if (late >= PERIOD_NS) {
        stats->missed += (unsigned)(late / PERIOD_NS);
        stats->deadline += late / PERIOD_NS * PERIOD_NS;
    }
    memcpy(frame_dst, frame_src, COPY_BYTES);
    // The inline barrier makes the whole buffer visible to the workload.
    __asm__ volatile("" : : "r"(frame_dst) : "memory");
    used_frame_byte = frame_dst[stats->samples % COPY_BYTES];
}

static void report(const char *phase, const struct latency *stats, uint64_t iterations)
{
    printf("BL_LATENCY phase=%s n=%u worst_us=%llu missed=%u bins=%u/%u/%u/%u/%u/%u work=%llu\n",
           phase, stats->samples, (unsigned long long)(stats->worst_ns / 1000),
           stats->missed, stats->bins[0], stats->bins[1], stats->bins[2],
           stats->bins[3], stats->bins[4], stats->bins[5],
           (unsigned long long)iterations);
    fflush(stdout);
}

struct spin_shared {
    _Atomic unsigned ready, stop;
    uint64_t iterations[2];
};

static int tcp_eof_socket(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t length = sizeof(address);
    need(listener >= 0 && bind(listener, (struct sockaddr*)&address, length) == 0 &&
         listen(listener, 1) == 0 && getsockname(listener, (struct sockaddr*)&address, &length) == 0,
         "TCP loopback listener");
    int client = socket(AF_INET, SOCK_STREAM, 0);
    need(client >= 0 && connect(client, (struct sockaddr*)&address, length) == 0,
         "TCP loopback connect");
    int server = accept(listener, NULL, NULL);
    need(server >= 0 && close(server) == 0, "TCP loopback peer close");
    close(listener);
    return client;
}

enum spinner_kind { USER_SPIN, UNIX_EOF, TCP_EOF };

static void periodic_with_spinners(const char *name, enum spinner_kind kind)
{
    struct spin_shared *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
                                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    need(shared != MAP_FAILED, "shared spinner state");
    pid_t pids[2];
    for (unsigned i = 0; i < 2; ++i) {
        pids[i] = fork();
        need(pids[i] >= 0, "fork spinner");
        if (!pids[i]) {
            int socket = -1;
            if (kind == UNIX_EOF) {
                int sockets[2];
                need(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
                need(close(sockets[1]) == 0, "close peer");
                socket = sockets[0];
            } else if (kind == TCP_EOF) {
                socket = tcp_eof_socket();
            }
            char byte;
            if (socket >= 0) need(recv(socket, &byte, 1, 0) == 0, "initial receive EOF");
            atomic_fetch_add_explicit(&shared->ready, 1, memory_order_release);
            uint64_t iterations = 0;
            while (!atomic_load_explicit(&shared->stop, memory_order_relaxed)) {
                if (socket >= 0) need(recv(socket, &byte, 1, 0) == 0, "receive EOF");
                ++iterations;
            }
            shared->iterations[i] = iterations;
            _exit(0);
        }
    }
    while (atomic_load_explicit(&shared->ready, memory_order_acquire) != 2) {
        const struct timespec wait = {.tv_nsec = 1000000};
        nanosleep(&wait, NULL);
    }
    struct latency stats = {.deadline = nanoseconds()};
    for (unsigned i = 0; i < SPINNER_SAMPLES; ++i) frame(&stats);
    atomic_store_explicit(&shared->stop, 1, memory_order_relaxed);
    for (unsigned i = 0; i < 2; ++i) {
        int status;
        need(waitpid(pids[i], &status, 0) == pids[i] && WIFEXITED(status) &&
             WEXITSTATUS(status) == 0 && shared->iterations[i] > 0, "spinner exit");
    }
    report(name, &stats, shared->iterations[0] + shared->iterations[1]);
    need(munmap(shared, sizeof(*shared)) == 0, "unmap spinner state");
}

static void churn(unsigned id)
{
    char dir[64],from[96],to[96];
    snprintf(dir,sizeof(dir),"/dev/shm/bl-storm-%u",id);
    snprintf(from,sizeof(from),"%s/from",dir);
    snprintf(to,sizeof(to),"%s/to",dir);
    need(mkdir(dir,0700)==0||errno==EEXIST,"mkdir");
    int notify=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
    need(notify>=0 && inotify_add_watch(notify,dir,IN_MOVED_TO|IN_CREATE|IN_DELETE)>=0,"inotify");
    int ep=epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev={.events=EPOLLIN|EPOLLET};
    need(ep>=0 && epoll_ctl(ep,EPOLL_CTL_ADD,notify,&ev)==0,"epoll register");
    int elf=open(FIXTURE,O_RDONLY|O_CLOEXEC);
    need(elf>=0,"open executable");
    for(unsigned i=0;i<ROUNDS;++i){
        int fd=open(from,O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
        need(fd>=0&&ftruncate(fd,8192)==0,"tmpfs create");
        char *page=mmap(NULL,8192,PROT_READ|PROT_WRITE,MAP_PRIVATE,fd,0);
        need(page!=MAP_FAILED,"tmpfs mmap");
        volatile char *exe=mmap(NULL,4096,PROT_READ,MAP_PRIVATE,elf,0);
        need(exe!=MAP_FAILED && exe[0]==127 && exe[1]=='E',"exec mmap");
        page[4096]=(char)i;
        need(munmap(page,8192)==0,"unmap tmpfs");
        close(fd);
        need(rename(from,to)==0,"rename");
        need(unlink(to)==0,"unlink");
        need(epoll_wait(ep,&ev,1,2000)==1,"edge");
        char events[512];
        need(read(notify,events,sizeof(events))>0,"inotify read");
        need(munmap((void*)exe,4096)==0,"unmap executable");
    }
    close(elf);
    close(ep);
    close(notify);
}

static void launch_burst(struct latency *launch)
{
    for(unsigned i=0;i<WORKERS;++i){
        pid_t pid=fork();
        need(pid>=0,"fork");
        if(!pid){
            char id[16],count[16];
            snprintf(id,sizeof(id),"%u",i);
            snprintf(count,sizeof(count),"%u",RELOADS);
            execl(FIXTURE,FIXTURE,id,count,(char*)0);
            need(0,"initial exec");
        }
    }
    unsigned done=0;
    while(done<WORKERS){
        int status=0;
        pid_t pid=waitpid(-1,&status,WNOHANG);
        need(pid>=0,"waitpid");
        if(pid){need(WIFEXITED(status)&&WEXITSTATUS(status)==0,"worker exit");++done;}
        frame(launch);
    }
}

int main(int argc,char **argv)
{
    if(argc==3){
        unsigned id=(unsigned)atoi(argv[1]),remaining=(unsigned)atoi(argv[2]);
        churn(id);
        if(remaining>1){
            char next[16];
            snprintf(next,sizeof(next),"%u",remaining-1);
            execl(FIXTURE,FIXTURE,argv[1],next,(char*)0);
            need(0,"exec");
        }
        _exit(0);
    }
    memset(frame_src, 127, sizeof(frame_src));
    struct latency idle = {.deadline = nanoseconds()};
    for (unsigned i = 0; i < SPINNER_SAMPLES; ++i) frame(&idle);
    report("idle", &idle, 0);
    const uint64_t start=nanoseconds();
    struct latency launch = {.deadline = start};
    for (unsigned i = 0; i < BURSTS; ++i) launch_burst(&launch);
    report("launch", &launch, BURSTS * WORKERS * RELOADS);
    printf("BL_STORM_PASS bursts=%d workers=%d execs=%d rounds=%d elapsed_ms=%llu\n",
           BURSTS, WORKERS, BURSTS*WORKERS*RELOADS, BURSTS*WORKERS*RELOADS*ROUNDS,
           (unsigned long long)((nanoseconds()-start)/1000000));
    periodic_with_spinners("user-spin", USER_SPIN);
    periodic_with_spinners("unix-eof", UNIX_EOF);
    periodic_with_spinners("tcp-eof", TCP_EOF);
    return 0;
}
