// Included by virtual_memory.cpp in namespace brook. Only the two tickets
// are consulted outside g_userPtLock. Under that lock there is one writer,
// no allocation and no second lock. Never instrument the kernel directory.
namespace {
PteTimingSnapshot g_ptTiming{};
uint64_t g_ptGeneration=0,g_ptReadTicket=0,g_ptRangeTicket=0,g_ptLastNs=0;
struct PteInterval {
    uint64_t acquired,last,remaining;
    PteTimingRow totals;
    bool invalid,expired,partial;
};
PteInterval g_ptInterval{}; // acquired!=0 only while a selected user walk holds the lock
struct PteStart { uint64_t ticket,before; };

__attribute__((noinline)) uint64_t PteClock() {
    uint64_t ns=0;
    return ReadStableElapsedClockNs(&ns)?ns:0;
}
inline PteStart PteBegin(bool range) {
    const auto ticket=__atomic_load_n(range?&g_ptRangeTicket:&g_ptReadTicket,__ATOMIC_ACQUIRE);
    return {ticket,__builtin_expect(ticket!=0,0)?PteClock():0};
}
void PteFreeze(PteTimingPhase phase,uint64_t now) {
    __atomic_store_n(&g_ptReadTicket,0,__ATOMIC_RELEASE);
    __atomic_store_n(&g_ptRangeTicket,0,__ATOMIC_RELEASE);
    g_ptTiming.phase=phase;
    g_ptTiming.finishedNs=now;
}
bool PteInTime(uint64_t now) {
    // Only compare serialized, under-lock stamps. Contending CPUs can take
    // their pre-lock timestamps before the previous holder has finished.
    if(now<g_ptLastNs)PteFreeze(PteTimingPhase::ClockError,0);
    else if(now-g_ptTiming.startNs>=PteTimingDurationNs)PteFreeze(PteTimingPhase::Expired,now);
    else g_ptLastNs=now;
    return g_ptTiming.phase==PteTimingPhase::Running;
}
__attribute__((noinline)) void PteEnter(PteStart start,bool range) {
    // Another CPU may have frozen, cleared and rearmed while we queued.
    if(__atomic_load_n(range?&g_ptRangeTicket:&g_ptReadTicket,__ATOMIC_RELAXED)!=start.ticket)return;
    const auto now=PteClock();
    if(start.before<g_ptTiming.startNs || now<start.before){
        g_ptTiming.droppedInterval=true;
        PteFreeze(PteTimingPhase::ClockError,0);return;
    }
    if(!PteInTime(now)){
        g_ptTiming.droppedInterval=start.before-g_ptTiming.startNs<PteTimingDurationNs;
        return;
    }
    g_ptInterval={};
    g_ptInterval.acquired=g_ptInterval.last=now;
    g_ptInterval.remaining=range?PteTimingRangeLookups-g_ptTiming.range.lookups:1;
}
void PteMax(uint64_t& value,uint64_t candidate){if(candidate>value)value=candidate;}

// Time one real Read including its single bucket traversal. On every exit,
// including invalid clocks and budget exhaustion, preserve the Read result.
__attribute__((noinline)) bool PteRead(PteOwnerSidecars& directory,uint64_t table,unsigned slot,uint16_t& owner) {
    auto& w=g_ptInterval;
    if(!w.remaining){
        w.partial=true;
        return directory.Read(table,slot,owner);
    }
    const auto before=PteClock();
    if(before<w.last || before-g_ptTiming.startNs>=PteTimingDurationNs){
        w.invalid=before<w.last;w.expired=!w.invalid;w.partial=true;
        if(w.expired)w.last=before;
        return directory.Read(table,slot,owner);
    }
    unsigned depth=0;
    const bool ok=directory.Read(table,slot,owner,&depth);
    const auto end=PteClock();
    if(end<before){w.invalid=w.partial=true;return ok;}
    w.last=end;
    --w.remaining;
    auto& a=w.totals;
    ++a.lookups;a.lookupNs+=end-before;a.probes+=depth;
    PteMax(a.maxLookupNs,end-before);PteMax(a.maxProbes,depth);
    a.ge16+=depth>=16;a.ge64+=depth>=64;a.ge256+=depth>=256;
    return ok;
}
__attribute__((noinline)) void PteLeave(PteStart start,bool range) {
    auto& w=g_ptInterval;
    if(!w.acquired)return;
    const auto end=PteClock(),acquired=w.acquired;
    w.acquired=0;
    if(w.invalid || end<w.last){g_ptTiming.droppedInterval=true;PteFreeze(PteTimingPhase::ClockError,0);return;}
    if(w.expired || !PteInTime(end)){
        g_ptTiming.droppedInterval=true;
        if(w.expired)PteFreeze(PteTimingPhase::Expired,end);
        return;
    }
    // At most 36,864 locks of <2s each, 40,960 lookups of <=UINT_MAX
    // probes each. No 64-bit sum can wrap within one window.
    const auto& a=w.totals;
    auto& s=g_ptTiming;
    auto& d=range?s.range:(a.lookups?s.escaped:s.plain);
    ++d.locks;d.acquireNs+=acquired-start.before;d.holdNs+=end-acquired;
    PteMax(d.maxAcquireNs,acquired-start.before);PteMax(d.maxHoldNs,end-acquired);
    d.lookups+=a.lookups;d.lookupNs+=a.lookupNs;d.probes+=a.probes;
    PteMax(d.maxLookupNs,a.maxLookupNs);PteMax(d.maxProbes,a.maxProbes);
    d.ge16+=a.ge16;d.ge64+=a.ge64;d.ge256+=a.ge256;
    if(range){
        s.partialRange|=w.partial;
        if(d.locks==PteTimingRanges || d.lookups==PteTimingRangeLookups){
            s.rangesClosedNs=end;__atomic_store_n(&g_ptRangeTicket,0,__ATOMIC_RELEASE);
        }
    }else if(s.plain.locks+s.escaped.locks==PteTimingReads){
        s.readsClosedNs=end;__atomic_store_n(&g_ptReadTicket,0,__ATOMIC_RELEASE);
    }
    if(s.readsClosedNs && s.rangesClosedNs)PteFreeze(PteTimingPhase::Limit,end);
}
}

