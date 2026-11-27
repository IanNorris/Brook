// The PMM frees only RAM inside the kernel direct map (memory/direct_map_limit.h). 27 Nov: the
// 64 GB RTX desktop handed out a frame at 16 GiB and PrepareZeroed faulted on its direct-map alias.
#include <cassert>
#include <cstdio>
#include "memory/direct_map_limit.h"

using namespace brook;

int main() {
    constexpr uint64_t G = 1ull << 30, P = 4096;
    static_assert(PagesBelowLimit(0, 10, kDirectMapBytes) == 10, "below");
    static_assert(PagesBelowLimit(kDirectMapBytes, 10, kDirectMapBytes) == 0, "at the limit");
    static_assert(PagesBelowLimit(kDirectMapBytes - 2 * P, 10, kDirectMapBytes) == 2, "straddling");
    // A desktop-like map: low RAM, the PCI hole, then RAM from 4 GiB to 66 GiB.
    struct R { uint64_t start, pages; } map[] = {{0x100000, (0x9c000000 - 0x100000) / P}, {4 * G, (66 - 4) * G / P}};
    uint64_t freed = 0, above = 0, top = 0;
    for (auto& r : map) {
        const uint64_t below = PagesBelowLimit(r.start, r.pages, kDirectMapBytes);
        freed += below; above += r.pages - below;
        if (below) { const uint64_t end = r.start + below * P; if (end > top) top = end; }
    }
    assert(top == kDirectMapBytes);                  // nothing handed out at or above the map
    assert(above == (66 - 16) * G / P);
    assert(freed == (0x9c000000 - 0x100000) / P + 12 * G / P);
    std::printf("test_direct_map_limit: OK (%llu MiB usable, %llu MiB above the map)\n",
                (unsigned long long)(freed * P >> 20), (unsigned long long)(above * P >> 20));
    return 0;
}
