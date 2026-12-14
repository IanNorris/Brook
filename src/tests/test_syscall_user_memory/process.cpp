// clone/vfork (H-07, H-23, H-25): real sys_clone over a fake process layer.
#include "harness.h"
#include "syscall_process.cpp"
#include <stdlib.h>

using namespace harness;
namespace {
unsigned g_forks,g_threads,g_adds,g_blocks;
bool g_namespaceAdmin;
brook::Process* g_child;
// When set, the next fork/thread birth fails with this cause.
brook::TaskBirthFailure g_birthFailure=brook::TaskBirthFailure::None;
brook::Process* Born(brook::TaskBirthFailure* why);
brook::Process* g_vforkParentWhenRunnable;
// What the child does as soon as it is runnable, before the parent blocks.
void (*g_childRunsFirst)(brook::Process*);
brook::Process* NewChild() {
    auto* child=static_cast<brook::Process*>(calloc(1,sizeof(brook::Process)));
    child->magic=brook::PROCESS_MAGIC;child->pid=8;child->tgid=8;
    return child;
}
brook::Process* Born(brook::TaskBirthFailure* why) {
    if(g_birthFailure==brook::TaskBirthFailure::None)return NewChild();
    brook::TaskBirthNote(why,g_birthFailure);
    return nullptr;
}
}
void harness::SetNamespaceAdmin(bool capable) { g_namespaceAdmin=capable; }
namespace brook {
FsContext* ProcessFsAcquire(Process*) { return nullptr; }
bool FsContextHasNamespaceRoot(FsContext*) { return true; }
void FsContextRelease(FsContext*) {}
Process* ProcessFork(Process*,uint64_t,uint64_t,uint64_t,bool,TaskBirthFailure* why) { ++g_forks;return g_child=Born(why); }
Process* ProcessCreateThread(Process*,uint64_t,uint64_t,uint64_t,uint64_t,bool,TaskBirthFailure* why) { ++g_threads;return g_child=Born(why); }
TaskIdStats SchedulerTaskIdStats() { return {1023,1023,1023,0,1020,1020,40,3,7,0,0,0,0,false}; }
int ProcessUserNamespaceCreate(Process*) { return 0; }
UserNamespace* ProcessUserNamespaceAcquire(Process*) { return nullptr; }
bool ProcessCapable(Process*,UserNamespace*,unsigned) { return g_namespaceAdmin; }
int ProcessFsIsolateMounts(Process*) { return 0; }
int SysvSemClone(Process*,Process*,bool) { return 0; }
void SysvSemExit(Process*) {}
void SysvSemRetireNamespace(const IpcNamespace*) {}
void SysvShmRetireNamespace(const IpcNamespace*) {}
struct MqueueDomain {};
MqueueDomain* MqueueInitialDomain() { static MqueueDomain domain; return &domain; }
MqueueDomain* MqueueDomainCreate(UserNamespace*) { return MqueueInitialDomain(); }
void MqueueDomainRetire(MqueueDomain*) {}
void ProcessDiscardUnpublished(Process*) {}
void ResetSignalActions(uint16_t,bool) {}
void SchedulerAddProcess(Process* child) {
    ++g_adds;
    g_vforkParentWhenRunnable=child->vforkParent;
    if(g_childRunsFirst)g_childRunsFirst(child);
}
bool SchedulerAddProcessWithSeccomp(Process* child, Process*) { SchedulerAddProcess(child); return true; }

}
// Overrides the shared stub for this TU's waits: count blocks and give up
// (terminate the parent) if nothing ever releases it.
static void BlockedParent(brook::Process* parent) {
    if(++g_blocks>3)parent->terminalPending=true;
}

static void Begin() {
    Reset();ResetProcess();g_namespaceAdmin=false;
    g_forks=g_threads=g_adds=g_blocks=0;g_child=nullptr;g_birthFailure=brook::TaskBirthFailure::None;g_vforkParentWhenRunnable=nullptr;g_childRunsFirst=nullptr;
    extern void (*g_schedulerBlockHook)(brook::Process*);
    g_schedulerBlockHook=BlockedParent;
}

