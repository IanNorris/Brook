#include <cassert>
#include <cstdlib>
#include <vector>
#include <elf.h>
#include "../../kernel/src/core_dump.cpp"

namespace {
struct WorkerIdle {};
brook::KernelThreadFn worker;
unsigned permits, pins, opens, syncs, closes, reads, reports;
uint64_t now = 100, targetGeneration = 41;
uint16_t targetPid = 39;
int syncError;
bool replacementOnWrite;
bool cancelDuringWrite;
uint32_t activeTicket;
brook::AddressSpaceState addressSpace{};
std::vector<unsigned char> emitted;

void RunTicket() {
    try { worker(nullptr); }
    catch (const WorkerIdle&) { return; }
    assert(false);
}

brook::CoreLiveStatus Status(uint32_t ticket) {
    brook::CoreLiveStatus result;
    assert(brook::CoreLiveQuery(ticket, result));
    return result;
}
}

namespace brook {

void KSemaphoreInit(KSemaphore*, int32_t count) { assert(count == 0); permits = 0; }
void KSemaphoreWait(KSemaphore*) { if (!permits) throw WorkerIdle{}; --permits; }
void KSemaphoreSignal(KSemaphore*) { ++permits; }
Process* KernelThreadCreate(const char*, KernelThreadFn fn, void*, uint8_t priority) {
    assert(priority == 3);
    worker = fn;
    return reinterpret_cast<Process*>(uintptr_t{1});
}
void SchedulerAddProcess(Process*) {}
uint64_t ApicTickCount() { return now; }
void AddressSpaceUnref(AddressSpaceState* space) { assert(space == &addressSpace && pins == 1); --pins; }
AddressSpaceState* SchedulerCoreDumpThreads(uint16_t pid, CoreThreadNote* note, uint32_t capacity,
        CoreProcessNote& info, CoreDumpResult& result, uint64_t incarnation) {
    assert(capacity);
    if (pid != targetPid || incarnation != targetGeneration) return nullptr;
    ++pins;
    result.threads = 1;
    info.pid = note[0].pid = pid;
    note[0].registers.rip = 0x200001;
    ++reports;
    return &addressSpace;
}
void KRwLockWriteLock(KRwLock*) {}
void KRwLockWriteUnlock(KRwLock*) {}
int VfsPathRoot(VfsPath*) { return 0; }
void VfsPathRelease(VfsPath) {}
int VfsMkdirAt(const VfsPath&, const VfsPath&, const char*, uint16_t, uint16_t) { return -17; }
Vnode* VfsOpenAt(const VfsPath&, const VfsPath&, const char* path, int flags, uint16_t mode,
                 uint16_t mask, int*, bool) {
    assert(path[0] == '/' && mode == 0600 && mask == 0);
    assert(flags == (VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL));
    ++opens;
    emitted.clear();
    return reinterpret_cast<Vnode*>(uintptr_t{1});
}
int VfsChown(Vnode*, uint32_t, uint32_t) { assert(false); return -1; }
int VfsSync(Vnode*) { ++syncs; return syncError; }
extern "C" int VfsWrite(Vnode*, const void* data, uint64_t size, uint64_t* offset) {
    if (replacementOnWrite) ++targetGeneration;
    if (cancelDuringWrite) assert(CoreLiveCancel(activeTicket));
    assert(*offset + size <= 4u << 20);
    if (emitted.size() < *offset + size) emitted.resize(*offset + size);
    memcpy(emitted.data() + *offset, data, size);
    *offset += size;
    return int(size);
}
extern "C" int VfsTruncate(Vnode*, uint64_t size) { emitted.resize(size); return 0; }
extern "C" void VfsClose(Vnode*) { ++closes; }
uint64_t VmmReadLeaf(PageTable, VirtualAddress) { ++reads; return 0; }
bool VmmCollectRangeAddresses(PageTable, uint64_t, uint64_t, uint64_t*, uint64_t, uint64_t*) {
    ++reads;
    return false;
}
uint32_t UserMappingReadArguments(AddressSpaceState*, uint64_t, void*, uint32_t, bool, bool) {
    ++reads;
    return 0;
}
bool UserMappingReadResidentPage(AddressSpaceState*, uint64_t, uint64_t, void*) { ++reads; return false; }
}

extern "C" void* kmalloc(uint64_t size) { return std::malloc(size); }
extern "C" void kfree(void* ptr) { std::free(ptr); }

int main() {
    using namespace brook;
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/diagnostic.core", true, activeTicket) == -19);
    CoreLiveStart();
    assert(CoreLiveSubmit(targetPid, targetGeneration - 1, "/tmp/diagnostic.core", true, activeTicket) == -3);
    assert(pins == 0 && opens == 0);
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/diagnostic.core", true, activeTicket) == 0);
    const auto first = activeTicket;
    assert(Status(first).ticket.state == CoreLiveState::Queued);
    assert(pins == 1 && opens == 0 && reports == 1);
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/other.core", true, activeTicket) == -11);
    replacementOnWrite = true;
    RunTicket();
    replacementOnWrite = false;
    const auto succeeded = Status(first);
    assert(succeeded.ticket.state == CoreLiveState::Complete && succeeded.threads == 1);
    assert(succeeded.ticket.incarnation == 41 && targetGeneration > 41 && reports == 1);
    assert(pins == 0 && opens == 1 && syncs == 1 && closes == 1 && reads == 0);
    assert(succeeded.bytes == emitted.size());
    Elf64_Ehdr header{};
    memcpy(&header, emitted.data(), sizeof(header));
    assert(header.e_phnum == 1 && header.e_type == ET_CORE);
    Elf64_Phdr program{};
    memcpy(&program, emitted.data() + header.e_phoff, sizeof(program));
    assert(program.p_type == PT_NOTE);
    assert(!CoreLiveCancel(first));

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/next.core", true, activeTicket) == 0);
    CoreLiveStatus stale;
    assert(!CoreLiveQuery(first, stale) && !CoreLiveCancel(first));
    assert(CoreLiveCancel(activeTicket));
    RunTicket();
    assert(Status(activeTicket).ticket.state == CoreLiveState::Canceled);
    assert(pins == 0 && opens == 1 && syncs == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/late.core", true, activeTicket) == 0);
    now += CoreLiveMaxMs;
    RunTicket();
    assert(Status(activeTicket).error == -110 && pins == 0 && opens == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/in-flight.core", true, activeTicket) == 0);
    cancelDuringWrite = true;
    RunTicket();
    cancelDuringWrite = false;
    assert(Status(activeTicket).ticket.state == CoreLiveState::Canceled);
    assert(pins == 0 && opens == 2 && closes == 2 && syncs == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/failed-sync.core", true, activeTicket) == 0);
    syncError = -5;
    RunTicket();
    const auto failed = Status(activeTicket);
    assert(failed.ticket.state == CoreLiveState::Failed && failed.error == -5 && failed.bytes == 0);
    assert(pins == 0 && opens == 3 && syncs == 2 && closes == 3 && reads == 0);
}
