// audio.cpp — Brook audio subsystem registry + software mixer.
//
// Each /dev/dsp open owns a FIFO of resampled 44100 Hz stereo 16-bit PCM.
// Delivery snapshots mix live streams without sharing write cursors.
// A dedicated kernel thread (audio_mix) wakes every ~10ms and drains
// accumulated data to the hardware driver in consistent chunks,
// decoupling application write timing from hardware playback timing.

#include "audio.h"
#include "audio_queue_capacity.h"
#include "fw_cfg.h"
#include "dsp_producer_timing.h"
#include "serial.h"
#include "kprintf.h"
#include "memory/heap.h"
#include "spinlock.h"
#include "string.h"
#include "scheduler.h"
#include "process.h"
#include "apic.h"
#include "kvmclock.h"
#ifndef BROOK_HOST_TEST
#include "tsc_clock.h"
#endif
#ifndef BROOK_HOST_TEST
#include "vfs.h"
#include "compositor.h"
#include "cpu_idle.h"
#endif

namespace brook {


extern "C" uint64_t AudioClockNowNs()
{
    // Delivered LAPIC ticks can undercount a CPU stall. Do not present that
    // fallback as a bound on elapsed DMA time. Add a hardware clock separately.
    uint64_t now = 0;
    if (KvmClockReadStableNs(&now)) return now;
#ifndef BROOK_HOST_TEST
    // Bare metal: the invariant TSC is calibrated and cross-CPU consistent
    // (tsc_clock.cpp). Without it, diagnostics/controls report an invalid clock.
    if (TscClockAvailable()) return TscClockReadNs();
    return ApicReadVmwareElapsedNs();
#else
    return 0;
#endif
}

static SpinLock g_dspProducerLock;
static DspProducerTimingModel g_dspProducerTiming;
static uint64_t g_dspProducerEpoch=0,g_dspProducerContention=0;
uint64_t DspProducerTimingToken(){return __atomic_load_n(&g_dspProducerEpoch,__ATOMIC_ACQUIRE);}
void DspProducerTimingEnable(bool on){
    SpinLockAcquire(&g_dspProducerLock);g_dspProducerTiming.Enable(on);
    __atomic_store_n(&g_dspProducerEpoch,g_dspProducerTiming.Token(),__ATOMIC_RELEASE);SpinLockRelease(&g_dspProducerLock);
}
void DspProducerTimingReset(){
    SpinLockAcquire(&g_dspProducerLock);g_dspProducerTiming.Reset();
    __atomic_store_n(&g_dspProducerEpoch,g_dspProducerTiming.Token(),__ATOMIC_RELEASE);SpinLockRelease(&g_dspProducerLock);
}
DspProducerSnapshot DspProducerTimingRead(){
    SpinLockAcquire(&g_dspProducerLock);auto s=g_dspProducerTiming.Snapshot();SpinLockRelease(&g_dspProducerLock);
    s.contended=__atomic_load_n(&g_dspProducerContention,__ATOMIC_RELAXED);return s;
}
void DspProducerTimingRecord(uint64_t token,const DspProducerEvent& event){
    // No diagnostic wait while returning from a user write. Drops remain visible.
    if(!SpinLockTryAcquire(&g_dspProducerLock)){
        auto old=__atomic_load_n(&g_dspProducerContention,__ATOMIC_RELAXED);
        while(old!=~uint64_t(0) && !__atomic_compare_exchange_n(&g_dspProducerContention,&old,old+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
        return;
    }
    g_dspProducerTiming.Observe(token,event);SpinLockRelease(&g_dspProducerLock);
}

static SpinLock g_deliveryTimingLock;
static AudioDeliveryTimingModel g_deliveryTiming;
static uint64_t g_deliveryTimingEpoch=0,g_deliveryTimingContention=0;
extern "C" uint64_t AudioDeliveryTimingToken(){return __atomic_load_n(&g_deliveryTimingEpoch,__ATOMIC_ACQUIRE);}
void AudioDeliveryTimingEnable(bool on){
    SpinLockAcquire(&g_deliveryTimingLock);g_deliveryTiming.Enable(on);
    __atomic_store_n(&g_deliveryTimingEpoch,g_deliveryTiming.Token(),__ATOMIC_RELEASE);SpinLockRelease(&g_deliveryTimingLock);
}
void AudioDeliveryTimingReset(){
    SpinLockAcquire(&g_deliveryTimingLock);g_deliveryTiming.Reset();
    __atomic_store_n(&g_deliveryTimingEpoch,g_deliveryTiming.Token(),__ATOMIC_RELEASE);SpinLockRelease(&g_deliveryTimingLock);
}
AudioDeliveryTimingSnapshot AudioDeliveryTimingRead(){
    SpinLockAcquire(&g_deliveryTimingLock);auto s=g_deliveryTiming.Snapshot();SpinLockRelease(&g_deliveryTimingLock);
    s.contendedRecords=__atomic_load_n(&g_deliveryTimingContention,__ATOMIC_RELAXED);return s;
}
extern "C" void AudioDeliveryTimingRecord(uint64_t token,const AudioDeliveryEvent* e){
    if(!e || !(token&1))return;
    // Driver owns its playback lock. Never wait for a diagnostic reader.
    if(!SpinLockTryAcquire(&g_deliveryTimingLock)){
        auto old=__atomic_load_n(&g_deliveryTimingContention,__ATOMIC_RELAXED);
        while(old!=~uint64_t(0) && !__atomic_compare_exchange_n(&g_deliveryTimingContention,&old,old+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
        return;
    }
    g_deliveryTiming.Observe(token,*e);SpinLockRelease(&g_deliveryTimingLock);
}

static const AudioDriver* g_audioDriver = nullptr;
static bool (*g_hdaStatus)(AudioHdaStatus&) = nullptr;
static uint32_t g_outputControl = BROOK_AUDIO_DEFAULT;
uint32_t AudioOutputControlSnapshot(){return __atomic_load_n(&g_outputControl,__ATOMIC_ACQUIRE);}
extern "C" uint32_t AudioOutputControlState(){return AudioOutputControlSnapshot();}
static const uint16_t* g_hardwareVolumeResidual=nullptr;
void AudioSetHardwareVolumeResidual(const uint16_t* table){__atomic_store_n(&g_hardwareVolumeResidual,table,__ATOMIC_RELEASE);}
const uint16_t* AudioHardwareVolumeResidual(){return __atomic_load_n(&g_hardwareVolumeResidual,__ATOMIC_ACQUIRE);}
// Master level for one mixed sample: linear software percent, or only the
// residual when the device's hardware gain carries the rest.
static inline int16_t ScaleOutput(int32_t sample,uint32_t control,const uint16_t* residual){
    if(!residual)return brook_audio_scale(sample,control);
    const unsigned v=brook_audio_volume(control);
    return brook_audio_scale_q15(sample,control,residual[v>100?100:v]);
}
uint32_t AudioOutputControl() { return AudioOutputControlSnapshot() & ~AudioUserUnmuteBit; }
bool AudioSetOutputControl(uint32_t control) {
    if (!brook_audio_control_valid(control)) return false;
    __atomic_store_n(&g_outputControl,control,__ATOMIC_RELEASE);
    return true;
}
static uint32_t g_userControlSerial=0;
static uint32_t g_hardwareControlSerial=0;
uint32_t AudioHardwareOutputControlSerial()
{
    return __atomic_load_n(&g_hardwareControlSerial, __ATOMIC_ACQUIRE);
}

extern "C" bool AudioTrySetHardwareOutputControl(uint32_t control, uint32_t expected)
{
    if (!brook_audio_control_valid(control)) return false;
    // Hardware can report mute, but cannot grant output authorization. If
    // the user changed the mixer during USB I/O, their newer choice wins.
    const uint32_t desired = (expected & AudioUserUnmuteBit) | control;
    uint32_t previous = expected;
    if (!__atomic_compare_exchange_n(&g_outputControl, &previous, desired, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
    if (desired == expected) return true;
    __atomic_add_fetch(&g_userControlSerial, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_hardwareControlSerial, 1u, __ATOMIC_RELEASE);
#ifndef BROOK_HOST_TEST
    CompositorWake();
#endif
    return true;
}
uint32_t AudioUserOutputControlSerial(){return __atomic_load_n(&g_userControlSerial,__ATOMIC_ACQUIRE);}
bool AudioSetUserOutputControl(uint32_t control,bool explicitUnmute) {
    if(!brook_audio_control_valid(control))return false;
    uint32_t previous=__atomic_load_n(&g_outputControl,__ATOMIC_ACQUIRE),desired;
    do {
        // A mute revokes authorization; an explicit unmute grants it. Volume
        // changes retain authorization only while the user keeps it unmuted.
        const bool authorized=!(control&BROOK_AUDIO_MUTED) &&
            (explicitUnmute || (previous&BROOK_AUDIO_MUTED) || (previous&AudioUserUnmuteBit));
        desired=control|(authorized?AudioUserUnmuteBit:0u);
    } while(!__atomic_compare_exchange_n(&g_outputControl,&previous,desired,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE));
    if((previous&~AudioUserUnmuteBit)!=control)__atomic_add_fetch(&g_userControlSerial,1u,__ATOMIC_RELEASE);
    return true;
}
bool AudioRestoreUserOutputControl(uint32_t control) {
    if(!brook_audio_control_valid(control))return false;
    // The user's own saved choice: authorized when unmuted, and not a fresh
    // change (no serial bump, so no feedback cue at session start).
    __atomic_store_n(&g_outputControl,control|((control&BROOK_AUDIO_MUTED)?0u:AudioUserUnmuteBit),__ATOMIC_RELEASE);
    return true;
}
bool AudioUserUnmuteRequested(){return (AudioOutputControlSnapshot()&AudioUserUnmuteBit)!=0;}
static SpinLock g_mixerLock;
static SpinLock g_audioTimingLock;
static AudioServiceTimingModel g_audioTiming;
static uint64_t g_audioTimingEpoch=0,g_audioTimingContention=0;
void AudioServiceTimingEnable(bool enabled){
    SpinLockAcquire(&g_audioTimingLock);g_audioTiming.Enable(enabled);
    __atomic_store_n(&g_audioTimingEpoch,g_audioTiming.Token(),__ATOMIC_RELEASE);
    SpinLockRelease(&g_audioTimingLock);
}
void AudioServiceTimingReset(){
    SpinLockAcquire(&g_audioTimingLock);g_audioTiming.Reset();
    __atomic_store_n(&g_audioTimingEpoch,g_audioTiming.Token(),__ATOMIC_RELEASE);
    SpinLockRelease(&g_audioTimingLock);
}
AudioServiceTimingSnapshot AudioServiceTimingRead(){
    SpinLockAcquire(&g_audioTimingLock);auto result=g_audioTiming.Snapshot();SpinLockRelease(&g_audioTimingLock);
    result.contendedRecords=__atomic_load_n(&g_audioTimingContention,__ATOMIC_RELAXED);return result;
}
static void AudioServiceTimingRecord(uint64_t token,uint64_t before,uint64_t deadline,
                                    uint64_t wake,uint64_t end,bool worked){
    // The mixer never waits for a diagnostic reader/reset. Lifetime drop count
    // is separate from resettable interval counters and must be checked.
    if(!SpinLockTryAcquire(&g_audioTimingLock)){
        auto old=__atomic_load_n(&g_audioTimingContention,__ATOMIC_RELAXED);
        while(old!=~uint64_t(0) && !__atomic_compare_exchange_n(&g_audioTimingContention,
              &old,old+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
        return;
    }
    g_audioTiming.Observe(token,before,deadline,wake,end,worked);
    SpinLockRelease(&g_audioTimingLock);
}

// Independently owned FIFO rings. Samples remain charged to their stream
// until the driver accepts them; prepared mixes never own pointers into a ring.
static constexpr uint32_t MIXER_BUF_MASK = MIXER_RING_FRAMES - 1;
static constexpr uint32_t MIXER_BATCH_FRAMES = 1764;
struct MixerStream {
    int16_t* samples = nullptr;
    AudioStreamId identity = 0;
    uint64_t epoch = 0;
    uint64_t read = 0, write = 0;
    bool enabled = true;
    uint64_t submittedFrames = 0, completedFrames = 0;
    uint32_t inFlight = 0;
    uint32_t capacity = MIXER_RING_FRAMES;
    uint32_t writableFrames = 1;
    uint32_t fragmentFrames = 1;
    uint32_t stagingFrames = 0;
    bool discontinuity = false;
    bool coalesceUsed = false; // one grace per empty software-queue episode
    bool cue = false;          // AudioMixerOpenCue: never extends a batch past live audio
    uint64_t lastSubmitNs = 0; // last non-empty submit (clocked), for cue pacing
};
static MixerStream g_streams[MIXER_MAX_STREAMS];
static uint64_t g_nextStreamIdentity = 1;
static bool g_mixerReady = false;
static uint32_t g_audioShutdown=0;
static bool g_stagingEnabled = false;
static uint32_t g_stagingFrameLimit = 1024;
static int16_t* g_flushBuf = nullptr;
static uint32_t g_flushBusy = 0;
static uint64_t g_deliveryEpoch = 0, g_flushEpoch = 0;
static uint32_t g_batchRemaining = 0;
struct Contribution {
    AudioStreamId identity = 0;
    uint64_t epoch = 0, read = 0;
    uint32_t frames = 0;
};
// If a generic driver accepts part of an encoded stereo frame, preserve the
// rest of that frame exactly. Later whole frames can be remixed after a close.
static uint8_t g_partialFrame[MIXER_FRAME_BYTES];
static uint32_t g_partialOffset = 0;
static Contribution g_partialContributions[MIXER_MAX_STREAMS];
static constexpr uint32_t COMPLETION_SLOTS = 128;
struct Completion {
    AudioSubmitReceipt receipt{};
    uint32_t credited = 0;
    Contribution parts[MIXER_MAX_STREAMS]{};
};
static Completion g_completions[COMPLETION_SLOTS];
static uint32_t g_completionHead = 0, g_completionCount = 0;
enum class DriverMode { Unknown, Legacy, Native };
static DriverMode g_driverMode = DriverMode::Unknown; // flush owner only
static AudioMixerHorizonSnapshot g_horizon;
static bool g_horizonActive=false;
#ifdef BROOK_HOST_TEST
// Hosted negative quantum control; the horizon wrapper exercises native policy.
static uint32_t g_testCommitQuantum = 0;
static uint64_t g_testCommitCount = 0;
void AudioMixerTestCommitQuantum(uint32_t frames) {
    AudioMixerHorizonEnable(false);
    SpinLockAcquire(&g_mixerLock);
    g_testCommitQuantum = frames <= MIXER_BATCH_FRAMES ? frames : 0;
    g_testCommitCount = 0;
    SpinLockRelease(&g_mixerLock);
}
void AudioMixerTestCommitHorizon(uint32_t frames) {
    AudioMixerTestCommitQuantum(0);
    if(frames==4096){AudioMixerHorizonEnable(true);AudioMixerHorizonReset();}
}
uint64_t AudioMixerTestCommitCount() {
    const auto h=AudioMixerHorizonRead();return h.enabled?h.decisions:g_testCommitCount;
}
#endif
static uint64_t g_hardwareEpoch = 0;
static bool g_clockSupported = false; // mixer lock
static AudioMixerSharedPrefixSnapshot g_sharedPrefix; // existing mixer lock
static bool g_sharedPrefixActive=false;
enum class MixLimitKind {None,SharedPrefix,Horizon,HostQuantum};
struct SharedPrefixAttempt {uint64_t token=0;uint32_t normal=0, requested=0;MixLimitKind kind=MixLimitKind::None;};
static void PrefixAdd(uint64_t& value,uint64_t amount=1) {
    AudioMixSaturatingAdd(value,amount,g_sharedPrefix.saturated);
}
static void PrefixAdvance(bool on) {
    if(g_sharedPrefix.exhausted || g_sharedPrefix.epoch>~uint64_t(0)-2){
        g_sharedPrefix.exhausted=true;g_sharedPrefix.epoch=0;on=false;
    }else g_sharedPrefix.epoch=((g_sharedPrefix.epoch&~uint64_t(1))+2)|(on?1:0);
    g_sharedPrefix.enabled=on;
    __atomic_store_n(&g_sharedPrefixActive,on,__ATOMIC_RELEASE);
}
void AudioMixerSharedPrefixEnable(bool enabled) {
    SpinLockAcquire(&g_mixerLock);PrefixAdvance(enabled && !g_horizon.enabled);SpinLockRelease(&g_mixerLock);
}
void AudioMixerSharedPrefixReset() {
    SpinLockAcquire(&g_mixerLock);
    const auto old=g_sharedPrefix;g_sharedPrefix={};g_sharedPrefix.epoch=old.epoch;
    g_sharedPrefix.exhausted=old.exhausted;PrefixAdvance(old.enabled);
    SpinLockRelease(&g_mixerLock);
}
AudioMixerSharedPrefixSnapshot AudioMixerSharedPrefixRead() {
    SpinLockAcquire(&g_mixerLock);const auto result=g_sharedPrefix;
    SpinLockRelease(&g_mixerLock);return result;
}
// Called with the preparation lock held. Empty queues do not restrict the
// shared prefix. A tiny positive prefix can postpone surplus only while fresh
// physical lead covers snapshot age plus one nominal service opportunity.
static uint32_t SharedPrefixFrames(uint32_t normal,const AudioDeviceProgress& device,
                                   uint64_t sampledBefore,SharedPrefixAttempt& attempt) {
    if(!g_sharedPrefix.enabled || !normal)return normal;
    unsigned positive=0;uint32_t shortest=normal;
    for(const auto& stream:g_streams){
        if(!stream.identity || !stream.enabled || stream.discontinuity || stream.write==stream.read)continue;
        ++positive;const uint32_t available=static_cast<uint32_t>(stream.write-stream.read);
        if(available<shortest)shortest=available;
    }
    if(positive<2 || shortest==normal)return normal;
    PrefixAdd(g_sharedPrefix.candidates);
    if(g_driverMode!=DriverMode::Native || strcmp(g_audioDriver->name,"intel_hda")){
        PrefixAdd(g_sharedPrefix.unsupportedDriver);return normal;
    }
    constexpr uint64_t serviceNs=10000000;
    const uint64_t now=AudioClockNowNs();
    if(!sampledBefore || !now || now<sampledBefore || now-sampledBefore>serviceNs || now>~uint64_t(0)-serviceNs){
        PrefixAdd(g_sharedPrefix.invalidClock);return normal;
    }
    const uint64_t travelNs=now-sampledBefore+serviceNs;
    const uint64_t frames=(travelNs*MIXER_HW_RATE+999999999)/1000000000;
    const uint64_t requiredBytes=12288+frames*MIXER_FRAME_BYTES;
    if(!device.running || device.discontinuity || device.epoch!=g_hardwareEpoch ||
       device.submitted<device.completed || device.submitted-device.completed<requiredBytes){
        PrefixAdd(g_sharedPrefix.headroomBypasses);return normal;
    }
    PrefixAdd(g_sharedPrefix.shortenedAttempts);
    attempt={g_sharedPrefix.epoch,normal,shortest,MixLimitKind::SharedPrefix};return shortest;
}
static void HorizonCount(uint64_t& count) {
    AudioMixSaturatingAdd(count,1,g_horizon.saturated);
}
static uint32_t HorizonFrames(uint32_t normal,const AudioDeviceProgress& device,
                               uint64_t sampledBefore,SharedPrefixAttempt& attempt) {
    if(!g_horizon.enabled || !normal)return normal;
    HorizonCount(g_horizon.decisions);
    if(g_driverMode!=DriverMode::Native || strcmp(g_audioDriver->name,"intel_hda")) {
        HorizonCount(g_horizon.unsupportedDriver);return normal;
    }
    const uint64_t now=AudioClockNowNs();constexpr uint64_t serviceNs=10000000;
    if(!sampledBefore || !now || now<sampledBefore || now-sampledBefore>serviceNs || now>~uint64_t(0)-serviceNs) {
        HorizonCount(g_horizon.invalidClock);return normal;
    }
    const uint64_t travel=((now-sampledBefore+serviceNs)*MIXER_HW_RATE+999999999)/1000000000;
    if(!device.running || device.discontinuity || device.epoch!=g_hardwareEpoch ||
       device.submitted<device.completed || device.submitted-device.completed<12288+travel*MIXER_FRAME_BYTES) {
        HorizonCount(g_horizon.headroomBypasses);return normal;
    }
    const uint64_t pending=(device.submitted-device.completed)/MIXER_FRAME_BYTES;
    const uint32_t limit=pending>=g_horizon.targetFrames?0:uint32_t(g_horizon.targetFrames-pending);
    if(normal<=limit)return normal;
    attempt={g_horizon.epoch,normal,limit,MixLimitKind::Horizon};
    if(limit)HorizonCount(g_horizon.shortenedAttempts);else HorizonCount(g_horizon.deferrals);
    return limit;
}
static AudioMixContributionModel g_mixContributions; // existing mixer lock
void AudioMixerContributionsEnable(bool enabled) {
    SpinLockAcquire(&g_mixerLock);g_mixContributions.Enable(enabled);SpinLockRelease(&g_mixerLock);
}
void AudioMixerContributionsReset() {
    SpinLockAcquire(&g_mixerLock);g_mixContributions.Reset();SpinLockRelease(&g_mixerLock);
}
AudioMixContributionSnapshot AudioMixerContributionsRead() {
    SpinLockAcquire(&g_mixerLock);const auto result=g_mixContributions.Snapshot();
    SpinLockRelease(&g_mixerLock);return result;
}


// All coalescing state is protected by g_mixerLock, including configuration.
// A return from Flush still allows Tick to call the driver's service routine.
static AudioMixerCoalesceSnapshot g_coalesce;
static bool g_coalesceActive = false;
static bool g_coalescePending = false;
static uint64_t g_coalesceDeadline = 0;
static Contribution g_coalesceMissing[MIXER_MAX_STREAMS]{};
static void CoalesceClearPending()
{
    g_coalescePending = false;
    g_coalesceDeadline = 0;
    for (auto& part : g_coalesceMissing) part = {};
}
static void CoalesceCount(uint64_t& value)
{
    if (value == ~uint64_t(0)) g_coalesce.saturated = true;
    else ++value;
}
void AudioMixerCoalesceEnable(bool enabled)
{
    SpinLockAcquire(&g_mixerLock);
    enabled=enabled && !g_horizon.enabled;
    g_coalesce.enabled = enabled;
    __atomic_store_n(&g_coalesceActive, enabled, __ATOMIC_RELEASE);
    CoalesceClearPending();
    for (auto& stream : g_streams) stream.coalesceUsed = false;
    SpinLockRelease(&g_mixerLock);
}
void AudioMixerCoalesceReset()
{
    SpinLockAcquire(&g_mixerLock);
    const bool enabled = g_coalesce.enabled;
    g_coalesce = {}; g_coalesce.enabled = enabled;
    CoalesceClearPending();
    for (auto& stream : g_streams) stream.coalesceUsed = false;
    SpinLockRelease(&g_mixerLock);
}
AudioMixerCoalesceSnapshot AudioMixerCoalesceRead()
{
    SpinLockAcquire(&g_mixerLock);
    const auto result = g_coalesce;
    SpinLockRelease(&g_mixerLock);
    return result;
}

static void HorizonAdvance(bool enabled) {
    if(g_horizon.exhausted || g_horizon.epoch>~uint64_t(0)-2) {
        g_horizon.exhausted=true;g_horizon.epoch=0;enabled=false;
    } else g_horizon.epoch=((g_horizon.epoch&~uint64_t(1))+2)|(enabled?1:0);
    g_horizon.enabled=enabled;
    __atomic_store_n(&g_horizonActive,enabled,__ATOMIC_RELEASE);
}
bool AudioMixerHorizonEnable(bool enabled) {
    SpinLockAcquire(&g_mixerLock);
    if(enabled && (g_sharedPrefix.enabled || g_coalesce.enabled)) {
        SpinLockRelease(&g_mixerLock);return false;
    }
    HorizonAdvance(enabled);const bool accepted=g_horizon.enabled==enabled;
    SpinLockRelease(&g_mixerLock);return accepted;
}
void AudioMixerHorizonReset() {
    SpinLockAcquire(&g_mixerLock);const auto old=g_horizon;g_horizon={};
    g_horizon.epoch=old.epoch;g_horizon.exhausted=old.exhausted;HorizonAdvance(old.enabled);
    SpinLockRelease(&g_mixerLock);
}
bool AudioMixerHorizonEnabled() { return __atomic_load_n(&g_horizonActive,__ATOMIC_ACQUIRE); }
AudioMixerHorizonSnapshot AudioMixerHorizonRead() {
    SpinLockAcquire(&g_mixerLock);auto out=g_horizon;
    for(const auto& stream:g_streams)if(stream.identity) {
        if(AudioRefillQualified(stream.capacity,stream.fragmentFrames))++out.qualifiedStreams;
        else ++out.unqualifiedStreams;
    }
    SpinLockRelease(&g_mixerLock);return out;
}


static MixerStream* FindStream(AudioStreamId identity)
{
    const uint32_t slot = static_cast<uint32_t>(identity & 15);
    if (!slot || slot > MIXER_MAX_STREAMS) return nullptr;
    auto& stream = g_streams[slot - 1];
    return identity && stream.identity == identity ? &stream : nullptr;
}
static uint32_t StreamAvailableLocked(MixerStream& stream) {
    uint32_t available=0;
    if(stream.discontinuity)return 0;
    if(!AudioQueueAvailable(stream.capacity,stream.write-stream.read,stream.inFlight,
                            stream.stagingFrames,&available)) {
        stream.discontinuity=true;return 0;
    }
    return available;
}
void AudioMixerStagingEnable(bool enabled) {
    SpinLockAcquire(&g_mixerLock);
    __atomic_store_n(&g_stagingEnabled,enabled,__ATOMIC_RELEASE);
    SpinLockRelease(&g_mixerLock);
}
bool AudioMixerStagingEnabled(){return __atomic_load_n(&g_stagingEnabled,__ATOMIC_ACQUIRE);}
bool AudioMixerStagingSetFrameLimit(uint32_t frames) {
    if(!frames || frames>4096)return false;
    SpinLockAcquire(&g_mixerLock);
    __atomic_store_n(&g_stagingFrameLimit,frames,__ATOMIC_RELEASE);
    SpinLockRelease(&g_mixerLock);return true;
}
uint32_t AudioMixerStagingFrameLimit(){return __atomic_load_n(&g_stagingFrameLimit,__ATOMIC_ACQUIRE);}
extern "C" bool AudioMixerRequestDefaultStaging(uint32_t frames) {
#ifndef BROOK_HOST_TEST
    if (Vnode* marker=VfsOpen("/etc/audio-staging-off",0)) {
        VfsClose(marker);
        SerialPuts("audio: /etc/audio-staging-off; downstream allowance stays off\n");
        return AudioMixerStagingEnabled();
    }
#endif
    // A boot option that already enabled staging keeps its own limit.
    if(AudioMixerStagingEnabled())return true;
    if(!AudioMixerStagingSetFrameLimit(frames))return false;
    AudioMixerStagingEnable(true);
    SerialPrintf("audio: driver default downstream allowance %u frames\n",frames);
    return true;
}
void AudioMixerConfigureBoot() {
#ifndef BROOK_HOST_TEST
    // Set before driver registration: a hardware bring-up image never starts
    // playback audibly merely because a driver appeared.
    if (Vnode* marker=VfsOpen("/etc/audio-muted",0)) {
        VfsClose(marker);
        AudioSetOutputControl(BROOK_AUDIO_PROBE_DEFAULT);
        SerialPuts("audio: hardware probe starts muted, level 20%\n");
    }
    char option[6]{};
    const uint32_t size=FwCfgReadFile("opt/audio-staging-frames",option,sizeof(option));
    uint32_t frames=0;
    if(size && AudioParseStagingFrames(option,size,&frames)) {
        if(frames)AudioMixerStagingSetFrameLimit(frames);
        AudioMixerStagingEnable(frames!=0);
        SerialPrintf("audio: prospective downstream allowance %u frames\n",frames);
    } else if(size)SerialPuts("audio: invalid opt/audio-staging-frames; staging remains off\n");
#endif
}
static void ResetStream(MixerStream& stream)
{
    ++stream.epoch;
    stream.read = stream.write = 0;
    stream.submittedFrames = stream.completedFrames = stream.inFlight = 0;
    stream.discontinuity = false;
    stream.coalesceUsed = false;
}
static void ResetAllStreams()
{
    SpinLockAcquire(&g_mixerLock);
    for (auto& stream : g_streams) ResetStream(stream);
    CoalesceClearPending();
    SpinLockRelease(&g_mixerLock);
}
void AudioMixerInit()
{
    // Boot-only initialization: allocate outside the mixer lock.
    for (auto& stream : g_streams)
        stream.samples = static_cast<int16_t*>(kmalloc(MIXER_RING_FRAMES * MIXER_FRAME_BYTES));
    g_flushBuf = static_cast<int16_t*>(kmalloc(MIXER_BATCH_FRAMES * MIXER_FRAME_BYTES));
    bool ready = g_flushBuf != nullptr;
    for (const auto& stream : g_streams) ready = ready && stream.samples;
    if (!ready) {
        for (auto& stream : g_streams) { kfree(stream.samples); stream.samples = nullptr; }
        kfree(g_flushBuf); g_flushBuf = nullptr;
        return;
    }
    g_mixerReady = true;
}
AudioStreamId AudioMixerOpen()
{
    AudioMixerRefresh();
    SpinLockAcquire(&g_mixerLock);
    AudioStreamId identity = 0;
    if (g_mixerReady && g_nextStreamIdentity <= (~uint64_t(0) >> 4)) {
        for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
            auto& stream = g_streams[i];
            if (stream.identity) continue;
            identity = (g_nextStreamIdentity++ << 4) | (i + 1);
            ResetStream(stream); stream.enabled = true; stream.capacity = MIXER_RING_FRAMES;
            stream.writableFrames = stream.fragmentFrames = 1; stream.stagingFrames=0;stream.cue=false;stream.lastSubmitNs=0;stream.identity = identity;
            break;
        }
    }
    SpinLockRelease(&g_mixerLock);
    return identity;
}
AudioStreamId AudioMixerOpenCue()
{
    const AudioStreamId identity=AudioMixerOpen();if(!identity)return 0;
    SpinLockAcquire(&g_mixerLock);
    if(auto* stream=FindStream(identity))stream->cue=true;
    SpinLockRelease(&g_mixerLock);
    return identity;
}
bool AudioMixerClose(AudioStreamId identity)
{
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    if (stream) { ResetStream(*stream); stream->identity = 0; }
    SpinLockRelease(&g_mixerLock);
    return stream != nullptr;
}
bool AudioMixerReset(AudioStreamId identity)
{
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    if (stream) ResetStream(*stream);
    SpinLockRelease(&g_mixerLock);
    return stream != nullptr;
}
bool AudioMixerSetEnabled(AudioStreamId identity, bool enabled)
{
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    if (stream && stream->enabled != enabled) {
        stream->enabled = enabled; stream->coalesceUsed = false;
    }
    SpinLockRelease(&g_mixerLock);
    return stream != nullptr;
}
bool AudioMixerSetCapacity(AudioStreamId identity, uint32_t frames, uint32_t writableFrames)
{
    if (!frames || frames > MIXER_RING_FRAMES || !writableFrames || writableFrames > frames) return false;
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    const bool empty = stream && stream->read == stream->write && !stream->inFlight;
    if (empty) {
        stream->capacity = frames; stream->writableFrames = stream->fragmentFrames = writableFrames;
        stream->stagingFrames=g_stagingEnabled && g_clockSupported
            ? g_stagingFrameLimit:0;
    }
    SpinLockRelease(&g_mixerLock);
    return empty;
}
bool AudioMixerSetWritableFrames(AudioStreamId identity, uint32_t frames)
{
    if (!frames) return false;
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    const bool valid = stream && frames <= stream->capacity;
    if (valid) stream->writableFrames = frames;
    SpinLockRelease(&g_mixerLock);
    return valid;
}
uint32_t AudioMixerAvailableFrames(AudioStreamId identity)
{
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    uint32_t available = stream?StreamAvailableLocked(*stream):0;
    SpinLockRelease(&g_mixerLock);
    return available;
}
uint32_t AudioMixerSubmit(const int16_t* samples, uint32_t frames, AudioStreamId identity)
{
    if (!samples || !frames) return 0;
    const uint64_t submitNs = AudioClockNowNs();
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    if (!stream || stream->discontinuity) { SpinLockRelease(&g_mixerLock); return 0; }
    const uint32_t available = StreamAvailableLocked(*stream);
    if(stream->discontinuity) { SpinLockRelease(&g_mixerLock);return 0; }
    if (frames > available) frames = available;
    // Empty queues may restart their indices, avoiding lifetime counter wrap.
    if (stream->read == stream->write) stream->read = stream->write = 0;
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t index = static_cast<uint32_t>(stream->write + i) & MIXER_BUF_MASK;
        stream->samples[index * 2] = samples[i * 2];
        stream->samples[index * 2 + 1] = samples[i * 2 + 1];
    }
    if (stream->submittedFrames > ~uint64_t(0) - frames) {
        stream->discontinuity = true; SpinLockRelease(&g_mixerLock); return 0;
    }
    stream->write += frames;
    stream->submittedFrames += frames;
    if (frames) { stream->coalesceUsed = false; stream->lastSubmitNs = submitNs; }
    SpinLockRelease(&g_mixerLock);
    return frames;
}
static void Consume(const Contribution* contributions, uint32_t frames, bool clocked = false)
{
    for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
        const auto& part = contributions[i];
        auto* stream = FindStream(part.identity);
        if (!stream || stream->epoch != part.epoch || stream->read != part.read) continue;
        uint32_t consumed = frames < part.frames ? frames : part.frames;
        stream->read += consumed;
        if (clocked) stream->inFlight += consumed;
    }
}
// Snapshot a new whole-frame attempt. Rebuilding unaccepted frames removes
// closed/reset/paused contributors without subtracting already-clamped sums.
static uint32_t Prepare(Contribution* contributions, AudioMixPreparedStream* prepared,
                        const AudioDeviceProgress& device,uint64_t sampledBefore,SharedPrefixAttempt& prefix)
{
    // Cue streams (AudioMixerOpenCue) are summed into batches sized by the
    // other streams. While another stream is producing (submitted within
    // CueHoldNs) the cue waits for its frames; mixing the cue ahead alone
    // would push the live stream's next frames after it, so the cue would
    // replace rather than overlay it. With no live stream it plays alone.
    constexpr uint64_t CueHoldNs = 50000000;
    const uint64_t nowNs = AudioClockNowNs();
    uint32_t frames = 0, cueFrames = 0;bool liveStream = false;
    for (const auto& stream : g_streams) {
        if (!stream.identity || !stream.enabled || stream.discontinuity) continue;
        const uint32_t queued = static_cast<uint32_t>(stream.write - stream.read);
        if (stream.cue) { if (queued > cueFrames) cueFrames = queued; continue; }
        if (queued > frames) frames = queued;
        if (stream.submittedFrames && stream.lastSubmitNs && nowNs >= stream.lastSubmitNs &&
            nowNs - stream.lastSubmitNs <= CueHoldNs) liveStream = true;
    }
    if (!frames && !liveStream) frames = cueFrames;
    if (frames > MIXER_BATCH_FRAMES) frames = MIXER_BATCH_FRAMES;
    if (g_batchRemaining && frames > g_batchRemaining) frames = g_batchRemaining;
    const uint32_t normalFrames=frames;
    frames=SharedPrefixFrames(frames,device,sampledBefore,prefix);
    frames=HorizonFrames(frames,device,sampledBefore,prefix);
#ifdef BROOK_HOST_TEST
    if (g_testCommitQuantum && frames > g_testCommitQuantum &&
        g_driverMode == DriverMode::Native && !strcmp(g_audioDriver->name,"intel_hda")) {
        const uint64_t now=AudioClockNowNs();
        constexpr uint64_t serviceNs=10000000;
        if (sampledBefore && now>=sampledBefore && now-sampledBefore<=serviceNs &&
            now<=~uint64_t(0)-serviceNs && device.running && !device.discontinuity &&
            device.epoch==g_hardwareEpoch && device.submitted>=device.completed) {
            const uint64_t travelFrames=((now-sampledBefore+serviceNs)*MIXER_HW_RATE+999999999)/1000000000;
            if (device.submitted-device.completed>=12288+travelFrames*MIXER_FRAME_BYTES) {
                const uint32_t limit=g_testCommitQuantum;
                if(frames>limit) {
                    frames=limit;
                    ++g_testCommitCount;
                    // Captured proposal owns remainder clearing even if a test
                    // changes configuration while the driver copies it.
                    prefix={~uint64_t(0),normalFrames,frames,MixLimitKind::HostQuantum};
                }
            }
        }
    }
#endif
    // Unsubmitted surplus is still in the source FIFO, not owned by this
    // short proposal. Keep the ordinary remainder bound so a low-headroom
    // retry can restore ordinary batching after rejection/partial acceptance.
    g_batchRemaining = normalFrames;
    // A deferred horizon decision never owned a submission/retry budget.
    if(prefix.kind==MixLimitKind::Horizon && !frames)g_batchRemaining=0;
    for (uint32_t slot = 0; slot < MIXER_MAX_STREAMS; ++slot) {
        const auto& stream = g_streams[slot];
        if (prepared) prepared[slot]={};
        if (!stream.identity || !stream.enabled || stream.discontinuity) continue;
        uint32_t count = static_cast<uint32_t>(stream.write - stream.read);
        if (count > frames) count = frames;
        contributions[slot] = {stream.identity, stream.epoch, stream.read, count};
        // An opened-but-never-written endpoint is not a producer. A previously
        // written drained-open endpoint remains observationally included; its
        // missing frames are not evidence that the app currently demands audio.
        if (prepared && stream.submittedFrames)
            prepared[slot]={stream.identity,stream.epoch,count,
                static_cast<uint32_t>(stream.write-stream.read),stream.inFlight,stream.capacity,
                stream.stagingFrames};
    }
    const uint32_t outputControl=AudioOutputControl();
    const uint16_t* residual=AudioHardwareVolumeResidual();
    for (uint32_t i = 0; i < frames; ++i) {
        int32_t left = 0, right = 0;
        for (uint32_t slot = 0; slot < MIXER_MAX_STREAMS; ++slot) {
            const auto& part = contributions[slot];
            if (i >= part.frames) continue;
            const uint32_t index = static_cast<uint32_t>(part.read + i) & MIXER_BUF_MASK;
            left += g_streams[slot].samples[index * 2];
            right += g_streams[slot].samples[index * 2 + 1];
        }
        g_flushBuf[i * 2] = ScaleOutput(left,outputControl,residual);
        g_flushBuf[i * 2 + 1] = ScaleOutput(right,outputControl,residual);
    }
    return frames;
}
// The sole flush owner owns the bounded completion ledger. Reserve before
// submitting; hardware acceptance can never outrun its ownership metadata.
static void Reconcile(const AudioDeviceProgress& device)
{
    SpinLockAcquire(&g_mixerLock);
    for (uint32_t n = 0; n < g_completionCount; ++n) {
        auto& entry = g_completions[(g_completionHead + n) % COMPLETION_SLOTS];
        const uint32_t total = entry.receipt.accepted / MIXER_FRAME_BYTES;
        const bool sameEpoch = entry.receipt.epoch == device.epoch;
        uint32_t proven = 0;
        if (sameEpoch && device.completed > entry.receipt.begin) {
            const uint64_t frames = (device.completed - entry.receipt.begin) / MIXER_FRAME_BYTES;
            proven = frames < total ? static_cast<uint32_t>(frames) : total;
        }
        // A backwards snapshot is not new completion evidence.
        if (proven < entry.credited) proven = entry.credited;
        const bool lost = !sameEpoch || device.discontinuity;
        for (const auto& part : entry.parts) {
            auto* stream = FindStream(part.identity);
            if (!stream || stream->epoch != part.epoch) continue;
            const uint32_t before = entry.credited < part.frames ? entry.credited : part.frames;
            const uint32_t after = proven < part.frames ? proven : part.frames;
            stream->inFlight -= after - before;
            stream->completedFrames += after - before;
            if (lost && part.frames > after) {
                stream->inFlight -= part.frames - after;
                stream->discontinuity = true;
            }
        }
        entry.credited = lost ? total : proven;
    }
    while (g_completionCount) {
        auto& entry = g_completions[g_completionHead];
        if (entry.credited != entry.receipt.accepted / MIXER_FRAME_BYTES) break;
        g_completionHead = (g_completionHead + 1) % COMPLETION_SLOTS;
        --g_completionCount;
    }
    SpinLockRelease(&g_mixerLock);
}
// A refused driver restart is not retried every refresh: the same epoch is
// retried after 1, 2, 4 ... 1024 skipped refreshes (about 10 s at the 10 ms
// service period). Only the flush owner (g_flushBusy) touches this state.
static uint64_t g_restartRefusedEpoch = 0;
static uint32_t g_restartSkip = 0, g_restartBackoff = 0;
static void RestartDriver(uint64_t epoch)
{
    if (g_restartRefusedEpoch == epoch && g_restartSkip) { --g_restartSkip; return; }
    if (g_audioDriver->restart(epoch)) { g_restartRefusedEpoch = 0; g_restartSkip = g_restartBackoff = 0; return; }
    if (g_restartRefusedEpoch != epoch) {
        g_restartRefusedEpoch = epoch; g_restartBackoff = 1;
        SerialPrintf("audio: driver '%s' refused restart of epoch %lu; retrying with backoff\n", g_audioDriver->name, epoch);
    } else if (g_restartBackoff < 1024) g_restartBackoff *= 2;
    g_restartSkip = g_restartBackoff;
}
static void RefreshDevice(uint64_t epoch, AudioDeviceProgress* fresh = nullptr)
{
    if (fresh) *fresh = {};
    if (g_flushEpoch != epoch) {
        g_batchRemaining = g_partialOffset = g_completionHead = g_completionCount = 0;
        g_driverMode = DriverMode::Unknown;
        g_flushEpoch = epoch;
    }
    if (!g_audioDriver || g_driverMode == DriverMode::Legacy) return;
    AudioDeviceProgress device{};
    const bool supported = g_audioDriver->trySubmit && g_audioDriver->progress && g_audioDriver->restart &&
                           g_audioDriver->progress(&device);
    if (__atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE) != epoch) return;
    if (!supported) {
        if (g_driverMode == DriverMode::Native) {
            // Previously clocked data cannot silently switch to an unclocked
            // path. Preserve only already proven completion and report loss.
            device.epoch = g_hardwareEpoch; device.discontinuity = true;
            Reconcile(device);
            return;
        }
        g_driverMode = DriverMode::Legacy;
        SerialPuts("audio: native DMA clock unavailable; using legacy delivery\n");
        SpinLockAcquire(&g_mixerLock); g_clockSupported = false; SpinLockRelease(&g_mixerLock);
        return;
    }
    if (g_driverMode != DriverMode::Native) SerialPuts("audio: native DMA completion accounting enabled\n");
    g_driverMode = DriverMode::Native;
    g_hardwareEpoch = device.epoch;
    SpinLockAcquire(&g_mixerLock); g_clockSupported = true; SpinLockRelease(&g_mixerLock);
    Reconcile(device);
    if (fresh) *fresh = device;
    // The terminal snapshot was reconciled before retiring this epoch. A failed
    // restart leaves the driver's fault and its last proven watermark latched.
    if (device.discontinuity) RestartDriver(device.epoch);
}
void AudioMixerRefresh()
{
    if(__atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE))return;
    if (__atomic_exchange_n(&g_flushBusy, 1u, __ATOMIC_ACQUIRE)) return;
    if(!__atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE))RefreshDevice(__atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE));
    __atomic_store_n(&g_flushBusy, 0u, __ATOMIC_RELEASE);
}
bool AudioMixerGetProgress(AudioStreamId identity, AudioStreamProgress* result)
{
    if (!result) return false;
    SpinLockAcquire(&g_mixerLock);
    auto* stream = FindStream(identity);
    const uint32_t available=stream?StreamAvailableLocked(*stream):0;
    if (stream) *result = {stream->epoch, stream->submittedFrames, stream->completedFrames,
        static_cast<uint32_t>(stream->write - stream->read) + stream->inFlight,
        g_clockSupported, stream->discontinuity, stream->capacity, stream->writableFrames,stream->fragmentFrames,
        available,stream->stagingFrames};
    SpinLockRelease(&g_mixerLock);
    return stream != nullptr;
}
void AudioMixerDiagnosticSnapshot(AudioMixerDiagnostic* result)
{
    if (!result) return;
    *result = {};
    result->clockNs = AudioClockNowNs();
    SpinLockAcquire(&g_mixerLock);
    result->ready = g_mixerReady;
    result->clocked = g_clockSupported;
    for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
        auto& stream = g_streams[i];
        if (!stream.identity) continue;
        const uint32_t available=StreamAvailableLocked(stream);
        result->streams[i] = {stream.identity, stream.epoch,
            stream.submittedFrames, stream.completedFrames,
            static_cast<uint32_t>(stream.write - stream.read), stream.inFlight,
            stream.capacity, stream.enabled, stream.discontinuity,stream.fragmentFrames,stream.writableFrames,
            available,stream.stagingFrames};
    }
    SpinLockRelease(&g_mixerLock);
}

// Called under the mixer lock, before preparing or consuming any samples.
// The native device snapshot was taken outside this lock by this flush owner.
static bool CoalesceRefill(const AudioDeviceProgress& device, uint64_t sampledBefore)
{
    if (!g_coalesce.enabled) return false;
    constexpr uint64_t graceNs = 10000000; // one nominal service opportunity
    const uint64_t now = AudioClockNowNs();
    if (g_coalescePending) {
        // Never defer two consecutive opportunities, even if another stream
        // becomes empty or this invocation arrives long after the deadline.
        CoalesceCount(g_coalesce.forcedResumes);
        if (now && now > g_coalesceDeadline) CoalesceCount(g_coalesce.lateResumes);
        for (const auto& part : g_coalesceMissing) {
            auto* stream = FindStream(part.identity);
            if (stream && stream->epoch == part.epoch && stream->enabled &&
                !stream->discontinuity && stream->write > stream->read)
                CoalesceCount(g_coalesce.recoveredContributors);
        }
        CoalesceClearPending();
        return false;
    }
    bool ready = false, missing = false;
    for (const auto& stream : g_streams) {
        if (!stream.identity || !stream.enabled || stream.discontinuity) continue;
        ready |= stream.write > stream.read;
        missing |= stream.write == stream.read && stream.inFlight && !stream.coalesceUsed;
    }
    if (!ready || !missing) return false;
    if (g_driverMode != DriverMode::Native || strcmp(g_audioDriver->name, "intel_hda")) {
        CoalesceCount(g_coalesce.unsupportedDriver); return false;
    }
    if (!sampledBefore || !now || now < sampledBefore || now - sampledBefore > graceNs ||
        now > ~uint64_t(0) - graceNs) {
        CoalesceCount(g_coalesce.invalidClock); return false;
    }
    // Fixed-HDA experiment only: retain the full unchanged 12-KiB safe write
    // lead plus sample age and one prospective 10-ms interval. This is an
    // opportunity bound, not a promise that the thread will run within 10 ms.
    const uint64_t travelNs = now - sampledBefore + graceNs;
    const uint64_t travelFrames = (travelNs * MIXER_HW_RATE + 999999999) / 1000000000;
    const uint64_t requiredBytes = 12288 + travelFrames * MIXER_FRAME_BYTES;
    if (!device.running || device.discontinuity || device.epoch != g_hardwareEpoch ||
        device.submitted < device.completed || device.submitted - device.completed < requiredBytes) {
        CoalesceCount(g_coalesce.headroomBypasses); return false;
    }
    for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
        auto& stream = g_streams[i];
        if (stream.identity && stream.enabled && !stream.discontinuity &&
            stream.write == stream.read && stream.inFlight && !stream.coalesceUsed) {
            stream.coalesceUsed = true;
            g_coalesceMissing[i] = {stream.identity, stream.epoch, 0, 0};
        }
    }
    g_coalescePending = true;
    g_coalesceDeadline = now + graceNs;
    CoalesceCount(g_coalesce.deferrals);
    return true;
}
void AudioMixerFlush()
{
    if(__atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE))return;
    if (__atomic_exchange_n(&g_flushBusy, 1u, __ATOMIC_ACQUIRE)) return;
    struct FlushOwner { ~FlushOwner() { __atomic_store_n(&g_flushBusy, 0u, __ATOMIC_RELEASE); } } owner;
    if(__atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE))return;
    const uint64_t epoch = __atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE);
    // Default-off avoids any additional clock reads on the normal path.
    bool controlled = __atomic_load_n(&g_coalesceActive, __ATOMIC_ACQUIRE) ||
                            __atomic_load_n(&g_sharedPrefixActive, __ATOMIC_ACQUIRE) ||
                            __atomic_load_n(&g_horizonActive,__ATOMIC_ACQUIRE);
