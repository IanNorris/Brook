#pragma once

#include "nv_bar1_aperture.h"
#include "nv_bar1_pool.h"
#include "memory/heap.h"
#include "memory/mapping_fault.h"
#include "memory/mapping_transaction.h"
#include "memory/physical_memory.h"
#include "apic.h"
#include "sync/kmutex.h"

namespace brook::nvbar1 {

struct FaultCounters {
    uint64_t faults, hits, retargets, revocations, busy, quarantined;
};

struct BarAlias {
    BarAlias* next;
    uint64_t space, va;
    uint32_t inSlot;
};

template <size_t Capacity>
struct FaultAperture {
    ApertureSlots<Capacity> slots;
    BarAlias* aliases[Capacity]{};
    uint16_t aliasCount[Capacity]{};
    KMutex lock{};
};

constexpr uint16_t kBarAliasLimit = 1024;

inline uint64_t SlotBarOffset(size_t slot) {
    return kPoolBegin + slot * kSlotBytes;
}

// The caller holds the aperture mutex. The drain is the only BAR access
// needed by revocation and runs after CPU translations have been detached.
template <size_t Capacity, class Drain>
bool RevokeBarSlot(FaultAperture<Capacity>& aperture, FaultCounters& stats,
                   size_t slot, uint64_t bar1, Drain drain) {
    // A record may outlive its VMA. The AS identity is never reused, and
    // identical bus addresses from some other mapping are left alone.
    for (auto* a = aperture.aliases[slot]; a;) {
        const uint64_t identity = a->space;
        auto* space = AddressSpaceNextReference(a->space - 1, a->space);
        if (!space) {
            do { a = a->next; } while (a && a->space == identity);
            continue;
        }
        KRwLockWriteLock(&space->mutation);
        bool busy = false, detached = false;
        // A detached alias can still be translated until the ACK below; a
        // concurrent munmap must not let mmap hand its address out before.
        PendingUnmapFlush pending;
        do {
            const auto va = VirtualAddress(a->va);
            const auto pa = PhysicalAddress(bar1 + SlotBarOffset(slot) + a->inSlot);
            const auto leaf = VmmReadLeaf(space->pageTable, va);
            if (VmmLeafBacked(leaf) && VmmLeafPhysical(leaf) == pa) {
                if (space->userAccess.CoversPage(a->va)) busy = true;
                else {
                    (void)VmmDetachOwnedPageIfMatches(space->pageTable, va, pa);
                    pending.Cover(space, a->va, a->va + 4096);
                    detached = true;
                }
            }
            a = a->next;
        } while (a && a->space == identity);
        // A concurrent munmap may have removed the leaf but not yet sent its
        // shootdown. A missing leaf alone does not permit reuse.
        const uint64_t cr3 = space->pageTable.pml4.raw();
        KRwLockWriteUnlock(&space->mutation);
        if (!busy || detached) TlbShootdownUser(cr3, 0, ~uint64_t{0});
        pending.Complete();
        AddressSpaceUnref(space);
        if (busy) {
            __atomic_fetch_add(&stats.busy, 1, __ATOMIC_RELAXED);
            return false;
        }
    }
    if (!drain(bar1)) return false;
    while (auto* a = aperture.aliases[slot]) {
        aperture.aliases[slot] = a->next;
        kfree(a);
    }
    aperture.aliasCount[slot] = 0;
    __atomic_fetch_add(&stats.revocations, 1, __ATOMIC_RELAXED);
    return true;
}

template <size_t Capacity, class Revoke, class Retarget>
MappingFaultResult VisibleBarFault(FaultAperture<Capacity>& aperture, FaultCounters& stats,
                                   Process* actor, AddressSpaceState* space,
                                   const MappingFaultSnapshot& snapshot, uint64_t page, uint32_t access,
                                   uint64_t bar1, uint64_t boVram, uint64_t boBytes,
                                   Revoke revoke, Retarget retarget) {
    using VisibleSlots = ApertureSlots<Capacity>;
    auto* backing = snapshot.range.backing;
    const uint64_t offset = snapshot.range.offset + page - snapshot.range.begin;
    if (offset >= boBytes) return MappingFaultResult::IoError;
    const uint64_t vram = boVram + (offset & ~(nvbar1::kSlotBytes - 1));
    const uint32_t inSlot = offset & (nvbar1::kSlotBytes - 1);
    auto* record = static_cast<BarAlias*>(kmalloc(sizeof(BarAlias)));
    if (!record) return MappingFaultResult::OutOfMemory;

    MappingFaultResult result = MappingFaultResult::IoError;
    KMutexLock(&aperture.lock);
    __atomic_fetch_add(&stats.faults, 1, __ATOMIC_RELAXED);
    size_t slot = aperture.slots.Find(backing, vram);
    if (slot != VisibleSlots::Invalid)
        __atomic_fetch_add(&stats.hits, 1, __ATOMIC_RELAXED);
    // Repeated mmap/unmap at new virtual addresses can leave weak records
    // until pressure. Bound them by revoking the aliases on this slot.
    if (slot != VisibleSlots::Invalid && aperture.aliasCount[slot] >= kBarAliasLimit &&
        !revoke(slot, bar1)) {
        KMutexUnlock(&aperture.lock);
        kfree(record);
        return MappingFaultResult::OutOfMemory;
    }
    if (slot == VisibleSlots::Invalid) {
        for (size_t candidate = aperture.slots.Candidate(); candidate != VisibleSlots::Invalid;) {
            const size_t newer = aperture.slots.Newer(candidate);
            auto* old = const_cast<MappingBacking*>(
                static_cast<const MappingBacking*>(aperture.slots.Get(candidate).backing));
            if (old && !revoke(candidate, bar1)) {
                candidate = newer;
                continue;
            }
            if (!retarget(SlotBarOffset(candidate), vram)) {
                aperture.slots.Quarantine(candidate);
                __atomic_fetch_add(&stats.quarantined, 1, __ATOMIC_RELAXED);
                // Either old or new may be reachable on a failed invalidate.
                // No CPU alias to it is installed, but retain both VRAM BOs.
                MappingBackingRef(backing);
            } else {
                MappingBackingRef(backing);
                (void)aperture.slots.Install(candidate, backing, vram);
                MappingBackingUnref(old);
                slot = candidate;
                __atomic_fetch_add(&stats.retargets, 1, __ATOMIC_RELAXED);
            }
            break;
        }
    }
    if (slot != VisibleSlots::Invalid) {
        MappingTransaction publish(actor, space);
        // The aperture mutex pins the slot while the leaf is prepared.
        const auto physical = PhysicalAddress(bar1 + SlotBarOffset(slot) + inSlot);
        if (publish.Prepare(0, 1) && publish.StagePage(0, physical, false) &&
            publish.LockFaultRange(page, true)) {
            if (!publish.ValidateRange(snapshot, page, access)) {
                // A changed VMA invalidates publication. Destruction drops
                // the unpublished record without releasing borrowed MMIO.
                result = MappingFaultResult::Resolved;
            } else {
                const auto va = VirtualAddress(page);
                const uint64_t flags = VMM_USER | VMM_NO_EXEC | VMM_LEAF_PAT |
                                       (snapshot.range.protection & 2 ? VMM_WRITABLE : 0);
                const auto installed = publish.Publish(0, va, flags, MemTag::Device, space->allocationPid);
                if (installed == VmmMapResult::Mapped) {
                    auto** alias = &aperture.aliases[slot];
                    while (*alias && ((*alias)->space < space->identity ||
                           ((*alias)->space == space->identity && (*alias)->va < page)))
                        alias = &(*alias)->next;
                    if (!*alias || (*alias)->space != space->identity || (*alias)->va != page) {
                        *record = {*alias, space->identity, page, inSlot};
                        *alias = record;
                        record = nullptr;
                        ++aperture.aliasCount[slot];
                    } else (*alias)->inSlot = inSlot;
                    result = MappingFaultResult::Resolved;
                } else if (installed == VmmMapResult::Occupied &&
                           (VmmReadLeaf(space->pageTable, va) & VMM_PRESENT)) {
                    result = MappingFaultResult::Resolved;
                }
            }
        } else result = MappingFaultResult::OutOfMemory;
    }
    KMutexUnlock(&aperture.lock);
    kfree(record);
    return result;
}

} // namespace brook::nvbar1
