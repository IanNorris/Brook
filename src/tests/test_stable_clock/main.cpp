// Stable elapsed-clock selection (pvclock on KVM, invariant TSC on bare metal)
// the TLB-shootdown IRQ-off wait statistics and the time-based ack-wait bound.
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include "../../kernel/src/stable_clock.h"
#include "../../kernel/src/tlb_wait_stats.h"
#include "../../kernel/src/tlb_ack_round.h"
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
    stats.IrqOnLockWait();stats.IrqOnLockWait();CHECK(stats.Snapshot().irqOnLockWaits==2);
    stats.Reset();s=stats.Snapshot();CHECK(!s.calls && !s.slow && !s.timeouts && !s.maxTotalNs && !s.lastTimeoutCaller);
    CHECK(!s.irqOnLockWaits);
}

// The acknowledgement wait's round is bounded by elapsed time, whatever one
// pause iteration costs. Returns the ns at which the round expired.
static uint64_t RunRound(TlbAckRound& round,uint64_t& clock,uint64_t nsPerSpin,uint64_t* spins=nullptr){
    uint64_t n=0;
    for(;;){
        clock+=nsPerSpin;++n;
        if(round.Expired([&]{return clock;}))break;
    }
    if(spins)*spins=n;
    return clock;
}
static void TlbRounds(){
    const uint64_t bound=TlbAckRound::BoundNs,stride=TlbAckRound::ClockStride;
    CHECK(bound==10000000);
    // The measured hardware case: 10,000,000 iterations took more than 227 ms
    // (about 23 ns each). The round now ends at 10 ms, not after 10M spins.
    for(uint64_t nsPerSpin:{uint64_t{5},uint64_t{23},uint64_t{140},uint64_t{25000}}){
        uint64_t clock=1000000000,spins=0;const uint64_t start=clock;
        TlbAckRound round(clock);
        const uint64_t end=RunRound(round,clock,nsPerSpin,&spins);
        CHECK(end-start>=bound && end-start<bound+stride*nsPerSpin);
        CHECK(spins<TlbAckRound::FallbackSpins && round.Spins()==spins);
        // The next round is bounded the same way: a silent target on the
        // target CR3 is re-IPIed every 10 ms for as long as it takes.
        round.Restart(clock);
        const uint64_t second=RunRound(round,clock,nsPerSpin);
        CHECK(second-end>=bound && second-end<bound+stride*nsPerSpin);
    }
    // It does not expire early, and reads the clock once per stride.
    {
        uint64_t clock=5000,reads=0;TlbAckRound round(clock);
        for(uint64_t i=0;i<stride*100;++i){
            clock+=10;
            CHECK(!round.Expired([&]{++reads;return clock;}));
        }
        CHECK(reads==100);
    }
    // No stable clock at all: the old iteration bound still ends the round.
    {
        TlbAckRound round(0);uint64_t n=0;
        while(!round.Expired([]{return uint64_t{0};}))++n;
        CHECK(n+1==TlbAckRound::FallbackSpins);
    }
    // The clock becomes readable mid-round: the bound runs from the first
    // sample, never from a zero start (which would expire at once).
    {
        TlbAckRound round(0);uint64_t clock=900000000000,n=0;bool ok=false;
        const uint64_t first=clock;uint64_t firstSample=0;
        for(;;){
            ++n;if(n>1000)ok=true;
            if(ok)clock+=100;
            if(round.Expired([&]{if(ok && !firstSample)firstSample=clock;return ok?clock:uint64_t{0};}))break;
        }
        CHECK(firstSample>=first && clock-firstSample>=bound && clock-firstSample<bound+stride*100);
    }
    // A sample that precedes the start (another CPU's bounded offset) restarts
    // the measurement instead of producing a huge unsigned difference.
    {
        TlbAckRound round(1000000);uint64_t clock=999000,n=0;
        for(;n<stride;++n)CHECK(!round.Expired([&]{return clock;}));
        clock=999000+bound-1;
        for(n=0;n<stride;++n)CHECK(!round.Expired([&]{return clock;}));
        clock=999000+bound;bool expired=false;
        for(n=0;n<stride;++n)expired|=round.Expired([&]{return clock;});
        CHECK(expired);
    }
    // A custom bound.
    {
        uint64_t clock=77;TlbAckRound round(clock,1000000);
        const uint64_t end=RunRound(round,clock,50);
        CHECK(end-77>=1000000 && end-77<1000000+stride*50);
    }
}

int main(){
    Selection();HandoffNeedsClock();TlbWaits();TlbRounds();
    std::printf("STABLE_CLOCK %s\n",failures?"FAIL":"PASS");return failures?1:0;
}
