// H-26 / M-18: wakeup sources for sync files, pipe POLLOUT and eventfds,
// through the real PollWait, read() and write() paths.
#include "harness.h"
#include "intel_bdw_prompt_wake.h"
#include "syscall_poll.cpp"
#include "syscall_eventfd.cpp"
// The real pipe endpoints and poll subscriptions (PipePollNotify).
#include "syscall_pipe.cpp"
#include "syscall_handlers.h"

namespace brook { extern bool g_pendingSignals; }
using namespace harness;
namespace {
brook::Process* g_woken[8];
unsigned g_wakes;
void CountWake(brook::Process* p) { if(g_wakes<8)g_woken[g_wakes]=p;++g_wakes; }
bool Woke(brook::Process* p) { for(unsigned i=0;i<g_wakes && i<8;++i)if(g_woken[i]==p)return true;return false; }
uint64_t g_blockTick;
brook::PipeBuffer* g_drainOnBlock;
void RecordBlock(brook::Process* p) {
    g_blockTick=p->wakeupTick;
    if(g_drainOnBlock) { char sink[16];(void)g_drainOnBlock->read(sink,sizeof(sink)); }
    brook::g_pendingSignals=true; // end the wait after one block
}
brook::Process* OtherProcess() {
    static brook::Process other{};other.magic=brook::PROCESS_MAGIC;other.pid=9;return &other;
}
}

// A pending Intel fence: poll must not sleep the default 50 ms safety tick.
static void PollSyncFile() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    brook::SyncFileData fence{1,0,1,brook::BdwFenceCreate(false)};
    proc->fds[3].type=brook::FdType::SyncFile;proc->fds[3].handle=&fence;
    g_blockInterruptibleHook=RecordBlock;g_blockTick=0;
    brook::pollfd fds[1]{{3,brook::POLLIN,0}};
    CHECK(brook::PollWait(fds,1,1000)==-brook::EINTR);
    // With prompt wakes off, the real wait registry falls back to every tick.
    CHECK(g_blockTick==brook::ApicTickCount()+1);
    // A fence that retires before the wait arms is rechecked, not slept on.
    brook::BdwFenceComplete(fence.fence,true);
    g_blockTick=0;brook::g_pendingSignals=false;
    CHECK(brook::PollWait(fds,1,1000)==1 && fds[0].revents==brook::POLLIN);
    CHECK(g_blockTick==0);
    brook::BdwFenceUnref(fence.fence);
    // The wait helper: a retirement between snapshot and arm means "recheck".
    brook::BdwPromptWakeSet(true);
    brook::SyncFileData pending{1,0,2,brook::BdwFenceCreate(false)};
    {
        brook::SyncFileWait wait;wait.Want(pending);
        brook::BdwGpuEventSignal(brook::BdwGpuEvent::Retire);
        CHECK(wait.Arm());
    }
    {
        brook::SyncFileWait wait;
        CHECK(!wait.Arm() && wait.SafetyMs(50)==50); // nothing pending: unchanged
    }
    brook::BdwFenceUnref(pending.fence);
    brook::BdwPromptWakeSet(false);
}

static brook::BdwFence* g_fenceOnBlock;
static void CompleteFenceOnBlock(brook::Process* p) {
    auto* fence = g_fenceOnBlock;
    g_fenceOnBlock = nullptr;
    if (!fence || !brook::BdwFenceComplete(fence, true) || !Woke(p))
        brook::g_pendingSignals = true;
}

static void PollArmedSyncFile() {
    Reset(); ResetProcess();
    auto* proc = CurrentProcess();
    auto* producer = brook::BdwFenceCreate(false);
    // An exported immutable fence may resolve through a dependency.
    brook::SyncFileData file{1, 0, 3, brook::BdwFenceCreate(true, nullptr, 0, producer)};
    proc->fds[3].type = brook::FdType::SyncFile;
    proc->fds[3].handle = &file;
    brook::pollfd fds[]{{3, brook::POLLIN, 0}};
    CHECK(brook::PollWait(fds, 1, 0) == 0 && fds[0].revents == 0);
    brook::BdwPromptWakeSet(true);
    g_wakes = 0;
    g_wakeHook = CountWake;
    g_blockInterruptibleHook = CompleteFenceOnBlock;
    g_fenceOnBlock = producer;
    CHECK(brook::PollWait(fds, 1, 1000) == 1 && fds[0].revents == brook::POLLIN);
    CHECK(!g_fenceOnBlock && g_wakes == 1 && Woke(proc));
    brook::BdwGpuEventSignal(brook::BdwGpuEvent::Retire);
    CHECK(g_wakes == 1); // one-shot and no lingering registration
    g_wakeHook = nullptr;
    g_blockInterruptibleHook = nullptr;
    brook::BdwPromptWakeSet(false);
    brook::BdwFenceUnref(file.fence);
    brook::BdwFenceUnref(producer);
}

