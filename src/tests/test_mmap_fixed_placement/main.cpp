// MAP_FIXED / MAP_FIXED_NOREPLACE placement errnos must match Linux, because Wine
// reads them: EPERM below mmap_min_addr (its preloader ignores that failure), ENOMEM
// beyond the user address space, and never EINVAL, which Wine's anon_mmap_tryfixed
// treats as "kernel lacks MAP_FIXED_NOREPLACE".
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include "syscall_memory.h"

int main() {
    using brook::MmapFixedPlacementError;
    constexpr uint64_t userEnd = 0x0000800000000000ULL;
    assert(MmapFixedPlacementError(false, 0, 4096) == 0);          // a hint is never refused
    assert(MmapFixedPlacementError(false, 0x1000, 4096) == 0);
    assert(MmapFixedPlacementError(true, 0, 4096) == -1);          // EPERM at zero
    assert(MmapFixedPlacementError(true, 0x1000, 4096) == -1);
    assert(MmapFixedPlacementError(true, 0xf000, 0x2000) == -1);   // starts under the guard
    assert(MmapFixedPlacementError(true, 0x10000, 4096) == 0);     // Wine's first reservation
    // The last page is never mapped: a SYSCALL there returns to 2^47.
    assert(MmapFixedPlacementError(true, userEnd - 4096, 4096) == -12);
    assert(MmapFixedPlacementError(true, userEnd - 8192, 4096) == 0);
    assert(MmapFixedPlacementError(true, userEnd - 8192, 4097) == -12);
    assert(MmapFixedPlacementError(true, userEnd - 4096, 8192) == -12);
    assert(MmapFixedPlacementError(true, userEnd, 4096) == -12);
    assert(MmapFixedPlacementError(true, 0xffff800000000000ULL, 4096) == -12);
    std::puts("MMAP_FIXED_PLACEMENT_PASS");
}
