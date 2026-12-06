// SPDX-License-Identifier: MIT
#include "cursor_timing.h"

#include <cassert>

int main()
{
    CursorTimingHistogram h;
    assert(!h.p99UpperNs());
    for (unsigned i=0;i<98;++i) h.add(500);
    h.add(1001);
    h.add(90000000000ull);
    assert(h.samples==100 && h.p99UpperNs()==2000 && h.maxNs==90000000000ull);
    h.add(80000000000ull);
    assert(h.samples==101 && h.p99UpperNs()==h.maxNs);
    CursorTimingHistogram equal;
    equal.add(1234);
    assert(equal.p99UpperNs()==1234);

    CursorMotionBatch motion;
    motion.moved({1000,3,60});
    motion.moved({1000+CursorTimingStallNs,3,2});
    assert(motion.motions==2 && motion.sourceCpus==((1ull<<60)|(1ull<<2)));
    assert(!motion.activelyStalled(motion.last.ns,3));
    assert(motion.activelyStalled(motion.last.ns+1,3));
    assert(!motion.activelyStalled(motion.last.ns+CursorTimingStallNs+1,3));
    assert(!motion.activelyStalled(motion.last.ns+1,5));
    motion.moved({40,5,3});
    assert(motion.first.ns==40 && motion.motions==1 && motion.sourceCpus==8);
    motion.moved({});
    assert(!motion.motions && !motion.sourceCpus);

    CursorTimingWindows windows;
    auto& first=windows.bank(3,1);
    first.reports=1;
    windows.bank(3,2).reports=2;
    assert(windows.bank(3,1).reports==1);
    assert(!windows.bank(3,3).reports);
    assert(windows.bank(3,2).reports==2);
    assert(!windows.bank(5,2).reports);
}