// poll(POLLOUT) on a full pipe write end is woken when a reader drains it.
static void PollPipeWriteEnd() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    auto* pipe=brook::PipeBufferCreate(16);pipe->readers=pipe->writers=1;
    char fill[15];__builtin_memset(fill,'x',sizeof(fill));
    CHECK(pipe->write(fill,sizeof(fill))==15 && pipe->space()==0);
    proc->fds[4].type=brook::FdType::Pipe;proc->fds[4].handle=pipe;proc->fds[4].flags=1;
    g_wakes=0;g_wakeHook=CountWake;g_blockInterruptibleHook=RecordBlock;g_drainOnBlock=pipe;
    brook::pollfd fds[1]{{4,static_cast<short>(4),0}};
    (void)brook::PollWait(fds,1,1000);
    CHECK(Woke(proc));
    g_drainOnBlock=nullptr;
}

// Several waiters on one eventfd all get the wake from one write.
static void EventFdWakesEveryWaiter() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    CHECK(brook::sys_eventfd2(0,0x800,0,0,0,0)==0);
    auto* efd=static_cast<brook::EventFdData*>(proc->fds[0].handle);
    // Two pollers (as poll and epoll_wait register) and a blocked reader.
    brook::EventFdWaitGroup pollerA,pollerB;
    CHECK(pollerA.add(efd,proc) && pollerB.add(efd,OtherProcess()));
    g_wakes=0;g_wakeHook=CountWake;
    const uint64_t one=1;
    __builtin_memcpy(reinterpret_cast<void*>(UserAddress(0)),&one,8);
    CHECK(brook::sys_write(0,UserAddress(0),8,0,0,0)==8);
    CHECK(Woke(proc) && Woke(OtherProcess()));
    // Reading frees capacity: POLLOUT waiters are woken too.
    g_wakes=0;
    CHECK(brook::sys_read(0,UserAddress(64),8,0,0,0)==8);
    CHECK(Woke(OtherProcess()));
    g_wakeHook=nullptr;
}

// Steam gen 415: pipe2() with only one free slot must publish neither end
// (no half-published read end to roll back by number while a sibling can
// dup/fork/close it); with two free slots both ends appear together.
static void PipeAtFullTable() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    for(unsigned fd=0;fd<brook::MAX_FDS;++fd)proc->fds[fd].type=brook::FdType::DevNull;
    proc->fds[700].type=brook::FdType::None;
    const uint64_t out=UserAddress(0);
    __builtin_memset(reinterpret_cast<void*>(out),0xff,8);
    CHECK(brook::sys_pipe2(out,0x80000,0,0,0,0)==-brook::EMFILE);
    CHECK(proc->fds[700].type==brook::FdType::None && proc->fds[700].file==nullptr);
    CHECK(*reinterpret_cast<const int32_t*>(out)==-1); // nothing reported
    proc->fds[900].type=brook::FdType::None;
    CHECK(brook::sys_pipe2(out,0x80000|0x800,0,0,0,0)==0);
    const auto* fds=reinterpret_cast<const int32_t*>(out);
    CHECK(fds[0]==700 && fds[1]==900);
    auto& r=proc->fds[700];auto& w=proc->fds[900];
    CHECK(r.type==brook::FdType::Pipe && w.type==brook::FdType::Pipe && r.handle==w.handle);
    CHECK(r.flags==0 && w.flags==1 && r.fdFlags==1 && w.fdFlags==1);
    CHECK(r.file && w.file && r.file!=w.file);
    CHECK(brook::FdStatus(&r)==0x800 && brook::FdStatus(&w)==(1|0x800));
    auto* pipe=static_cast<brook::PipeBuffer*>(r.handle);
    CHECK(pipe->readers==1 && pipe->writers==1 && pipe->magic==brook::PipeBufferLive);
}