static void SetTls() {
    Begin();
    constexpr uint64_t thread=0x00000100|0x00000200|0x00000400|0x00000800|0x00010000|0x00080000;
    // Non-canonical and kernel-half TLS bases are refused before any task exists.
    CHECK(brook::sys_clone(thread,UserAddress(PageSize),0,0,0x8000000000000000ULL,0)==-brook::EPERM);
    CHECK(brook::sys_clone(thread,UserAddress(PageSize),0,0,0xffff800000001000ULL,0)==-brook::EPERM);
    CHECK(brook::sys_clone(0x00080000|17,0,0,0,0x8000000000000000ULL,0)==-brook::EPERM);
    CHECK(g_threads==0 && g_forks==0);
    // clone3 delegates to the same check.
    struct { uint64_t flags,pidfd,child_tid,parent_tid,exit_signal,stack,stack_size,tls; } args{};
    args.flags=thread;args.tls=0x8000000000000000ULL;
    __builtin_memcpy(reinterpret_cast<void*>(UserAddress(0)),&args,sizeof(args));
    CHECK(brook::sys_clone3(UserAddress(0),sizeof(args),0,0,0,0)==-brook::EPERM);
    CHECK(g_threads==0);
    // A canonical user base still creates the thread.
    CHECK(brook::sys_clone(thread,UserAddress(PageSize),0,0,UserAddress(2*PageSize),0)==8);
    CHECK(g_threads==1);
    CHECK(brook::sys_arch_prctl(0x1002,0x8000000000000000ULL,0,0,0,0)==-brook::EPERM);
}

static void VforkChildFirst() {
    Begin();
    auto* parent=CurrentProcess();
    // The child becomes runnable with its parent already published, so an
    // exec or exit before the parent blocks still releases it.
    g_childRunsFirst=[](brook::Process* child) { brook::ProcessVforkRelease(child); };
    const int32_t before=parent->refCount;
    CHECK(brook::sys_vfork(0,0,0,0,0,0)==8);
    CHECK(g_vforkParentWhenRunnable==parent);
    CHECK(g_blocks==0);
    CHECK(!parent->terminalPending);
    CHECK(parent->vforkWaiting==0);
    CHECK(g_child->vforkParent==nullptr);
    CHECK(parent->refCount==before);
}

static void VforkParentWaitsForRelease() {
    Begin();
    auto* parent=CurrentProcess();
    // Spurious wakes (any SchedulerUnblock) do not end the wait; only the
    // release does. Here nothing releases, so the wait runs until the
    // parent is terminated rather than returning after the first wake.
    CHECK(brook::sys_vfork(0,0,0,0,0,0)==8);
    CHECK(g_vforkParentWhenRunnable==parent);
    CHECK(g_blocks==4);
    CHECK(parent->vforkWaiting==1);
    // The release is exactly once and drops the child's parent reference.
    const int32_t held=parent->refCount;
    brook::ProcessVforkRelease(g_child);
    brook::ProcessVforkRelease(g_child);
    CHECK(parent->vforkWaiting==0);
    CHECK(parent->refCount==held-1);
}

static void ChildTid() {
    Begin();
    constexpr uint64_t fork=17|0x01000000|0x00200000|0x00100000; // CHILD_SETTID|CHILD_CLEARTID|PARENT_SETTID
    const uint64_t childTid=UserAddress(0),parentTid=UserAddress(64);
    CHECK(brook::sys_clone(fork,0,parentTid,childTid,0,0)==8);
    // Fork-style clones honour all three TID flags.
    CHECK(g_child->clearChildTid==childTid);
    CHECK(g_child->setChildTid==childTid);
    CHECK(*reinterpret_cast<const int32_t*>(parentTid)==8);
    // A bad PARENT_SETTID address on a fork is ignored, as on Linux.
    CHECK(brook::sys_clone(17|0x00100000,0,g_kernel.Address(),0,0,0)==8);
    CHECK(g_kernel.Intact());
}

