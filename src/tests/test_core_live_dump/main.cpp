#include <cassert>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <map>
#include <string>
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
constexpr uint64_t SharedStart = 0x400000;
constexpr uint64_t SecretStart = 0x800000;
unsigned pageCopies;

struct Receipt {
    std::map<std::string, uint64_t> fields;
    std::vector<std::string> strings;
    void field(const char* name, uint64_t value) { assert(fields.emplace(name, value).second); }
    void text(const char*) {}
    void quoted(const char* value) { strings.emplace_back(value); }
};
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
        CoreProcessNote& info, CoreDumpResult& result, uint64_t incarnation, uint64_t* observed) {
    assert(capacity);
    if (pid != targetPid || (incarnation && incarnation != targetGeneration)) return nullptr;
    *observed = targetGeneration;
    ++pins;
    result.threads = 1;
    __builtin_strcpy(result.executable, "/nix/bin/sample");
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
uint64_t VmmReadLeaf(PageTable, VirtualAddress address) {
    ++reads;
    assert(address.raw() == SharedStart);
    return VMM_PRESENT | VMM_USER;
}
bool VmmCollectRangeAddresses(PageTable, uint64_t begin, uint64_t end, uint64_t* pages, uint64_t capacity,
                              uint64_t* count) {
    ++reads;
    assert(begin == SharedStart && end == begin + 4096 && capacity);
    pages[0] = begin;
    *count = 1;
    return true;
}
uint32_t UserMappingReadArguments(AddressSpaceState*, uint64_t, void*, uint32_t, bool, bool) {
    ++reads;
    return 0;
}
bool UserMappingReadResidentPage(AddressSpaceState*, uint64_t address, uint64_t identity, void* data) {
    assert(address == SharedStart && identity == 1);
    memset(data, 0x7a, 4096);
    ++pageCopies;
    return true;
}
}

extern "C" void* kmalloc(uint64_t size) { return std::malloc(size); }
extern "C" void kfree(void* ptr) { std::free(ptr); }

int main() {
    using namespace brook;
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/diagnostic.core", CoreLiveMode::Notes, activeTicket) == -19);
    CoreLiveStart();
    assert(CoreLiveSubmit(targetPid, targetGeneration - 1, "/tmp/diagnostic.core", CoreLiveMode::Notes, activeTicket) == -3);
    assert(pins == 0 && opens == 0);
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/diagnostic.core", CoreLiveMode::Notes, activeTicket) == 0);
    const auto first = activeTicket;
    assert(Status(first).ticket.state == CoreLiveState::Queued);
    assert(pins == 1 && opens == 0 && reports == 1);
    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/other.core", CoreLiveMode::Notes, activeTicket) == -11);
    replacementOnWrite = true;
    RunTicket();
    replacementOnWrite = false;
    const auto succeeded = Status(first);
    assert(succeeded.ticket.state == CoreLiveState::Complete && succeeded.dump.threads == 1);
    assert(succeeded.ticket.incarnation == 41 && targetGeneration > 41 && reports == 1);
    assert(pins == 0 && opens == 1 && syncs == 1 && closes == 1 && reads == 0);
    assert(succeeded.dump.bytes == emitted.size());
    Elf64_Ehdr header{};
    memcpy(&header, emitted.data(), sizeof(header));
    assert(header.e_phnum == 1 && header.e_type == ET_CORE);
    Elf64_Phdr program{};
    memcpy(&program, emitted.data() + header.e_phoff, sizeof(program));
    assert(program.p_type == PT_NOTE);
    assert(!CoreLiveCancel(first));

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/next.core", CoreLiveMode::Notes, activeTicket) == 0);
    CoreLiveStatus stale;
    assert(CoreLiveQuery(first, stale) && !CoreLiveCancel(first));
    assert(stale.dump.bytes == succeeded.dump.bytes && stale.ticket.state == CoreLiveState::Complete);
    assert(CoreLiveCancel(activeTicket));
    RunTicket();
    assert(Status(activeTicket).ticket.state == CoreLiveState::Canceled);
    assert(pins == 0 && opens == 1 && syncs == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/late.core", CoreLiveMode::Notes, activeTicket) == 0);
    now += CoreLiveMaxMs;
    RunTicket();
    assert(Status(activeTicket).error == -110 && pins == 0 && opens == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/in-flight.core", CoreLiveMode::Notes, activeTicket) == 0);
    cancelDuringWrite = true;
    RunTicket();
    cancelDuringWrite = false;
    assert(Status(activeTicket).ticket.state == CoreLiveState::Canceled);
    assert(pins == 0 && opens == 2 && closes == 2 && syncs == 1);

    assert(CoreLiveSubmit(targetPid, targetGeneration, "/tmp/failed-sync.core", CoreLiveMode::Notes, activeTicket) == 0);
    syncError = -5;
    RunTicket();
    const auto failed = Status(activeTicket);
    assert(failed.ticket.state == CoreLiveState::Failed && failed.error == -5 && failed.dump.bytes == 0);
    assert(pins == 0 && opens == 3 && syncs == 2 && closes == 3 && reads == 0);
    syncError = 0;
    MappingRangeNode shared{}, secret{};
    shared.range.begin = SharedStart;
    shared.range.end = SharedStart + 4096;
    shared.range.identity = 1;
    shared.range.protection = 1;
    shared.range.sharing = MappingSharing::Shared;
    shared.next = &secret;
    secret.range.begin = SecretStart;
    secret.range.end = SecretStart + 4096;
    secret.range.protection = 1;
    secret.range.dumpFlags = MappingSecret;
    addressSpace.ranges.head = &shared;

    const auto pinnedGeneration = targetGeneration;
    assert(CoreLiveSubmit(targetPid, 0, "/tmp/standard.core", CoreLiveMode::Standard, activeTicket) == 0);
    assert(Status(activeTicket).ticket.incarnation == pinnedGeneration);
    ++targetGeneration; // A reused PID cannot retarget work already admitted.
    now += CoreLiveMaxMs;
    RunTicket();
    const auto standard = Status(activeTicket);
    assert(standard.ticket.state == CoreLiveState::Complete && standard.dump.mappings == 0);
    assert(standard.ticket.incarnation == pinnedGeneration && pageCopies == 0);

    assert(CoreLiveSubmit(targetPid, 0, "/tmp/full.core", CoreLiveMode::Full, activeTicket) == 0);
    now += CoreLiveMaxMs;
    RunTicket();
    const auto full = Status(activeTicket);
    assert(full.ticket.state == CoreLiveState::Complete && full.dump.mappings == 1);
    assert(full.ticket.incarnation == targetGeneration && pageCopies == 1);
    memcpy(&header, emitted.data(), sizeof(header));
    assert(header.e_phnum == 2 && full.dump.bytes == emitted.size());
    Receipt receipt;
    CoreLiveWriteStatus(receipt, full);
    assert(receipt.fields.at("ticket") == activeTicket && receipt.fields.at("pid") == targetPid);
    assert(receipt.fields.at("bytes") == emitted.size() && receipt.fields.at("threads") == 1);
    assert(receipt.fields.at("duration_ms") == 0 && receipt.fields.at("errno") == 0);
    assert(receipt.fields.at("excluded_secret_ranges") == 1 && receipt.fields.at("excluded_secret_pages") == 1);
    assert(receipt.fields.at("dropped_data_pages") == 0);
    assert((receipt.strings == std::vector<std::string>{"complete", "full", "/nix/bin/sample", "complete"}));

}
