#include <cassert>
#include <cstdio>
#include "memory/direct_map_limit.h"

using namespace brook;

int main() {
    constexpr uint64_t G = 1ull << 30, P = 4096;
    static_assert(PagesBelowLimit(0, 10, kBootIdentityBytes) == 10);
    static_assert(PagesBelowLimit(kBootIdentityBytes, 10, kBootIdentityBytes) == 0);
    static_assert(PagesBelowLimit(kBootIdentityBytes - 2 * P, 10, kBootIdentityBytes) == 2);
    static_assert(PagesBelowLimit(kPhysicalSpan, ~0ull, kPhysicalSpan) == 0);
    static_assert(PagesBelowLimit(kPhysicalSpan-P, ~0ull, kPhysicalSpan) == 1);
    static_assert(DirectMapEnd(0)==4*G && DirectMapEnd(24*G+P)==24*G+kDirectMapLargeBytes);
    static_assert(DirectMapEnd(~0ull)==kPhysicalSpan);
    static_assert(DirectMapHugePage(63*G,64*G,true,0,0));
    static_assert(!DirectMapHugePage(63*G,64*G,false,0,0));
    static_assert(!DirectMapHugePage(63*G,64*G-P,true,0,0));
    static_assert(!DirectMapHugePage(63*G,64*G,true,63*G+P,63*G+2*P));
    static_assert(!DirectMapHugePage(3*G,64*G,true,0,0));

    // 64 GiB installed with a 2 GiB PCI hole. High RAM is eligible only
    // after its last page is covered by the kernel's installed direct map.
    const uint64_t highPages=(66-4)*G/P;
    assert(PagesBelowLimit(4*G,highPages,kBootIdentityBytes)==0);
    assert(PagesBelowLimit(4*G,highPages,DirectMapEnd(66*G))==highPages);
    std::puts("DIRECT_MAP_PLAN_PASS");
}