static void UtsNamespaceIsolation() {
    using namespace brook;
    Begin();
    auto* parent=ProcessCurrent();
    CHECK(sys_clone(CloneNewUts|17,0,0,0,0,0)==-EPERM);
    CHECK(sys_unshare(CloneNewUts,0,0,0,0,0)==-EPERM);
    CHECK(!g_forks);
    g_namespaceAdmin=true;
    CHECK(sys_clone(CloneNewUts|17,0,0,0,0,0)==8);
    auto* child=g_child;
    CHECK(!ProcessUtsWrite(child,false,"isolated",8));
    char host[UtsNameBytes],domain[UtsNameBytes];
    ProcessUtsRead(parent,host,domain);
    CHECK(!strcmp(host,"brook")&&!strcmp(domain,"(none)"));
    ProcessUtsRead(child,host,domain);
    CHECK(!strcmp(host,"isolated")&&!strcmp(domain,"(none)"));
    ProcessNamespacesRelease(child);
    free(child);
    g_child=nullptr;
    CHECK(!ProcessIpcScope(parent));
    CHECK(!sys_unshare(CloneNewUts|CloneNewIpc,0,0,0,0,0));
    CHECK(ProcessIpcScope(parent));
    CHECK(!ProcessUtsWrite(parent,true,"test-domain",11));
    ProcessUtsRead(parent,host,domain);
    CHECK(!strcmp(host,"brook")&&!strcmp(domain,"test-domain"));
    ProcessNamespacesRelease(parent);
    g_namespaceAdmin=false;
}

// 9 Dec Bugsnax: a full task-ID pool is EAGAIN (Linux copy_process), an
// allocation failure stays ENOMEM, for thread, fork, vfork and clone3 alike.
static void BirthFailureErrno() {
    using brook::TaskBirthFailure;
    constexpr uint64_t thread=0x00000100|0x00000200|0x00000400|0x00000800|0x00010000;
    const struct { TaskBirthFailure cause; int64_t error; } cases[]={
        {TaskBirthFailure::TaskId,-brook::EAGAIN},{TaskBirthFailure::ProcessStruct,-brook::ENOMEM},
        {TaskBirthFailure::KernelStack,-brook::ENOMEM},{TaskBirthFailure::AddressSpace,-brook::ENOMEM},
        {TaskBirthFailure::Setup,-brook::ENOMEM}};
    for(const auto& c:cases) {
        Begin();g_birthFailure=c.cause;
        CHECK(brook::sys_clone(thread,UserAddress(PageSize),0,0,0,0)==c.error);
        CHECK(brook::sys_clone(17,0,0,0,0,0)==c.error);
        CHECK(brook::sys_fork(0,0,0,0,0,0)==c.error);
        CHECK(brook::sys_vfork(0,0,0,0,0,0)==c.error);
        struct { uint64_t flags,pidfd,child_tid,parent_tid,exit_signal,stack,stack_size,tls; } args{};
        args.flags=thread;args.stack=UserAddress(0);args.stack_size=PageSize;
        __builtin_memcpy(reinterpret_cast<void*>(UserAddress(2*PageSize)),&args,sizeof(args));
        CHECK(brook::sys_clone3(UserAddress(2*PageSize),sizeof(args),0,0,0,0)==c.error);
        CHECK(g_threads==2 && g_forks==3 && g_adds==0);
    }
    // A cause-less null (none recorded) keeps the historical ENOMEM.
    CHECK(brook::TaskBirthErrno(TaskBirthFailure::None)==-brook::ENOMEM);
    // The first recorded cause wins.
    TaskBirthFailure why=TaskBirthFailure::None;
    brook::TaskBirthNote(&why,TaskBirthFailure::TaskId);brook::TaskBirthNote(&why,TaskBirthFailure::Setup);
    CHECK(why==TaskBirthFailure::TaskId);brook::TaskBirthNote(nullptr,TaskBirthFailure::Setup);
    // Rate limit: 1..16, then powers of two only.
    unsigned logged=0;
    for(uint64_t i=1;i<=1024;++i)logged+=brook::TaskBirthFailureLogged(i);
    CHECK(logged==16+6); // 32,64,128,256,512,1024
    CHECK(!brook::TaskBirthFailureLogged(0)&&!brook::TaskBirthFailureLogged(17)&&brook::TaskBirthFailureLogged(4096));
    CHECK(!__builtin_strcmp(brook::TaskBirthFailureName(TaskBirthFailure::TaskId),"task-id"));
}

void RunProcessTests() {
    SetTls();
    BirthFailureErrno();
    VforkChildFirst();
    VforkParentWaitsForRelease();
    ChildTid();
    UtsNamespaceIsolation();
    extern void (*g_schedulerBlockHook)(brook::Process*);
    g_schedulerBlockHook=nullptr;
}
