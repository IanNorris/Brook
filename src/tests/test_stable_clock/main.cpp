// Stable elapsed-clock selection (pvclock on KVM, invariant TSC on bare metal)
// and the TLB-shootdown IRQ-off wait statistics.
#include <cstdint>
#include <cstdio>
#include "../../kernel/src/stable_clock.h"
#include "../../kernel/src/tlb_wait_stats.h"
#include "../../kernel/src/wake_scan_handoff.h"
using namespace brook;
namespace {int failures=0;}
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"stable clock line %d: %s\n",__LINE__,#x);++failures;}}while(0)

static void Selection(){
    CHECK(StableClockSelect(false,false)==StableClockSource::None);
    CHECK(StableClockSelect(false,true)==StableClockSource::NativeTsc);
    // A registered kvmclock always wins: the two ns domains never mix.
    CHECK(StableClockSelect(true,false)==StableClockSource::Pvclock);
    CHECK(StableClockSelect(true,true)==StableClockSource::Pvclock);

    unsigned pvReads=0,tscReads=0;bool pvOk=true;uint64_t pvValue=700,tscValue=900;
    auto pv=[&](uint64_t* ns){++pvReads;if(!pvOk)return false;*ns=pvValue;return true;};
    auto tsc=[&]{++tscReads;return tscValue;};
    uint64_t now=5;
    CHECK(!StableClockRead(StableClockSource::None,pv,tsc,&now) && now==5 && !pvReads && !tscReads);
    CHECK(!StableClockRead(StableClockSource::NativeTsc,pv,tsc,nullptr) && !tscReads);
    // Bare metal: the TSC alone, no pvclock read.
    CHECK(StableClockRead(StableClockSource::NativeTsc,pv,tsc,&now) && now==900 && !pvReads && tscReads==1);
    // A zero TSC sample is "clock not available", never a timestamp.
    tscValue=0;now=5;CHECK(!StableClockRead(StableClockSource::NativeTsc,pv,tsc,&now) && now==5);
    // KVM: pvclock alone. An unstable/failed pvclock read is a failure, not a
    // silent switch to a clock with a different origin.
    tscValue=900;tscReads=0;
    CHECK(StableClockRead(StableClockSource::Pvclock,pv,tsc,&now) && now==700 && pvReads==1 && !tscReads);
    pvOk=false;now=5;CHECK(!StableClockRead(StableClockSource::Pvclock,pv,tsc,&now) && now==5 && !tscReads);
}

