#pragma once
#include "boot_protocol/boot_protocol.h"
#include "../../drivers/intel_hda/hda_probe_session.h"
#include "../../drivers/intel_hda/hda_dell_queue_diagnostics.h"
namespace brook {
struct HdaObservation {
    bool requested=false, attempted=false, mapped=false;
    const char* reason="not requested";
    uint64_t base=0;
    HdaSessionReport session{};
    bool toneRequested=false,toneAttempted=false,toneAudible=false,toneFinished=false,toneQuarantined=false;
    uint8_t toneResult=0xff;
    const char* toneReason="not requested";
    uint32_t toneAdmission=0;uint64_t tonePage=0;uint8_t tonePageStatus=0;
    uint8_t tonePrepareStage=0,toneStreamStage=0;uint32_t tonePrepareValue=0,toneStreamDetail=0;uint16_t toneCommand=0,toneFifoSize=0;
    bool toneIciFailed=false,toneFifoSampled=false;
    uint8_t tonePlayReason=0,toneProgressReason=0,toneProgressStatus=0;uint16_t toneProgressControl=0;
    uint32_t tonePlayLoops=0,tonePlayProgress=0,toneProgressFirst=0,toneProgressLast=0;uint64_t tonePlayElapsed=0;
    bool streamRequested=false,streamAttempted=false,streamFinished=false,streamQuarantined=false;
    uint32_t streamSubmissions=0;uint64_t streamAccepted=0,streamCompleted=0,streamElapsedNs=0;
    uint16_t streamCommand=0;const char* streamReason="not requested";
    bool runtimeRequested=false,runtimePrepared=false,runtimeRegistered=false,runtimeQuarantined=false;
    bool runtimeAudibleEnabled=false;
    uint32_t runtimePagesValidated=0,runtimePageRejections=0;
    bool runtimeShutdown=false,runtimeShutdownOk=false;
    uint32_t runtimeStops=0,runtimeStopFailures=0,runtimeRestarts=0,runtimeRestartFailures=0,runtimeRestartRefused=0;
    uint32_t runtimeRestartDeferred=0;
    bool runtimeFaultRecoveryEnabled=false,runtimeLateResolution=false;
    uint32_t runtimeDelayInterruptsOff=0;
    const char* runtimeReason="not requested";
    bool cacheRequested=false,cacheCaptured=false,cacheMatch=false;
    uint32_t cacheCpuCount=0;uint64_t cachePat=0;
    bool cachePagesRequested=false,cacheMmioMapping=false,cacheDmaMappings=false,cachePageTypes=false;
    uint32_t cachePages=0;
};
// Called once on CPU 0 before AP scheduler activation or driver loading.
void HdaObserveConfigure(const BootProtocol* boot);
const HdaObservation& HdaObserveRead();
// Called on the BSP after AudioMixerInit/ConfigureBoot and before modules.
// On success it also enables the mixer's downstream allowance (default
// HdaRuntimeDefaultStagingFrames) unless /etc/audio-staging-off exists or a
// boot option already configured staging.
inline constexpr uint32_t HdaRuntimeDefaultStagingFrames=4096;
void HdaRuntimeRegister();
// Final teardown; unlike ordinary AudioStop, cannot be restarted afterward.
void HdaRuntimeShutdown();
uint32_t HdaRuntimeFailureStage();
uint32_t HdaRuntimeStreamFailureStage();
uint32_t HdaRuntimeStreamFailureDetail();
bool HdaRuntimeDrainClockAvailable();
uint64_t HdaRuntimeDrainClockNs();
HdaDellQueueDiagnostics HdaRuntimeQueueDiagnostics();
// /etc/dell-hda-fault-recovery: device-suspect faults (position jump/stall,
// FIFO error) get at most this many verified recoveries per boot, and one
// sooner than the spacing after the last recovery is terminal.
inline constexpr uint32_t HdaRuntimeFaultRecoveryBudget=3;
inline constexpr uint64_t HdaRuntimeFaultRecoverySpacingNs=10000000000ULL;
// Timing faults (a missed service deadline: on the Dell a lost timer wake)
// are rate limited instead: a burst of 4, then one per 30 s, at least 1 s
// apart. Over the limit the stream waits muted and stopped; it is never
// quarantined for the boot by timing alone (20 Dec: four late wakes in 40
// minutes of YouTube killed audio for the boot under the per-boot budget).
inline constexpr uint32_t HdaRuntimeTimingRecoveryBurst=4;
inline constexpr uint64_t HdaRuntimeTimingRecoveryIntervalNs=30000000000ULL;
inline constexpr uint64_t HdaRuntimeTimingRecoverySpacingNs=1000000000ULL;
struct HdaRuntimeFaultSnapshot {
    uint64_t count=0;HdaDellQueueFault first{},last{};HdaDellRecoveryStatus recovery{};
    bool clockFailed=false;uint8_t clockFailReason=0;uint32_t clockFailCpu=0,clockLastCpu=0,clockKhz=0;
    uint64_t clockFailTsc=0,clockFailLast=0;
};
HdaRuntimeFaultSnapshot HdaRuntimeFaults();
}
