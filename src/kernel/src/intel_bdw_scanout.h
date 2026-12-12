#pragma once
#include <stdint.h>
#include "intel_bdw_forcewake.h"
#include "intel_bdw_ggtt_space.h"
#include "intel_bdw_scratch_takeover.h"
#include "intel_bdw_bcs_init.h"
#include "intel_bdw_render_transaction.h"
#include "intel_bdw_hang_diag.h"
struct BrookGpuPresentProbe;
namespace brook {
struct BdwGpuBuffer;struct BdwFence;
// Snapshot already-admitted application submissions; caller excludes new
// producer writes and retains the source through the consumer's completion.
int64_t BdwAcquireApplicationBufferFence(BdwGpuBuffer*,BdwFence**);
bool BdwOffscreenRendererOwnedBy(uint64_t owner);
enum class BdwRendererRecovery { NoOwner, Idle, Pending };
BdwRendererRecovery BdwOffscreenRendererRecovery(uint64_t owner);
// Builds and releases private command images only; does not access hardware.
bool BdwPreparePrivateImages();
bool BdwPreparePrivateRenderImages(uint32_t (&staging)[20*1024]);
// One boot-lifetime allocation; caller serializes these calls. No GPU mapping
// or submission is performed and a released allocation cannot be recreated.
bool BdwRetainPrivateBcsImages(uint32_t ggttEntries);
struct BdwOwnedPage;
#if defined(BROOK_SSD_AUTO_RECOVERY) && !defined(BROOK_HOST_TEST)
struct BdwGopBacking;
struct CompositorPresentRegion;
struct BdwBcsExecutionBackend;
struct BdwBcsRunResult;
bool BdwPrepareBcsScanout(BdwGpuBuffer*,uint64_t token,const BdwGopBacking&,
    const CompositorPresentRegion*,uint32_t count,BdwGgttReservation&,BdwOwnedPage&);
bool BdwRunPreparedBcsScanout(BdwBcsExecutionBackend&,uint64_t scratchDma,BdwBcsRunResult&);
bool BdwRetirePreparedBcsScanout(BdwBcsExecutionBackend&);
bool BdwReleasePreparedBcsScanout();
bool BdwBcsScanoutEnabled();
bool BdwSetScanoutFairness(bool enabled);
bool BdwScanoutFairness();
void BdwScanoutFairnessCounts(uint64_t&,uint64_t&,uint64_t&,uint64_t&);
// Completed: the frame reached the scanout (copied, or flipped/queued).
// Unavailable: nothing was committed; the caller may use the CPU fallback.
// Deferred: a healthy front is retained; the submitted frame was dropped.
// RepairRequired: a kernel flip buffer may be live or the flip chain is no
// longer trustworthy; the compositor must repaint the GOP in full.
enum class BdwScanoutStatus : uint8_t {Completed,CompletedFlip,Unavailable,RepairRequired,Deferred};
struct CapturePrivacy;
BdwScanoutStatus BdwExecuteBcsScanout(BdwGpuBuffer*,uint64_t token,const CompositorPresentRegion*,
                                      uint32_t count,const CapturePrivacy&);
#if defined(BROOK_BDW_PERSISTENT_SCANOUT_MAP) || defined(BROOK_BDW_SCANOUT_FLIP)
struct BdwPpgttLeaf;struct BdwBlitRegion;struct BdwBlitBuffer;
bool BdwPrepareBcsScanoutTarget(BdwGpuBuffer* source,uint64_t token,const BdwPpgttLeaf* leaves,uint32_t leafCount,
    const BdwBlitRegion* repairs,uint32_t repairCount,const BdwBlitBuffer& destination,
    const CompositorPresentRegion* regions,uint32_t count,BdwGgttReservation& reservation,BdwOwnedPage& scratch);
bool BdwPrivatePageAlloc(BdwOwnedPage& out,bool zero=true);
bool BdwPrivatePagesPublish(BdwOwnedPage* pages,unsigned count);
bool BdwPrivatePageOwned(const BdwOwnedPage& page);
#endif
struct BdwScanoutCopyStats {uint64_t requested=0,submitted=0,full=0,partial=0;uint32_t lastStage=0;};
BdwScanoutCopyStats BdwReadScanoutCopyStats();
#endif
// Retained render allocation only; callers serialize against the BCS owner.
bool BdwRetainPrivateRenderImages(uint32_t ggttEntries,bool ppgttProbe=false,bool storeProbe=false);
bool BdwReleasePrivateRenderImages();
bool BdwRetainedRenderReservation(BdwGgttReservation& out);
uint32_t BdwInspectPrivateRenderDma();
// Point-in-time VT-d and private PMM inspection for additional render-table
// pages; the caller owns the array and must maintain its lifetime and exclusion.
uint32_t BdwInspectAdditionalRenderDma(const BdwOwnedPage* pages,unsigned count);
bool BdwPinRetainedRenderScratch(BdwOwnedPage& out,BdwGgttReservation& reservation);
#ifndef BROOK_HOST_TEST
struct BdwExecSnapshot;
struct BdwSubmissionPreparation;
struct BdwSubmissionOutcome;
// VA-API phase 4 lane: complete the parked VCS job (worker thread only).
bool BdwVcsLanePoll(BdwExecSnapshot* snapshot,BdwSubmissionOutcome& out);
struct BdwWorkerProbeResult {uint32_t submitted=0,completed=0;bool failed=false;uint32_t values[3]{},contextHashes[2]{};};
bool BdwTestSubmissionWorker(BdwWorkerProbeResult& result);
bool BdwTestContextSubmissionWorker(BdwWorkerProbeResult& result);
// Experimental fixed-store syscall probe only. This does not advertise or
// accept general i915 execution and requires a separate boot marker.
bool BdwStoreProbeEnabled();
int64_t BdwSubmitStoreProbe(void*,BdwExecSnapshot* snapshot);
bool BdwRenderExperimentEnabled();
int64_t BdwSubmitRenderExperiment(void*,BdwExecSnapshot* snapshot);
int64_t BdwBeginRenderPreparation(void*,uint64_t owner,BdwSubmissionPreparation& entry);
void BdwEndRenderPreparation(void*,BdwSubmissionPreparation& entry);
struct BdwGpuBuffer;
int64_t BdwOffscreenHandoffControl(uint64_t owner,uint64_t op,uint64_t arg,BdwGpuBuffer* buffer,uint64_t baseline=0);
struct WmDesktopLayers;
struct WmDesktopLayer;
// On success takes ownership of the heap-allocated, pinned snapshot.
int64_t BdwOffscreenRegisterScene(uint64_t owner,WmDesktopLayers* layers,uint64_t* token);
struct CompositorBackdropInfo;
int64_t BdwOffscreenRegisterBackdrop(uint64_t owner,const CompositorBackdropInfo& info);
int64_t BdwOffscreenRegisterChrome(uint64_t owner,const WmDesktopLayer& layer);
struct CompositorPresentRegion;
int64_t BdwOffscreenHandoffPresentProbe(uint64_t owner,::BrookGpuPresentProbe& probe,bool lease=false,bool region=false,
                                       bool collectSamples=true,bool fromQueue=false);
int64_t BdwQueueOffscreenPresent(uint64_t owner,uint64_t ticket,uint32_t width,uint32_t height,uint32_t stride,
                                 const CompositorPresentRegion* regions,uint32_t count);
int64_t BdwOffscreenPresentResult(uint64_t owner,uint64_t ticket);
void BdwOffscreenPresentCounts(uint64_t& accepted,uint64_t& presented);
int64_t BdwOffscreenHandoffPresentRegions(uint64_t owner,uint64_t ticket,const CompositorPresentRegion* regions,uint32_t count,
                                         bool fromQueue=false);
void BdwOffscreenHandoffOwnerExit(uint64_t owner);
bool BdwOffscreenHandoffSubmit(void*,BdwExecSnapshot*,int64_t* result);
// The owner currently attached to the offscreen handoff (zero-copy adoption).
bool BdwOffscreenHandoffAttached(uint64_t owner);
// Fixed-test worker executor. The worker retains the snapshot; no userspace
// submission is authorized by this entry point.
BdwSubmissionOutcome BdwExecuteRetainedWorkerSnapshot(void*,BdwExecSnapshot* snapshot);
// Fixed, kernel-authored context-switch diagnostic only; never install as a
// userspace submission callback without independent command isolation.
BdwSubmissionOutcome BdwExecuteRetainedContextWorkerSnapshot(void*,BdwExecSnapshot* snapshot);
// Caller owns the serialized render/device lease and retains the snapshot.
// These helpers do not validate commands or authorize a userspace submission.
// Ready: armed. Refused: a deterministic limit (size, table count, an
// allocation) stopped it before anything became device-visible; the image and
// tables are back to Released and the job can fail without a reset.
// Uncertain: DMA/ownership evidence or published state failed.
enum class BdwPrepareOutcome : uint8_t { Ready, Refused, Uncertain };
bool BdwUnwindFailedReprepare();
BdwPrepareOutcome BdwPrepareRetainedSubmissionChecked(BdwExecSnapshot* snapshot,const char*& reason);
bool BdwPrepareRetainedSubmission(BdwExecSnapshot* snapshot);
// PPGTT table-set reuse across retained submissions (default off). Worker
// state; the switch takes effect at the next job's preparation.
struct BdwPpgttCacheStats;
void BdwPpgttCacheSetEnabled(bool on);
bool BdwPpgttCacheEnabled();
void BdwPpgttCacheStatsRead(BdwPpgttCacheStats& out,uint32_t& cachedSets);
bool BdwRetireRetainedSubmission(BdwExecSnapshot* snapshot);
bool BdwSetupRetainedGemProbe(bool externalTables);
bool BdwFinishRetainedGemProbe(bool safelyStopped);
bool BdwReleaseRetainedGemProbe();
void BdwFailRetainedGemProbe();
bool BdwReprepareRetainedGemProbe();
bool BdwReprepareRetainedSubmission(const uint32_t (*saved)[20*1024],uint32_t nonce);
// Per-job render image and PPGTT table pages are reused by the render
// allocator instead of cycling through the PMM quarantine (worker only;
// idempotent). Stats: pooled page count and hit/miss/return/overflow totals.
void BdwRetainedRenderPagePoolEnable();
void BdwRetainedRenderPagePoolStats(uint32_t& pooled,uint64_t& hits,uint64_t& misses,uint64_t& overflow);
bool BdwReuseRetainedRenderScratch(BdwOwnedPage& out,BdwGgttReservation& reservation);
#endif
struct BdwRenderExecutionBackend;
struct BdwForcewakeAdapterResult;
struct BdwRenderRunResult {
    // Input: the job writes zero-copy scanout images (uncached PTEs, PPAT
    // slot 3). The PAT lease then also makes slot 3 UC for the job, as the
    // BCS scanout copy does; the inherited policy has every slot WB.
    bool uncachedScanout=false;
    uint8_t scanoutPat=0; // slot-3 value while uncachedScanout: 0 UC, 2 WT
    bool admitted=false,attempted=false,breadcrumb=false,contextComplete=false;
    // Output: the callback refused before any device write
    // (BdwRenderEntryRefusal, intel_bdw_render_refusal.h); detail is the page
    // index for evidence and the GT init refusal code for GT NotStarted.
    uint8_t entryRefusal=0,entryDetail=0;uint32_t gtWrites=0;
    // Output (gen 400): why an attempted run did not complete. runFailSite:
    // 1 scratch/reservation precheck, 2 submission (ExecuteTakenOver), 3
    // context-status poll fault (csb* fields), 4 retirement wait ended.
    uint8_t runFailSite=0,csbSite=0,csbTail=0,csbHead=0,csbEvents=0;uint64_t csbEvent=0;
    uint32_t eir=0,esr=0;
    // Submission diagnostics (gen 401, site 2): submitSite names the first
    // failed step in ExecuteTakenOver (see BdwRenderOneShot::SubmitDiag);
    // completionSeen/Nonce the last breadcrumb value read and the expected
    // one; completionPolls the breadcrumb polls made.
    uint8_t submitSite=0;uint32_t completionSeen=0,completionNonce=0,completionPolls=0;
    // The run failed but the engine was reset (verified) and this run's GGTT
    // binding retired: device state is known and the job can just fail.
    bool retiredAfterFailedRun=false;
    bool ggttClearRequested=false,ggttCleared=false;
    bool gemReleaseRequested=false,gemReleased=false;
    bool externalTablesRequested=false;
    bool gemQueued=false;
    bool gemIoctlDecoded=false;
    bool gemIoctlSubmitted=false;
    bool pollYieldRequested=false,pollYieldFailed=false;
    // pollYields counts one-tick sleeps only; pollSpins counts the short
    // interrupts-enabled spin slices chosen by BdwPollPacer (opt-in below).
    uint32_t pollYields=0,pollSpins=0;
    bool pollSpinRequested=false;
    // Input: predicted first-poll-to-breadcrumb TSC ticks (0 = unknown).
    // Output: TSC at the first completion poll and at the observing poll.
    uint64_t expectedCompletionTicks=0,completionStartTicks=0,completionEndTicks=0;
#if defined(BROOK_GPU_SUBMISSION_TIMING)
    // Diagnostic TSC durations for GT, PAT setup, run, save, reset/unbind,
    // PAT restore. Zero or backwards-clock intervals are omitted.
    uint64_t transactionTicks[6]{};
    uint64_t issueTicks=0,breadcrumbTicks=0,contextRetiredTicks=0;
    struct FrequencySample {
        uint64_t ticks;
        uint32_t status;
    };
    static constexpr unsigned FrequencySampleLimit=12;
    bool sampleFrequency=false;
#if defined(BROOK_BDW_RPS_TRIAL)
    bool tryFrequency=false;
    uint32_t trialBin=10; // requested render ratio, 50 MHz units (intel_bdw_render_clock.h)
    uint32_t trialFrequencyCaps=0;
    uint32_t trialFrequencyOriginal=0,trialFrequencyPosted=~uint32_t{0};
#endif
    unsigned frequencySamples=0;
    FrequencySample frequency[FrequencySampleLimit]{};
    uint32_t frequencyRequest=~uint32_t{0},rpsControl=~uint32_t{0},rc6Control=~uint32_t{0};
    // Worker statistics: RPSTAT1 at the first completion poll (issue) and at
    // the poll that observed the breadcrumb, from the existing sample site.
    bool statsFrequency=false;
    uint32_t statsFrequencySamples=0,statsIssueStatus=0,statsEndStatus=0;
    uint32_t completionPollYields=0,completionPollSpins=0;
    uint64_t pollYieldTicks=0,pollSpinTicks=0;
#endif
    BdwRenderTransactionResult transaction{};
    uint32_t ggttWriteAttempts=0,portWriteAttempts=0;
    uint32_t preflightStage=0,dmaStatus=0;
    uint32_t contextHash=0;
    bool engineSampled=false;
    uint32_t head=0,tail=0,mode=0,control=0,acthd=0,ipeir=0,ipehr=0,execlist=0;
    // Hang diagnostics (intel_bdw_hang_diag.h): per-job breadcrumb inputs,
    // and the capture storage filled after a failed run before its reset
    // (or after any run when hangCaptureAlways); nullptr = no capture.
    BdwRenderJobDiag diag{};
    BdwHangCapture* hangCapture=nullptr;bool hangCaptureAlways=false;
};
bool BdwRunRetainedRender(BdwRenderExecutionBackend& backend,uint64_t scratchDma,BdwRenderRunResult& result);
bool BdwRetireRetainedRenderAfterReset(BdwRenderExecutionBackend& backend);
bool BdwRetainedRenderRetirableAfterFailedRun();
bool BdwTestRenderRun(BdwForcewakeAdapterResult& out,BdwRenderRunResult& result);
// Explicitly opted-in first-use bootstrap; this does not initialize the GPU.
bool BdwAutomaticRenderRequested();
bool BdwTestRenderRepeat(BdwForcewakeAdapterResult& out,BdwRenderRunResult& result);
bool BdwTestRebasedRenderRun(BdwForcewakeAdapterResult& out,BdwRenderRunResult& result);
// Explicitly opted-in Intel file-interface testing; no rendering readiness is
// implied. The node must remain unavailable without exact Dell admission.
#if defined(BROOK_GENERIC_DELL_MEDIA)
bool BdwArmCheckedGenericDesktop();
#endif
#if defined(BROOK_GENERIC_DELL_GLASS)
bool BdwRenderExperimentEnabled(); // also declared for kernel builds above; generic startup tests use this one
bool BdwAutomaticRenderRequested();
#endif
// After a definite first-use bootstrap failure, hide the Intel render node.
void BdwMarkAutoBootstrapFailed();
bool BdwIntelUserNodeEnabled();
bool BdwCopyRetainedRenderContext(BdwRenderExecutionBackend& backend,uint32_t (&out)[20*1024]);
bool BdwRetainRebasedRenderImages(const uint32_t (&saved)[20*1024]);
bool BdwRebasedRenderReservation(BdwGgttReservation& out);
uint32_t BdwInspectRebasedRenderDma();
bool BdwPinRebasedRenderScratch(BdwOwnedPage& out,BdwGgttReservation& reservation);
bool BdwRunRebasedRender(BdwRenderExecutionBackend& backend,uint64_t scratchDma,BdwRenderRunResult& result);
bool BdwCopyRebasedRenderContext(BdwRenderExecutionBackend& backend,uint32_t (&out)[20*1024]);
struct BdwBcsExecutionBackend;
struct BdwBcsRunResult;
// Caller has already checked/pinned all pages and holds the device lease.
// Never call while relying on PMM locks; retained pages stay pinned even on
// success, because a context-complete result alone does not reclaim them.
bool BdwRunRetainedBcs(BdwBcsExecutionBackend& backend,uint64_t scratchDma,BdwBcsRunResult& result);
// VCS diagnostics serviced on the CPU0 application worker between jobs
// (BROOK_BDW_VIDEO_ENGINE builds only).
bool BdwVideoWorkerPending();
bool BdwVideoWorkerService();
bool BdwVideoWakeWorker();
void BdwVideoWorkerCounts(uint64_t& serviced,uint64_t& leaseBusy,uint64_t& timeouts);
// VCS0 self-test image (VA-API phase 1b; BROOK_BDW_VIDEO_ENGINE builds only).
bool BdwPrepareVcsSelftest(uint32_t nonce,uint32_t data,BdwGgttReservation& reservation,BdwOwnedPage& scratch);
bool BdwRunPreparedVcsSelftest(BdwBcsExecutionBackend& backend,uint64_t scratchDma,BdwBcsRunResult& result);
bool BdwRetirePreparedVcsSelftest(BdwBcsExecutionBackend& backend);
uint32_t BdwVcsSelftestReadback();
bool BdwReleasePreparedVcsSelftest();
// VCS0 user jobs (VA-API phase 1c; BROOK_BDW_VIDEO_ENGINE builds only). CPU0
// application worker only. Ready arms the snapshot; Refused unwound cleanly.
struct BdwVcsTableSink;
#ifndef BROOK_HOST_TEST
BdwPrepareOutcome BdwPrepareVcsUserJob(BdwExecSnapshot* snapshot,uint32_t nonce,BdwGgttReservation& reservation,
                                       BdwOwnedPage& scratch,const char*& reason);
bool BdwRunPreparedVcsUser(BdwBcsExecutionBackend& backend,BdwVcsTableSink& sink,uint64_t scratchDma,BdwBcsRunResult& result);
bool BdwRetirePreparedVcsUser(BdwBcsExecutionBackend& backend);
bool BdwSubmitPreparedVcsUser(BdwBcsExecutionBackend& backend,BdwVcsTableSink& sink,uint64_t scratchDma,BdwBcsRunResult& result);
bool BdwCompleteSubmittedVcsUser(BdwBcsExecutionBackend& backend,BdwBcsRunResult& result);
bool BdwVcsUserLaneBreadcrumb();
bool BdwReleaseVcsUserJob(BdwExecSnapshot* snapshot,bool verifiedStopped);
#endif
// Snapshot only. It does not grant GPU access or release the retained page.
bool BdwRetainedBcsScratch(BdwOwnedPage& out);
// Caller serializes against retain/release; this is a one-way boot-lifetime
// pin before any scratch PTE write can be attempted.
bool BdwPinRetainedScratchForTakeover(BdwOwnedPage& out,BdwGgttReservation& reservation);
// Caller holds engine exclusion; only valid for the already pinned scratch.
// These perform PMM checks and must not run while holding the VMM page-table lock.
bool BdwPrepareRetainedScratchStatus();
bool BdwReadRetainedScratchProducer(uint32_t& producer);
bool BdwReleasePrivateBcsImages();
// Point-in-time inspection only; does not authorize hardware DMA.
enum BdwDmaSnapshotStatus : uint32_t {
    BdwDmaSnapshotOk=0, BdwDmaNotPrepared=1, BdwDmaResetUnarmed=2,
    BdwDmaWrongCpu=3, BdwDmaMissingVtdEvidence=4, BdwDmaFirstVtdRead=5,
    BdwDmaFirstVtdRestricted=6, BdwDmaPageAddress=7, BdwDmaPageOwner=8,
    BdwDmaPageShared=9, BdwDmaPageAlias=10, BdwDmaSecondVtdRead=11,
    BdwDmaSecondVtdRestricted=12, BdwDmaVtdChanged=13, BdwDmaUnavailable=14,
    BdwDmaReservationLost=15
};
// A passing snapshot is not a DMA authorization.
uint32_t BdwInspectPrivateBcsDma();
bool BdwRetainedBcsReservation(BdwGgttReservation& out);
struct BdwGgttReservedPtes;
struct BdwRcsGgttPtes;
bool BdwObserveReservedGgtt(BdwGgttReservedPtes& out);
bool BdwObserveRcsGgtt(BdwRcsGgttPtes& out);
struct BdwGopPtes;
bool BdwObserveGopPtesLive(BdwGopPtes& out);
struct BdwGopBacking;
bool BdwObserveGopBacking(BdwGopBacking& out);
struct BdwDisplaySnapshot;
// BdwObserveDisplayLive plus the GOP-mode check, accepting a mapped kernel
// flip buffer as the plane A surface; see BdwDisplayCompatible.
bool BdwObserveDisplayAccepted(BdwDisplaySnapshot& out,unsigned registers=11);
struct BdwGgttSurvey;
bool BdwObserveGgttSurvey(uint32_t first,BdwGgttSurvey& out);
bool BdwObserveDisplayLive(BdwDisplaySnapshot& out);
struct BdwForcewakeAdapterResult;
struct BdwRcsResetTestResult {bool attempted=false,complete=false,uncertain=false;};
bool BdwTestRcsReset(BdwForcewakeAdapterResult& out,BdwRcsResetTestResult& reset);
// VA-API phase 1: VCS0 bring-up behind BROOK_BDW_VIDEO_ENGINE and a runtime gate.
class BdwVideoGate;enum class BdwVideoRefusal : uint8_t;
bool BdwVideoBuilt();
bool BdwVideoStatus(BdwVideoGate& out);
// VCS0 user jobs run by the worker (phase 1c). Counters are relaxed reads.
struct BdwVcsUserCounts {uint64_t jobs=0,completed=0,refused=0,failed=0,retries=0,lastUs=0,maxUs=0;bool quarantined=false;const char* detail="none";
    // Phase 4 timing sums over `timed` completed jobs (microseconds): CPU-side
    // preparation, the critical-section run (= worker blocked on VCS), and
    // its parts; skipped GDRSTs under minimal-reset tuning.
    uint64_t timed=0,prepUs=0,runUs=0,releaseUs=0,resetBeforeUs=0,patUs=0,initUs=0,decodeUs=0,csbUs=0,tailUs=0,maxRunUs=0;
    uint64_t skippedResetsBefore=0,skippedResetsAfter=0,firstJobNs=0,lastJobNs=0;
    // Phase 4 lane: jobs completed through the lane, their submit-to-retire
    // latency sum, complete attempts refused before any device access, and
    // the worker's parked jobs / jobs run while one was parked.
    uint64_t laneJobs=0,laneLatencyUs=0,laneCompleteRetries=0,parked=0,overlapped=0;
    // Lane timing sums: submit to first breadcrumb sighting, sighting to
    // retired, and breadcrumb polls.
    uint64_t laneCrumbUs=0,laneRetireUs=0,lanePolls=0;};
void BdwApplicationWorkerParkedCounts(uint64_t& parked,uint64_t& overlapped);
void BdwVideoUserCountsRead(BdwVcsUserCounts& out);
bool BdwVideoSetEnabled(bool on,BdwVideoRefusal& refusal);
bool BdwVideoProbe(BdwForcewakeAdapterResult& out,BdwVideoRefusal& refusal);
bool BdwVideoReset(BdwForcewakeAdapterResult& out,BdwRcsResetTestResult& reset,BdwVideoRefusal& refusal);
bool BdwVideoSelftest(BdwForcewakeAdapterResult& out,BdwBcsRunResult& run,uint32_t& readback,uint32_t& expected,BdwVideoRefusal& refusal);
struct BdwGtPmSnapshot;
// VCS PM experiment (BdwVcsPmOp value); run through BdwVideoRunOnCpu0 as op 10+value.
bool BdwVideoPmOp(uint8_t op,BdwForcewakeAdapterResult& out,BdwRcsResetTestResult& r,BdwVideoRefusal& refusal);
// The last `pm sample` pair and the TSC-measured interval between them.
void BdwVideoPmSamples(BdwGtPmSnapshot& a,BdwGtPmSnapshot& b,uint64_t& us);
// op 1 probe, 2 reset, 3 self-test, 10+BdwVcsPmOp PM experiments, on a CPU0-pinned kernel thread (10 s wait).
bool BdwVideoRunOnCpu0(uint8_t op,BdwForcewakeAdapterResult& fw,BdwRcsResetTestResult& reset,BdwBcsRunResult& run,
        uint32_t& readback,uint32_t& expected,BdwVideoRefusal& refusal,bool& pending);
struct BdwRenderGtInitResult;
bool BdwTestRenderGtInit(BdwForcewakeAdapterResult& out,BdwRenderGtInitResult& init);
struct BdwPatTestResult;
bool BdwTestPrivatePat(BdwForcewakeAdapterResult& out,BdwPatTestResult& pat);
bool BdwTestBcsCopy(BdwForcewakeAdapterResult& out,BdwBcsRunResult& copy);
bool BdwObserveForcewakeLive(BdwForcewakeAdapterResult& out,bool otherEngines=false,bool scopeCheck=false);
bool BdwTestTlbInvalidate(BdwForcewakeAdapterResult& out);
bool BdwTestBcsReset(BdwForcewakeAdapterResult& out);
bool BdwTestScratchTakeover(BdwForcewakeAdapterResult& out,BdwScratchTakeoverResult& scratch);
bool BdwTestBcsInitialize(BdwForcewakeAdapterResult& out,BdwBcsInitResult& init);
bool BdwClearPriorScratch(BdwForcewakeAdapterResult& out,BdwScratchTakeoverResult& clear);
struct BdwGopPtePlan { uint64_t firstIndex=0,lastIndex=0,firstAddress=0,lastAddress=0; };
struct BootProtocol;
struct BdwGopObservation {
    bool prepareRequested=false,prepareBuilt=false,renderPrepareRequested=false,renderPrepareBuilt=false;
    bool bcsPresentRequested=false;
    bool retainRequested=false,retainBuilt=false;
    bool renderRetainRequested=false,renderRetainBuilt=false;
    bool inventory=false,planned=false,probeRequested=false,powerD0=false,pagesAdmitted=false,sampled=false;
    BdwGopPtePlan plan{};uint64_t firstPte=0,lastPte=0;
    bool ackRequested=false,ackPageAdmitted=false,ackSampled=false;uint32_t ackRaw=0;
    bool wakeRequested=false,otherEnginesRequested=false,otherEnginePagesAdmitted=false,patRequested=false,patPageAdmitted=false,wakePagesAdmitted=false,wakeClockReady=false,wakeAliases=false,wakeClock=false,wakeClearDelivered=false;
    BdwForcewakeResult wake{};
};
void BdwGopObserveConfigure(const BootProtocol* boot);
const BdwGopObservation& BdwGopObserveRead();
// The extents supplied here must be independently verified by the caller.
// This performs arithmetic only and grants no MMIO or allocation rights.
inline bool BdwPlanGopPtes(uint64_t bar0,uint64_t bar0Bytes,uint64_t bar2,uint64_t bar2Bytes,
                           uint8_t msac,uint16_t ggc,uint64_t framebuffer,uint32_t width,
                           uint32_t height,uint32_t stride,BdwGopPtePlan& out) {
    constexpr uint64_t MiB=1024ull*1024, page=4096;
    if(!bar0 || !bar2 || (bar0&(16*MiB-1)) || (bar2&(256*MiB-1)) ||
       bar0Bytes!=16*MiB || bar2Bytes!=256*MiB || (msac&0x1f)!=1 || msac==0xff || ggc==0xffff ||
       ((ggc>>6)&3)!=3 || !width || !height || uint64_t(width)*4>stride || !framebuffer)return false;
    if(bar0>~uint64_t{0}-bar0Bytes || bar2>~uint64_t{0}-bar2Bytes || framebuffer<bar2)return false;
    if(bar0<bar2+bar2Bytes && bar2<bar0+bar0Bytes)return false;
    const uint64_t bytes=uint64_t(stride)*height;
    const uint64_t offset=framebuffer-bar2;
    if(!bytes || offset>=bar2Bytes || bytes>bar2Bytes-offset)return false;
    const uint64_t first=offset/page,last=(offset+bytes-1)/page;
    constexpr uint64_t gttOffset=8*MiB,gttSize=8*MiB;
    if(first>=gttSize/8 || last>=gttSize/8)return false;
    BdwGopPtePlan result{first,last,bar0+gttOffset+first*8,bar0+gttOffset+last*8};
    out=result;return true;
}
}
