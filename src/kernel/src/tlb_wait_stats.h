#pragma once
#include <stdint.h>

namespace brook {

// How long TLB-shootdown initiators keep interrupts off. An initiator waits
// IF=0 for every target CPU's acknowledgement, and for the single global
// request lock when it queues for it (a caller that had interrupts off, or one
// whose interrupts-on wait ran out), so one unresponsive target stalls the
// initiator and the CPUs queued behind it, with no timer ticks. Diagnostic only:
// lock-free relaxed counters, each field individually consistent.
struct TlbWaitSnapshot {
    uint64_t calls=0,slow=0,timeouts=0,forgiven=0,invalidClock=0,irqOnLockWaits=0;
    uint64_t maxTotalNs=0,maxLockNs=0,maxAckNs=0,maxEndNs=0,maxCaller=0,maxCpu=0,maxPendingMask=0;
    uint64_t lastTimeoutNs=0,lastTimeoutCaller=0,lastTimeoutCpu=0,lastTimeoutPendingMask=0;
};
class TlbWaitStats {
    TlbWaitSnapshot s_{};
    static uint64_t Load(const uint64_t& v){return __atomic_load_n(&v,__ATOMIC_RELAXED);}
    static void Store(uint64_t& v,uint64_t x){__atomic_store_n(&v,x,__ATOMIC_RELAXED);}
    static void Add(uint64_t& v,uint64_t n=1){
        auto old=Load(v);
        while(!__atomic_compare_exchange_n(&v,&old,n>~uint64_t(0)-old?~uint64_t(0):old+n,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
    }
    // True when this caller published the new maximum.
    static bool Max(uint64_t& v,uint64_t x){
        auto old=Load(v);
        while(old<x)if(__atomic_compare_exchange_n(&v,&old,x,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))return true;
        return false;
    }
public:
    static constexpr uint64_t SlowNs=1000000;
    // An initiator found the request lock busy and waited for it with
    // interrupts on (not part of the IF=0 times below).
    void IrqOnLockWait(){Add(s_.irqOnLockWaits);}
    // The acknowledgement wait ended a 10 ms round (TlbAckRound) with `pendingMask` targets
    // still silent; `forgiven` of them (not running the target CR3) were dropped.
    void Timeout(uint64_t now,uint64_t cpu,uint64_t caller,uint64_t pendingMask,uint64_t forgiven){
        Add(s_.timeouts);Add(s_.forgiven,forgiven);
        Store(s_.lastTimeoutNs,now);Store(s_.lastTimeoutCpu,cpu);Store(s_.lastTimeoutCaller,caller);
        Store(s_.lastTimeoutPendingMask,pendingMask);
    }
    // One shootdown with remote targets. Times are stable-clock ns, 0 if the
    // clock was unavailable. `pendingMask` is the widest set of silent targets
    // seen at a timeout during this call (0 if it never timed out).
    void Complete(uint64_t start,uint64_t locked,uint64_t end,uint64_t cpu,uint64_t caller,uint64_t pendingMask){
        Add(s_.calls);
        if(!start || !locked || !end || locked<start || end<locked){Add(s_.invalidClock);return;}
        const uint64_t total=end-start;
        if(total>=SlowNs)Add(s_.slow);
        Max(s_.maxLockNs,locked-start);Max(s_.maxAckNs,end-locked);
        if(Max(s_.maxTotalNs,total)){
            Store(s_.maxEndNs,end);Store(s_.maxCpu,cpu);Store(s_.maxCaller,caller);Store(s_.maxPendingMask,pendingMask);
        }
    }
    // Not atomic against concurrent updates; a racing sample may survive.
    void Reset(){
        uint64_t* const fields[]={&s_.calls,&s_.slow,&s_.timeouts,&s_.forgiven,&s_.invalidClock,&s_.maxTotalNs,
            &s_.maxLockNs,&s_.maxAckNs,&s_.maxEndNs,&s_.maxCaller,&s_.maxCpu,&s_.maxPendingMask,&s_.lastTimeoutNs,
            &s_.lastTimeoutCaller,&s_.lastTimeoutCpu,&s_.lastTimeoutPendingMask,&s_.irqOnLockWaits};
        for(uint64_t* v:fields)Store(*v,0);
    }
    TlbWaitSnapshot Snapshot()const{
        TlbWaitSnapshot o;
        o.calls=Load(s_.calls);o.slow=Load(s_.slow);o.timeouts=Load(s_.timeouts);o.forgiven=Load(s_.forgiven);
        o.invalidClock=Load(s_.invalidClock);o.maxTotalNs=Load(s_.maxTotalNs);o.maxLockNs=Load(s_.maxLockNs);
        o.maxAckNs=Load(s_.maxAckNs);o.maxEndNs=Load(s_.maxEndNs);o.maxCaller=Load(s_.maxCaller);o.maxCpu=Load(s_.maxCpu);
        o.maxPendingMask=Load(s_.maxPendingMask);o.lastTimeoutNs=Load(s_.lastTimeoutNs);
        o.lastTimeoutCaller=Load(s_.lastTimeoutCaller);o.lastTimeoutCpu=Load(s_.lastTimeoutCpu);
        o.lastTimeoutPendingMask=Load(s_.lastTimeoutPendingMask);o.irqOnLockWaits=Load(s_.irqOnLockWaits);return o;
    }
};
TlbWaitSnapshot TlbWaitStatsRead();
void TlbWaitStatsReset();

} // namespace brook