#ifdef BROOK_HOST_TEST
    controlled = controlled || g_testCommitQuantum;
#endif
    const uint64_t sampledBefore = controlled ? AudioClockNowNs() : 0;
    AudioDeviceProgress device{};
    RefreshDevice(epoch, controlled ? &device : nullptr);
    Contribution contributions[MIXER_MAX_STREAMS]{};
    AudioMixPreparedStream prepared[MIXER_MAX_STREAMS]; // initialized only when recording
    const bool partial = g_partialOffset != 0;
    SpinLockAcquire(&g_mixerLock);
    if (!g_mixerReady || !g_audioDriver || !g_audioDriver->play) {
        SpinLockRelease(&g_mixerLock); return;
    }
    if (!partial && CoalesceRefill(device, sampledBefore)) {
        SpinLockRelease(&g_mixerLock); return;
    }
    const uint64_t contributionToken=g_driverMode==DriverMode::Native?g_mixContributions.Token():0;
    SharedPrefixAttempt prefix;
    const uint32_t frames = partial ? 0 : Prepare(contributions,(contributionToken&1)?prepared:nullptr,device,sampledBefore,prefix);
    SpinLockRelease(&g_mixerLock);
    if (!partial && !frames) return;
    if (__atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE) != epoch) {
        g_batchRemaining = g_partialOffset = 0; return;
    }
    if (g_driverMode == DriverMode::Native) {
        if (g_completionCount == COMPLETION_SLOTS) return;
        const auto receipt = g_audioDriver->trySubmit(g_flushBuf, frames * MIXER_FRAME_BYTES);
        if (__atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE) != epoch) return;
        if (!receipt.accepted) return;
        if (receipt.accepted > frames * MIXER_FRAME_BYTES || receipt.accepted % MIXER_FRAME_BYTES ||
            receipt.begin % MIXER_FRAME_BYTES) {
            SerialPuts("audio: invalid native receipt\n");
            AudioStop(); return;
        }
        const uint32_t acceptedFrames = receipt.accepted / MIXER_FRAME_BYTES;
        SpinLockAcquire(&g_mixerLock);
        if(prefix.kind==MixLimitKind::SharedPrefix && prefix.token && prefix.token==g_sharedPrefix.epoch && g_sharedPrefix.enabled){
            PrefixAdd(g_sharedPrefix.shortenedReceipts);
            PrefixAdd(g_sharedPrefix.acceptedPrefixFrames,acceptedFrames);
            // This is planned/requested surplus, not counterfactual driver
            // acceptance or proven avoided missing contributions.
            PrefixAdd(g_sharedPrefix.requestedTailFrames,prefix.normal-prefix.requested);
        }
        if(prefix.kind==MixLimitKind::Horizon && prefix.token==g_horizon.epoch && g_horizon.enabled) {
            HorizonCount(g_horizon.shortenedReceipts);
            AudioMixSaturatingAdd(g_horizon.acceptedFrames,acceptedFrames,g_horizon.saturated);
        }
        if (contributionToken&1)
            g_mixContributions.Observe(contributionToken,frames,acceptedFrames,prepared,MIXER_MAX_STREAMS);
        auto& entry = g_completions[(g_completionHead + g_completionCount) % COMPLETION_SLOTS];
        entry.receipt = receipt; entry.credited = 0;
        for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
            entry.parts[i] = contributions[i];
            if (entry.parts[i].frames > acceptedFrames) entry.parts[i].frames = acceptedFrames;
        }
        ++g_completionCount;
        Consume(contributions, acceptedFrames, true);
        g_batchRemaining -= acceptedFrames;
        // A fully accepted shortened proposal is complete. Its unsubmitted
        // surplus has no ownership claim on a later batch. This decision uses
        // the captured attempt, even if controls changed during the copy.
        if(prefix.token && acceptedFrames==prefix.requested)g_batchRemaining=0;
        SpinLockRelease(&g_mixerLock);
        return;
    }
    const uint32_t bytes = partial ? MIXER_FRAME_BYTES - g_partialOffset : frames * MIXER_FRAME_BYTES;
    const void* data = partial ? static_cast<const void*>(g_partialFrame + g_partialOffset) : g_flushBuf;
    const int accepted = g_audioDriver->play(data, bytes,
        MIXER_HW_RATE, MIXER_HW_CHANNELS, MIXER_HW_BITS, false);
    if (__atomic_load_n(&g_deliveryEpoch, __ATOMIC_ACQUIRE) != epoch) {
        g_batchRemaining = g_partialOffset = 0; return;
    }
    if (accepted <= 0) return;
    if (static_cast<uint32_t>(accepted) > bytes) {
        SerialPrintf("audio: driver returned %d for %u pending bytes\n", accepted, bytes); return;
    }
    SpinLockAcquire(&g_mixerLock);
    if (partial) {
        g_partialOffset += static_cast<uint32_t>(accepted);
        if (g_partialOffset == MIXER_FRAME_BYTES) {
            Consume(g_partialContributions, 1);
            g_partialOffset = 0; --g_batchRemaining;
        }
    } else {
        const uint32_t whole = static_cast<uint32_t>(accepted) / MIXER_FRAME_BYTES;
        Consume(contributions, whole);
        g_batchRemaining -= whole;
        const uint32_t tail = static_cast<uint32_t>(accepted) % MIXER_FRAME_BYTES;
        if (tail) {
            memcpy(g_partialFrame, reinterpret_cast<uint8_t*>(g_flushBuf) + whole * MIXER_FRAME_BYTES, MIXER_FRAME_BYTES);
            g_partialOffset = tail;
            for (uint32_t i = 0; i < MIXER_MAX_STREAMS; ++i) {
                const auto& part = contributions[i];
                g_partialContributions[i] = part.frames > whole
                    ? Contribution{part.identity, part.epoch, part.read + whole, 1} : Contribution{};
            }
        }
    }
    SpinLockRelease(&g_mixerLock);
}

