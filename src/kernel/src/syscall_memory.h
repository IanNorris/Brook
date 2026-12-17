#pragma once

// syscall_memory.h -- internal declarations shared from syscall_memory.cpp.
// Internal to the syscall layer; split from syscall.cpp.

#include "process.h"
#include "memory/mapping_fault.h"
#include "memory/virtual_memory.h"

namespace brook {

MappingFaultResult ResolveMappingFaultForSpace(Process* actor,AddressSpaceState* space,uint64_t address,uint64_t error,uint32_t retryBudget=0,bool allowPageableReclaim=false);

enum MmapFlags : uint64_t {
    MAP_SHARED    = 0x01,
    MAP_PRIVATE   = 0x02,
    MAP_FIXED     = 0x10,
    MAP_FIXED_NOREPLACE = 0x100000,
    MAP_ANONYMOUS = 0x20,
    MAP_32BIT     = 0x40,
    MAP_DENYWRITE = 0x0800,
    MAP_POPULATE  = 0x8000,
};

enum MmapProt : uint64_t {
    PROT_READ     = 0x1,
    PROT_WRITE    = 0x2,
    PROT_EXEC     = 0x4,
};

// Linux answers a fixed placement the process may not use with distinct errnos, and
// Wine depends on them: below mmap_min_addr it is EPERM (the preloader's low
// reservations are best-effort and ignore failure), past the user address space
// ENOMEM. EINVAL is reserved for a kernel that lacks MAP_FIXED_NOREPLACE, which
// Wine's anon_mmap_tryfixed reads as "fall back to a hint", so returning EINVAL
// here made it abandon exact placement. Brook's null guard (64 KiB, like
// mmap_min_addr) cannot be lowered: VmmMapPage refuses user leaves beneath it.
inline int64_t MmapFixedPlacementError(bool exactAddress,uint64_t addr,uint64_t length) {
    constexpr uint64_t userEnd = 0x0000800000000000ULL;
    if (!exactAddress) return 0;
    if (addr < VIRTUAL_NULL_GUARD) return -1; // EPERM
    if (addr>=userEnd || length > userEnd-addr) return -12; // ENOMEM
    return 0;
}
struct MappingBackingGuard {
    MappingBacking* value = nullptr;
    ~MappingBackingGuard() { MappingBackingUnref(value); }
};

} // namespace brook
