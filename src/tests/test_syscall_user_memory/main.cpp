// Shared host stand-ins: user memory, the current process, the fd table pin
// and logging. Handler-specific dependencies live in the per-file TUs.
#include "harness.h"
#include "user_copy.h"
#include "user_access_scope.h"
#include "fd_table.h"
#include "syscall_internal.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

namespace brook { extern bool g_pendingSignals; }
namespace harness {
namespace {
uint8_t* g_arena;
Access g_pages[ArenaPages];
brook::Process* g_process;
brook::FdEntry g_fds[brook::MAX_FDS];
unsigned g_failures;
}
KernelCanary g_kernel;
unsigned g_refusedKernelCopies;
void (*g_userCopyHook)(uint64_t,uint64_t,bool);
void (*g_wakeHook)(brook::Process*);
bool g_raceUnmapAfterCheck;
void (*g_afterWritableCheckHook)(uint64_t checkedAddress);
void (*g_afterReadableCheckHook)(uint64_t checkedAddress);
bool g_captureSerial;
char g_serialText[1024];
unsigned g_racedUnmaps;
void (*g_blockInterruptibleHook)(brook::Process*);
bool g_admitPreciseTimers;
uint64_t g_preciseDeadlineNs;
unsigned g_userCopies;

void KernelCanary::Fill() { for(uint64_t i=0;i<Size;++i)bytes[i]=static_cast<uint8_t>(0xA5^i); }
bool KernelCanary::Intact() const {
    for(uint64_t i=0;i<Size;++i)if(bytes[i]!=static_cast<uint8_t>(0xA5^i))return false;
    return true;
}

void Reset() {
    if(!g_arena) {
        void* p=mmap(nullptr,ArenaPages*PageSize,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if(p==MAP_FAILED)abort();
        g_arena=static_cast<uint8_t*>(p);
    }
    for(uint64_t i=0;i<ArenaPages*PageSize;++i)g_arena[i]=0;
    for(auto& page:g_pages)page=Access::ReadWrite;
    g_kernel.Fill();
    g_refusedKernelCopies=0;
    g_userCopyHook=nullptr;g_userCopies=0;
    g_wakeHook=nullptr;g_blockInterruptibleHook=nullptr;
    g_admitPreciseTimers=false;g_preciseDeadlineNs=0;
    g_raceUnmapAfterCheck=false;g_afterWritableCheckHook=nullptr;g_afterReadableCheckHook=nullptr;g_captureSerial=false;g_serialText[0]=0;g_racedUnmaps=0;brook::g_pendingSignals=false;
}
uint64_t UserBase() { return reinterpret_cast<uint64_t>(g_arena); }
uint64_t UserAddress(uint64_t offset) { return UserBase()+offset; }
void Protect(uint64_t offset,uint64_t length,Access access) {
    for(uint64_t page=offset/PageSize;page<(offset+length+PageSize-1)/PageSize && page<ArenaPages;++page)
        g_pages[page]=access;
}
bool InArena(uint64_t address,uint64_t length,Access need) {
    const uint64_t base=UserBase();
    if(address<base || length>ArenaPages*PageSize || address-base>ArenaPages*PageSize-length)return false;
    if(!length)return true;
    for(uint64_t page=(address-base)/PageSize;page<=(address-base+length-1)/PageSize;++page) {
        if(g_pages[page]==Access::None)return false;
        if(need==Access::ReadWrite && g_pages[page]!=Access::ReadWrite)return false;
    }
    return true;
}
static bool Refuse(uint64_t address) {
    const uint64_t base=UserBase();
    if(address<base || address>=base+ArenaPages*PageSize)++g_refusedKernelCopies;
    return false;
}

brook::Process* CurrentProcess() { if(!g_process)ResetProcess();return g_process; }
brook::OpenFile* Describe(brook::FdEntry& entry,uint32_t status) {
    // Leaked deliberately: fake finalizers never release descriptions.
    entry.file=brook::OpenFileCreate(status);
    return entry.file;
}
void ResetProcess() {
    if(!g_process)g_process=static_cast<brook::Process*>(calloc(1,sizeof(brook::Process)));
    else for(uint64_t i=0;i<sizeof(brook::Process);++i)reinterpret_cast<uint8_t*>(g_process)[i]=0;
    for(auto& entry:g_fds)entry=brook::FdEntry{};
    g_process->magic=brook::PROCESS_MAGIC;
    g_process->pid=7;g_process->tgid=7;
    g_process->fds=g_fds;
}

void Check(bool condition,const char* expression,const char* file,int line) {
    if(condition)return;
    ++g_failures;fprintf(stderr,"FAIL %s:%d: %s\n",file,line,expression);
}
unsigned Failures() { return g_failures; }
}

// --- Kernel symbols shared by every TU --------------------------------------
// Live-allocation registry: a kfree of a pointer that is not live (double
// free, or a stray pointer) is counted instead of corrupting the host heap.
namespace harness {
unsigned g_invalidFrees;
namespace {
constexpr unsigned LiveSlots=1u<<16;
void* g_live[LiveSlots];
unsigned Slot(void* p) { return static_cast<unsigned>((reinterpret_cast<uintptr_t>(p)>>4)*2654435761u)&(LiveSlots-1); }
void Track(void* p) {
    for(unsigned i=Slot(p),n=0;n<LiveSlots;++n,i=(i+1)&(LiveSlots-1))
        if(!g_live[i] || g_live[i]==reinterpret_cast<void*>(1)) { g_live[i]=p;return; }
}
bool Untrack(void* p) {
    for(unsigned i=Slot(p),n=0;n<LiveSlots && g_live[i];++n,i=(i+1)&(LiveSlots-1))
        if(g_live[i]==p) { g_live[i]=reinterpret_cast<void*>(1);return true; }
    return false;
}
}
}
extern "C" void* kmalloc(uint64_t size) { void* p=malloc(size?size:1);if(p)harness::Track(p);return p; }
extern "C" void kfree(void* p) {
    if(!p)return;
    if(!harness::Untrack(p)) { ++harness::g_invalidFrees;return; }
    free(p);
}

namespace brook {
using harness::Access;
extern "C" void SerialPuts(const char*) {}
extern "C" void SerialPrintf(const char* format,...) {
    if(!harness::g_captureSerial)return;
    const size_t used=__builtin_strlen(harness::g_serialText);
    va_list arguments;va_start(arguments,format);
    vsnprintf(harness::g_serialText+used,sizeof(harness::g_serialText)-used,format,arguments);
    va_end(arguments);
}
extern "C" void SerialPutChar(char) {}
void SerialLock() {}
void SerialUnlock() {}
uint64_t ApicTickCount() { return 1000; }
Process* ProcessCurrent() { return harness::CurrentProcess(); }
void SchedulerKernelRegionEnter(Process*) {}
void SchedulerKernelRegionLeave(Process*) {}
UserAccessScope::UserAccessScope(Process*) {}
UserAccessScope::~UserAccessScope() {}

// With g_raceUnmapAfterCheck set, a successful validation is followed by a
// simulated sibling munmap of the range: a handler that dereferences after
// validating then "writes into unmapped memory", which the tests detect.
static bool RaceAfterCheck(uint64_t address,uint64_t length) {
    if(harness::g_raceUnmapAfterCheck && length) {
        harness::Protect(address-harness::UserBase(),length,Access::None);
        ++harness::g_racedUnmaps;
    }
    return true;
}
bool UserBufferReadable(uint64_t address,uint64_t length) {
    if(!harness::InArena(address,length,Access::Read))return harness::Refuse(address);
    if(harness::g_afterReadableCheckHook)harness::g_afterReadableCheckHook(address);
    return RaceAfterCheck(address,length);
}
bool UserBufferWritable(uint64_t address,uint64_t length) {
    if(!harness::InArena(address,length,Access::ReadWrite))return harness::Refuse(address);
    if(harness::g_afterWritableCheckHook)harness::g_afterWritableCheckHook(address);
    return RaceAfterCheck(address,length);
}
uint64_t CopyFromUserBytes(void* destination,uint64_t source,uint64_t length) {
    ++harness::g_userCopies;if(harness::g_userCopyHook)harness::g_userCopyHook(source,length,false);
    if(!length || !harness::InArena(source,length,Access::Read)) { if(length)harness::Refuse(source);return 0; }
    __builtin_memcpy(destination,reinterpret_cast<const void*>(source),length);return length;
}
uint64_t CopyToUserBytes(uint64_t destination,const void* source,uint64_t length) {
    ++harness::g_userCopies;if(harness::g_userCopyHook)harness::g_userCopyHook(destination,length,true);
    if(!length || !harness::InArena(destination,length,Access::ReadWrite)) { if(length)harness::Refuse(destination);return 0; }
    __builtin_memcpy(reinterpret_cast<void*>(destination),source,length);return length;
}
int CopyUserCStringResult(uint64_t address,char* destination,uint32_t capacity) {
    if(!destination || !capacity)return -22;
    for(uint32_t i=0;i<capacity;++i) {
        if(!harness::InArena(address+i,1,Access::Read)) { harness::Refuse(address+i);return -14; }
        destination[i]=*reinterpret_cast<const char*>(address+i);
        if(!destination[i])return 0;
    }
    destination[capacity-1]=0;return -36;
}
bool CopyUserCString(uint64_t address,char* destination,uint32_t capacity) {
    return CopyUserCStringResult(address,destination,capacity)==0;
}

bool StrEq(const char* a,const char* b) {
    while(*a && *b) { if(*a++!=*b++)return false; }
    return *a==*b;
}
// Scheduling and locking: tests never block; a wait returns at once.
bool g_pendingSignals;
bool HasPendingSignals() { return g_pendingSignals; }
bool HasReadInterruptSignal() { return g_pendingSignals; }
void WakeProcess(Process* p) { if(harness::g_wakeHook)harness::g_wakeHook(p); }
}
void (*g_schedulerBlockHook)(brook::Process*);
namespace brook {
void SchedulerBlock(Process* p) { if(g_schedulerBlockHook)g_schedulerBlockHook(p);else g_pendingSignals=true; }
// Killable waits are ordinary blocks to these tests (they replaced SchedulerBlock).
void SchedulerBlockKillable(Process* p) { SchedulerBlock(p); }
void SchedulerBlockInterruptible(Process* p) { if(harness::g_blockInterruptibleHook)harness::g_blockInterruptibleHook(p);else g_pendingSignals=true; }
bool ApicHighresDeadlinesEnabled() { return harness::g_admitPreciseTimers; }
void SchedulerBlockInterruptibleUntil(Process* p, uint64_t deadline, uint64_t fallbackTick) {
    if (harness::g_admitPreciseTimers) harness::g_preciseDeadlineNs = deadline;
    p->wakeupTick = fallbackTick;
    SchedulerBlockInterruptible(p);
}
void SchedulerUnblock(Process* p) { if(harness::g_wakeHook)harness::g_wakeHook(p); }
void KMutexInit(KMutex*) {}
void KMutexLock(KMutex*) {}
void KMutexUnlock(KMutex*) {}
FdEntry* FdGetRef(Process* proc,int fd) {
    if(!proc || fd<0 || fd>=static_cast<int>(MAX_FDS) || proc->fds[fd].type==FdType::None || proc->fds[fd].closing)return nullptr;
    ++proc->fds[fd].pinCount;return &proc->fds[fd];
}
void FdPut(Process* proc,int fd) { --proc->fds[fd].pinCount; }
}

int main() {
    RunInputWmTests();
    RunDirOpenTests();
    RunRwTests();
    RunSocketTests();
    RunUnixTests();
    RunProcessTests();
    RunMemfdTests();
    RunWaitTests();
    RunValidateRaceTests();
    RunIoctlTests();
    RunGrabTests();
    RunStraceTests();
    RunGpuSubmitTests();
    if(harness::Failures()) { fprintf(stderr,"%u failure(s)\n",harness::Failures());return 1; }
    printf("test_syscall_user_memory: all passed\n");
    return 0;
}
