#include <cassert>
#include <cstdlib>
#include <cstring>

#include "pipe.h"
#include "process.h"
#include "rtx_pairing_process.h"
#include "rtx_pairing_worker_image.h"
#include "vfs.h"

namespace {
brook::Process task{};
brook::FdEntry slots[4]{};
brook::AddressSpaceState space{};
brook::Vnode* const root = reinterpret_cast<brook::Vnode*>(1);
unsigned releases = 0, childDisposals = 0, allocations = 0;
bool backing = true, revokedDuringCreate = false, refuseMemory = false;
int imageResult = 0;
}

extern "C" void* kmalloc(uint64_t size)
{
    if (refuseMemory && size == sizeof(brook::OpenFile)) return nullptr;
    ++allocations;
    return std::malloc(size);
}
extern "C" void kfree(void* p) { --allocations; std::free(p); }

namespace brook {
bool UsbSystemPairingBackingAvailable() { return backing; }
Vnode* UsbSystemPairingOpenRoot() { return backing ? root : nullptr; }
void VfsRelease(Vnode* node) { assert(node == root); ++releases; }
int RtxPairingReadWorker(ExecutableImage&) { return imageResult; }
void FreeExecutableImage(ExecutableImage*) {}
void KMutexInit(KMutex*) {}
void PipeReleaseEnd(PipeBuffer* end, bool write)
{
    assert(end);
    if (write) --end->writers;
    else --end->readers;
    if (!end->readers && !end->writers) PipeBufferDestroy(end);
}
void FdReleaseOwnedEntry(const FdEntry& entry)
{
    if (entry.type == FdType::Vnode) VfsRelease(static_cast<Vnode*>(entry.handle));
    if (entry.type == FdType::Pipe) PipeReleaseEnd(static_cast<PipeBuffer*>(entry.handle),false);
    OpenFileRelease(entry.file);
}
Process* ProcessCreateExecutable(const ExecutableImage&, int argc, const char* const* argv,
                                 int envc, const char* const*, const FdEntry* fds, uint32_t uid, uint32_t gid)
{
    assert(argc == 1 && !std::strcmp(argv[0], RtxPairingWorkerPath) && !envc && !uid && !gid);
    task.pid = 7;
    task.incarnation = 9;
    task.addressSpace = &space;
    task.fds = slots;
    space.identity = 15;
    space.dumpable = true;
    for (unsigned i = 0; i < 3; ++i) slots[i] = fds[i];
    slots[3].type = FdType::DebugSerial;
    if (revokedDuringCreate) backing = false;
    return &task;
}
void ProcessDiscardUnpublished(Process* child)
{
    assert(child == &task && !space.dumpable);
    ++childDisposals;
    for (auto& entry : slots) {
        FdReleaseOwnedEntry(entry);
        entry = {};
    }
}
}

int main()
{
    using namespace brook;
    RtxPairingProcess worker{};
    backing = false;
    assert(RtxPairingPrepareProcess(worker) == -19 && !worker.task && !releases);
    backing = true;
    imageResult = -13;
    assert(RtxPairingPrepareProcess(worker) == -13 && !worker.task && releases == 1);
    imageResult = 0;
    refuseMemory = true;
    assert(RtxPairingPrepareProcess(worker) == -12 && !worker.task && releases == 2 && !allocations);
    refuseMemory = false;
    revokedDuringCreate = true;
    assert(RtxPairingPrepareProcess(worker) == -19 && !worker.task && releases == 3 &&
           !allocations && childDisposals == 1);
    backing = true;
    revokedDuringCreate = false;
    assert(RtxPairingPrepareProcess(worker) == 0 && worker.task == &task && worker.actions && allocations == 3);
    assert(RtxPairingPrepareProcess(worker) == -22 && RtxPairingProcessMatches(worker.identity,&task));
    assert(!space.dumpable && slots[0].flags == 0 && slots[0].fdFlags == 1 && slots[3].fdFlags == 1);
    assert(slots[3].handle == root && slots[3].type == FdType::Vnode && !FdStatus(slots+3));
    ++space.identity; // exec with identical PID and incarnation
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    --space.identity;
    ++task.incarnation; // PID reuse
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    --task.incarnation;
    task.isThread = true;
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    task.isThread = false;
    task.euid = 1000;
    assert(!RtxPairingProcessMatches(worker.identity,&task));
    ProcessDiscardUnpublished(worker.task);
    PipeReleaseEnd(worker.actions,true);
    assert(releases == 4 && !allocations && childDisposals == 2);
}