bool VmmPteTiming(PteTimingCommand command,uint64_t expected,PteTimingSnapshot& out) {
    const auto irq=IrqSpinLockAcquire(&g_userPtLock);
    auto& s=g_ptTiming;
    const bool running=s.phase==PteTimingPhase::Running;
    const auto now=running || command==PteTimingCommand::Arm ? PteClock():0;
    if(running)PteInTime(now); // lazy expiry also works when a class has no traffic
    bool ok=false;
    if(command==PteTimingCommand::Status)ok=!expected;
    else if(command==PteTimingCommand::Arm){
        if(!expected && s.phase==PteTimingPhase::Idle && now && g_ptGeneration!=~uint64_t(0)){
            s.generation=++g_ptGeneration;s.startNs=g_ptLastNs=now;s.phase=PteTimingPhase::Running;
            __atomic_store_n(&g_ptReadTicket,s.generation,__ATOMIC_RELEASE);
            __atomic_store_n(&g_ptRangeTicket,s.generation,__ATOMIC_RELEASE);
            ok=true;
        }
    }else if(expected && expected==s.generation){
        if(command==PteTimingCommand::Stop){
            if(s.phase==PteTimingPhase::Running)PteFreeze(PteTimingPhase::Stopped,now);
            ok=true;
        }else if(command==PteTimingCommand::Clear && s.phase!=PteTimingPhase::Running){
            s={};ok=true;
        }
    }
    out=s;
    IrqSpinLockRelease(&g_userPtLock,irq);
    return ok;
}