// While any stream is open, keep CPU 0's timer alive on platforms that lose
// LAPIC ticks in halted states (CpuIdleTimerPollWanted). Two seconds of
// slack survives a few missed wakes of this thread itself. An unlocked
// identity read is only a hint; a stale answer costs one extra slice.
static void AudioKeepTimerAlive()
{
#ifndef BROOK_HOST_TEST
    if (!CpuIdleTimerPollAllowed()) return;
    for (const auto& stream : g_streams)
        if (__atomic_load_n(&stream.identity, __ATOMIC_RELAXED)) { CpuIdleTimerPollKeepAlive(2000); return; }
#endif
}

void AudioMixerTick()
{
    if (!g_mixerReady || __atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE)) return;
    AudioKeepTimerAlive();
    AudioMixerFlush();
    if (!__atomic_load_n(&g_audioShutdown,__ATOMIC_ACQUIRE) && g_audioDriver && g_audioDriver->service)
        g_audioDriver->service();
}

// --- Driver registration ---

extern "C" bool AudioRegister(const AudioDriver* drv)
{
    if (g_audioDriver)
    {
        SerialPrintf("audio: driver '%s' already registered, rejecting '%s'\n",
                     g_audioDriver->name, drv->name);
        return false;
    }
    g_audioDriver = drv;
    KPrintf("audio: registered driver '%s'\n", drv->name);
    return true;
}

