#pragma once

#include "nvrm_r570_obj.h"

namespace brook::nvgsp {

// TU104 dev_pbdma.ref: MEM_OP_A through D latch one HUB operation. The
// nonprivileged sysmem invalidate waits for the HUB acknowledgement.
inline constexpr uint32_t kMemOpA = 0x28;
inline constexpr uint32_t kHostWfi = 0x78;
inline constexpr uint32_t kSysMembar = 0x05u << 27;
inline constexpr uint32_t kSysmemL2Invalidate = 0x0eu << 27;
inline constexpr uint32_t kL2FlushDirty = 0x10u << 27;
inline constexpr uint32_t kGpuPushSlots = 128;
inline constexpr uint32_t kUncachedPushSlotBytes = 64;
inline constexpr uint32_t kCachedPushSlotBytes = 128;
inline constexpr uint32_t kCachedPushBytes = kGpuPushSlots * kCachedPushSlotBytes;
inline constexpr uint32_t kGpuNoPrefetch = 1u << 31;

inline uint32_t* EmitHostMemOp(uint32_t* push, uint32_t operation) {
    *push++ = rm570::host::IncHeader(0, kMemOpA, 4);
    *push++ = 0;
    *push++ = 0;
    *push++ = 0;
    *push++ = operation;
    return push;
}
inline uint32_t* EmitCachedRetire(uint32_t* push) {
    *push++ = rm570::host::IncHeader(0, kHostWfi, 1);
    // Engine switches on the GR runlist already drain the previous target
    // (TU104 dev_ram.ref). Wait for every VEID of the last target here.
    *push++ = 1; // WFI_SCOPE_ALL
    push = EmitHostMemOp(push, kL2FlushDirty);
    return EmitHostMemOp(push, kSysMembar);
}
inline uint32_t* EmitRenderFence(uint32_t* push, uint64_t address, uint32_t seq, bool timestamp,
                                 bool notify = false) {
    namespace h = rm570::host;
    *push++ = h::IncHeader(0, h::SEM_ADDR_LO, 3);
    *push++ = uint32_t(address);
    *push++ = uint32_t(address >> 32);
    *push++ = seq;
    *push++ = h::IncHeader(0, h::SEM_EXECUTE, 1);
    *push++ = h::SEM_EXECUTE_RELEASE | h::SEM_EXECUTE_RELEASE_WFI |
              (timestamp ? h::SEM_EXECUTE_RELEASE_TIMESTAMP : 0);
    if (notify) {
        // Order the volatile semaphore store before the IRQ wakes its CPU poller.
        push = EmitHostMemOp(push, kSysMembar);
        *push++ = h::IncHeader(0, h::NON_STALL_INTERRUPT, 1);
        *push++ = 0;
    }
    return push;
}
static_assert(13 * sizeof(uint32_t) <= kUncachedPushSlotBytes);
static_assert((5 + 2 + 5 + 5 + 13) * sizeof(uint32_t) <= kCachedPushSlotBytes);

struct CachedSubmitFence {
    uint32_t last = 0;
    bool pending = false;

    void Submit(uint32_t seq) { last = seq; pending = true; }
    bool Retired(uint32_t completed) const {
        return !pending || int32_t(completed - last) >= 0;
    }
};

} // namespace brook::nvgsp
