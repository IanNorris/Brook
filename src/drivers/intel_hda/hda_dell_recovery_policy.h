#pragma once
#include "hda_dell_queue_diagnostics.h"

namespace brook {
// Which recovery rules apply to a recorded queue fault. The queue only ever
// offers a fault for recovery after it verified mute, RUN clear, BME off and
// no latched descriptor error (HdaDellStreamQueue::recoverableFault); this
// classification decides how often such a fault may be recovered.
//
// Timing: the software missed its own service deadline or its clock sample
//   was unusable. The controller did nothing unexpected. On the Dell this is
//   what a lost timer wake produces (stall-watch, 20 Dec), so it must degrade
//   to a gap in the audio, never to a dead device for the rest of the boot.
// DeviceSuspect: the DMA cursor jumped, stalled or the stream reported an
//   error bit. These may be hardware misbehaviour and keep the original
//   per-boot budget with terminal spacing.
enum class HdaDellFaultClass : uint8_t {Terminal,Timing,DeviceSuspect};
inline bool HdaDellTimingReason(HdaDellFaultReason r){
    return r==HdaDellFaultReason::ServiceLate || r==HdaDellFaultReason::ClockBackwards;
}
inline HdaDellFaultClass HdaDellClassifyFault(HdaDellFaultStage stage,HdaDellFaultReason reason,HdaDellFaultReason sampleReason){
    switch(stage){
        case HdaDellFaultStage::Service:
            if(HdaDellTimingReason(reason))return HdaDellFaultClass::Timing;
            return HdaDellFaultReasonRecoverable(reason)?HdaDellFaultClass::DeviceSuspect:HdaDellFaultClass::Terminal;
        case HdaDellFaultStage::Publish:case HdaDellFaultStage::Reclaim:
            if(reason!=HdaDellFaultReason::PublishUncertain && reason!=HdaDellFaultReason::PublishUnsafe)return HdaDellFaultClass::Terminal;
            if(sampleReason==HdaDellFaultReason::None || HdaDellTimingReason(sampleReason))return HdaDellFaultClass::Timing;
            return HdaDellFaultReasonRecoverable(sampleReason)?HdaDellFaultClass::DeviceSuspect:HdaDellFaultClass::Terminal;
        default:return HdaDellFaultClass::Terminal;}
}
enum class HdaDellRecoveryDecision : uint8_t {Recover,Defer,Refuse};
// Pure admission bookkeeping, serialized by the bridge lock.
//
// Timing faults use a rate limit (generic cell rate algorithm): up to
// timingBurst recoveries back to back, then one per timingIntervalNs, and
// never two within timingSpacingNs. A fault over the limit is deferred, not
// refused: the stream stays muted, stopped and retained, and the next
// restart at or after retryAtNs() recovers it. There is no per-boot cap, so
// a storm of late wakes costs audio for its duration only.
//
// DeviceSuspect faults keep the original rule: at most deviceBudget per boot,
// and one sooner than deviceSpacingNs after the previous recovery of any
// class is refused (permanent quarantine). With timingBurst 0 (the legacy
// configuration) timing faults follow that rule too.
struct HdaDellRecoveryPolicy {
    uint32_t timingBurst=0,deviceBudget=0;
    uint64_t timingIntervalNs=0,timingSpacingNs=0,deviceSpacingNs=0;
    // Theoretical arrival time of the next timing recovery; 0 before the first.
    uint64_t timingTat=0,lastRecoveryNs=0,retryAt=0;
    uint32_t deviceSuccesses=0,timingSuccesses=0,deferrals=0;
    bool configured()const{return timingBurst || deviceBudget;}
    // The clock must be monotonic; a regression is treated as untrustworthy
    // evidence (Refuse), exactly like the original spacing check.
    HdaDellFaultClass effective(HdaDellFaultClass cls)const{
        return cls==HdaDellFaultClass::Timing && !(timingBurst && timingIntervalNs)?HdaDellFaultClass::DeviceSuspect:cls;}
    HdaDellRecoveryDecision decide(HdaDellFaultClass cls,uint64_t now){
        retryAt=0;cls=effective(cls);
        if(!now || (lastRecoveryNs && now<lastRecoveryNs))return HdaDellRecoveryDecision::Refuse;
        if(cls==HdaDellFaultClass::DeviceSuspect){
            if(deviceSuccesses>=deviceBudget)return HdaDellRecoveryDecision::Refuse;
            if(lastRecoveryNs && now-lastRecoveryNs<deviceSpacingNs)return HdaDellRecoveryDecision::Refuse;
            return HdaDellRecoveryDecision::Recover;
        }
        if(cls!=HdaDellFaultClass::Timing)return HdaDellRecoveryDecision::Refuse;
        uint64_t earliest=0;
        if(lastRecoveryNs && timingSpacingNs)earliest=lastRecoveryNs>~uint64_t(0)-timingSpacingNs?~uint64_t(0):lastRecoveryNs+timingSpacingNs;
        // Burst tolerance tau = (burst-1)*interval; admit when tat-now <= tau.
        const unsigned __int128 tau=static_cast<unsigned __int128>(timingBurst-1)*timingIntervalNs;
        if(timingTat && static_cast<unsigned __int128>(timingTat)>tau){
            const uint64_t bucket=uint64_t(static_cast<unsigned __int128>(timingTat)-tau);
            if(bucket>earliest)earliest=bucket;
        }
        if(now>=earliest)return HdaDellRecoveryDecision::Recover;
        retryAt=earliest;++deferrals;return HdaDellRecoveryDecision::Defer;
    }
    void recovered(HdaDellFaultClass cls,uint64_t now){
        lastRecoveryNs=now;retryAt=0;cls=effective(cls);
        if(cls!=HdaDellFaultClass::Timing){++deviceSuccesses;return;}
        ++timingSuccesses;
        const uint64_t base=timingTat>now?timingTat:now;
        timingTat=base>~uint64_t(0)-timingIntervalNs?~uint64_t(0):base+timingIntervalNs;
    }
    // Whether a future fault of this class can ever be offered for recovery.
    bool mayEverRecover(HdaDellFaultClass cls)const{
        cls=effective(cls);
        if(cls==HdaDellFaultClass::Timing)return true;
        if(cls==HdaDellFaultClass::DeviceSuspect)return deviceSuccesses<deviceBudget;
        return false;
    }
    uint64_t retryAtNs()const{return retryAt;}
};
}