extern "C" bool AudioRegisterWithHdaStatus(const AudioDriver* drv, bool (*read)(AudioHdaStatus&))
{
    if (!AudioRegister(drv)) return false;
    __atomic_store_n(&g_hdaStatus,read,__ATOMIC_RELEASE);
    return true;
}

bool AudioReadHdaStatus(AudioHdaStatus& status)
{
    const auto read=__atomic_load_n(&g_hdaStatus,__ATOMIC_ACQUIRE);
    return read && read(status);
}

bool AudioAvailable()
{
    return g_audioDriver != nullptr;
}

int AudioPlay(const void* samples, uint32_t byteCount,
              uint32_t sampleRate, uint8_t channels, uint8_t bitsPerSample,
              bool nonblock)
{
    if (!g_audioDriver || !g_audioDriver->play) return -1;
    const auto control=AudioOutputControl();
    const uint16_t* residual=AudioHardwareVolumeResidual();
    if (control==BROOK_AUDIO_DEFAULT && !residual)
        return g_audioDriver->play(samples,byteCount,sampleRate,channels,bitsPerSample,nonblock);
    // Legacy diagnostic tones bypass the mixer. Apply the same master level
    // to a private copy, never mutate caller memory or its unaccepted suffix.
    if (!samples || (bitsPerSample!=8 && bitsPerSample!=16) ||
        (bitsPerSample==16 && (byteCount&1))) return -1;
    auto* scaled=static_cast<uint8_t*>(kmalloc(byteCount?byteCount:1));
    if (!scaled) return -1;
    const auto* input=static_cast<const uint8_t*>(samples);
    for (uint32_t i=0;i<byteCount;) {
        if (bitsPerSample==16) {
            const auto sample=static_cast<int16_t>(uint16_t(input[i])|(uint16_t(input[i+1])<<8));
            const auto result=static_cast<uint16_t>(ScaleOutput(sample,control,residual));
            scaled[i++]=result&255;scaled[i++]=result>>8;
        } else {
            scaled[i]=static_cast<uint8_t>(ScaleOutput((int(input[i])-128)*256,control,residual)/256+128);
            ++i;
        }
    }
    const int result=g_audioDriver->play(scaled,byteCount,sampleRate,channels,bitsPerSample,nonblock);
    kfree(scaled);return result;
}

