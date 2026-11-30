#pragma once
#include <stdint.h>
#include "memory/heap.h"
#include "sync/kmutex.h"

namespace brook::nvdrm {
// BO-owned bytes, distinct from allocator residency (which also includes
// granule rounding, VMA-only references and quarantined hardware resources).
// An export transfers its charge to Shared. Imports never duplicate it.
struct MemoryOwnerCounters {
    uint64_t vram_bytes = 0, gart_bytes = 0, peak_bytes = 0;
    uint64_t quarantined_bytes = 0, allocation_failures = 0, failed_bytes = 0;
    uint64_t last_failed_size = 0, vram_fallbacks = 0, bar_overflows = 0;
    uint32_t last_failed_domain = 0;
    bool closed = false;
};
struct MemoryOwner {
    uint32_t refs = 1, pid = 0;
    uint64_t identity = 0;
    KMutex lock{};
    MemoryOwnerCounters counters;
    MemoryOwner* next = nullptr; // live glue registry, protected separately
};
struct MemoryOwnerSnapshot {
    uint32_t pid = 0;
    uint64_t identity = 0;
    MemoryOwnerCounters counters;
};
inline uint64_t g_memory_owner_identity = 0;
inline uint64_t g_memory_allocation_failures = 0;
inline MemoryOwner* MemoryOwnerCreate(uint32_t pid) {
    auto* owner = static_cast<MemoryOwner*>(kmalloc(sizeof(MemoryOwner)));
    if (!owner) return nullptr;
    *owner = MemoryOwner{};
    owner->pid = pid;
    owner->identity = __atomic_add_fetch(&g_memory_owner_identity, 1, __ATOMIC_RELAXED);
    KMutexInit(&owner->lock);
    return owner;
}
inline void MemoryOwnerRef(MemoryOwner* owner) {
    if (owner) __atomic_fetch_add(&owner->refs, 1, __ATOMIC_RELAXED);
}
inline void MemoryOwnerUnref(MemoryOwner* owner) {
    if (owner && __atomic_fetch_sub(&owner->refs, 1, __ATOMIC_ACQ_REL) == 1) kfree(owner);
}
inline MemoryOwnerCounters ReadMemoryOwner(MemoryOwner* owner) {
    if (!owner) return {};
    KMutexLock(&owner->lock);
    const auto counters = owner->counters;
    KMutexUnlock(&owner->lock);
    return counters;
}
inline void MemoryOwnerCharge(MemoryOwner* owner, bool vram, uint64_t bytes) {
    if (!owner) return;
    MemoryOwnerRef(owner);
    KMutexLock(&owner->lock);
    (vram ? owner->counters.vram_bytes : owner->counters.gart_bytes) += bytes;
    const uint64_t total = owner->counters.vram_bytes + owner->counters.gart_bytes;
    if (total > owner->counters.peak_bytes) owner->counters.peak_bytes = total;
    KMutexUnlock(&owner->lock);
}
inline void MemoryOwnerRelease(MemoryOwner* owner, bool vram, uint64_t bytes) {
    if (!owner) return;
    KMutexLock(&owner->lock);
    (vram ? owner->counters.vram_bytes : owner->counters.gart_bytes) -= bytes;
    KMutexUnlock(&owner->lock);
    MemoryOwnerUnref(owner);
}
inline void MemoryOwnerQuarantine(MemoryOwner* owner, uint64_t bytes) {
    if (!owner) return;
    KMutexLock(&owner->lock);
    owner->counters.quarantined_bytes += bytes;
    KMutexUnlock(&owner->lock);
}
inline void MemoryOwnerFailure(MemoryOwner* owner, uint64_t bytes, uint32_t domain) {
    __atomic_fetch_add(&g_memory_allocation_failures, 1, __ATOMIC_RELAXED);
    if (!owner) return;
    KMutexLock(&owner->lock);
    ++owner->counters.allocation_failures;
    owner->counters.failed_bytes += bytes;
    owner->counters.last_failed_size = bytes;
    owner->counters.last_failed_domain = domain;
    KMutexUnlock(&owner->lock);
}
inline void MemoryOwnerFallback(MemoryOwner* owner, bool bar = false) {
    if (!owner) return;
    KMutexLock(&owner->lock);
    ++owner->counters.vram_fallbacks;
    if (bar) ++owner->counters.bar_overflows;
    KMutexUnlock(&owner->lock);
}
inline void MemoryOwnerClose(MemoryOwner* owner) {
    if (!owner) return;
    KMutexLock(&owner->lock);
    owner->counters.closed = true;
    KMutexUnlock(&owner->lock);
    MemoryOwnerUnref(owner);
}
}
