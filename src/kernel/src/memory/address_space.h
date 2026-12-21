#pragma once
#include "mapping_ranges.h"
#include "mapping_growth.h"
#include <stdint.h>
#include "address.h"
#include "spinlock.h"
#include "sync/krwlock.h"
#include "paging_admission.h"
#include "user_access_ranges.h"

namespace brook {
struct Process;
struct Vnode;
struct ProcessCleanupCompletion { Process* waiter; volatile bool done; };
struct CompositorVfbAllocation;

// Virtual addresses whose leaves one operation detached and whose TLB
// shootdown has not yet been acknowledged. Mapping operations drop the AS
// lock before their (possibly slow) shootdown, so a hole can become visible
// while another CPU still caches a translation to the retired frame. Non-fixed
// placement must not hand such a hole out: the new owner's accesses could go
// to the old frame. The record lives inside its operation (no allocation),
// is covered while the AS lock that edits the leaves is held, and is
// completed after the acknowledgement.
struct PendingUnmapFlush {
    AddressSpaceState* space = nullptr; // non-null while linked into space
    PendingUnmapFlush* next = nullptr;
    uint64_t begin = 0, end = 0;        // one hull of every detached interval
    void Cover(AddressSpaceState* owner, uint64_t intervalBegin, uint64_t intervalEnd);
    void Complete();                    // after the shootdown acknowledgement; idempotent
};

// Independent of task/PID lifetime. Every sharing task owns a reference;
// faults and mutation jobs may retain additional references across blocking I/O.
struct AddressSpaceState {
    volatile uint32_t references;
    uint64_t identity;
    bool dumpable = true; // read and written atomically, shared by CLONE_VM threads

    uint64_t generation;
    KRwLock mutation;
    PageTable pageTable;
    uint16_t allocationPid;
    bool kernel;
    PagingAdmission pagingAdmission;
    bool pagingApplication; // boot-only executable experiment; fork inherits, exec resets
    bool pagingPressureActive; // advisory application hysteresis; fresh AS/fork recompute
    bool pagingReclaimEnabled; // explicit single-task experiment; mutation protects both
    uint64_t pagingReclaimCursor;
    uint64_t pagingResidentTarget; // soft target in pages; zero disables
    uint64_t pagingRecentFaults[8];
    unsigned pagingRecentNext;
    UserAccessRegistry userAccess;
    volatile uint64_t tlbCpuMask;
    // Shared by CLONE_VM; copied on fork, reset by a fresh exec address space.
    volatile uint32_t membarrierPrivateRegistered;
    uint64_t programBreak;
    // Unhinted mmap takes the lowest fitting hole at or above mmapFloor, so
    // released ranges and their page tables are reused (Linux reuses holes
    // too). mmapNext only records the high-water end for diagnostics.
    uint64_t mmapFloor;
    uint64_t mmapNext;
    IrqSpinLock pendingFlushLock;          // leaf lock; protects pendingFlushes only
    PendingUnmapFlush* pendingFlushes;     // detached intervals awaiting their ACK
    CompositorVfbAllocation* fbAllocations; // legacy graphics backing owned by this AS
    AddressSpaceState* cleanupNext;
    // Weak diagnostic registry: only completed construction is published.
    AddressSpaceState* registryNext;
    bool published;
    uint64_t programBreakLow, programBreakHigh; // bounds of this image, independent of leader exec
    MappingRangeTable ranges; // authoritative mapping extents, permissions and ownership
    static constexpr uint32_t SavedAuxvWords=48;
    uint64_t savedAuxv[SavedAuxvWords];
    uint32_t savedAuxvWords;
    uint64_t argumentStart, argumentEnd; // live, contiguous exec argument strings; mutation protects reads
    uint64_t environmentEnd;             // the environment strings follow at [argumentEnd, environmentEnd)
    // Irreversible for this AS identity. Registry guard serializes publication
    // of every user sharing task with OOM selection, including non-thread clones.
    bool oomTerminating;
    [[no_unique_address]] ActiveMappingGrowth growth; // zero on create/exec/fork; do not copy the parent's history
};

// Single bounded recovery observer. The caller pins the AS while registering;
// the watch itself must remain resident until canceled or completed. It owns
// no AS reference, so it cannot prevent the destruction it is observing.
struct AddressSpaceDestructionWatch {
    uint64_t identity=0;
    volatile bool done=false;
};
// Lowest hole of length at or above start, below limit, that no pending
// shootdown covers. Requires the AS mutation lock that orders range edits.
uint64_t AddressSpaceFindSettledGap(AddressSpaceState* space, uint64_t start,
                                    uint64_t length, uint64_t floor, uint64_t limit);
// Whether [begin,end) intersects an interval whose shootdown is pending.
bool AddressSpaceFlushPending(AddressSpaceState* space, uint64_t begin, uint64_t end);

bool AddressSpaceWatchDestruction(AddressSpaceState*,AddressSpaceDestructionWatch*);
void AddressSpaceCancelDestructionWatch(AddressSpaceDestructionWatch*);

void AddressSpaceKernelInit();
AddressSpaceState* AddressSpaceKernel(); // Immortal; initialized before APs/tasks.
AddressSpaceState* AddressSpaceCreate(uint16_t allocationPid);
void AddressSpacePublish(AddressSpaceState* space);
uint64_t AddressSpaceIdentityCeiling();
// Owned reference to the lowest published identity in (after,ceiling].
// Registry protects acquisition against last-unref/queued teardown.
AddressSpaceState* AddressSpaceNextReference(uint64_t after, uint64_t ceiling);
void AddressSpaceRef(AddressSpaceState* space);
// Raw pointer lifetime must be protected (e.g. file registry lock). Never resurrects zero.
bool AddressSpaceTryRef(AddressSpaceState* space);
// Final release queues destruction to process context; never performs FS I/O.
void AddressSpaceUnref(AddressSpaceState* space);
// Fault guard (fault_guard.cpp): call `visit` for every published space under
// the registry lock, whose holders keep each root frame live. Try-acquire only
// (interrupt context): false, with no visits, when the lock is busy. The
// visitor must not block, allocate or take the registry lock.
bool AddressSpaceVisitPublished(void (*visit)(AddressSpaceState* space, void* context), void* context);
// Execute at most one queued finalizer, exclusively from process context.
bool ProcessCleanupStep();
void ProcessStartCleanupWorker();
// One cleanup-lock snapshot. Includes unpublished/retained user AS lifetimes,
// not just queued work; zero queues alone never proves cleanup is drained.
struct ProcessCleanupStatus {
    uint64_t liveUserAddressSpaces,queuedProcesses,queuedAddressSpaces,activeFinalizers;
    uint64_t completedProcesses,completedAddressSpaces;
};
ProcessCleanupStatus ProcessGetCleanupStatus();
void ProcessQueueDestroy(Process* process);
// Consuming wait only; caller must retain a kernel region across this wait.
void ProcessDestroyAndWait(Process* process);
}