// The bare-metal failure this fixes: with no stable clock every completion was
// invalid, so the anchor stayed 0 and no AP could ever claim.
static void HandoffNeedsClock(){
    WakeScanHandoff boot(2000000,true);CHECK(boot.Shared());   // shared is the kernel default
    uint64_t now=0;
    auto read=[&](StableClockSource source,uint64_t tscValue){
        now=0;
        if(!StableClockRead(source,[](uint64_t*){return false;},[&]{return tscValue;},&now))now=0;
        return now;
    };
    // KVM-only clock on hardware: pvclock unavailable -> invalid samples.
    for(unsigned i=0;i<4;++i){
        auto t=boot.Begin(0,read(StableClockSource::None,0));CHECK(t.sequence);
        CHECK(boot.Complete(t,read(StableClockSource::None,0),0));
        CHECK(!boot.Begin(1,read(StableClockSource::None,0)).sequence);
    }
    auto s=boot.Snapshot();CHECK(s.invalidClock==4 && s.bspScans==4 && !s.apScans && !s.lastCompletionNs);
    // Same machine with the invariant TSC selected.
    CHECK(boot.Control(-1,true));
    auto t=boot.Begin(0,read(StableClockSource::NativeTsc,10000000));CHECK(t.sequence);
    CHECK(boot.Complete(t,read(StableClockSource::NativeTsc,10000500),2));
    CHECK(!boot.Begin(3,read(StableClockSource::NativeTsc,11000000)).sequence);   // BSP on time
    // BSP stalls for 550 ms: APs alternate at the fallback period, never overlap.
    uint64_t clock=10000500,scans=0;
    for(unsigned tick=1;tick<=550;++tick){
        clock+=1000000;const unsigned cpu=1+tick%11;
        auto ap=boot.Begin(cpu,read(StableClockSource::NativeTsc,clock));
        if(!ap.sequence)continue;
        CHECK(!boot.Begin(1+(tick+1)%11,read(StableClockSource::NativeTsc,clock)).sequence);
        CHECK(!boot.Begin(0,read(StableClockSource::NativeTsc,clock)).sequence);   // BSP also excluded mid-scan
        CHECK(boot.Complete(ap,read(StableClockSource::NativeTsc,clock+300),1));++scans;
    }
    s=boot.Snapshot();
    // Worst case, every AP tick phase-aligned at 1 ms: a scan completing 300 ns
    // after a tick is 1999700 ns old two ticks later, so the next claim is at
    // the third tick. Real AP ticks are spread in phase and claim sooner.
    CHECK(scans==183 && s.apScans==183 && s.bspScans==1 && !s.invalidClock && s.consistent);
    CHECK(s.maxGapNs==3000000);   // bound on the timed-wakeup scan gap during the stall
    // BSP resumes: it scans unconditionally and APs stand down again.
    clock+=1000000;t=boot.Begin(0,read(StableClockSource::NativeTsc,clock));CHECK(t.sequence);
    CHECK(boot.Complete(t,read(StableClockSource::NativeTsc,clock+200),0));
    CHECK(!boot.Begin(2,read(StableClockSource::NativeTsc,clock+1000000)).sequence);
    // A clock that steps backwards across CPUs invalidates the anchor: APs
    // stand down until the BSP re-anchors with a valid completion.
    t=boot.Begin(0,clock+2000000);CHECK(boot.Complete(t,clock-5,0));
    CHECK(boot.Snapshot().invalidClock==1 && !boot.Begin(2,clock+900000000).sequence);
    // Live opt-out keeps working.
    CHECK(boot.Control(0,false) && !boot.Shared());
    WakeScanHandoff legacy;CHECK(!legacy.Shared());
}

static void TlbWaits(){
    TlbWaitStats stats;auto s=stats.Snapshot();CHECK(!s.calls && !s.maxTotalNs);
    stats.Complete(100,150,400,3,0xaaaa,0);                    // 300 ns: fast
    stats.Complete(0,150,400,3,0xaaaa,0);                      // no clock
    stats.Complete(500,400,900,3,0xaaaa,0);                    // regressing
    s=stats.Snapshot();
    CHECK(s.calls==3 && !s.slow && s.invalidClock==2 && s.maxTotalNs==300 && s.maxLockNs==50 && s.maxAckNs==250);
    CHECK(s.maxCpu==3 && s.maxCaller==0xaaaa && s.maxEndNs==400 && !s.maxPendingMask);
    stats.Timeout(700000000,5,0xbbbb,0x801,1);
    stats.Complete(1000000,2000000,553000000,5,0xbbbb,0x801);  // the 552 ms case
    stats.Complete(1000,1500,TlbWaitStats::SlowNs+1000,7,0xcccc,0);
    s=stats.Snapshot();
    CHECK(s.calls==5 && s.slow==2 && s.timeouts==1 && s.forgiven==1);
    CHECK(s.maxTotalNs==552000000 && s.maxLockNs==1000000 && s.maxAckNs==551000000);
    CHECK(s.maxCpu==5 && s.maxCaller==0xbbbb && s.maxPendingMask==0x801 && s.maxEndNs==553000000);
    CHECK(s.lastTimeoutCpu==5 && s.lastTimeoutCaller==0xbbbb && s.lastTimeoutPendingMask==0x801 && s.lastTimeoutNs==700000000);
    stats.Reset();s=stats.Snapshot();CHECK(!s.calls && !s.slow && !s.timeouts && !s.maxTotalNs && !s.lastTimeoutCaller);
}

int main(){
    Selection();HandoffNeedsClock();TlbWaits();
    std::printf("STABLE_CLOCK %s\n",failures?"FAIL":"PASS");return failures?1:0;
}