void AudioStop()
{
    // Invalidate retained delivery at both boundaries: a batch can be formed
    // while the sleeping driver stop is in progress. Only its flush owner
    // mutates the batch; this does not retract an in-flight hardware write.
    __atomic_fetch_add(&g_deliveryEpoch, 1ULL, __ATOMIC_ACQ_REL);
    ResetAllStreams();
    if (g_audioDriver && g_audioDriver->stop)
        g_audioDriver->stop();
    ResetAllStreams();
    __atomic_fetch_add(&g_deliveryEpoch, 1ULL, __ATOMIC_ACQ_REL);
}
void AudioPrepareShutdown(){__atomic_store_n(&g_audioShutdown,1u,__ATOMIC_RELEASE);}

bool AudioIsPlaying()
{
    if (!g_audioDriver || !g_audioDriver->isPlaying) return false;
    return g_audioDriver->isPlaying();
}

uint32_t AudioGetPosition()
{
    if (!g_audioDriver || !g_audioDriver->getPosition) return 0;
    return g_audioDriver->getPosition();
}

// --- Mixer kernel thread ---
// Wakes every 10ms, flushes accumulated mix data to hardware.

static void AudioMixerThreadFn(void* /*arg*/)
{
    SerialPuts("audio: mixer thread running\n");
    for (;;)
    {
        const uint64_t timingToken=__atomic_load_n(&g_audioTimingEpoch,__ATOMIC_ACQUIRE);
        const uint64_t beforeSleep=(timingToken&1)?AudioClockNowNs():0;
        // Sleep ~10ms
        Process* self = ProcessCurrent();
        self->wakeupTick = ApicTickCount() + AudioServicePeriodNs/1000000;
        const uint64_t afterDeadline=(timingToken&1)?AudioClockNowNs():0;
        SchedulerBlock(self);
        const uint64_t wake=(timingToken&1)?AudioClockNowNs():0;

        // Flush whatever has accumulated
        const bool worked=g_mixerReady && g_audioDriver && g_audioDriver->play;
        if (worked)
            AudioMixerTick();
        if(timingToken&1)AudioServiceTimingRecord(timingToken,beforeSleep,afterDeadline,
            wake,AudioClockNowNs(),worked);
    }
}

void AudioMixerThreadStart()
{
    // Priority 0: the shortest EEVDF request (1 ms) and MLFQ's realtime level,
    // so a woken mixer is the earliest deadline at the next preemption point
    // even when every CPU runs decoder threads. It runs for microseconds per
    // period. This bounds dispatch after a wake; it cannot make a wake that
    // never fires (lost LAPIC tick, see cpu_idle.cpp) arrive on time.
    Process* thread = KernelThreadCreate("audio_mix", AudioMixerThreadFn, nullptr, 0);
    if (!thread)
    {
        SerialPuts("audio: failed to create mixer thread\n");
        return;
    }
    SpinLockAcquire(&g_audioTimingLock);g_audioTiming.Worker(thread->pid,thread->incarnation);SpinLockRelease(&g_audioTimingLock);
    SchedulerAddProcess(thread);
    SerialPrintf("audio: mixer thread started (pid %u)\n", thread->pid);
}

} // namespace brook