// Poll subscriptions keep a pipe's storage; the last release frees it only
// after every subscriber unlinked, and freed storage is marked dead.
static void PollHoldOutlivesEndpoints() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    auto* pipe=brook::PipeBufferCreate(16);pipe->readers=pipe->writers=1;
    {
        brook::PipePollGroup a,b;
        CHECK(a.add(pipe,proc,1) && b.add(pipe,OtherProcess(),4) && a.add(pipe,proc,4));
        CHECK(pipe->pollHolds==2);
        brook::PipeReleaseEnd(pipe,false);
        brook::PipeReleaseEnd(pipe,true);
        CHECK(pipe->destroyPending && pipe->magic==brook::PipeBufferLive);
    }
    // Both groups unlinked and dropped their holds: the storage was freed
    // (host malloc), so only the counters observed above are checked.
}

static void GpuFdDiagnosticNames() {
    using brook::FdType;
    struct Item { FdType type; const char* name; };
    const Item items[] = {
        {FdType::SyncFile, "anon_inode:sync_file"},
        {FdType::IntelSyncObj, "anon_inode:syncobj_file"},
        {FdType::DrmPrime, "anon_inode:dmabuf"},
        {FdType::IntelPrime, "anon_inode:dmabuf"},
        {FdType::DevDri, "/dev/dri/renderD128"},
        {FdType::DevIntelDri, "/dev/dri/renderD129"},
        {FdType::EventFd, "eventfd"},
    };
    char out[64];
    brook::FdEntry fd{};
    for (const auto& item : items) {
        fd.type = item.type;
        brook::FdDiagnosticPath(fd, out, sizeof(out));
        CHECK(brook::StrEq(out, item.name));
    }
    fd.type = FdType::SyncFile;
    brook::FdDiagnosticPath(fd, out, 5);
    CHECK(brook::StrEq(out, "anon"));
    __builtin_memcpy(fd.dirPath, "/existing", sizeof("/existing"));
    brook::FdDiagnosticPath(fd, out, sizeof(out));
    CHECK(brook::StrEq(out, "/existing"));
}

static void PollAndSelectTimeoutUnits()
{
    for (unsigned precise = 0; precise < 2; ++precise) {
        Reset(); ResetProcess();
        g_admitPreciseTimers = precise != 0;
        auto* timeout = reinterpret_cast<int64_t*>(UserBase());
        const uint64_t now = brook::ClockNowNs(1);
        timeout[1] = 100000; // ppoll: ns
        CHECK(brook::sys_ppoll(0, 0, UserBase(), 0, 0, 0) == -brook::EINTR);
        CHECK(g_preciseDeadlineNs == (precise ? now + 100000 : 0));

        brook::g_pendingSignals = false;
        timeout[1] = 100; // select: µs, updated with the unslept duration
        g_preciseDeadlineNs = 0;
        CHECK(brook::sys_select(0, 0, 0, 0, UserBase(), 0) == -brook::EINTR);
        CHECK(g_preciseDeadlineNs == (precise ? now + 100000 : 0));
        CHECK(timeout[0] == 0 && timeout[1] == (precise ? 100 : 1000));
    }
    Reset(); ResetProcess();
    auto* longTimeout = reinterpret_cast<int64_t*>(UserBase());
    longTimeout[0] = 20000000000LL;
    longTimeout[1] = 100;
    CHECK(brook::sys_select(0, 0, 0, 0, UserBase(), 0) == -brook::EINTR);
    CHECK(longTimeout[0] == 20000000000LL && longTimeout[1] == 1000);
}

void RunWaitTests() {
    PollAndSelectTimeoutUnits();
    GpuFdDiagnosticNames();
    PipeAtFullTable();
    PollHoldOutlivesEndpoints();
    PollSyncFile();
    PollArmedSyncFile();
    PollPipeWriteEnd();
    EventFdWakesEveryWaiter();
}
