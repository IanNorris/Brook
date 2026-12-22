#define _GNU_SOURCE
#include "desktop_layers_abi.h"
#include "brook_desktop_wire.h"
#include "brook_glass_body.h"
#include "gpu_output_abi.h"
#include "brook_outputs.h"
#include "desktop_buffer_age.h"
#include "brook_debug_frame.h"
#include "renderer.h"
#include "frame_cpu_clock.h"
#include "graphics_pass.h"
#include "quad_pass.h"
#include "quad_plan.h"
#include "desktop_track.h"
#include "desktop_fence_recovery.h"
#include "desktop_blocked_recovery.h"
#include "scene.h"
#include "backdrop_cache.h"
#include "desktop_content_layer.h"
#include "desktop_chrome_spans.h"
#include "desktop_glass_frame.h"
#include "desktop_damage.h"
#include "desktop_graphics_damage.h"
#include "desktop_head_damage.h"
#include "desktop_retry.h"
#include "desktop_present_pace.h"
#include "desktop_supervisor_restart.h"
#include "desktop_tile.h"
#include "overlay_copy.h"
#include "desktop_overlay_cache.h"
#include "desktop_chrome_cache.h"
#include "desktop_client_cache.h"
#include "source_size_policy.h"
#include "desktop_gpu_channel.h"
#include "desktop_glass_policy.h"
#include "desktop_async_source_barrier.h"
#include "desktop_stats.h"
#include "desktop_pipeline.h"
#include "desktop_app_present.h"
#include "desktop_surfaces.h"
#include "glass_rain.h"
#include "glass_rain_preferences_file.h"
#include "desktop_snow.h"
#include "desktop_snow_enable.h"
#include "desktop_weather_file.h"
#include "glass_snow_tune.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <signal.h>
#include <poll.h>
#include <unistd.h>

#define IOC(n,s) ((3u<<30)|((unsigned)(s)<<16)|('d'<<8)|(n))
enum { SCENE_HEADER=2048 };
struct create {uint64_t size;uint32_t handle,pad;};
struct nv_gem_info {uint32_t handle,domain;uint64_t size,offset,map_handle;uint32_t tile_mode,tile_flags;};
struct nv_gem_new {struct nv_gem_info info;uint32_t channel_hint,align;};
enum { NV_GEM_VRAM=2, NV_GEM_GART=4, NV_GEM_MAPPABLE=8 };
_Static_assert(sizeof(struct nv_gem_new)==48,"Nouveau GEM_NEW ABI");
enum FullscreenOutcome { FULLSCREEN_COPIED, FULLSCREEN_COMPOSED, FULLSCREEN_SKIPPED, FULLSCREEN_FAILED, FULLSCREEN_SCANNED,
                         FULLSCREEN_OUTCOMES };
struct FullscreenCounters {
    uint64_t commits[DESKTOP_FULLSCREEN_UNKNOWN+1], latchDeferred;
    uint64_t reasons[DESKTOP_DIRECT_REASONS];
};
static struct FullscreenCounters g_fullscreenStats[FULLSCREEN_OUTCOMES];
static struct DesktopFullscreenSource g_fullscreenShown;
static int g_nvGlass,g_nvTimingVerbose,g_nvFullscreenCopy,g_nvRegionalDraw,g_nvRegionalRects;
/* Light present (T34, kernel nv_glass_light.h). on: the live policy bit from
 * the focus query (desktop present light on|off, Settings
 * nv-glass-light-present). active: the last frame put the game on its head
 * with a fullscreen CE copy while the output BO kept the rest of the desktop,
 * so the first ordinary frame afterwards must redraw everything. A frame whose
 * sibling head changed copies the game, then composes only that sibling. */
static struct {
    int on,active;
    uint64_t copies,siblingFrames,copyNs,copyMaxNs,leaves,abandoned;
} g_nvLight;
static int nv_fullscreen_copy_on(void){return g_nvFullscreenCopy || g_nvLight.on;}
static int g_nvNeutralSupported;
static int g_nvDirectScanout,g_nvDirectProvisioned,g_nvDirectPolicyUnsupported;
static uint64_t g_nvDirectReplacement,g_nvDirectPolicyNextNs;
static int g_nvDirectHeld;
static struct {
    struct BrookGpuWindowIdentity identity;
    uint64_t token, pending;
    uint32_t output;
} g_nvDirect;
/* nv-glass-fast-release (BROOK_NV_FAST_RELEASE=1): see the NV present path. */
static int g_nvOccludedThrottle;
static uint64_t g_nvOccludedOffers;
static int g_nvFastRelease,g_nvImportCache,g_nvCursorRetry,g_nvRegionalRetry;
/* nv-glass-present-poll / nv-glass-present-pace (desktop_present_pace.h):
 * boot values from BROOK_NV_GLASS_PRESENT_POLL / BROOK_NV_GLASS_PRESENT_PACE
 * ("0" = off, default on), run-time overrides /tmp/brook-glass-present-poll and
 * /tmp/brook-glass-present-pace ("0"/"1", polled with the blur file). */
static int g_nvPresentPollBoot=1,g_nvPresentPaceBoot=1,g_nvPresentPoll=1,g_nvPresentPace=1;
static struct DesktopPresentPace g_presentPace;
/* Times glass_latch was zeroed by /tmp/brook-glass-frame-time-reset. */
static uint64_t g_desktopGpuLatchResets;
/* nv-glass-latch-ready (int30n, desktop_gpu_channel.h): the boot setting
 * (BROOK_NV_GLASS_LATCH_READY, "0" = off, default on) and the run-time
 * override /tmp/brook-glass-latch-ready ("0"/"1", polled with the blur file). */
static int g_nvLatchReadyBoot=-1;
static uint64_t g_nvPresentSequence,g_nvPresentedSequence,g_nvRegionalFallbacks;
#define NV_GLASS_TIMING_INTERVAL_NS 5000000000ull
#define DESKTOP_NV_UNTRACKED_BYTES (4u<<20)
static struct {
    uint64_t client,backdrop,chrome,overlay,submit,wait,present;
    struct BrookVkQuadFrameTiming gpu;
    struct BrookVkQuadCpuTiming cpu;
    /* syncPending: client sync inputs still unsignalled when the composite
     * was submitted (the composite waits on the client's render). */
    unsigned frames,gpuFrames,retries,dropped,backdropUploads,syncInputs,syncPending;
    uint64_t firstNs;
    /* Time each frame spent retrying an EAGAIN present (desktop_nv_retry_bin),
     * and frames whose sources were released at composite completion. */
    uint64_t retryWaitNs,retryWaitMaxNs;unsigned retryHist[DESKTOP_NV_RETRY_BINS],earlyReleases;
    unsigned cursorFrames,cursorCapped,cursorRetries,cursorLate;
    unsigned regionalRetryFrames,regionalRetrySleeps;
    uint64_t cursorWaitNs,cursorWaitMaxNs;
    unsigned outputModeFrames[3]; /* GPU-timed frames per output mode (copy, direct, blit) */
} g_nvTiming;
struct map_offset {uint32_t handle,pad;uint64_t offset,flags,extensions;};
struct prime {uint32_t handle,flags;int32_t fd;};
struct gem_close {uint32_t handle,pad;};
struct Source {uint32_t handle;int fd;uint64_t size;void *map;unsigned smallUses;uint64_t serial,lastUseNs,snapshotVersion;};
struct RenderContext {
    BrookVkRenderer *renderer;int output;uint32_t width,height;uint64_t outputBytes;
    BrookVkGraphicsPass *graphics;
    /* Per-layer quad compositor (default for asynchronous frames), its
     * draw plan, and this context's change-tracking state of the frame it
     * prepared (swapped with g_trackDisplayed when that frame presents). */
    BrookVkQuadPass *quad;struct QuadPlan *plan;struct DesktopTrackState *track;
    BrookVkRenderer *batchRenderer;int batchOutput;uint64_t batchOutputBytes;unsigned batchOutputSmallUses;
    uint32_t *batchScenes;struct Source batchBackdrop;int lastPartial,expiryInjected;
    uint64_t lastPresentNs;
    int nvOutputReady,snowTier;
    /* Snow pipelines are built lazily, the first time Snow is chosen. */
    struct DesktopSnowEnable snowEnable;
    struct Source client[BROOK_DESKTOP_LAYER_LIMIT],chrome[BROOK_DESKTOP_LAYER_LIMIT];
    struct Source body[BROOK_DESKTOP_LAYER_LIMIT];
    /* Span-only chrome capture leaves the client interior of chrome[i]
     * untouched: the interior zeroed last (per buffer allocation), so a
     * frame that falls back to the whole chrome layer samples transparency. */
    struct DesktopTrackHole chromeInterior[BROOK_DESKTOP_LAYER_LIMIT];uint64_t chromeInteriorSerial[BROOK_DESKTOP_LAYER_LIMIT];
    /* Compute and graphics reject shared input buffers. Keep a compact,
     * lazily populated source per piece for window and panel shadows. */
    struct {
        struct Source source;
        uint64_t serial;
        uint32_t tile;
    } shadow[DESKTOP_SHADOW_WINDOWS+BROOK_DESKTOP_OVERLAY_MAX_SURFACES][DESKTOP_SHADOW_PIECES];
    struct DesktopChromeHeld chromeHeld[BROOK_DESKTOP_LAYER_LIMIT];
    struct DesktopClientHeld clientHeld[BROOK_DESKTOP_LAYER_LIMIT];
    struct Source background,overlay[BROOK_DESKTOP_OVERLAY_MAX_BANDS];
    /* Retained overlay capture: reused while the kernel generation matches. */
    uint64_t overlayGeneration;uint32_t overlayWidth,overlayHeight;
    struct BrookDesktopOverlayBands overlayBands;
    /* Per band, from kernel op 9: opaque bits and content keys (0 = unknown). */
    uint32_t overlayOpaque;uint64_t overlayKeys[BROOK_DESKTOP_OVERLAY_MAX_BANDS];
    /* Overlay op 10: shell surface records for the held capture. */
    struct BrookDesktopOverlaySurfaces overlaySurfaces;
    struct Source cursor;uint64_t cursorSerial;
    struct BackdropIdentity backdropIdentity;
    struct DesktopDamageState damage;
    /* Zero-copy scanout ring (g_ring, shared by every context): when set,
     * this context owns no output; ctx->output names the ring image picked
     * for the frame being prepared. */
    unsigned scanoutCount;int scanoutImage;
};
struct PendingDesktopFrame {
    long ticket;uint64_t frame,started,nextReport,skippedBytes;uint32_t width,height,visible,skippedLayers;unsigned direct;
    int partial,graphics,quad,compositionReady;struct BrookGpuPresentRegions regions;struct DesktopDamageState damage;
    int ringImage; /* 1 + ring image in flight for this frame, 0 = none */
    /* Regions handed to the kernel when they differ from the frame's own
     * damage (zero-copy: everything drawn into the image). */
    struct BrookGpuPresentRegions kernelRegions;int hasKernelRegions;
    uint64_t presentCallNs,drawPixels,cursorEpoch;int drawPartial;
    uint64_t rainRevision,snowRevision;
    unsigned snowHeads,drawHeads; /* outputs the frame drew snow on / drew at all (head-scoped snow stats) */
    struct BrookDesktopBodies bodies;
    float rainApplied;
    int rainEligible;
    /* Pipelined: an older in-flight frame failed, so this frame's success
     * must not re-establish the change-tracking baseline. */
    int tainted;
    /* Presents more than the carry slack beyond its own damage: the next
     * frame waits for it instead of carrying its regions (desktop_pipeline.h). */
    int carryExcess;
    uint32_t statsLayers,statsDraws;uint64_t statsShaded,statsDamage;
    uint64_t statsCpuNs;
    int statsGpuReady;
    struct DesktopOverlayFrameState overlay;
    uint64_t traceStart,traceSubmitStart,traceReceived,traceCompleted,statsSubmitStart,statsFence;uint32_t traceWindow;uint64_t traceIncarnation,traceCommit;
    uint64_t traceChannel,traceQuery,traceClients,traceBackdrop,traceChrome,traceOverlay,tracePixels;
    uint32_t traceLayers,traceRegions;
    struct AsyncWindowSource sources[BROOK_DESKTOP_LAYER_LIMIT];
};
struct AsyncTimelineRow {uint64_t frame,ticket,window,incarnation,commit,received,start,submitStart,submitted,completed,presented,finish,gpuNs,gpuValid;
    uint64_t channel,query,clients,backdrop,chrome,overlay,pixels;uint32_t layers,regions,graphics,partial;};
static struct AsyncTimelineRow g_asyncTimeline[512];static unsigned g_asyncTimelineCount,g_asyncTimelineDropped;
static int g_asyncTimelineAllArmed;
static struct DesktopGpuChannel g_gpuChannel;
static struct AsyncSourceBarrier g_asyncSourceBarriers[BROOK_DESKTOP_LAYER_LIMIT];
static volatile sig_atomic_t g_asyncStop;
static void async_stop_signal(int signalNumber){(void)signalNumber;g_asyncStop=1;}
static uint64_t g_gpuDirectLayers;
static uint64_t g_graphicsSubmitted,g_graphicsFallback;
static uint64_t g_gpuSkippedBytes,g_gpuSkippedLayers;
static uint64_t g_gpuDirectTraced[BROOK_DESKTOP_LAYER_LIMIT];
static struct {uint64_t sum[6],maxTotal;unsigned frames;} g_stageTiming;
static int g_presentFrame,g_asyncPresent,g_dependentPartial;
/* Overlay state of the last presented frame (damage baseline), and whether
 * the kernel tracks overlay generations and exports the pointer (op 6/8);
 * otherwise the pointer stays in every per-frame overlay capture. */
static struct DesktopOverlayFrameState g_overlayDisplayed;static uint64_t g_overlayDisplayedTicket;
static int g_overlayTracked=-1;
static struct BrookDesktopOverlayCursorFrame g_cursorInfo;
static struct BrookDesktopOverlayCursorLarge g_cursorLarge;
static struct BrookDesktopOverlayCursor g_cursorLegacy;
static long g_presentingTicket;
/* Change tracking: the state of the frame on screen (valid=0: unknown),
 * the last successful present, and the idle poll / lease keepalive policy.
 * The kernel's presentation lease lasts 500 ms; keep it with a minimal
 * partial present when nothing changes. */
static struct DesktopTrackState *g_trackDisplayed;
static uint64_t g_lastPresentNs;
/* Each poll recaptures the desktop on the CPU (window chrome is rendered
 * by the kernel on request), so idle polling stays near the display rate;
 * producer offers wake the renderer at once. */
static uint64_t g_idlePollNs=16000000ull;
enum { DESKTOP_KEEPALIVE_NS=200000000ull };
static int g_backdropBlur;
/* Glass blur (transparency) A/B at run time (int30l, Ian 2 Dec: transparency on by
 * default; measure Glass frame time on vs off). /tmp/brook-glass-blur holding "0" turns the
 * backdrop blur off (the kernel falls back to the Opaque theme), "1" turns it on, absent =
 * the boot setting (BROOK_RENDER_BLUR). Polled once a second. Frame times are kept per
 * state in the stats file's "glass_frame_time"; touch /tmp/brook-glass-frame-time-reset to
 * restart them. */
static int g_backdropBlurBoot=-1;
struct GlassFrameTime {uint64_t frames,sumNs,maxNs,gpuFrames,gpuNs,atlasNs,drawNs;uint64_t hist[8];};
static struct GlassFrameTime g_glassFrameTime[2];
static uint64_t g_blurPollNs;
static struct DesktopGlassPolicy g_glassPolicy;
static uint64_t g_backdropSkips;
static struct BrookVkBackdropStats g_backdropRetired;
static int g_quadMode=1,g_quadOcclusion=1,g_chromeHoles=1,g_trackDamage=1;
/* BROOK_RENDER_CARRY_SLACK (desktop_pipeline_carry_slack). */
static const char *g_carrySlack;
/* Keep unchanged window chrome (kernel keyed capture); BROOK_RENDER_CHROME_KEEP=0 disables. */
static int g_chromeKeep=1;
/* Stage 1.3/1.4: surface records (layers op 16), window shadows from them,
 * span-only chrome (op 17, the frame strips sampled in place) and opaque
 * frame spans that occlude. BROOK_RENDER_CHROME_SPANS=0 draws whole chrome
 * layers; BROOK_RENDER_SURFACES=0 ignores records (no shadows, no opaque). */
static int g_surfaceRecords=1,g_chromeSpans=1,g_chromeSpanCapture=1;
/* A lease only advertises Glass after proving it can draw the backing atlas. */
#ifndef BROOK_DESKTOP_CAP_SNOW
#define BROOK_DESKTOP_CAP_SNOW 8u
#endif
/* g_snowRequested: the glass-snow kill switch is on (BROOK_RENDER_SNOW=1).
 * g_snowFailed: the pipelines were refused; Snow is withdrawn until restart. */
static int g_snowRequested,g_snowCapable,g_snowThrottled,g_snowFailed;
static uint64_t g_snowEnables;
static struct DesktopSnowHeadStats g_snowHeads[SNOW_HEAD_MAX];
static struct GlassRainPreferencesFile g_snowTuneFile;
static struct DesktopSnowStyle g_snowStyle={1,1,1,1,1,1,0,1,1,1,1,1,1,1};
static struct {uint64_t start;unsigned frames,slow,seconds;} g_snowLoad;
static struct DesktopWeatherFile g_weatherFile={.settings={BROOK_WEATHER_RAIN,100,BROOK_SNOW_SHOWERS,1}};
static struct BrookWeatherPreferences g_weather={BROOK_WEATHER_RAIN,100,BROOK_SNOW_SHOWERS,1};
static struct DesktopSnow *g_snow;
static struct SnowPassFrame *g_snowPlan;

static uint32_t g_rendererCapsAccepted,g_rendererCapsRequested=UINT32_MAX;
static bool g_rendererCapsKnown;
static int g_backdropUnavailable;
static int g_bodyProtocol=1;
static struct {uint64_t requested,admitted,fallback,stale,atlasRejected;} g_bodyStats;
static void renderer_report_capabilities(uint32_t requested)
{
    if(g_snowCapable)requested|=BROOK_DESKTOP_CAP_SNOW;
    if(g_rendererCapsRequested==requested)return;
    const long accepted=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_RENDERER_CAPS,0,0,
                                BROOK_DESKTOP_CAPS_VERSION,requested,0);
    const int older=accepted<0 && errno==EINVAL;
    g_rendererCapsRequested=requested;
    g_rendererCapsKnown=accepted>=0;
    g_rendererCapsAccepted=accepted>0?(uint32_t)accepted&requested:0u;
    fprintf(stderr,"DESKTOP_RENDERER_CAPS requested=%#x accepted=%#x%s\n",requested,g_rendererCapsAccepted,
            older?" kernel_without_caps":"");
}
static void disable_backdrop(void)
{
    g_backdropUnavailable=1;
    desktop_glass_policy_blur_unavailable(&g_glassPolicy);
    renderer_report_capabilities(0);
}
/* Frame stamps (int30o): head-0 flip completions from the kernel flip log
 * (BROOK_GPU_HANDOFF_NV_FLIP_LOG), drained after each present and each loop. */
/* Both heads (glass-latency): the stamps join each Glass serial to the flip
 * that put it on each head. */
static uint64_t g_glassFlipCursor[2];static int g_glassFlipLogOff,g_glassStampsLatch=-1;
static void glass_flip_drain(void)
{
    if(!g_glassStamps.on || g_glassFlipLogOff)return;
    for(unsigned head=0;head<2 && !g_glassFlipLogOff;++head)
    for(unsigned round=0;round<8;++round){
        struct BrookGpuNvFlipLog log={.cursor=g_glassFlipCursor[head],.head=head,.capacity=BROOK_GPU_NV_FLIP_LOG_MAX};
        const int savedErrno=errno;
        if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_FLIP_LOG,&log,0,0,0,0)){
            if(errno!=EAGAIN){g_glassFlipLogOff=1;
                fprintf(stderr,"DESKTOP_GLASS_STAMPS flip log unavailable errno=%d (older kernel?)\n",errno);}
            errno=savedErrno;break;
        }
        errno=savedErrno;
        if(log.dropped)GLASS_STAMP("{\"ev\":\"flip_drop\",\"t\":%llu,\"n\":%u}",
            (unsigned long long)brook_frame_stamps_now(),log.dropped);
        for(uint32_t i=0;i<log.count && i<BROOK_GPU_NV_FLIP_LOG_MAX;++i){const struct BrookGpuNvFlipEvent *e=&log.events[i];
            GLASS_STAMP("{\"ev\":\"flip\",\"t\":%llu,\"arm_t\":%llu,\"head\":%u,\"line\":%u,\"vtotal\":%u,\"frame_us\":%u,"
                        "\"lat_us\":%u,\"serial\":%llu,\"seq\":%u,\"slot\":%d}",
                (unsigned long long)e->completeNs,(unsigned long long)e->armNs,head,e->line,e->vtotal,e->frameUs,e->latUs,
                (unsigned long long)e->serial,e->completes,e->slot);}
        g_glassFlipCursor[head]=log.cursor;
        if(log.count<log.capacity)break;
    }
}
static void glass_stamps_poll(uint64_t now)
{
    if(brook_frame_stamps_poll(&g_glassStamps,now)){
        GLASS_STAMP("{\"ev\":\"hdr\",\"src\":\"glass\",\"pid\":%ld,\"t\":%llu,\"latch_ready\":%d,\"fast_release\":%d,\"regional\":%d}",
            (long)getpid(),(unsigned long long)now,g_desktopGpuLatchReady,g_nvFastRelease,g_nvRegionalDraw);
        g_glassStampsLatch=-1;
    }
    if(g_glassStamps.on && g_glassStampsLatch!=g_desktopGpuLatchReady){
        g_glassStampsLatch=g_desktopGpuLatchReady;
        GLASS_STAMP("{\"ev\":\"latch_mode\",\"t\":%llu,\"on\":%d}",(unsigned long long)now,g_desktopGpuLatchReady);
    }
    glass_flip_drain();
}
static void glass_stamps_exit(void){glass_flip_drain();brook_frame_stamps_close(&g_glassStamps);}
static struct BrookGpuGlassPolicy g_glassPolicyKernel;
static uint64_t g_glassPolicyPollNs;
static int g_glassPolicyUnmatched;

static int glass_policy_waiting(void)
{
    return g_glassPolicyKernel.phase==BROOK_GPU_GLASS_POLICY_PENDING ||
           g_glassPolicyKernel.phase==BROOK_GPU_GLASS_POLICY_REVERTING;
}

static void glass_policy_poll(uint64_t now,uint32_t configured)
{
    if(!g_nvGlass || g_glassPolicyUnmatched ||
       (g_glassPolicyPollNs && now<g_glassPolicyPollNs))return;
    g_glassPolicyPollNs=now+(glass_policy_waiting()?32000000ull:250000000ull);
    if(g_desktopGpuLatchConsumed && g_desktopGpuLatchConsumed==g_desktopGpuLatchRevision){
        const struct BrookGpuGlassLatchAck ack={g_glassPolicyKernel.display,g_desktopGpuLatchConsumed,
                                              g_desktopGpuLatchConsumedOn,0};
        if(!syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_GLASS_LATCH_ACK,&ack,0,0,0,0))
            g_desktopGpuLatchConsumed=0;
    }
    struct BrookGpuGlassPolicy policy={0};
    policy.version=BROOK_GPU_GLASS_POLICY_VERSION;
    policy.configured=configured;
    if(!syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_GLASS_POLICY,&policy,0,0,0,0)){
        if(policy.version==BROOK_GPU_GLASS_POLICY_VERSION)g_glassPolicyKernel=policy;
        else g_glassPolicyUnmatched=1;
    }else if(errno==ENOSYS || errno==EINVAL)g_glassPolicyUnmatched=1;
    if(g_glassPolicyUnmatched)g_glassPolicyKernel=(struct BrookGpuGlassPolicy){0};
}

static void glass_blur_poll(uint64_t now)
{
    glass_stamps_poll(now);
    const int reread=!g_blurPollNs || now<g_blurPollNs || now-g_blurPollNs>=1000000000ull;
    static int configuredLatch,configuredBlur;
    if(reread){
        g_blurPollNs=now;
        if(g_backdropBlurBoot<0)g_backdropBlurBoot=g_backdropBlur;
        if(!access("/tmp/brook-glass-frame-time-reset",F_OK)){
            (void)unlink("/tmp/brook-glass-frame-time-reset");memset(g_glassFrameTime,0,sizeof(g_glassFrameTime));
            memset(&g_desktopGpuLatch,0,sizeof(g_desktopGpuLatch));++g_desktopGpuLatchResets;
            fprintf(stderr,"DESKTOP_GLASS_FRAME_TIME reset\n");
        }
        configuredLatch=g_nvLatchReadyBoot>0;
        if(g_nvLatchReadyBoot>=0){
            FILE *f=fopen("/tmp/brook-glass-latch-ready","r");
            if(f){const int c=fgetc(f);if(c=='0')configuredLatch=0;else if(c=='1')configuredLatch=1;fclose(f);}
        }
        if(g_nvGlass){
            int poll=g_nvPresentPollBoot,pace=g_nvPresentPaceBoot;
            FILE *pf=fopen("/tmp/brook-glass-present-poll","r");
            if(pf){const int c=fgetc(pf);if(c=='0')poll=0;else if(c=='1')poll=1;fclose(pf);}
            pf=fopen("/tmp/brook-glass-present-pace","r");
            if(pf){const int c=fgetc(pf);if(c=='0')pace=0;else if(c=='1')pace=1;fclose(pf);}
            if(poll!=g_nvPresentPoll || pace!=g_nvPresentPace){
                g_nvPresentPoll=poll;g_nvPresentPace=pace;
                desktop_present_pace_dropped(&g_presentPace);
                fprintf(stderr,"DESKTOP_NV_GLASS_PRESENT_PACE poll=%d pace=%d (run-time toggle)\n",poll,pace);
                GLASS_STAMP("{\"ev\":\"present_mode\",\"t\":%llu,\"poll\":%d,\"pace\":%d}",(unsigned long long)now,poll,pace);
            }
        }
        configuredBlur=g_backdropBlurBoot;
        FILE *f=fopen("/tmp/brook-glass-blur","r");
        if(f){const int c=fgetc(f);if(c=='0')configuredBlur=0;else if(c=='1')configuredBlur=1;fclose(f);}
    }
    const uint32_t configured=(configuredLatch?BROOK_GPU_GLASS_POLICY_LATCH:0)|
                              (configuredBlur?BROOK_GPU_GLASS_POLICY_BLUR:0);
    glass_policy_poll(now,configured);
    const uint32_t selected=(configured&~g_glassPolicyKernel.overrides)|
        (g_glassPolicyKernel.values&g_glassPolicyKernel.overrides);
    const int latch=(selected&BROOK_GPU_GLASS_POLICY_LATCH)!=0;
    if(g_nvLatchReadyBoot>=0 && latch!=g_desktopGpuLatchReady){
        g_desktopGpuLatchReady=latch;
        fprintf(stderr,"DESKTOP_GLASS_LATCH_READY %s (run-time toggle)\n",latch?"on":"off");
        glass_stamps_poll(now);
    }
    g_desktopGpuLatchRevision=glass_policy_waiting() && g_glassPolicyKernel.active==BROOK_GPU_GLASS_POLICY_LATCH?
        g_glassPolicyKernel.revision:0;
    const int want=(selected&BROOK_GPU_GLASS_POLICY_BLUR)!=0;
    desktop_glass_policy_request(&g_glassPolicy,want!=0,g_desktopGpuLatchReady!=0);
    if(want==g_backdropBlur)return;
    g_backdropBlur=want;
    if(!want)renderer_report_capabilities(0);   /* the next frame draws without blur */
    else g_backdropUnavailable=0;                /* re-probe at the next frame */
    fprintf(stderr,"DESKTOP_GLASS_BLUR %s (run-time toggle)\n",want?"on":"off");
}
/* The renderer's existing idle poll also checks for replaced preferences
 * and the separate debugging override. */
static struct GlassRain g_rain;
static struct GlassRainPreferencesFile g_rainFile;
static uint64_t g_rainPollNs;
static unsigned g_surfacesVersion=BROOK_DESKTOP_SURFACES_VERSION_LOAD;
static uint64_t g_rainFrames;
static struct {float intensity;int known,eligible;} g_rainPresented;
static void snow_tune_poll(void)
{
    struct stat identity;
    const int fd=glass_rain_open_config(GLASS_SNOW_TUNE_PATH,&identity);
    if (fd<0 && errno!=ENOENT) return;
    if (fd>=0 && g_snowTuneFile.present && glass_rain_file_same(&g_snowTuneFile.identity,&identity)){
        close(fd);return;
    }
    if (fd<0 && g_snowTuneFile.initialized && !g_snowTuneFile.present) return;
    char text[GLASS_SNOW_TUNE_FILE_MAX];
    const size_t bytes=fd>=0?glass_rain_read_text(fd,text,sizeof(text)):0;
    if (fd>=0) close(fd);
    if (bytes>=sizeof(text) || memchr(text,0,bytes)) return;
    struct GlassSnowTune config;
    glass_snow_tune_defaults(&config);
    if (bytes) (void)glass_snow_tune_parse(text,bytes,&config);
    const float *t=config.v;
    g_snowStyle=(struct DesktopSnowStyle){t[GLASS_SNOW_TUNE_SPEED],t[GLASS_SNOW_TUNE_WIND],t[GLASS_SNOW_TUNE_SWAY],
        t[GLASS_SNOW_TUNE_DENSITY],t[GLASS_SNOW_TUNE_SIZE],t[GLASS_SNOW_TUNE_NEAR],t[GLASS_SNOW_TUNE_FRONT],
        t[GLASS_SNOW_TUNE_SETTLE_RATE],t[GLASS_SNOW_TUNE_MAX_HEIGHT],t[GLASS_SNOW_TUNE_MELT],
        t[GLASS_SNOW_TUNE_SPARKLE],t[GLASS_SNOW_TUNE_GRIP],t[GLASS_SNOW_TUNE_BURST],t[GLASS_SNOW_TUNE_GRAVITY]};
    if (fd>=0) g_snowTuneFile.identity=identity;
    g_snowTuneFile.initialized=1;g_snowTuneFile.present=fd>=0;
}

static void snow_measure_lite(int tier,uint64_t now,uint64_t ns)
{
    if (tier!=1 || !g_snow || !g_snow->snowing || g_snow->paused || g_snowThrottled) return;
    if (!g_snowLoad.start) g_snowLoad.start=now;
    ++g_snowLoad.frames;
    g_snowLoad.slow+=ns>12000000ull;
    if (now-g_snowLoad.start<1000000000ull) return;
    if (g_snowLoad.slow*20u>g_snowLoad.frames) ++g_snowLoad.seconds;
    else g_snowLoad.seconds=0;
    if (g_snowLoad.seconds==5) g_snowThrottled=1;
    g_snowLoad.start=now;g_snowLoad.frames=g_snowLoad.slow=0;
}

static uint32_t snow_lifecycle(uint32_t window,uint64_t incarnation)
{
    const long result=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_SNOW_LIFECYCLE,
        0L,0L,(long)window,(long)incarnation,0L);
    return result>=BROOK_DESKTOP_SNOW_CLOSED && result<=BROOK_DESKTOP_SNOW_MAXIMIZED?
        (uint32_t)result:BROOK_DESKTOP_SNOW_UNKNOWN;
}

static int snow_enable_pass(void *quad)
{
    return brook_vk_quad_pass_enable_snow(quad);
}

/* Between frames (this context's quad pass has no frame pending): build the
 * snow pipelines the first time the resolved weather is Snow. */
static int snow_enable_step(struct RenderContext *ctx,uint64_t now)
{
    const int ready=ctx->quad && desktop_snow_enable_step(&ctx->snowEnable,
        g_snowRequested && ctx->snowTier && !g_snowFailed,g_weather.kind==BROOK_WEATHER_SNOW,now,
        snow_enable_pass,ctx->quad,&g_snowEnables);
    if (ctx->snowEnable.failed && !g_snowFailed) {
        g_snowFailed=1;
        g_snowCapable=0;
        fprintf(stderr,"DESKTOP_SNOW_UNAVAILABLE pipelines refused after %u attempts\n",ctx->snowEnable.attempts);
        renderer_report_capabilities(g_rendererCapsRequested==UINT32_MAX?0:g_rendererCapsRequested&~BROOK_DESKTOP_CAP_SNOW);
    }
    return ready;
}

static void weather_poll(uint64_t now)
{
    if (g_weatherFile.read_at && now>=g_weatherFile.read_at && now-g_weatherFile.read_at<1000000000ull) return;
    g_weatherFile.read_at=now;
    g_weather=desktop_weather_reload(&g_weatherFile);
    if (g_snowRequested) snow_tune_poll();
}

static void glass_rain_poll(uint64_t now)
{
    if(g_rainPollNs && now>=g_rainPollNs && now-g_rainPollNs<1000000000ull)return;
    g_rainPollNs=now;
    char path[4096];
    if(brook_rain_preferences_path(getenv("BROOK_USER_SETTINGS"),path,sizeof(path)))
        glass_rain_reload_preferences(&g_rainFile,path,&g_rain.settings);
    struct stat identity;
    char text[32];
    size_t n=0;
    const int fd=glass_rain_open_config("/tmp/brook-glass-rain",&identity);
    if(fd>=0){n=glass_rain_read_text(fd,text,sizeof(text));close(fd);}
    g_rain.forced=0.0f;
    g_rain.override=glass_rain_parse_override(text,n,&g_rain.forced);
}
static void glass_rain_record_presented(uint64_t revision,uint64_t now,int eligible,float intensity)
{
    glass_rain_retired(&g_rain,revision,now,1);
    if(revision)++g_rainFrames;
    g_rainPresented.known=1;g_rainPresented.eligible=eligible;
    g_rainPresented.intensity=eligible?intensity:0.0f;
}
/* Read the live multipliers from the same kind of bounded, stable snapshot
 * used for Appearance preferences. Atomic replacement can change the inode. */
static struct GlassRainTune g_rainTune;
static struct GlassRainPreferencesFile g_rainTuneFile;
static uint64_t g_rainTunePollNs;
static void glass_rain_tune_poll(uint64_t now)
{
    if(g_rainTunePollNs && now>=g_rainTunePollNs && now-g_rainTunePollNs<250000000ull)return;
    g_rainTunePollNs=now;
    struct stat identity;
    const int fd=glass_rain_open_config("/tmp/brook-glass-rain-params",&identity);
    if(fd<0 && errno!=ENOENT && g_rainTuneFile.initialized)return;
    if(fd>=0 && g_rainTuneFile.present && glass_rain_file_same(&g_rainTuneFile.identity,&identity)){
        close(fd);return;
    }
    if(fd<0 && g_rainTuneFile.initialized && !g_rainTuneFile.present)return;
    char text[2048];
    const size_t n=fd>=0?glass_rain_read_text(fd,text,sizeof(text)):0;
    if(fd>=0)close(fd);
    if(n==sizeof(text) || memchr(text,0,n)){
        if(!g_rainTuneFile.initialized)glass_rain_tune_defaults(&g_rainTune);
        return;
    }
    const unsigned count=glass_rain_tune_parse(text,n,&g_rainTune);
    glass_rain_set_speed(&g_rain,now,g_rainTune.v[GLASS_RAIN_TUNE_SPEED]);
    if(fd>=0 || g_rainTuneFile.initialized)
        fprintf(stderr,"DESKTOP_GLASS_RAIN_TUNE %s keys=%u speed=%.2f\n",fd>=0?"file":"defaults",count,g_rain.speed);
    if(fd>=0)g_rainTuneFile.identity=identity;
    g_rainTuneFile.initialized=1;g_rainTuneFile.present=fd>=0;
}
static void glass_frame_time_add(uint64_t frameNs,int gpuValid,uint64_t gpuNs,uint64_t atlasNs,uint64_t drawNs)
{
    struct GlassFrameTime *t=&g_glassFrameTime[(g_rendererCapsAccepted&BROOK_DESKTOP_CAP_BACKDROP_BLUR)?1:0];
    static const uint64_t bounds[7]={4000000ull,8000000ull,12000000ull,16700000ull,25000000ull,33400000ull,50000000ull};
    unsigned b=0;while(b<7 && frameNs>=bounds[b])++b;
    ++t->frames;t->sumNs+=frameNs;if(frameNs>t->maxNs)t->maxNs=frameNs;++t->hist[b];
    if(gpuValid){++t->gpuFrames;t->gpuNs+=gpuNs;t->atlasNs+=atlasNs;t->drawNs+=drawNs;}
}
/* The last GLASS_FRAME_RING optimal-output frames with their raw GPU timestamps (the
 * kernel Glass timeline's clock), published as "glass_frames" in the stats file so each
 * kernel timeline row (begin/end of one EXEC on this channel) can be split into the time
 * before the first timestamp, upload, atlas, draw, output copy and the time after. */
#define GLASS_FRAME_RING 48u
struct GlassFrameStamp { uint64_t cpuSubmitNs,startNs,uploadNs,atlasNs,drawNs,outputNs,endNs,outputPixels; uint32_t outputRegions,outputMode; };
static struct GlassFrameStamp g_glassFrames[GLASS_FRAME_RING];
static uint64_t g_glassFramesTotal;
static void glass_frame_stamp(uint64_t cpuSubmitNs,const struct BrookVkQuadFrameTiming *t)
{
    g_glassFrames[g_glassFramesTotal%GLASS_FRAME_RING]=(struct GlassFrameStamp){cpuSubmitNs,t->startNs,t->uploadNs,
        t->atlasNs,t->drawNs,t->outputNs,t->endNs,t->outputPixels,t->outputRegions,t->outputMode};
    ++g_glassFramesTotal;
}
static struct DesktopSurfaceSet g_frameSurfaces;
/* In-place spans make several layers sample one chrome buffer, which only
 * the quad pass accepts (the compute and graphics paths reject aliased
 * sources). They are used only for frames the quad pass is meant to draw;
 * if it rejects one anyway, the frame is retried with whole chrome layers
 * (the same pixels) for a second. */
static uint64_t g_sharedLayersHoldNs;static unsigned long long g_sharedLayerFallbacks;
static struct {unsigned long long queries,shadows,shadowLayers,shadowSkips,spanCaptures,spanLayers,opaqueSpans,interiorClears;} g_surfaceStats;
static struct {unsigned long long keeps,keepMisses,captures,bytesCopied;} g_chromeStats;
/* Keep unchanged CPU client windows (kernel CAPTURE_TRACKED_KEEP);
 * BROOK_RENDER_CLIENT_KEEP=0 disables. g_clientKeepAccepted: the kernel
 * has accepted the op at least once (an EINVAL before that means an older
 * kernel, which disables keeping for good). */
static int g_clientKeep=1,g_clientKeepAccepted;
/* Occlusion culling (BROOK_DESKTOP_LAYERS_CULL_OCCLUDED with the keep op):
 * windows wholly under an opaque legacy window are not copied or drawn.
 * BROOK_RENDER_CULL_OCCLUDED=0 disables; an EINVAL before the kernel first
 * accepts it means an older kernel and disables it for good. */
static int g_cullOccluded=1,g_cullAccepted;
/* occluded: layers hidden by culling; dropped: layers left undrawn for a
 * frame because they could not be exported (E2BIG, buffer allocation). */
static struct {unsigned long long keeps,keepMisses,captures,bytesCopied,bytesKept,bandReuses,occluded,dropped,dropFrames;} g_clientStats;
/* Bounded runs (--frames N) present a minimal frame instead of idling. */
static int g_neverIdle;
static uint64_t g_quadSubmitted,g_quadFallback;
/* Frames in flight (desktop_pipeline.h): 1 serial admission, 2 pipelined. */
static unsigned g_pipeline=DESKTOP_PIPELINE_SERIAL;
/* Baseline of a pipelined frame: the latest submitted frame's tracking and
 * overlay state, and, while that frame is still in flight, its present
 * regions (carried into this frame's damage) and its ticket (the dependent
 * reservation is retried on it if the kernel accepted it meanwhile). */
struct PipelineBase {
    const struct DesktopTrackState *track;const struct DesktopOverlayFrameState *overlay;
    const struct BrookGpuPresentRegions *carry;long rebase;
};
/* Always-on counters (desktop_stats.h), published by stats_tick(). */
static struct DesktopStats g_stats;
static volatile sig_atomic_t g_statsRequested;
static void stats_request_signal(int signalNumber){(void)signalNumber;g_statsRequested=1;}

static int present_full(uint64_t ticket,uint32_t width,uint32_t height){
    if(g_presentFrame){
        struct BrookGpuPresentFrame frame={ticket,width,height,width,0};
        return (int)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_PRESENT_FRAME,&frame,0,0,0,0);
    }
    struct BrookGpuPresentProbe probe={ticket,0,0,width,height,width,0,{0}};
    return (int)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_PRESENT_LEASE,&probe,0,0,0,0);
}

static void source_close(int drm,struct Source *s);
static int nv_source_open(int drm,uint64_t size,int upload,struct Source *out);
/* The desktop path never parks: a GPU or handoff failure is logged and the
 * renderer exits so the supervisor restarts it. Process exit is the kernel's
 * designed recovery: it quarantines or reclaims any in-flight GPU work and
 * the buffers it references, so nothing is freed under the device. */
static uint64_t plan_draw_pixels(const struct QuadPlan *plan){return plan?plan->pixelsShaded:0;}
static void renderer_exit_for_restart(const char *cause,long detail){
    fprintf(stderr,"DESKTOP_RENDERER_EXIT_FOR_RESTART cause=%s detail=%ld\n",cause,detail);
    fflush(stderr);_exit(76);
}
/* Zero-copy scanout ring size (0 = off): the kernel advertises
 * BROOK_GPU_PRESENT_CAP_SCANOUT; BROOK_RENDER_SCANOUT_IMAGES=0|3|4 overrides. */
static unsigned g_scanoutImages;
static const char *g_failStage="none";
static int g_vulkanCreated;static unsigned g_vulkanCreateFailures;
static const char kNvPresentStage[]="nv_present";
/* Trial switch for the one-frame band seen when the GPU is slow (P8): wait
 * this long after the render fence before presenting or reusing staging
 * buffers. If the band goes away, the fence signalled before the submission
 * finished. /etc/nv-glass-settle-ms or /tmp/brook-nv-glass-settle-ms hold the
 * delay in milliseconds (1 to 200); the /tmp file is re-read every second so
 * the delay can be changed on a running desktop. Off when neither exists. */
static uint64_t monotonic_ns(void);
#include "desktop_flip_trace.h"
static struct DesktopFlipTrace g_flipTrace;
static unsigned desktop_nv_settle_read(const char *path){
    FILE *f=fopen(path,"r");unsigned ms=0;
    if(!f)return 0;
    if(fscanf(f,"%u",&ms)!=1 || ms>200)ms=0;
    fclose(f);return ms;
}
/* One-second A/B control alongside the existing Glass diagnostic. Inspect
 * the marker itself, never open it or follow a link from a shared directory. */
static int nv_retry_marker(const struct stat *st){
    return S_ISREG(st->st_mode) && !st->st_uid && !(st->st_mode&022) && !st->st_size;
}
static void desktop_nv_settle(void){
    static uint64_t checked;static unsigned ms;static int announced=-1;
    const uint64_t now=monotonic_ns();
    if(!checked || now-checked>=1000000000ull){
        checked=now?now:1;
        struct stat marker;
        const int cursorRetry=!lstat("/tmp/brook-glass-cursor-retry",&marker) && nv_retry_marker(&marker);
        if(announced<0 || cursorRetry!=g_nvCursorRetry){
            g_nvCursorRetry=cursorRetry;
            fprintf(stderr,"DESKTOP_NV_GLASS_CURSOR_RETRY enabled=%d fast_release=%d\n",cursorRetry,g_nvFastRelease);
        }
        const int regionalRetry=!lstat("/tmp/brook-glass-regional-retry",&marker) && nv_retry_marker(&marker);
        if(announced<0 || regionalRetry!=g_nvRegionalRetry){
            g_nvRegionalRetry=regionalRetry;
            fprintf(stderr,"DESKTOP_NV_GLASS_REGIONAL_RETRY enabled=%d fast_release=%d\n",regionalRetry,g_nvFastRelease);
        }
        const int saved=errno;
        const int trace=lstat("/tmp/brook-glass-flip-trace",&marker);
        const int active=g_flipTrace.start!=0;
        desktop_flip_marker(&g_flipTrace,trace && errno==ENOENT,!trace && nv_retry_marker(&marker),now);
        if(active && !g_flipTrace.start)fprintf(stderr,"DESKTOP_NV_FLIP_TRACE marker off\n");
        errno=saved;
        ms=desktop_nv_settle_read("/tmp/brook-nv-glass-settle-ms");
        if(!ms)ms=desktop_nv_settle_read("/etc/nv-glass-settle-ms");
        if((int)ms!=announced){announced=(int)ms;fprintf(stderr,"DESKTOP_NV_GLASS_SETTLE ms=%u\n",ms);}
    }
    if(ms)usleep(ms*1000u);
}
#define DESKTOP_OVERLAY_ONLY_NS 250000000ull
static uint64_t g_lastOverlayOnlyNs,g_overlayOnlySkips,g_overlayBandsKept;
/* Frames drawn with the previous overlay because the kernel refused a new
 * capture (e.g. while a protected RTX prompt holds the capture fence). */
static uint64_t g_overlayCaptureHeld;static int g_overlayHeldEpisode;
/* Per presented frame timeline (CLOCK_MONOTONIC us; on the Dell the same TSC
 * as the kernel's "gpu zerocopy timeline"): start, quad submit, fence,
 * present call, present done; ring image, drawn partial/full, drawn pixels,
 * newest game commit sampled. */
enum { DESKTOP_TIMELINE=32 };
/* Report each new GPU-source client commit once so the kernel taskbar's APP
 * cadence covers GPU clients (their frames never pass the CPU publication
 * path). A retained offer sampled again is not re-reported; an older kernel
 * (EINVAL/ENODEV) disables the report. */
static int g_clientFrameReports=1;
static uint64_t g_clientFrameIncarnation[BROOK_DESKTOP_LAYER_LIMIT],g_clientFrameCommit[BROOK_DESKTOP_LAYER_LIMIT];
static void desktop_note_client_frame(uint32_t window,uint64_t incarnation,uint64_t commit){
    if(!g_clientFrameReports || !window || window>BROOK_DESKTOP_LAYER_LIMIT || !incarnation || !commit)return;
    const unsigned slot=window-1;
    if(g_clientFrameIncarnation[slot]==incarnation && g_clientFrameCommit[slot]>=commit)return;
    g_clientFrameIncarnation[slot]=incarnation;g_clientFrameCommit[slot]=commit;
    if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_CLIENT_FRAME,0L,0L,(long)window,(long)incarnation,(long)commit) &&
       (errno==EINVAL || errno==ENODEV))g_clientFrameReports=0;
}
struct DesktopTimelineRow {uint64_t start,submit,fence,presentCall,presented,commit,drawPixels;int image,partial;};
static struct DesktopTimelineRow g_timeline[DESKTOP_TIMELINE];static uint64_t g_timelineCount;
/* Zero-copy active at the last pick: presents then name every region drawn
 * into the image (own damage plus buffer-age repair), which the kernel's
 * "flush" cache mode writes back before scanning the image out. */
static int g_scanoutActive,g_scanoutRequested;
static uint64_t g_scanoutPicks,g_scanoutWaits,g_scanoutStarved,g_scanoutPresentDefers;
static uint64_t g_scanoutFullDraws,g_scanoutPartialDraws,g_scanoutRepairPixels;
/* The ring is process-wide: registered once (the kernel accepts one
 * registration per boot) and used by every render context. */
static struct DesktopScanoutRing g_ring;static int g_ringFds[DESKTOP_AGE_MAX_IMAGES]={-1,-1,-1,-1};
static int g_ringTried;static uint64_t g_ringBytes;
static int scanout_ring_open(uint32_t width,uint32_t height){
    if(g_ring.count)return 0;
    if(g_ringTried || width!=3200 || height!=1800 || g_scanoutImages<3 || g_scanoutImages>DESKTOP_AGE_MAX_IMAGES)return -1;
    g_ringTried=1;
    /* A previous renderer's ring survives our restart: adopt it (contents
     * unknown, so every image's first use is a full draw). */
    {struct BrookGpuScanoutImages adopted;memset(&adopted,0,sizeof(adopted));
     if(!syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_SCANOUT_ADOPT,&adopted,0,0,0,0)){
         if(adopted.count<3 || adopted.count>DESKTOP_AGE_MAX_IMAGES || adopted.width!=width || adopted.height!=height){
             for(unsigned i=0;i<adopted.count && i<DESKTOP_AGE_MAX_IMAGES;++i)if(adopted.fds[i]>=0)close(adopted.fds[i]);
             fprintf(stderr,"DESKTOP_SCANOUT_ADOPT_MISMATCH count=%u %ux%u single outputs\n",adopted.count,adopted.width,adopted.height);
             return -1;
         }
         const uint64_t bytes=(uint64_t)width*height*4;
         for(unsigned i=0;i<adopted.count;++i){g_ringFds[i]=adopted.fds[i];
             const off_t size=lseek(adopted.fds[i],0,SEEK_END);(void)lseek(adopted.fds[i],0,SEEK_SET);
             g_ringBytes=size>=(off_t)bytes?(uint64_t)size:bytes;}
         g_ring.count=adopted.count;
         fprintf(stderr,"DESKTOP_SCANOUT_RING images=%u adopted=1\n",g_ring.count);
         return 0;
     }
     if(errno!=ENOENT){fprintf(stderr,"DESKTOP_SCANOUT_ADOPT_FAILED errno=%d single outputs\n",errno);return -1;}}
    struct BrookGpuScanoutImages images={g_scanoutImages,width,height,width*4,BROOK_GPU_SCANOUT_FOURCC_XRGB8888,0,{-1,-1,-1,-1}};
    const uint64_t bytes=(uint64_t)width*height*4;
    for(unsigned i=0;i<g_scanoutImages;++i){
        const int fd=(int)syscall(BROOK_SYS_GPU_OUTPUT_ALLOC,(long)bytes,0L,0L,0L,0L,0L);
        const off_t size=fd>=0?lseek(fd,0,SEEK_END):-1;
        if(fd<0 || size<(off_t)bytes || lseek(fd,0,SEEK_SET)!=0){if(fd>=0)close(fd);
            for(unsigned j=0;j<i;++j){close(g_ringFds[j]);g_ringFds[j]=-1;}return -1;}
        g_ringFds[i]=images.fds[i]=fd;g_ringBytes=(uint64_t)size;
    }
    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_SCANOUT_REGISTER,&images,0,0,0,0)){
        fprintf(stderr,"DESKTOP_SCANOUT_REGISTER_FAILED errno=%d single outputs\n",errno);
        for(unsigned j=0;j<g_scanoutImages;++j){close(g_ringFds[j]);g_ringFds[j]=-1;}
        return -1;
    }
    g_ring.count=g_scanoutImages;
    fprintf(stderr,"DESKTOP_SCANOUT_RING images=%u\n",g_ring.count);
    return 0;
}
/* Do not block a renderer context here: it may need to retire its
 * pending frames before a locally held image becomes available. */
static int scanout_pick(void){
    struct BrookGpuScanoutStatus status={0};
    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_SCANOUT_STATUS,&status,0,0,0,0))return -1;
    g_scanoutActive=(status.flags&BROOK_GPU_SCANOUT_ACTIVE)!=0;
    g_scanoutRequested=(status.flags&BROOK_GPU_SCANOUT_REQUESTED)!=0;
    if(status.flags&BROOK_GPU_SCANOUT_DISABLED){
        g_scanoutImages=0;
        errno=EIO;
        return -1;
    }
    const int image=desktop_scanout_ring_pick(&g_ring,status.freeMask);
    if(image>=0){++g_scanoutPicks;return image;}
    ++g_scanoutWaits;++g_scanoutStarved;
    if(g_scanoutStarved<=8 || !(g_scanoutStarved&(g_scanoutStarved-1)))
        fprintf(stderr,"DESKTOP_SCANOUT_STARVED kernel_free=0x%x in_flight=0x%x flags=0x%x front=%u armed=%u queued=%u count=%llu\n",
            status.freeMask,desktop_scanout_ring_busy(&g_ring),status.flags,status.front,status.armed,status.queued,
            (unsigned long long)g_scanoutStarved);
    errno=EAGAIN;
    return -1;
}
/* ---- App-driven present cadence and direct scanout ----------------------
 * (desktop_app_present.h, docs/app-driven-present.md.) The mode is the
 * kernel policy, set by the "desktop present ..." debug command and read
 * with BROOK_DESKTOP_FOCUS_QUERY every frame, unless pinned with
 * BROOK_RENDER_APP_PRESENT=0|1 or BROOK_RENDER_DIRECT_SCANOUT=off|shadow|on.
 * The boot default is cadence on, direct scanout shadow (counters only). */
/* Use movement relative to the accepted desktop, including mixed app and
 * cursor damage. Exclude protected, direct, and policy transactions. */
static int nv_regional_present(int op){
    return op==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL || op==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS;
}
static int nv_cursor_motion(int op,const struct DesktopOverlayFrameState *base,
                            const struct DesktopOverlayFrameState *next){
    return nv_regional_present(op) &&
        base->valid && next->valid && base->width==next->width && base->height==next->height &&
        base->cursor.visible && next->cursor.visible &&
        (base->cursor.x!=next->cursor.x || base->cursor.y!=next->cursor.y);
}
static enum DesktopNvSlotRetry nv_slot_retry_mode(int op,int moving,int special,int protectedOp){
    if(g_nvFastRelease)return DESKTOP_NV_SLOT_FAST;
    /* nv-glass-present-poll: a busy slot frees at a LOADV, which the doubling
     * backoff overshoots by up to a refresh. Protected and neutral frames
     * (RTX pairing) keep the old schedule. */
    if(g_nvPresentPoll && !protectedOp)return DESKTOP_NV_SLOT_FAST;
    if(moving && g_nvCursorRetry)return DESKTOP_NV_SLOT_CURSOR;
    // EAGAIN also covers transient CE, fence and lock contention. Only
    // shorten sleeps for ordinary regional presents, never other requests.
    if(g_nvRegionalRetry && !special && nv_regional_present(op))return DESKTOP_NV_SLOT_REGIONAL;
    return DESKTOP_NV_SLOT_NORMAL;
}
static void nv_cursor_timing(unsigned retries,uint64_t ns,enum DesktopNvSlotRetry mode){
    ++g_nvTiming.cursorFrames;
    g_nvTiming.cursorCapped+=mode==DESKTOP_NV_SLOT_CURSOR;
    g_nvTiming.cursorRetries+=retries;
    g_nvTiming.cursorLate+=ns>=34000000ull;
    g_nvTiming.cursorWaitNs+=ns;
    if(ns>g_nvTiming.cursorWaitMaxNs)g_nvTiming.cursorWaitMaxNs=ns;
}
static void nv_timing_report(uint32_t width,uint32_t height,uint64_t now){
    const unsigned n=g_nvTiming.frames,gpu=g_nvTiming.gpuFrames;
    if(n<20 || (!g_nvTimingVerbose &&
        (now<g_nvTiming.firstNs || now-g_nvTiming.firstNs<NV_GLASS_TIMING_INTERVAL_NS)))return;
    const uint64_t d=(uint64_t)n*1000,gpuDiv=(uint64_t)(gpu?gpu:1)*1000;
    const unsigned long long id=(unsigned long long)(g_nvTiming.firstNs/1000000ull);
    fprintf(stderr,"DESKTOP_NV_GLASS_TIMING capture id=%llu size=%ux%u n=%u client_us=%llu backdrop_us=%llu chrome_us=%llu overlay_us=%llu backdrop_n=%u\n",
            id,width,height,n,(unsigned long long)(g_nvTiming.client/d),(unsigned long long)(g_nvTiming.backdrop/d),
            (unsigned long long)(g_nvTiming.chrome/d),(unsigned long long)(g_nvTiming.overlay/d),g_nvTiming.backdropUploads);
    fprintf(stderr,"DESKTOP_NV_GLASS_TIMING submit id=%llu submit_us=%llu queue_us=%llu imports=%u sync_inputs=%u sync_pending=%u\n",
            id,(unsigned long long)(g_nvTiming.submit/d),(unsigned long long)(g_nvTiming.cpu.queueNs/d),
            g_nvTiming.cpu.outputImports,g_nvTiming.syncInputs,g_nvTiming.syncPending);
    {const struct DesktopGpuLatchStats *l=&g_desktopGpuLatch;const uint64_t p50=desktop_gpu_latch_p50_us(l);
     fprintf(stderr,"DESKTOP_NV_GLASS_TIMING latch id=%llu latch_ready=%d latched_ready=%llu deferred_unsignalled=%llu "
             "latched_after_wait=%llu wait_mean_us=%llu wait_p50_us=%lld wait_max_us=%llu unready_first=%llu unready_selected=%llu\n",
             id,g_desktopGpuLatchReady,(unsigned long long)l->latchedReady,(unsigned long long)l->deferred,
             (unsigned long long)l->latchedAfterWait,(unsigned long long)(l->latchedAfterWait?l->waitNs/l->latchedAfterWait/1000ull:0),
             p50==UINT64_MAX?-1ll:(long long)p50,(unsigned long long)(l->waitMaxNs/1000ull),
             (unsigned long long)l->unreadyFirst,(unsigned long long)l->unreadySelected);}
    fprintf(stderr,"DESKTOP_NV_GLASS_TIMING wait id=%llu wait_us=%llu fence_us=%llu retire_us=%llu present_us=%llu retry=%u dropped=%u\n",
            id,(unsigned long long)(g_nvTiming.wait/d),(unsigned long long)(g_nvTiming.cpu.fenceNs/d),
            (unsigned long long)(g_nvTiming.cpu.retireNs/d),(unsigned long long)(g_nvTiming.present/d),
            g_nvTiming.retries,g_nvTiming.dropped);
    {const unsigned *h=g_nvTiming.retryHist;
     fprintf(stderr,"DESKTOP_NV_GLASS_TIMING retry id=%llu n=%u fast_release=%d early_releases=%u retry_wait_us=%llu retry_wait_max_us=%llu "
             "retry_hist=%u,%u,%u,%u,%u,%u,%u,%u\n",id,n,g_nvFastRelease,g_nvTiming.earlyReleases,
             (unsigned long long)(g_nvTiming.retryWaitNs/1000ull),(unsigned long long)(g_nvTiming.retryWaitMaxNs/1000ull),
             h[0],h[1],h[2],h[3],h[4],h[5],h[6],h[7]);}
    /* output_kpix: pixels the output copy moved per frame; output_mbps: its read+write rate
     * (8 bytes per XRGB pixel moved), megabytes per second; mode_copy/direct/blit: the frames of
     * each output mode in the window (direct frames move no pixels in the output phase). */
    fprintf(stderr,"DESKTOP_NV_GLASS_TIMING gpu id=%llu gpu_n=%u upload_us=%llu atlas_us=%llu draw_us=%llu output_us=%llu upload_bytes=%llu "
            "output_kpix=%llu output_mbps=%llu mode_copy=%u mode_direct=%u mode_blit=%u\n",
            id,gpu,(unsigned long long)(g_nvTiming.gpu.uploadNs/gpuDiv),(unsigned long long)(g_nvTiming.gpu.atlasNs/gpuDiv),
            (unsigned long long)(g_nvTiming.gpu.drawNs/gpuDiv),(unsigned long long)(g_nvTiming.gpu.outputNs/gpuDiv),
            (unsigned long long)(g_nvTiming.cpu.uploadBytes/n),(unsigned long long)(g_nvTiming.gpu.outputPixels/gpuDiv),
            (unsigned long long)(g_nvTiming.gpu.outputNs?g_nvTiming.gpu.outputPixels*8000ull/g_nvTiming.gpu.outputNs:0),
            g_nvTiming.outputModeFrames[0],g_nvTiming.outputModeFrames[1],g_nvTiming.outputModeFrames[2]);
    if(g_nvTiming.regionalRetryFrames)
        fprintf(stderr,"DESKTOP_NV_GLASS_TIMING regional_retry id=%llu frames=%u sleeps=%u\n",
                id,g_nvTiming.regionalRetryFrames,g_nvTiming.regionalRetrySleeps);
    if(g_nvTiming.cursorFrames)
        fprintf(stderr,"DESKTOP_NV_GLASS_TIMING cursor id=%llu n=%u capped=%u retries=%u wait_us=%llu max_us=%llu ge34ms=%u\n",
                id,g_nvTiming.cursorFrames,g_nvTiming.cursorCapped,g_nvTiming.cursorRetries,
                (unsigned long long)(g_nvTiming.cursorWaitNs/1000ull),
                (unsigned long long)(g_nvTiming.cursorWaitMaxNs/1000ull),g_nvTiming.cursorLate);
    memset(&g_nvTiming,0,sizeof(g_nvTiming));
}

static uint64_t monotonic_ns(void);
enum { DIRECT_MODE_OFF=0, DIRECT_MODE_SHADOW=1, DIRECT_MODE_ON=2 };
static const char *const g_directModeNames[3]={"off","shadow","on"};
static int g_appPinned=-1,g_directPinned=-1,g_focusSupported=1;
static struct DesktopAppCadence g_appCadence;
/* Set by render_frame when it defers non-app damage: the idle wait ends then. */
static uint64_t g_appWakeNs;
static struct {int app,direct;uint64_t deferNs;uint32_t dominant;
    uint64_t dominance[DESKTOP_APP_REASONS],actions[DESKTOP_APP_ACTIONS],earlyNotifies,overlayCaptureSkips,pointerOnly,pointerOnlyDriven;} g_app;
static struct {uint64_t evaluated,eligible,eligibleEnters,eligibleExits,latched,rejected,reasons[DESKTOP_DIRECT_REASONS];
    int last,wasEligible;} g_direct;
static int g_clientScanoutCap,g_directLeaveSent,g_directStatusKnown;
static uint64_t g_directLeaveSince,g_directSubmitNs,g_directRingWaitSince;
static struct DesktopDirectMachine g_directMachine;
static struct BrookGpuClientScanoutStatus g_directStatus;
static struct BrookGpuWindowIdentity g_directLastOffer;
static struct {uint64_t frame,buffer;} g_directPending;
static void app_present_env(void){
    const char *app=getenv("BROOK_RENDER_APP_PRESENT"),*direct=getenv("BROOK_RENDER_DIRECT_SCANOUT");
    if(app && *app)g_appPinned=app[0]!='0';
    if(direct && *direct)g_directPinned=!strcmp(direct,"on")?DIRECT_MODE_ON:!strcmp(direct,"shadow")?DIRECT_MODE_SHADOW:DIRECT_MODE_OFF;
}
/* Focused window and policy for this frame. Without the query (older
 * kernel) the cadence stays the desktop's own and nothing is evaluated. */
static void focus_query(struct DesktopFocusInfo *out){
    *out=(struct DesktopFocusInfo){0};
    g_app.app=g_appPinned>0;g_app.direct=g_directPinned>0?g_directPinned:DIRECT_MODE_OFF;g_app.deferNs=DESKTOP_APP_DEFER_NS;
    if(!g_focusSupported)return;
    struct BrookDesktopFocus f;memset(&f,0,sizeof(f));
    /* A version 1 kernel takes only the 32-byte request (no pointer). */
    static size_t size=sizeof(struct BrookDesktopFocus);
    long r=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_FOCUS_QUERY,&f,size,0,0,0);
    if(r && errno==EINVAL && size!=BROOK_DESKTOP_FOCUS_V1_SIZE){
        size=BROOK_DESKTOP_FOCUS_V1_SIZE;memset(&f,0,sizeof(f));
        r=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_FOCUS_QUERY,&f,size,0,0,0);
    }
    if(r){
        if(errno==EINVAL || errno==ENOSYS){g_focusSupported=0;fprintf(stderr,"DESKTOP_APP_PRESENT_UNAVAILABLE errno=%d (no focus query)\n",errno);}
        return;
    }
    if(f.version!=BROOK_DESKTOP_FOCUS_VERSION && f.version!=BROOK_DESKTOP_FOCUS_VERSION_POINTER)return;
    if(g_appPinned<0)g_app.app=(f.policy&BROOK_DESKTOP_POLICY_APP_CADENCE)!=0;
    g_nvLight.on=g_nvGlass && (f.policy&BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT)!=0;
    if(g_directPinned<0)g_app.direct=(f.policy&BROOK_DESKTOP_POLICY_DIRECT_ON)?DIRECT_MODE_ON:
        (f.policy&BROOK_DESKTOP_POLICY_DIRECT_SHADOW)?DIRECT_MODE_SHADOW:DIRECT_MODE_OFF;
    if(f.deferUs)g_app.deferNs=(uint64_t)f.deferUs*1000ull;
    *out=(struct DesktopFocusInfo){1,f.window,f.state,f.incarnation,f.shell,f.version==BROOK_DESKTOP_FOCUS_VERSION_POINTER,f.pointerX,f.pointerY};
}
/* End of an idle wait: the next poll, or sooner when deferred damage is due. */
static uint64_t idle_until(void){
    const uint64_t now=monotonic_ns(),poll=now+g_idlePollNs,wake=g_appWakeNs;g_appWakeNs=0;
    const uint64_t next=g_directPending.frame || g_nvDirect.pending || g_nvDirectReplacement || (g_directMachine.fullDrawOwed && g_directMachine.held)?
        now+2000000ull:poll;
    return wake && wake<next?(wake>now?wake:now+1):next;
}
/* Shadow uses the same scene checks without accessing the client plane. */
static int direct_scanout_evaluate(int dominant,const struct BrookDesktopLayers *layers,const struct DesktopTrackState *track,
                                   const struct DesktopGpuOffer *offer,int sampled,const struct DesktopOverlayFrameState *overlay,
                                   int shellOpen,int ringActive,int32_t originX,int32_t originY,
                                   uint32_t width,uint32_t height,int nvBlock,struct DesktopDirectBuffer *layout,
                                   enum DesktopDirectReason *reasonOut){
    if(g_app.direct==DIRECT_MODE_OFF && !nv_fullscreen_copy_on() && !g_nvDirectScanout)return 0;
    struct DesktopDirectScene s={.dominant=dominant,.originX=originX,.originY=originY,.layers=layers->layers,.count=layers->count,.ringActive=ringActive,
        .kernelCapable=nv_fullscreen_copy_on() || g_nvDirectScanout || g_app.direct==DIRECT_MODE_SHADOW || g_clientScanoutCap,.overlayBands=shellOpen!=0,
        .nvBlock=nvBlock};
    if(dominant>=0 && (unsigned)dominant<layers->count){
        const struct BrookDesktopLayer *l=&layers->layers[dominant];
        s.chromeVisible=track->windows[dominant].hasChrome!=0;s.gpuSource=offer && sampled;
        s.offerLayers=offer?desktop_gpu_offer_layer_count(offer):0;
        if(offer && offer->layers){const struct BrookGpuWindowLayer *g=&offer->layer[0];
            s.buffer=(struct DesktopDirectBuffer){g->width,g->height,g->stride,g->offset,g->fourcc,g->flags,g->words,
                g->srcX,g->srcY,g->srcWidth,g->srcHeight,g->dstWidth,g->dstHeight};
            if(g->dstX || g->dstY)s.buffer.dstWidth=0;
        }else if(offer){const struct BrookGpuWindowPacket *p=&offer->packet;
            s.buffer=(struct DesktopDirectBuffer){p->width,p->height,p->stride,p->offset,p->fourcc,0,p->words,
                0,0,p->width,p->height,l->clientWidth,l->clientHeight};}
        for(unsigned i=(unsigned)dominant+1;i<layers->count;++i){
            const struct DesktopTrackWindow *w=&track->windows[i];
            if(w->hasChrome && desktop_direct_overlaps(w->chromeX,w->chromeY,w->chromeWidth,w->chromeHeight,
                                                       originX,originY,width,height))++s.overlayBands;
        }
        if((l->flags&BROOK_DESKTOP_LAYER_HAS_OPACITY) &&
           (l->flags&BROOK_DESKTOP_LAYER_OPACITY_MASK)!=BROOK_DESKTOP_LAYER_OPACITY_MASK)s.buffer.fourcc=0;
    }
    for(unsigned i=0;i<track->bodyDamage.count;++i){
        const struct DesktopDamageRect *r=&track->bodyDamage.rects[i];
        if(desktop_direct_overlaps(r->left,r->top,r->right-r->left,r->bottom-r->top,
                                   originX,originY,width,height))++s.overlayBands;
    }
    for(uint32_t i=0;i<overlay->bands.count && i<BROOK_DESKTOP_OVERLAY_MAX_BANDS;++i){const struct BrookDesktopOverlayBand *b=&overlay->bands.bands[i];
        if(desktop_direct_overlaps(b->x,b->y,b->width,b->height,originX,originY,width,height))++s.overlayBands;}
    {const struct DesktopOverlayCursorState *c=&overlay->cursor;
     s.cursorVisible=c->visible && desktop_direct_overlaps(c->x,c->y,c->width,c->height,
                                                          originX,originY,width,height);}
    const enum DesktopDirectReason reason=desktop_direct_eligible(&s,width,height);
    if(reasonOut)*reasonOut=reason;
    ++g_direct.evaluated;++g_direct.reasons[reason];g_direct.last=(int)reason;
    const int eligible=reason==DESKTOP_DIRECT_OK;
    if(eligible && !g_direct.wasEligible)++g_direct.eligibleEnters;
    if(!eligible && g_direct.wasEligible)++g_direct.eligibleExits;
    g_direct.wasEligible=eligible;
    if(!eligible)return 0;
    ++g_direct.eligible;
    if(layout)*layout=s.buffer;
    return 1;
}
static int direct_scanout_status(void){
    struct BrookGpuClientScanoutStatus status={0};
    g_directStatusKnown=!syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_CLIENT_SCANOUT_STATUS,&status,0,0,0,0) &&
        status.version==BROOK_GPU_CLIENT_SCANOUT_VERSION;
    if(g_directStatusKnown)g_directStatus=status;
    return g_directStatusKnown;
}
static void direct_scanout_leave(void){
    if(g_directMachine.state==DESKTOP_DIRECT_SCANNING){
        desktop_direct_composite(&g_directMachine);
        desktop_buffer_age_reset(&g_ring.age);
        if(g_trackDisplayed)g_trackDisplayed->valid=0;
        g_directLeaveSince=monotonic_ns();
    }
    if(!g_directMachine.held)return;
    if(!g_directLeaveSent &&
       !syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_CLIENT_SCANOUT_LEAVE,0,0,0,0,0))g_directLeaveSent=1;
    if(desktop_stop_drain_expired(g_directLeaveSince,monotonic_ns()))
        renderer_exit_for_restart("client_scanout_release_unknown",0);
}
/* Only an unambiguous snapshot can retire an offer. PRESENTED is tied to
 * observing the client front, while SAFE also waits for latch-away and any
 * compositor uses of the DMA-BUF (including aliases). */
static uint64_t direct_scanout_poll(void){
    if(!g_directMachine.held)return 0;
    if(!direct_scanout_status() || (g_directStatus.flags&BROOK_GPU_CLIENT_SCANOUT_UNCERTAIN)){
        direct_scanout_leave();
        return 0;
    }
    const struct DesktopDirectKernel kernel={g_directStatus.front,g_directStatus.armed,g_directStatus.queued,0};
    const uint64_t pending=g_directPending.buffer;
    uint64_t latched=0;
    if(pending && (pending==kernel.front || (pending!=kernel.armed && pending!=kernel.queued))){
        const uint64_t frame=g_directPending.frame;
        g_directPending.frame=g_directPending.buffer=0;
        if(pending==kernel.front){
            latched=monotonic_ns();
            ++g_direct.latched;
            desktop_gpu_channel_presented(&g_gpuChannel,frame);
        }else{
            if(g_directStatus.failedOffer==frame && g_directStatus.error)++g_direct.rejected;
            direct_scanout_leave();
        }
        desktop_gpu_channel_finish(&g_gpuChannel,frame);
    }
    struct DesktopDirectHold released[DESKTOP_DIRECT_HOLDS];
    const unsigned n=desktop_direct_release(&g_directMachine,&kernel,released,DESKTOP_DIRECT_HOLDS);
    for(unsigned i=0;i<n;++i)for(unsigned j=0;j<DESKTOP_GPU_OFFERS;++j){
        struct DesktopGpuOffer *offer=&g_gpuChannel.offers[j];
        if(offer->scanoutHeld && offer->packet.identity.inode==released[i].buffer)offer->scanoutHeld=0;
    }
    if(n)desktop_gpu_channel_flush(&g_gpuChannel);
    if(g_directMachine.fullDrawOwed || (g_directStatus.flags&BROOK_GPU_CLIENT_SCANOUT_RESTORING) ||
       !g_directMachine.held)direct_scanout_leave();
    if(!g_directMachine.held)g_directLeaveSent=0;
    return latched;
}
static int direct_scanout_ring_active(struct BrookGpuScanoutStatus *ring){
    const unsigned required=BROOK_GPU_SCANOUT_ACTIVE|BROOK_GPU_SCANOUT_REQUESTED;
    return !syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_SCANOUT_STATUS,ring,0,0,0,0) &&
        (ring->flags&required)==required;
}
static int direct_scanout_fence_ready(int fd){
    if(fd<0)return 0;
    struct pollfd fence={.fd=fd,.events=POLLIN};
    struct DesktopSyncFileInfo info={0};
    return poll(&fence,1,0)==1 && fence.revents==POLLIN &&
        !ioctl(fd,DESKTOP_SYNC_IOC_FILE_INFO,&info) && info.status>0;
}

static int nv_direct_held(const struct BrookGpuNvDirectStatus *status,uint64_t token){
    for(unsigned h=0;h<BROOK_GPU_NV_DIRECT_HEADS;++h)
        for(unsigned i=0;i<BROOK_GPU_NV_DIRECT_HOLDS;++i)
            if(status->heads[h].held[i]==token)return 1;
    return 0;
}

static void nv_direct_poll(void){
    const uint64_t now=g_nvDirectProvisioned?monotonic_ns():0;
    if(g_nvDirectProvisioned && !g_nvDirectPolicyUnsupported &&
       (g_nvDirectReplacement || now>=g_nvDirectPolicyNextNs)){
        struct BrookGpuNvDirectPolicy policy={0};
        const long result=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_DIRECT_POLICY,&policy,0,0,0,0);
        if(!result){
            g_nvDirectPolicyNextNs=now+27000000ull;
            const int known=policy.version==BROOK_GPU_NV_DIRECT_POLICY_VERSION;
            g_nvDirectScanout=known && policy.phase==BROOK_GPU_NV_DIRECT_ON;
            g_nvDirectReplacement=known && policy.phase==BROOK_GPU_NV_DIRECT_DRAINING?policy.generation:0;
        }else if(result<0 && (errno==EINVAL || errno==ENOSYS)){
            // Direct scanout requires the matched wire, including its drain.
            g_nvDirectPolicyUnsupported=1;
            g_nvDirectScanout=0;
            g_nvDirectReplacement=0;
        }
    }
    if(!g_nvDirectHeld)return;
    struct BrookGpuNvDirectStatus status;
    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_DIRECT_STATUS,&status,0,0,0,0))return;
    g_nvDirectHeld=0;
    for(unsigned h=0;h<BROOK_GPU_NV_DIRECT_HEADS;++h)
        for(unsigned i=0;i<BROOK_GPU_NV_DIRECT_HOLDS;++i)g_nvDirectHeld|=status.heads[h].held[i]!=0;
    const uint64_t pending=g_nvDirect.pending;
    if(pending){
        int visible=0;
        for(unsigned h=0;h<BROOK_GPU_NV_DIRECT_HEADS;++h)visible|=status.heads[h].front==pending;
        if(visible || !nv_direct_held(&status,pending)){
            if(visible)desktop_gpu_channel_presented(&g_gpuChannel,pending);
            desktop_gpu_channel_finish(&g_gpuChannel,pending);
            g_nvDirect.pending=0;
        }
    }
    int released=0;
    for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i){
        struct DesktopGpuOffer *offer=&g_gpuChannel.offers[i];
        if(offer->nvScanoutToken && !nv_direct_held(&status,offer->nvScanoutToken)){
            offer->nvScanoutToken=0;offer->scanoutHeld=0;released=1;
        }
    }
    if(released)desktop_gpu_channel_flush(&g_gpuChannel);
}

/* Give display ownership its own frame slot. A sibling GPU submission must
 * neither acknowledge this offer early nor retire its provider buffer. */
static int nv_direct_present(struct DesktopGpuOffer *offer,uint64_t frame,
                             const struct BrookGpuNvFullscreenHeadCopy *head,uint64_t modifier){
    const struct BrookGpuWindowIdentity *id=&offer->packet.identity;
    const int same=g_nvDirect.token && g_nvDirect.output==head->output &&
        g_nvDirect.identity.window==id->window && g_nvDirect.identity.incarnation==id->incarnation;
    if(g_nvDirect.token && !same)return 0;
    if(g_nvDirect.pending){
        if(!same)return 0;
        desktop_gpu_channel_unselect(&g_gpuChannel,offer,frame);
        return 1;
    }
    unsigned use=0;
    while(use<DESKTOP_GPU_OFFER_USES && offer->uses[use]!=frame)++use;
    if(use==DESKTOP_GPU_OFFER_USES)return 0;
    const int repeat=same && brook_gpu_window_identity_equal(id,&g_nvDirect.identity);
    if(!repeat && offer->scanoutHeld)return 0;
    const uint64_t token=repeat ? g_nvDirect.token : desktop_gpu_channel_begin_frame(&g_gpuChannel);
    if(!token)return 0;
    const struct BrookGpuNvDirectPresent request={.head=*head,.modifier=modifier,.offer=token,.fenceFd=offer->fence};
    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT,&request,0,0,0,0)){
        if(errno==EIO && !repeat){
            /* A failed arm can still have reached the display channel. */
            offer->uses[use]=token;
            offer->nvScanoutToken=token;offer->scanoutHeld=1;
            g_nvDirectHeld=1;
            g_nvDirect.identity=*id;g_nvDirect.output=head->output;
            g_nvDirect.token=g_nvDirect.pending=token;
        }
        if(errno!=EAGAIN || !same)return 0;
        desktop_gpu_channel_unselect(&g_gpuChannel,offer,frame);
        return 1;
    }
    if(repeat){
        desktop_gpu_channel_unselect(&g_gpuChannel,offer,frame);
        return 1;
    }
    offer->uses[use]=token;
    offer->nvScanoutToken=token;offer->scanoutHeld=1;
    g_nvDirectHeld=1;
    g_nvDirect.identity=*id;g_nvDirect.output=head->output;
    g_nvDirect.token=g_nvDirect.pending=token;
    return 1;
}
/* Return 1 when the client path owns this iteration. The only compositor
 * frame allowed after a client front is a complete draw after latch-away. */
static int direct_scanout_frame(struct DesktopGpuOffer *offer,const struct DesktopDirectBuffer *layout,uint64_t frame,int ringBusy){
    const struct BrookGpuWindowIdentity *id=&offer->packet.identity;
    const uint64_t now=monotonic_ns(),buffer=id->inode;
    if(g_directMachine.held && now-g_directSubmitNs>=DESKTOP_KEEPALIVE_NS)return 0;
    if(g_directPending.frame)return 1;
    if(brook_gpu_window_identity_equal(id,&g_directLastOffer))
        return desktop_direct_holding(&g_directMachine,buffer);
    if(!direct_scanout_fence_ready(offer->fence))return g_directMachine.held!=0;
    if(!buffer || desktop_direct_holding(&g_directMachine,buffer) || g_gpuChannel.peer<0)return 0;
    if(ringBusy){
        if(!g_directRingWaitSince)g_directRingWaitSince=now;
        if(now-g_directRingWaitSince<25000000ull){
            g_appWakeNs=now+2000000ull;
            return 1;
        }
        return 0;
    }
    if(g_directMachine.held==DESKTOP_DIRECT_HOLDS){++g_directMachine.refusedHold;return 0;}
    if(!direct_scanout_status() || g_directStatus.flags || g_directStatus.armed || g_directStatus.queued ||
       (g_directStatus.front && !desktop_direct_holding(&g_directMachine,g_directStatus.front)))return 0;
    const struct BrookGpuClientScanoutPresent request={
        .version=BROOK_GPU_CLIENT_SCANOUT_VERSION,.width=layout->width,.height=layout->height,.stride=layout->stride*4u,
        .fourcc=BROOK_GPU_SCANOUT_FOURCC_XRGB8888,.tiling=(layout->flags&BROOK_GPU_WINDOW_LAYER_TILED_X)!=0,
        .window=id->window,.primeFd=offer->buffer,.providerSocket=g_gpuChannel.peer,.incarnation=id->incarnation,.offer=frame
    };
    g_directLastOffer=*id;
    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_CLIENT_SCANOUT_PRESENT,&request,0,0,0,0)){
        ++g_direct.rejected;
        return 0;
    }
    /* Slots and uniqueness were checked before kernel admission. */
    (void)desktop_direct_present(&g_directMachine,buffer,id->window,id->commit);
    offer->scanoutHeld=1;
    g_directPending.frame=frame;g_directPending.buffer=buffer;g_directSubmitNs=now;
    for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i)if(&g_gpuChannel.offers[i]!=offer)
        desktop_gpu_channel_unselect(&g_gpuChannel,&g_gpuChannel.offers[i],frame);
    return 1;
}
static void direct_scanout_repainted(void){
    if(!g_directMachine.fullDrawOwed)return;
    desktop_direct_full_drawn(&g_directMachine);
    g_directMachine.state=DESKTOP_DIRECT_COMPOSITING;
    g_directLeaveSince=0;
}
static void direct_scanout_drain(void){
    direct_scanout_leave();
    const uint64_t start=monotonic_ns();
    while(g_directMachine.held){
        (void)direct_scanout_poll();
        if(!g_directMachine.held)return;
        if(desktop_stop_drain_expired(start,monotonic_ns()))
            renderer_exit_for_restart("client_scanout_release_unknown",0);
        direct_scanout_leave();
        usleep(1000);
    }
}
static void context_init(struct RenderContext *ctx){
    memset(ctx,0,sizeof(*ctx));ctx->output=-1;ctx->batchOutput=-1;ctx->background.fd=-1;ctx->batchBackdrop.fd=-1;ctx->cursor.fd=-1;
    ctx->scanoutImage=-1;
    for(unsigned w=0;w<DESKTOP_SHADOW_WINDOWS+BROOK_DESKTOP_OVERLAY_MAX_SURFACES;++w)
        for(unsigned k=0;k<DESKTOP_SHADOW_PIECES;++k)ctx->shadow[w][k].source.fd=-1;
    for(unsigned i=0;i<BROOK_DESKTOP_OVERLAY_MAX_BANDS;++i)ctx->overlay[i].fd=-1;
    for(unsigned i=0;i<BROOK_DESKTOP_LAYER_LIMIT;++i){
        ctx->client[i].fd=-1;ctx->chrome[i].fd=-1;ctx->body[i].fd=-1;
    }
}

static void backdrop_stats_merge(struct BrookVkBackdropStats *total,struct BrookVkBackdropStats s){
    total->rebuilds+=s.rebuilds;total->reuses+=s.reuses;total->atlasNs+=s.atlasNs;
    total->glassNs+=s.glassNs;total->frameNs+=s.frameNs;total->shellNs+=s.shellNs;
    total->tileRebuilds+=s.tileRebuilds;total->tileReuses+=s.tileReuses;
    total->timedFrames+=s.timedFrames;total->atlasTimedFrames+=s.atlasTimedFrames;
    total->snowNs+=s.snowNs;total->snowTimedFrames+=s.snowTimedFrames;
    for(unsigned h=0;h<BROOK_VK_SNOW_HEADS;++h){
        total->snowHeadNs[h]+=s.snowHeadNs[h];total->snowHeadTimedFrames[h]+=s.snowHeadTimedFrames[h];
    }
}
static void context_close(int drm,struct RenderContext *ctx){
    backdrop_stats_merge(&g_backdropRetired,brook_vk_quad_pass_backdrop_stats(ctx->quad));
    if(ctx->quad && !brook_vk_quad_pass_destroy(ctx->quad)){
        fprintf(stderr,"DESKTOP_QUAD_DESTROY_UNCERTAIN resources retained\n");renderer_exit_for_restart("quad_destroy_uncertain",0);
    }
    free(ctx->plan);free(ctx->track);
    if(ctx->graphics && !brook_vk_graphics_pass_destroy(ctx->graphics)){
        fprintf(stderr,"DESKTOP_GRAPHICS_DESTROY_UNCERTAIN resources retained\n");renderer_exit_for_restart("graphics_destroy_uncertain",0);
    }
    if(ctx->renderer && !brook_vk_renderer_destroy(ctx->renderer)){
        fprintf(stderr,"DESKTOP_RENDERER_DESTROY_UNCERTAIN resources retained\n");renderer_exit_for_restart("renderer_destroy_uncertain",0);
    }
    if(ctx->batchRenderer && !brook_vk_renderer_destroy(ctx->batchRenderer)){
        fprintf(stderr,"DESKTOP_BATCH_DESTROY_UNCERTAIN resources retained\n");renderer_exit_for_restart("batch_destroy_uncertain",0);
    }
    free(ctx->batchScenes);source_close(drm,&ctx->batchBackdrop);
    if(ctx->batchOutput>=0)close(ctx->batchOutput);
    if(!ctx->scanoutCount && ctx->output>=0)close(ctx->output); /* ring images are process-wide */
    for(unsigned i=0;i<BROOK_DESKTOP_OVERLAY_MAX_BANDS;++i)source_close(drm,&ctx->overlay[i]);
    source_close(drm,&ctx->cursor);
    for(unsigned w=0;w<DESKTOP_SHADOW_WINDOWS+BROOK_DESKTOP_OVERLAY_MAX_SURFACES;++w)
        for(unsigned k=0;k<DESKTOP_SHADOW_PIECES;++k)source_close(drm,&ctx->shadow[w][k].source);
    source_close(drm,&ctx->background);
    for(unsigned i=0;i<BROOK_DESKTOP_LAYER_LIMIT;++i){
        source_close(drm,&ctx->chrome[i]);source_close(drm,&ctx->client[i]);source_close(drm,&ctx->body[i]);
    }
    context_init(ctx);
}
static int context_prepare(int drm,struct RenderContext *ctx,uint32_t width,uint32_t height,size_t words){
    if(ctx->renderer && ctx->width==width && ctx->height==height && (!ctx->scanoutCount || g_scanoutImages))return 0;
    /* The damage baseline describes the screen, not this context's
     * resources; keep it (identity and size are checked on use). */
    const struct DesktopDamageState baseline=ctx->damage;
    context_close(drm,ctx);ctx->damage=baseline;
    if(g_scanoutImages && !scanout_ring_open(width,height)){
        ctx->scanoutCount=g_ring.count;ctx->output=g_ringFds[0];ctx->outputBytes=g_ringBytes;
    }else if(g_nvGlass){
        struct Source output;
        if(nv_source_open(drm,(uint64_t)width*height*4,0,&output))return -1;
        ctx->output=output.fd;
        ctx->outputBytes=output.size;
        struct gem_close closeHandle={output.handle,0};
        if(ioctl(drm,IOC(9,sizeof(closeHandle)),&closeHandle)){context_close(drm,ctx);return -1;}
    }else{
    ctx->output=(int)syscall(BROOK_SYS_GPU_OUTPUT_ALLOC,(long)((uint64_t)width*height*4),0L,0L,0L,0L,0L);
    if(ctx->output<0)return -1;
    {const off_t size=lseek(ctx->output,0,SEEK_END);
     if(size<(off_t)((uint64_t)width*height*4) || lseek(ctx->output,0,SEEK_SET)!=0){context_close(drm,ctx);return -1;}
     ctx->outputBytes=(uint64_t)size;}
    }
    ctx->renderer=brook_vk_renderer_create_multi_output(words,0);
    if(ctx->renderer)g_vulkanCreated=1;
    else if(!g_vulkanCreated && ++g_vulkanCreateFailures>=DESKTOP_NO_VULKAN_ATTEMPTS){
        /* Never had a device: no usable ICD. Retrying recreates the instance
         * every frame (and floods stderr with driver warnings) forever. */
        fprintf(stderr,"DESKTOP_RENDERER_NO_VULKAN attempts=%u errno=%d: no usable Vulkan device; exiting\n",
                g_vulkanCreateFailures,errno);
        fflush(stderr);_exit(DESKTOP_NO_VULKAN);
    }
    ctx->plan=calloc(1,sizeof(*ctx->plan));ctx->track=calloc(1,sizeof(*ctx->track));
    if(!ctx->renderer || !ctx->plan || !ctx->track){context_close(drm,ctx);return -1;}
    if(g_quadMode && !getenv("BROOK_RENDER_GRAPHICS_SCENE")){
        VkPhysicalDevice physical;VkDevice device;VkQueue queue;uint32_t family;
        if(brook_vk_renderer_graphics_context(ctx->renderer,&physical,&device,&queue,&family)){
            ctx->quad=g_nvGlass?brook_vk_quad_pass_create_optimal_output(physical,device,queue,family):
                brook_vk_quad_pass_create(physical,device,queue,family);
            if(ctx->quad){
                VkPhysicalDeviceProperties deviceProperties;
                vkGetPhysicalDeviceProperties(physical,&deviceProperties);
                ctx->snowTier=deviceProperties.vendorID==0x10de && g_nvGlass?2:
                    deviceProperties.vendorID==0x8086?1:0;
                /* No snow resources at start: the frame path builds them the
                 * first time Snow is chosen (snow_enable_step). The capability
                 * means "draws snow when chosen", so the kill switch withholds it. */
                ctx->snowEnable=(struct DesktopSnowEnable){0};
                const int snowCapable=ctx->snowTier && g_snowRequested && !g_snowFailed;
                if(g_snowCapable!=snowCapable){
                    g_snowCapable=snowCapable;
                    renderer_report_capabilities(g_rendererCapsRequested==UINT32_MAX?0:g_rendererCapsRequested&~BROOK_DESKTOP_CAP_SNOW);
                }
            }
        }
        if(g_nvGlass && !ctx->quad){context_close(drm,ctx);errno=ENOTSUP;return -1;}
        if(g_nvRegionalDraw)brook_vk_quad_pass_enable_regional_output(ctx->quad);
        if(!ctx->quad)fprintf(stderr,"DESKTOP_QUAD_UNAVAILABLE compute fallback\n");
        else brook_vk_quad_pass_set_modifiers(ctx->quad,brook_vk_renderer_modifiers(ctx->renderer));
    }
    if(getenv("BROOK_RENDER_GRAPHICS_SCENE")){
        VkPhysicalDevice physical;VkDevice device;VkQueue queue;uint32_t family;
        if(brook_vk_renderer_graphics_context(ctx->renderer,&physical,&device,&queue,&family))
            ctx->graphics=brook_vk_graphics_pass_create(physical,device,queue,family);
        if(!ctx->graphics)fprintf(stderr,"DESKTOP_GRAPHICS_UNAVAILABLE compute fallback\n");
    }
    if(!g_nvGlass && (getenv("BROOK_RENDER_PARTIAL") || getenv("BROOK_RENDER_ASYNC_PARTIAL"))){
        ctx->batchScenes=calloc((size_t)BROOK_VK_MAX_TILES*BROOK_VK_TILE_STRIDE,sizeof(uint32_t));
        ctx->batchRenderer=brook_vk_renderer_create_batch_output(BROOK_VK_MAX_TILES,0);
        if(!ctx->batchScenes || !ctx->batchRenderer){context_close(drm,ctx);return -1;}
    }
    ctx->width=width;ctx->height=height;return 0;
}

static void source_close(int drm,struct Source *s){
    if(s->map && s->map!=MAP_FAILED)munmap(s->map,s->size);
    if(s->fd>=0)close(s->fd);
    if(s->handle){struct gem_close c={s->handle,0};(void)ioctl(drm,IOC(9,sizeof(c)),&c);}
    *s=(struct Source){.fd=-1};
}
static int nv_source_open(int drm,uint64_t size,int upload,struct Source *out){
    *out=(struct Source){.fd=-1};
    if(!size || size>BROOK_GPU_OUTPUT_MAX_BYTES){errno=EINVAL;return -1;}
    const uint32_t domain=upload?(NV_GEM_GART|NV_GEM_MAPPABLE):NV_GEM_VRAM;
    struct nv_gem_new gem={.info={.domain=domain,.size=size}};
    if(ioctl(drm,IOC(0x80,sizeof(gem)),&gem))return -1;
    out->handle=gem.info.handle;
    out->size=gem.info.size;
    if(out->size<size || gem.info.domain!=domain){errno=EIO;goto fail;}
    if(upload){
        out->map=mmap(NULL,out->size,PROT_READ|PROT_WRITE,MAP_SHARED,drm,(off_t)gem.info.map_handle);
        if(out->map==MAP_FAILED)goto fail;
    }
    struct prime prime={out->handle,O_CLOEXEC|O_RDWR,-1};
    if(ioctl(drm,IOC(0x2d,sizeof(prime)),&prime))goto fail;
    out->fd=prime.fd;
    static uint64_t serial;
    out->serial=++serial;
    return 0;
fail:
    {int error=errno;source_close(drm,out);errno=error;}
    return -1;
}
static int source_open(int drm,uint64_t size,struct Source *out){
    if(g_nvGlass)return nv_source_open(drm,size,1,out);
    *out=(struct Source){.fd=-1};
    if(!size || size>64ull*1024*1024)return -1;
    struct create gem={size,0,0};if(ioctl(drm,IOC(0x5b,sizeof(gem)),&gem))return -1;
    out->handle=gem.handle;out->size=gem.size;
    struct map_offset map={gem.handle,0,0,2,0};
    if(ioctl(drm,IOC(0x64,sizeof(map)),&map))goto fail;
    out->map=mmap(NULL,gem.size,PROT_READ|PROT_WRITE,MAP_SHARED,drm,(off_t)map.offset);
    if(out->map==MAP_FAILED)goto fail;
    struct prime prime={gem.handle,O_CLOEXEC|O_RDWR,-1};
    if(ioctl(drm,IOC(0x2d,sizeof(prime)),&prime))goto fail;
    static uint64_t serials;out->serial=++serials;
    out->fd=prime.fd;return 0;
fail: source_close(drm,out);return -1;
}
static uint64_t monotonic_ns(void);
static int source_ensure_owned(int drm,uint64_t size,struct Source *source,BrookVkQuadPass *quad){
    if(!size)return -1;
    if(!source->handle || desktop_source_should_resize(source->size,size,&source->smallUses)){
        if(g_nvGlass)brook_vk_quad_pass_forget_source(quad,source->fd);
        source_close(drm,source);
        if(source_open(drm,size,source))return -1;
    }
    if(quad && g_nvGlass)source->lastUseNs=monotonic_ns();
    return 0;
}
static int source_ensure(int drm,uint64_t size,struct Source *source){
    return source_ensure_owned(drm,size,source,NULL);
}
static void nv_trim_window_sources(int drm,struct RenderContext *ctx,uint64_t now){
    // This is the synchronous NV path. Every previously submitted draw
    // retired before we got here. Release both references to expired BOs.
    brook_vk_quad_pass_trim_shared(ctx->quad,g_nvImportCache?now:UINT64_MAX);
    for(unsigned i=0;i<BROOK_DESKTOP_LAYER_LIMIT;++i){
        if(desktop_source_idle(ctx->client[i].lastUseNs,now)){
            brook_vk_quad_pass_forget_source(ctx->quad,ctx->client[i].fd);
            source_close(drm,&ctx->client[i]);
            desktop_client_forget(&ctx->clientHeld[i]);
        }
        if(desktop_source_idle(ctx->chrome[i].lastUseNs,now)){
            brook_vk_quad_pass_forget_source(ctx->quad,ctx->chrome[i].fd);
            source_close(drm,&ctx->chrome[i]);
            desktop_chrome_forget(&ctx->chromeHeld[i]);
        }
    }
}
static int batch_output_ensure(struct RenderContext *ctx,uint64_t bytes){
    if(!bytes || bytes>BROOK_GPU_OUTPUT_MAX_BYTES)return -1;
    if(ctx->batchOutput>=0 && !desktop_source_should_resize(ctx->batchOutputBytes,bytes,&ctx->batchOutputSmallUses))return 0;
    if(ctx->batchOutput>=0)close(ctx->batchOutput);
    ctx->batchOutput=-1;ctx->batchOutputBytes=0;ctx->batchOutputSmallUses=0;
    int fd=(int)syscall(BROOK_SYS_GPU_OUTPUT_ALLOC,(long)bytes,0L,0L,0L,0L,0L);if(fd<0)return -1;
    off_t size=lseek(fd,0,SEEK_END);
    if(size<0 || (uint64_t)size<bytes || (size&3) || lseek(fd,0,SEEK_SET)!=0){close(fd);return -1;}
    ctx->batchOutput=fd;ctx->batchOutputBytes=(uint64_t)size;return 0;
}
/* Returns the generation of the captured content (0 if untracked) through
 * generation. Waits in the kernel for completion where supported. */
/* bands/opaque/keys: in, the held capture whose pixels are in output (an
 * unchanged band is not reread); out, the new capture. */
static int g_overlayRecords=2; /* 2: expanded records, 1: legacy, 0: unsupported */static unsigned long long g_overlayRecordCaptures;
static int capture_overlay(int drm,struct Source *output,uint32_t width,uint32_t height,
                           struct BrookDesktopOverlayBands *bands,uint32_t *opaque,uint64_t *keys,uint64_t *generation,
                           struct BrookDesktopOverlaySurfaces *records){
    const struct BrookDesktopOverlayBands held=*bands;uint64_t heldKeys[BROOK_DESKTOP_OVERLAY_MAX_BANDS];
    memcpy(heldKeys,keys,sizeof(heldKeys));memset(keys,0,sizeof(heldKeys));*opaque=0;
    uint64_t start=monotonic_ns(),ready=0,pollEnd=0;unsigned polls=0;*generation=0;
    long token=syscall(BROOK_SYS_DESKTOP_OVERLAY,0,0,0,0,g_overlayTracked==1?BROOK_DESKTOP_OVERLAY_NO_CURSOR:0,0);
    /* -2: refused before any state changed; the caller may keep its previous overlay. */
    if(token<=0){desktop_stats_overlay(&g_stats,0,0,0);return -2;}
    struct BrookDesktopOverlayInfo overlayInfo={{0},0};
    struct BrookDebugFrameInfo info={0};int result=-1,blocking=1;
    for(unsigned retry=0;retry<5000;++retry){
        ++polls;
        if(blocking){
            if(!syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_WAIT,token,&overlayInfo,sizeof(overlayInfo),100,0)){
                info=overlayInfo.frame;
                if(info.state!=1)break;
                if(retry>=50)break; /* about 5 s, as before */
                continue;
            }
            if(errno!=EINVAL)goto done;
            blocking=0; /* older kernel: short backoff polling */
        }
        if(syscall(BROOK_SYS_DESKTOP_OVERLAY,1,token,&info,sizeof(info),0,0))goto done;
        if(info.state!=1)break;
        usleep(1000);
    }
    pollEnd=monotonic_ns();
    if(info.state!=2 || info.width!=width || info.height!=height || info.stride!=width ||
       info.bytes!=(uint64_t)width*height*4)goto done;
    ready=monotonic_ns();
    memset(bands,0,sizeof(*bands));
    /* Op 9 adds per-band opacity and content keys; older kernels: op 4. */
    struct BrookDesktopOverlayBandsV2 v2;memset(&v2,0,sizeof(v2));
    uint64_t newKeys[BROOK_DESKTOP_OVERLAY_MAX_BANDS]={0};uint32_t newOpaque=0;
    if(!syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_BANDS_V2,token,&v2,sizeof(v2),0,0)){
        if(v2.reserved || v2.bands.count>BROOK_DESKTOP_OVERLAY_MAX_BANDS || (v2.opaque>>v2.bands.count))goto done;
        *bands=v2.bands;newOpaque=v2.opaque;memcpy(newKeys,v2.keys,sizeof(newKeys));
    }else if(errno!=EINVAL || syscall(BROOK_SYS_DESKTOP_OVERLAY,4,token,bands,sizeof(*bands),0,0))goto done;
    if(bands->reserved || bands->count>BROOK_DESKTOP_OVERLAY_MAX_BANDS)goto done;
    for(uint32_t i=0;i<bands->count;++i){
        const struct BrookDesktopOverlayBand *b=&bands->bands[i];
        if(!b->width || !b->height || b->x>=width || b->y>=height || b->width>width-b->x || b->height>height-b->y ||
           (i && b->y<bands->bands[i-1].y+bands->bands[i-1].height))goto done;
        /* The same keyed band is already in this context's buffer. */
        if(newKeys[i] && i<held.count && heldKeys[i]==newKeys[i] && held.bands[i].x==b->x && held.bands[i].y==b->y &&
           held.bands[i].width==b->width && held.bands[i].height==b->height && output[i].map){++g_overlayBandsKept;continue;}
        const uint64_t rowBytes=(uint64_t)b->width*4;
        if(source_ensure(drm,rowBytes*b->height,&output[i]))goto done;
        if(desktop_overlay_copy_band(token,i,output[i].map,width,height,b))goto done;
    }
    *opaque=newOpaque;memcpy(keys,newKeys,sizeof(newKeys));
    memset(records,0,sizeof(*records));
    if(g_overlayRecords==2){
        struct BrookDesktopOverlaySurfaces reply={0};
        if(!syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_SURFACES,token,&reply,sizeof(reply),0,0)){
            if(reply.count<=BROOK_DESKTOP_OVERLAY_MAX_SURFACES){*records=reply;++g_overlayRecordCaptures;}
        }else if(errno==EINVAL)g_overlayRecords=1;
    }
    if(g_overlayRecords==1){
        struct BrookDesktopOverlaySurfacesLegacy legacy={0};
        if(!syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_SURFACES,token,&legacy,sizeof(legacy),0,0)){
            if(legacy.count<=BROOK_DESKTOP_OVERLAY_LEGACY_SURFACES){
                records->count=legacy.count;
                memcpy(records->surfaces,legacy.surfaces,legacy.count*sizeof(legacy.surfaces[0]));
                ++g_overlayRecordCaptures;
            }
        }else if(errno==EINVAL)g_overlayRecords=0;
    }
    if(blocking && g_overlayTracked==1)*generation=overlayInfo.generation;
    result=0;
done: (void)syscall(BROOK_SYS_DESKTOP_OVERLAY,3,token,0,0,0,0);
    if(!pollEnd)pollEnd=monotonic_ns();
    desktop_stats_overlay(&g_stats,!result,polls,start && pollEnd>=start?pollEnd-start:0);
    if(getenv("BROOK_RENDER_TIMING") && ready>=start && start){uint64_t end=monotonic_ns();
        if(end>=ready)fprintf(stderr,"DESKTOP_OVERLAY_TIMING wait_ms=%lu copy_ms=%lu polls=%u bands=%u\n",
            (unsigned long)((ready-start)/1000000ull),(unsigned long)((end-ready)/1000000ull),polls,bands->count);}
    return result;
}
/* Kernel overlay generation (op 6), or 0 when untracked (older kernel). */
static uint64_t overlay_generation(void){
    if(!g_overlayTracked)return 0;
    long generation=syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_GENERATION,0,0,0,0,0);
    if(g_overlayTracked<0)g_overlayTracked=generation>0;
    return generation>0?(uint64_t)generation:0;
}
/* Buffered contexts, so one can adopt another's overlay capture. */
static struct RenderContext *g_contexts;static unsigned g_contextCount;
/* A capture re-renders the kernel overlay, and its content (the compositor
 * cadence graph) changes with every present, so capturing bumps the
 * generation. Two contexts that each recapture the generation the other one
 * produced would then damage the taskbar on every frame forever. Copy the
 * current generation's bands from the context that captured them instead
 * (CPU reads only; that context's GPU work merely samples them). */
static int overlay_adopt(int drm,struct RenderContext *ctx,uint64_t generation,uint32_t width,uint32_t height){
    for(unsigned k=0;k<g_contextCount;++k){const struct RenderContext *peer=&g_contexts[k];
        if(peer==ctx || !desktop_overlay_cache_valid(peer->overlayGeneration,peer->overlayWidth,peer->overlayHeight,generation,width,height))continue;
        const struct BrookDesktopOverlayBands *bands=&peer->overlayBands;
        if(bands->count>BROOK_DESKTOP_OVERLAY_MAX_BANDS)return 0;
        ctx->overlayGeneration=0;
        for(uint32_t i=0;i<bands->count;++i){const struct BrookDesktopOverlayBand *b=&bands->bands[i];
            const uint64_t bytes=(uint64_t)b->width*4*b->height;
            if(!peer->overlay[i].map || peer->overlay[i].size<bytes || source_ensure(drm,bytes,&ctx->overlay[i]))return 0;
            memcpy(ctx->overlay[i].map,peer->overlay[i].map,bytes);
        }
        ctx->overlayBands=*bands;ctx->overlayGeneration=generation;ctx->overlayWidth=width;ctx->overlayHeight=height;
        ctx->overlayOpaque=peer->overlayOpaque;memcpy(ctx->overlayKeys,peer->overlayKeys,sizeof(ctx->overlayKeys));
        ctx->overlaySurfaces=peer->overlaySurfaces;
        ++g_stats.pipeline.overlayAdopted;return 1;
    }
    return 0;
}
/* App-driven cadence: a changed overlay is recaptured at most every
 * DESKTOP_APP_OVERLAY_CAPTURE_NS (desktop_app_overlay_capture_due). Until
 * then the frame uses the newest complete capture of this output size that
 * any context holds (copied in when a peer's is newer, so pipelined
 * contexts never alternate between two captures). 1: reuse, 0: capture. */
static uint64_t g_lastOverlayCaptureNs;
static int overlay_capture_deferred(int drm,struct RenderContext *ctx,uint32_t width,uint32_t height){
    const struct RenderContext *best=ctx->overlayGeneration && ctx->overlayWidth==width && ctx->overlayHeight==height?ctx:NULL;
    for(unsigned k=0;k<g_contextCount;++k){const struct RenderContext *peer=&g_contexts[k];
        if(peer==ctx || !peer->overlayGeneration || peer->overlayWidth!=width || peer->overlayHeight!=height)continue;
        if(!best || peer->overlayGeneration>best->overlayGeneration)best=peer;}
    if(!desktop_app_overlay_capture_due(g_app.app && g_app.dominant,best!=NULL,g_lastOverlayCaptureNs,monotonic_ns(),
                                        DESKTOP_APP_OVERLAY_CAPTURE_NS)){
        if(best!=ctx && !overlay_adopt(drm,ctx,best->overlayGeneration,width,height))return 0;
        ++g_app.overlayCaptureSkips;return 1;
    }
    return 0;
}
/* Copies a smaller record's header into g_cursorInfo. */
#define OVERLAY_CURSOR_HEADER(record) do{ \
        g_cursorInfo.visible=(record).visible;g_cursorInfo.width=(record).width; \
        g_cursorInfo.height=(record).height;g_cursorInfo.stride=(record).stride; \
        g_cursorInfo.x=(record).x;g_cursorInfo.y=(record).y;g_cursorInfo.serial=(record).serial; \
    }while(0)
/* Pointer layer state; prefer the whole-frame record (room for the locator
 * ring at the largest cursor), with fallbacks for older kernels. */
static int overlay_cursor(int drm,struct RenderContext *ctx,struct DesktopOverlayCursorState *state,uint64_t *epoch){
    *epoch=0;
    *state=(struct DesktopOverlayCursorState){0};
    if(g_overlayTracked!=1)return 0;
    const uint64_t known=ctx->cursor.handle?ctx->cursorSerial:0;
    long result=syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_CURSOR,0,&g_cursorInfo,sizeof(g_cursorInfo),known,BROOK_DESKTOP_CURSOR_PLANE_V3);
    const uint32_t *pixels=g_cursorInfo.pixels;
    uint32_t limit=BROOK_DESKTOP_CURSOR_FRAME_MAX;
    if(result<0 && errno==EINVAL){
        result=syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_CURSOR,0,&g_cursorLarge,sizeof(g_cursorLarge),known,BROOK_DESKTOP_CURSOR_PLANE_V3);
        OVERLAY_CURSOR_HEADER(g_cursorLarge);
        pixels=g_cursorLarge.pixels;limit=BROOK_DESKTOP_CURSOR_LARGE_MAX;
    }
    if(result<0 && errno==EINVAL){
        result=syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_CURSOR,0,&g_cursorLegacy,sizeof(g_cursorLegacy),known,BROOK_DESKTOP_CURSOR_PLANE_V3);
        if(result<0 && errno==EINVAL)
            result=syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_CURSOR,0,&g_cursorLegacy,sizeof(g_cursorLegacy),known,0);
        OVERLAY_CURSOR_HEADER(g_cursorLegacy);
        pixels=g_cursorLegacy.pixels;limit=BROOK_DESKTOP_CURSOR_MAX;
    }
    if(result<0)return -1;
    *epoch=(uint64_t)result;
    const struct BrookDesktopOverlayCursorFrame *c=&g_cursorInfo;
    if(!c->visible || !c->width || !c->height || c->width>limit || c->height>limit || c->stride!=limit)return 0;
    if(!ctx->cursor.handle || c->serial!=known){
        const size_t bytes=(size_t)c->stride*c->height*sizeof(*pixels);
        if(source_ensure(drm,bytes,&ctx->cursor))return -1;
        memcpy(ctx->cursor.map,pixels,bytes);ctx->cursorSerial=c->serial;
    }
    *state=(struct DesktopOverlayCursorState){1,c->width,c->height,c->x,c->y,c->serial,c->stride};
    return 0;
}
static void cursor_presented(uint64_t epoch){
    if(epoch)(void)syscall(BROOK_SYS_DESKTOP_OVERLAY,BROOK_DESKTOP_OVERLAY_CURSOR_PRESENTED,0,0,0,epoch,0);
}
static void desktop_glass_shell(struct QuadBackdrop *blur,const struct BrookDesktopOverlaySurfaces *records,
                                const struct BrookVkSceneLayer *band,unsigned slot,unsigned below)
{
    const struct QuadRect clip={band->x,band->y,band->x+(int32_t)band->width,band->y+(int32_t)band->height};
    for(unsigned i=0;i<records->count && i<sizeof(records->surfaces)/sizeof(records->surfaces[0]);++i){
        const struct BrookDesktopSurface *s=&records->surfaces[i];
        if(!desktop_surface_valid(s) || s->material!=BROOK_DESKTOP_MATERIAL_GLASS)continue;
        const struct QuadRect rect={s->x,s->y,s->x+(int32_t)s->width,s->y+(int32_t)s->height};
        quad_backdrop_add(blur,quad_rect_intersect(rect,clip),slot,below,s->level);
    }
}

static int push(uint32_t *scene,unsigned *count,struct BrookVkExternalSource *sources,
                const struct Source *source,const struct BrookVkSceneLayer *layer){
    if(*count>=BROOK_VK_MAX_LAYERS || source->fd<0)return -1;
    sources[*count]=(struct BrookVkExternalSource){source->fd,source->size/4,-1};
    memcpy(scene+BROOK_VK_SCENE_HEADER+(*count)*BROOK_VK_LAYER_WORDS,layer,sizeof(*layer));++*count;return 0;
}
static int push_shadow(int drm,struct RenderContext *ctx,unsigned slot,const struct BrookDesktopSurface *surface,
                       const struct BrookVkSceneLayer *pieces,unsigned pieceCount,uint32_t *scene,unsigned *count,
                       struct BrookVkExternalSource *sources,struct QuadBackdrop *blur,uint64_t *keys,unsigned chromeClass){
    const uint32_t tile=brook_chrome_shadow_tile_y(surface->shadow,surface->flags);
    const size_t bytes=BROOK_CHROME_SHADOW_SIZE*BROOK_CHROME_SHADOW_SIZE*sizeof(uint32_t);
    for(unsigned k=0;k<pieceCount;++k){
        struct Source *source=&ctx->shadow[slot][k].source;
        if(source_ensure(drm,bytes,source) || *count>=BROOK_VK_MAX_LAYERS)return -1;
        if(ctx->shadow[slot][k].serial!=source->serial || ctx->shadow[slot][k].tile!=tile){
            memcpy(source->map,desktop_shadow_tile(surface),bytes);
            ctx->shadow[slot][k].serial=source->serial;
            ctx->shadow[slot][k].tile=tile;
        }
        blur->chromeClass[*count]=chromeClass;
        keys[*count]=tile;
        if(push(scene,count,sources,source,&pieces[k]))return -1;
    }
    ++g_surfaceStats.shadows;
    g_surfaceStats.shadowLayers+=pieceCount;
    return 0;
}

// Returns 0 for a presented frame, -1 for a safe retry, and never returns if
// GPU completion is uncertain: the retained process allows OS fallback while
// preserving all userspace resources until device recovery.
static uint64_t monotonic_ns(void){struct timespec t={0};return clock_gettime(CLOCK_MONOTONIC,&t)?0:(uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;}
static void stats_wait_end(enum DesktopStatsWait kind,uint64_t start){
    const int saved=errno;
    desktop_stats_span(&g_stats.waits[kind],start,monotonic_ns());
    errno=saved;
}
static void stats_sleep(enum DesktopStatsWait kind,unsigned usec){
    const uint64_t start=monotonic_ns();
    usleep(usec);
    stats_wait_end(kind,start);
}
struct PendingDesktopFence {long ticket;BrookVkRenderer **renderer;long observed;int observeErrno;long released;int releaseErrno;};
static long pending_observe(void *p){struct PendingDesktopFence *f=p;
    f->observed=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_OBSERVE,f->ticket,0,0,0,0);
    f->observeErrno=f->observed<0?errno:0;return f->observed;}
static int pending_retire(void *p){struct PendingDesktopFence *f=p;return brook_vk_renderer_retire_timeout(f->renderer);}
static long pending_release(void *p){struct PendingDesktopFence *f=p;
    f->released=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RELEASE,f->ticket,0,0,0,0);
    f->releaseErrno=f->released<0?errno:0;return f->released;}
struct BlockedRecovery {long ticket,begin,status,abort;};
static long blocked_call(unsigned op,long arg){long r=syscall(BROOK_SYS_GPU_HANDOFF_CTL,op,arg,0,0,0,0);return r<0?-errno:r;}
static long blocked_begin(void *p){struct BlockedRecovery *r=p;return r->begin=blocked_call(BROOK_GPU_HANDOFF_RECOVERY_BEGIN,r->ticket);}
static long blocked_status(void *p){struct BlockedRecovery *r=p;return r->status=blocked_call(BROOK_GPU_HANDOFF_RECOVERY_STATUS,0);}
static long blocked_abort(void *p){struct BlockedRecovery *r=p;return r->abort=blocked_call(BROOK_GPU_HANDOFF_RECOVERY_ABORT,0);}
static void blocked_wait(void *p){(void)p;usleep(250000);}
static int arm_test_block(long ticket){
    const char *marker=getenv("BROOK_RENDER_TEST_BLOCKED_FENCE");
    if(!marker || !*marker || !access(marker,F_OK))return 0;
    if(errno!=ENOENT || syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_TEST_BLOCK_NEXT,ticket,0,0,0,0))return -1;
    const int fd=open(marker,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);if(fd<0)return -1;
    close(fd);fprintf(stderr,"DESKTOP_TEST_BLOCKED_FENCE_ARMED\n");return 1;
}
/* Reserve a handoff ticket for output, dependent on the last accepted
 * ticket when baseline is nonzero. A queued present of the in-flight frame
 * may have been accepted after this frame chose its baseline; the carried
 * damage covers that frame too, so it is an equally valid baseline. */
static long reserve_output(int output,uint64_t baseline,const struct PipelineBase *pipe,int *rebased){
    long ticket=syscall(BROOK_SYS_GPU_HANDOFF_CTL,baseline?BROOK_GPU_HANDOFF_RESERVE_DEPENDENT:BROOK_GPU_HANDOFF_RESERVE,output,(long)baseline,0,0,0);
    if(ticket<=0 && baseline && errno==ESTALE && pipe && pipe->rebase>0 && (uint64_t)pipe->rebase!=baseline){
        ticket=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RESERVE_DEPENDENT,output,pipe->rebase,0,0,0);
        if(ticket>0){++g_stats.pipeline.rebased;*rebased=1;}
    }
    /* Nothing in flight: a plain reservation is equivalent (the session is
     * idle), so never let a baseline disagreement stall the renderer. */
    if(ticket<=0 && baseline && errno==ESTALE && pipe && !pipe->carry)
        ticket=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RESERVE,output,0,0,0,0);
    return ticket;
}
/* A transient refusal after the free-mask query is another deferred frame.
 * Retry with fresh state instead of falling through to a different target. */
static int scanout_reserve_wait(int image){
    if(image<0 || (errno!=EBUSY && errno!=EAGAIN))return -1;
    ++g_scanoutWaits;
    g_appWakeNs=monotonic_ns()+2000000ull;
    return 2;
}
/* Returns 0 for a presented frame, 1 for a submitted asynchronous frame,
 * 2 when nothing changed since the displayed frame (no GPU work; poll
 * again later) and -1 for a safe retry. quiescent: no other frame is in
 * flight, so the displayed frame is the baseline for change tracking.
 * pipe (pipelined admission only): the baseline to compare with instead. */
/* A layered offer occupies several scene slots; it is still sampled when
 * any of them is used. */
static int desktop_offer_slot_used(struct DesktopGpuOffer *const *offers,const uint8_t *used,unsigned count,const struct DesktopGpuOffer *o){
    for(unsigned i=0;i<count;++i)if(offers[i]==o && used[i])return 1;
    return 0;
}
/* used[], with every slot of a layered offer marked used when any is. */
static const uint8_t *desktop_offer_used_merge(struct DesktopGpuOffer *const *offers,const uint8_t *used,unsigned count,uint8_t *out){
    for(unsigned i=0;i<count;++i)out[i]=used[i] || (offers[i] && desktop_offer_slot_used(offers,used,count,offers[i]));
    return out;
}
static void desktop_nv_report_occlusion(const uint32_t *scene,const struct QuadRect *holes,
    struct DesktopGpuOffer *const *offers,const uint8_t *sampled,unsigned count,unsigned blurTiles,
    const struct DesktopGpuOffer *direct,uint64_t frame){
    // Any backdrop tile can depend on a layer outside this frame's damage.
    if(!g_nvOccludedThrottle || !g_quadOcclusion || blurTiles)return;
    struct brook_outputs_header header={0};
    struct brook_output_desc output[BROOK_OUTPUTS_MAX];
    struct QuadRect rects[BROOK_OUTPUTS_MAX];
    const long reported=brook_wm_get_outputs(&header,output,BROOK_OUTPUTS_MAX);
    if(reported<=0 || reported>BROOK_OUTPUTS_MAX)return;
    unsigned n=0;
    for(long i=0;i<reported;++i){
        const struct brook_output_desc *o=&output[i];
        if(!(o->flags&BROOK_OUTPUT_ENABLED))continue;
        const int64_t right=(int64_t)o->x+o->width,bottom=(int64_t)o->y+o->height;
        if(right>INT32_MAX || bottom>INT32_MAX)return;
        rects[n++]=(struct QuadRect){o->x,o->y,(int32_t)right,(int32_t)bottom};
    }
    uint8_t visible[BROOK_VK_MAX_LAYERS]={0};
    for(unsigned i=0;i<count;++i)
        if(offers[i])visible[i]=offers[i]==direct || (sampled && sampled[i]) ||
                               !quad_layer_fully_covered(scene,holes,i,rects,n);
    for(unsigned i=0;i<count;++i)
        if(offers[i] && !visible[i] && !desktop_offer_slot_used(offers,visible,count,offers[i]))
            g_nvOccludedOffers+=desktop_gpu_channel_occluded(&g_gpuChannel,offers[i],frame);
}
/* Match the body descriptor to the actual captured client layer, which can
 * have changed since the earlier query. Do not reuse a material past a remap. */
static unsigned client_body_row(const struct BrookDesktopBodies *bodies,const struct BrookDesktopLayer *layer)
{
    for(unsigned i=0;i<bodies->count;++i){
        const struct BrookDesktopBody *b=&bodies->bodies[i];
        if(b->window!=layer->window)continue;
        if(b->incarnation==layer->incarnation && b->generation==layer->generation &&
           b->x==layer->clientX && b->y==layer->clientY &&
           b->width==layer->clientWidth && b->height==layer->clientHeight &&
           (b->flags&BROOK_GLASS_BODY_MATERIAL) && brook_glass_body_flags_valid(b->flags))
            return i+1;
        break;
    }
    return 0;
}

static void client_bodies_presented(struct BrookDesktopBodies *bodies,int quad)
{
    if(!bodies->count)return;
    const int saved=errno;
    if(!quad)bodies->admitted=0;
    if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_BODIES_APPLIED,bodies,sizeof(*bodies),0,0,0))
        ++g_bodyStats.stale;
    else {
        const unsigned admitted=(unsigned)__builtin_popcount(bodies->admitted);
        g_bodyStats.requested+=bodies->count;
        g_bodyStats.admitted+=admitted;
        g_bodyStats.fallback+=bodies->count-admitted;
    }
    errno=saved;
}

static int render_frame(int drm,struct RenderContext *ctx,uint32_t *visible,uint64_t *presentedNs,struct PendingDesktopFrame *pending,
                        int asyncPartial,uint64_t baselineTicket,int quiescent,const struct PipelineBase *pipe){
    const uint64_t statsCpuStart=frame_thread_cpu_ns();
    const struct DesktopTrackState *trackBase=pipe?pipe->track:g_trackDisplayed;
    const struct DesktopOverlayFrameState *overlayBase=pipe?pipe->overlay:&g_overlayDisplayed;
    int carried=0;
    const int traceEnabled=getenv("BROOK_RENDER_TIMELINE")!=NULL;
    const uint64_t traceStart=traceEnabled?monotonic_ns():0;
    nv_direct_poll();
    struct BrookGpuNvNeutralQuery refresh={0};
    const long refreshType=g_nvNeutralSupported?
        syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_NEUTRAL_QUERY,&refresh,0,0,0,0):0;
    if(refreshType<0)refresh=(struct BrookGpuNvNeutralQuery){0};
    g_gpuChannel.blockAccept=g_directMachine.held!=0 || g_nvDirectHeld;
    desktop_gpu_channel_poll(&g_gpuChannel);
    if(g_directMachine.held && g_gpuChannel.peer<0)direct_scanout_leave();
    const uint64_t traceChannel=traceEnabled?monotonic_ns():0;
    const uint64_t frame=desktop_gpu_channel_begin_frame(&g_gpuChannel);if(!frame)return -1;
    uint64_t timing[6]={traceEnabled?traceStart:monotonic_ns(),0,0,0,0,0},presentStartNs=0,chromeEndNs=0,traceQuery=0;
    struct Source *client=ctx->client,*chrome=ctx->chrome;
    struct Source *background=&ctx->background,*overlay=ctx->overlay;
    struct BrookDesktopLayers layers={.version=BROOK_DESKTOP_LAYERS_VERSION};
    struct BrookDesktopLayers backdrop={.version=BROOK_DESKTOP_LAYERS_VERSION};
    struct BrookDesktopBodies bodies={.version=BROOK_DESKTOP_BODIES_VERSION};
    struct BrookVkExternalSource sources[BROOK_VK_MAX_LAYERS];
    uint64_t sourceModifier[BROOK_VK_MAX_LAYERS]={0};
    /* Tiled offers only for frames the quad pass draws (see g_desktopGpuTiledOk). NV Glass
     * always draws with the quad pass; its frames are synchronous, so there is no pending
     * frame object. That is where an NVIDIA block-linear client buffer is sampled in place. */
    g_desktopGpuTiledOk=(pending || g_nvGlass) && ctx->quad && brook_vk_renderer_modifiers(ctx->renderer) && !getenv("BROOK_RENDER_TEST_BLOCKED_FENCE");
    uint8_t directSource[BROOK_VK_MAX_LAYERS]={0};
    struct DesktopGpuOffer *directOffer[BROOK_VK_MAX_LAYERS]={0};uint8_t mergedUsed[BROOK_VK_MAX_LAYERS]={0};
    struct DesktopGpuOffer *preselected[BROOK_DESKTOP_LAYER_LIMIT]={0};uint32_t skipMask=0,keepMask=0,keptMask=0;
    /* hiddenMask: drawn only from a direct GPU offer, never from the client
     * buffer (occluded by the kernel, or dropped; dropMask is in skipMask). */
    uint32_t dropMask=0,hiddenMask=0;
    struct AsyncWindowSource frameSources[BROOK_DESKTOP_LAYER_LIMIT]={{0}};
    unsigned clientSourceIndex[BROOK_DESKTOP_LAYER_LIMIT]={0};
    uint64_t traceReceived=0,traceIncarnation=0,traceCommit=0,traceSubmitStart=0;uint32_t traceWindow=0;
    uint32_t scene[SCENE_HEADER]={0};long ticket=-1;int result=-1,attemptPartial=0,savedErrno=0,presentFailed=0;unsigned frameDirect=0;const char *stage="query";
    const char *deferReason=NULL;
    uint64_t rainFrame=0,snowFrame=0;
    const struct SnowPassFrame *snowPlan=NULL;
    unsigned snowHeads=0;
    unsigned snowAfter[BROOK_DESKTOP_LAYER_LIMIT]={0};
    int rainVisible=0,quadUsed=0;
    uint64_t statsSubmitStart=0,statsGpuNs=0,statsFenceCpuNs=0;
    int statsGpuValid=0;
    struct DesktopGpuOffer *layerOffer[BROOK_DESKTOP_LAYER_LIMIT]={0};
    int fullscreenObserved=0, fullscreenCopied=0, fullscreenScanned=0, fullscreenLatchDeferred=0, fullscreenLayer=-1;
    /* Light present: the game head was copied and only siblingDraw is composed
     * (presented with FULLSCREEN_COPY_SIBLING, skipping lightOutput). */
    int lightSiblingDraw=0;uint32_t lightOutput=0,lightWindow=0;uint64_t lightIncarnation=0;
    enum DesktopDirectReason fullscreenReason=DESKTOP_DIRECT_PREPARE;
    struct DesktopDamageSet siblingDraw={0};
    struct DesktopFullscreenSource fullscreenSource={0};

    g_appWakeNs=0;
    long queried=g_bodyProtocol?syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_LAYERS_QUERY_SCENE,&layers,sizeof(layers),0,0,0):-1;
    if(g_bodyProtocol && queried && errno==EINVAL)g_bodyProtocol=0;
    if(!g_bodyProtocol)queried=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_LAYERS_QUERY,&layers,sizeof(layers),0,0,0);
    if(queried || layers.count>BROOK_DESKTOP_LAYER_LIMIT ||
       syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_BACKDROP_QUERY,&backdrop,sizeof(backdrop),0,0,0))goto done;
    if(layers.reserved&BROOK_DESKTOP_BODY_PRESENT){
        bodies.scene=layers.reserved&~BROOK_DESKTOP_BODY_PRESENT;
        if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_BODIES_QUERY,&bodies,sizeof(bodies),0,0,0) ||
           bodies.count>BROOK_DESKTOP_LAYER_LIMIT){++g_bodyStats.stale;goto done;}
    }
    layers.reserved=0;
    uint32_t width=backdrop.layers[0].width,height=backdrop.layers[0].height;
    if(g_nvGlass ? !BrookGpuNvGlassFrameFits(width,height) :
       (!width || !height || width>4096 || height>2160 ||
        (uint64_t)width*height*4>BROOK_GPU_OUTPUT_MAX_BYTES)){errno=ENOTSUP;goto done;}
    /* Surface records (layers ABI v2): EINVAL from an older kernel turns
     * them off for good; any other failure leaves this frame without. */
    g_frameSurfaces.count=0;
    if(g_surfaceRecords){
        /* Surfaces v3 also carries the system load (rain); an older kernel
         * refuses v3 with EINVAL: ask v2 from then on. */
        static struct BrookDesktopSurfaces reply;memset(&reply,0,sizeof(reply));reply.version=g_surfacesVersion;
        long queried=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_SURFACES_QUERY,&reply,sizeof(reply),0,0,0);
        if(queried && errno==EINVAL && g_surfacesVersion!=BROOK_DESKTOP_SURFACES_VERSION){
            g_surfacesVersion=BROOK_DESKTOP_SURFACES_VERSION;
            memset(&reply,0,sizeof(reply));reply.version=g_surfacesVersion;
            queried=syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_SURFACES_QUERY,&reply,sizeof(reply),0,0,0);
        }
        if(!queried){
            desktop_surface_set_from(&g_frameSurfaces,&reply);++g_surfaceStats.queries;
            if(g_rain.enabled && reply.version==BROOK_DESKTOP_SURFACES_VERSION_LOAD)
                glass_rain_feed(&g_rain,monotonic_ns(),reply.reserved);
            else glass_rain_feed(&g_rain,monotonic_ns(),0);
        }
        else {
            if(errno==EINVAL)g_surfaceRecords=0;
            glass_rain_feed(&g_rain,monotonic_ns(),0);
        }
    }
    const size_t words=SCENE_HEADER;
    if(context_prepare(drm,ctx,width,height,words))goto done;
    if(g_backdropBlur && !g_backdropUnavailable && (pending || g_nvGlass) && g_surfaceRecords &&
       !getenv("BROOK_RENDER_TEST_BLOCKED_FENCE")){
        if(brook_vk_quad_pass_enable_backdrop(ctx->quad))
            renderer_report_capabilities(BROOK_DESKTOP_CAP_BACKDROP_BLUR |
                (g_rain.enabled?BROOK_DESKTOP_CAP_GLASS_FRAME_EDGES:0) |
                (g_bodyProtocol?BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY:0));
        else disable_backdrop();
    }
    if(traceEnabled)traceQuery=monotonic_ns();
    struct DesktopTrackState *track=ctx->track;int trackOk=g_trackDamage;
    track->valid=0;track->count=0;track->width=width;track->height=height;
    /* Output rectangles a scene layer leaves unchanged (chrome interiors). */
    struct QuadRect holes[BROOK_VK_MAX_LAYERS];memset(holes,0,sizeof(holes));
    scene[0]=width;scene[1]=height;
    struct QuadBackdrop blur={0};
    struct DesktopGlassFrameEdges frameEdges={.count=0};
    struct QuadBackdropTile bodyTiles[BROOK_DESKTOP_LAYER_LIMIT];
    unsigned bodyCount=0;
    uint64_t bodyKey=0;
    struct DesktopGlassFrameEdges *edges=(g_rendererCapsAccepted&BROOK_DESKTOP_CAP_GLASS_FRAME_EDGES)?
        &frameEdges:NULL;
    uint64_t blurKeys[BROOK_VK_MAX_LAYERS]={0};
    const int blurEnabled=(g_rendererCapsAccepted&BROOK_DESKTOP_CAP_BACKDROP_BLUR) && (pending || g_nvGlass) && ctx->quad;
    track->glassKey=track->shellShadowKey=track->rainKey=0;
    track->glassDamage=track->bodyDamage=track->rainDamage=track->snowFootprint=(struct DesktopDamageSet){0};
    track->shellShadowDamage=(struct DesktopDamageSet){0};
    const int sharedOk=pending && ctx->quad && !getenv("BROOK_RENDER_TEST_BLOCKED_FENCE") && monotonic_ns()>=g_sharedLayersHoldNs;
    int sharedUsed=0;unsigned shadowWindows=0;
    for(unsigned i=0;i<layers.count;++i){
        if(getenv("BROOK_RENDER_SELECTIVE_CAPTURE")){
            struct BrookVkSceneLayer candidate;
            preselected[i]=desktop_gpu_channel_select(&g_gpuChannel,&layers.layers[i],width,height,&candidate,frame);
            if(preselected[i]){skipMask|=1u<<i;layers.layers[i].pixels=layers.layers[i].capacity=0;continue;}
        }
        if(source_ensure_owned(drm,layers.layers[i].bytes,&client[i],ctx->quad)){
            /* Degrade rather than stall: no buffer for this window this frame. */
            desktop_client_forget(&ctx->clientHeld[i]);
            dropMask|=1u<<i;skipMask|=1u<<i;layers.layers[i].pixels=layers.layers[i].capacity=0;continue;
        }
        if(g_clientKeep && desktop_client_can_keep(&ctx->clientHeld[i],&layers.layers[i],client[i].serial)){
            keepMask|=1u<<i;desktop_client_keep_request(&ctx->clientHeld[i],&layers.layers[i]);
        }else desktop_client_forget(&ctx->clientHeld[i]);
        layers.layers[i].pixels=(uintptr_t)client[i].map;layers.layers[i].capacity=client[i].size;
    }
    stage="client_capture";
    {
        long legacyOp=skipMask?BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE:BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED;
        struct BrookDesktopLayers request=layers;
        long captureResult=-1;
        for(;;){
            const long cull=g_clientKeep && g_cullOccluded?BROOK_DESKTOP_LAYERS_CULL_OCCLUDED:0;
            captureResult=syscall(BROOK_SYS_DESKTOP_LAYERS,g_clientKeep?BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP:legacyOp,
                                  &layers,sizeof(layers),skipMask,g_clientKeep?keepMask:0,cull);
            if(captureResult && cull && !g_cullAccepted && errno==EINVAL){
                /* Older kernel: no occlusion culling. Off for good. */
                g_cullOccluded=0;layers=request;continue;
            }
            if(captureResult && g_clientKeep && !g_clientKeepAccepted && errno==EINVAL){
                /* Older kernel: no client keep. Fall back for good. */
                g_clientKeep=0;keepMask=0;layers=request;
                for(unsigned i=0;i<layers.count;++i)desktop_client_forget(&ctx->clientHeld[i]);
                continue;
            }
            if(captureResult && errno==E2BIG){
                /* More than the kernel will copy at once: degrade by leaving
                 * the lowest window still being copied undrawn this frame,
                 * then retry; never repeat the same request. */
                unsigned victim=layers.count;
                for(unsigned i=0;i<layers.count && victim==layers.count;++i)if(!(skipMask&(1u<<i)))victim=i;
                if(victim==layers.count)break;
                layers=request;desktop_client_forget(&ctx->clientHeld[victim]);
                dropMask|=1u<<victim;skipMask|=1u<<victim;keepMask&=~(1u<<victim);
                layers.layers[victim].pixels=layers.layers[victim].capacity=0;request=layers;
                legacyOp=BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE;
                continue;
            }
            break;
        }
        if(captureResult){
            /* A failed copy may have partly overwritten held buffers. */
            for(unsigned i=0;i<BROOK_DESKTOP_LAYER_LIMIT;++i)desktop_client_forget(&ctx->clientHeld[i]);
            goto done;
        }
        if(g_clientKeep)g_clientKeepAccepted=1;
        if(g_clientKeep && g_cullOccluded)g_cullAccepted=1;
        if(dropMask){
            g_clientStats.dropped+=(unsigned long long)__builtin_popcount(dropMask);++g_clientStats.dropFrames;
            static unsigned logged;
            if(logged<8 || g_clientStats.dropFrames%1000==0){++logged;fprintf(stderr,"DESKTOP_LAYER_DROP mask=0x%x count=%u frames=%llu\n",
                dropMask,layers.count,g_clientStats.dropFrames);}
        }
        hiddenMask=dropMask;
        for(unsigned i=0;i<layers.count;++i){
            if(skipMask&(1u<<i))continue;
            struct BrookDesktopLayer *l=&layers.layers[i];
            if(l->flags&BROOK_DESKTOP_LAYER_OCCLUDED){
                /* Not copied: the buffer is stale and must not be kept. */
                l->flags&=~BROOK_DESKTOP_LAYER_OCCLUDED;hiddenMask|=1u<<i;++g_clientStats.occluded;
                desktop_client_forget(&ctx->clientHeld[i]);continue;
            }
            if(l->flags&BROOK_DESKTOP_LAYER_KEPT){
                l->flags&=~BROOK_DESKTOP_LAYER_KEPT;keptMask|=1u<<i;++g_clientStats.keeps;g_clientStats.bytesKept+=l->bytes;
            }else{
                if(keepMask&(1u<<i))++g_clientStats.keepMisses;
                if(g_nvGlass && ++client[i].snapshotVersion==0)client[i].snapshotVersion=1;
                ++g_clientStats.captures;g_clientStats.bytesCopied+=l->bytes;
                if(g_clientKeep)desktop_client_hold(&ctx->clientHeld[i],l,client[i].serial);
            }
        }
    }
    for(unsigned i=0;i<layers.count;++i)desktop_gpu_channel_unselect(&g_gpuChannel,preselected[i],frame);
    timing[1]=monotonic_ns();
    struct BackdropIdentity identity={backdrop.layers[0].incarnation,backdrop.layers[0].generation,
        backdrop.layers[0].bytes,backdrop.layers[0].width,backdrop.layers[0].height};
    const uint64_t neutral=refresh.display==identity.display && !g_nvDirectReplacement?
        refresh.generation:0;
    const bool protectedRefresh=refreshType==BROOK_GPU_NV_PRESENT_PROTECTED_REFRESH &&
        refresh.display==identity.display && !g_nvDirectReplacement;
    stage="backdrop_capture";
    const int reuseBackdrop=backdrop_cache_matches(ctx->backdropIdentity,identity,background->size,background->handle!=0);
    if(!reuseBackdrop){
        ctx->backdropIdentity=(struct BackdropIdentity){0};
        // Its cached optimal image is immutable. A new wallpaper or layout
        // needs a new upload BO and therefore a new cache identity.
        if(g_nvGlass)source_close(drm,background);
        if(source_ensure(drm,backdrop.layers[0].bytes,background))goto done;
        backdrop.layers[0].pixels=(uintptr_t)background->map;backdrop.layers[0].capacity=background->size;
        if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE,&backdrop,sizeof(backdrop),0,0,0))goto done;
        ctx->backdropIdentity=identity;
    }
    track->display=identity.display;track->backdrop=identity.generation;
    timing[2]=monotonic_ns();
    stage="chrome_capture";
    unsigned count=0;uint64_t clientBytes=0,chromeBytes=0;
    struct DesktopDamageSet footprint={0};
    struct BrookVkSceneLayer base={0,width,width,height,0,0,width,height,0,0,width,height,0,0,width,height,255};
    if(push(scene,&count,sources,background,&base))goto done;
    blurKeys[0]=quad_backdrop_mix(identity.display,identity.generation);
    for(unsigned i=0;i<layers.count;++i){
        struct BrookDesktopLayer *l=&layers.layers[i];
        // Unsupported external GPU windows and glass still fail safely.
        struct BrookVkSceneLayer content;
        if(!desktop_content_layer(l,width,height,&content))goto done;
        desktop_damage_add(&footprint,(struct DesktopDamageRect){
            content.x,content.y,(int64_t)content.x+content.width,(int64_t)content.y+content.height},width,height);
        /* The record's shadow, beneath the window (top ChromeShadowWindowLimit
         * windows, as virgl, and only when the layer budget allows). */
        const struct BrookDesktopSurface *surface=desktop_surface_find(&g_frameSurfaces,l->window,l->incarnation);
        const unsigned belowWindow=count;
        struct DesktopDamageRect shadowBounds={0,0,0,0};int shadowShown=0;
        if(desktop_surface_has_shadow(surface)){
            struct BrookVkSceneLayer pieces[DESKTOP_SHADOW_PIECES];
            const unsigned n=shadowWindows<DESKTOP_SHADOW_WINDOWS && i+DESKTOP_SHADOW_WINDOWS>=layers.count?
                desktop_surface_shadow_layers(surface,width,height,pieces):0;
            /* Headroom of 4 for layered GPU offers beyond the 2-per-window reserve. */
            if(n && count+n+2*(layers.count-i)+bodies.count+4+BROOK_DESKTOP_OVERLAY_MAX_BANDS+1<=BROOK_VK_MAX_LAYERS){
                if(push_shadow(drm,ctx,shadowWindows,surface,pieces,n,scene,&count,sources,&blur,blurKeys,QUAD_GPU_FRAME))
                    goto done;
                ++shadowWindows;
                (void)desktop_surface_shadow_bounds(surface,&shadowBounds);shadowShown=1;
                desktop_damage_add(&footprint,shadowBounds,width,height);
            }else if(n)++g_surfaceStats.shadowSkips;
        }
        struct DesktopGpuOffer *direct=desktop_gpu_channel_select(&g_gpuChannel,l,width,height,&content,frame);
        if(direct)desktop_note_client_frame(l->window,l->incarnation,direct->packet.identity.commit);
        layerOffer[i]=direct;
        if(direct && getenv("BROOK_RENDER_SOURCE_GEOMETRY")){
            static unsigned samples;
            if(samples++<16)fprintf(stderr,"DESKTOP_SOURCE_GEOMETRY window=%u incarnation=%llu commit=%llu source=%ux%u destination=%ux%u fourcc=%08x offset_words=%u stride_words=%u size_words=%llu\n",
                l->window,(unsigned long long)l->incarnation,(unsigned long long)direct->packet.identity.commit,
                direct->packet.width,direct->packet.height,content.width,content.height,direct->packet.fourcc,
                direct->packet.offset,direct->packet.stride,(unsigned long long)direct->packet.words);
        }
        if((skipMask&~dropMask&(1u<<i)) && direct!=preselected[i])goto done;
        /* A hidden window shows only through a GPU offer; its client
         * buffer holds nothing current. */
        const int hidden=((hiddenMask>>i)&1u) && !direct;
        uint64_t snapshotCommit=0;
        if(pending && !direct)(void)syscall(BROOK_SYS_WM_QUERY_SOURCE_COMMIT,(long)l->window,(long)l->incarnation,
                                           (long)l->generation,(long)&snapshotCommit,0L,0L);
        frameSources[i]=(struct AsyncWindowSource){l->incarnation,l->generation,direct?direct->packet.identity.commit:0,snapshotCommit,l->window,0};
        const unsigned bodyRow=hidden?0:client_body_row(&bodies,l);
        const unsigned bodyCandidate=bodyCount;
        if(bodyRow){
            const struct QuadRect r={l->clientX,l->clientY,l->clientX+(int32_t)l->clientWidth,l->clientY+(int32_t)l->clientHeight};
            const struct DesktopDamageRect damageRect={r.x0,r.y0,r.x1,r.y1};
            desktop_damage_add(&track->bodyDamage,damageRect,width,height);
            desktop_damage_add(&footprint,damageRect,width,height);
            const unsigned reserve=2*(layers.count-i)+4+BROOK_DESKTOP_OVERLAY_MAX_BANDS+1;
            if(count+1+reserve<=BROOK_VK_MAX_LAYERS){
                if(source_ensure(drm,sizeof(uint32_t),&ctx->body[i]))goto done;
                *(uint32_t *)ctx->body[i].map=bodies.tint;
                const struct BrookVkSceneLayer underlay={0,1,1,1,0,0,1,1,r.x0,r.y0,
                    l->clientWidth,l->clientHeight,0,0,width,height,255|BROOK_VK_STRAIGHT_ALPHA};
                blurKeys[count]=bodies.tint;
                bodyKey=quad_backdrop_mix_rect(quad_backdrop_mix(bodyKey,bodies.tint),r);
                if(blurEnabled && bodies.radius && (g_rendererCapsAccepted&BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY)){
                    bodyTiles[bodyCount++]=(struct QuadBackdropTile){.screen=r,.layer=count,.below=belowWindow,
                        .radius=bodies.radius,.bodyIndex=bodyRow,.bodyOpacity=bodies.opacity};
                }
                if(push(scene,&count,sources,&ctx->body[i],&underlay))goto done;
            }
        }
        clientSourceIndex[i]=count;
        if(direct){
            if(!traceWindow){traceReceived=direct->receivedNs;traceWindow=l->window;traceIncarnation=l->incarnation;traceCommit=direct->packet.identity.commit;}
            const unsigned parts=desktop_gpu_offer_layer_count(direct);
            if(count+parts>BROOK_VK_MAX_LAYERS)goto done;
            for(unsigned k=0;k<parts;++k){
                struct BrookVkSceneLayer part=content;
                if(direct->layers)desktop_gpu_offer_scene_layer(direct,l,width,height,k,&part);
                const size_t words=direct->layers?(size_t)direct->layer[k].words:(size_t)direct->packet.words;
                sources[count]=(struct BrookVkExternalSource){desktop_gpu_offer_buffer(direct,k),words,desktop_gpu_offer_fence(direct,k)};
                directSource[count]=1;directOffer[count]=direct;sourceModifier[count]=desktop_gpu_offer_modifier(direct,k);
                memcpy(scene+BROOK_VK_SCENE_HEADER+count*BROOK_VK_LAYER_WORDS,&part,sizeof(part));++count;
            }
            if(direct->layers){
                /* Damage tracking sees the window's client rectangle. */
                content.x=(int32_t)l->clientX;content.y=(int32_t)l->clientY;
                content.width=l->width<l->clientWidth?l->width:l->clientWidth;
                content.height=l->height<l->clientHeight?l->height:l->clientHeight;
            }
        }else if(!hidden && push(scene,&count,sources,&client[i],&content))goto done;
        /* The application's own XRGB buffer may hide its underlay until it
         * switches to ARGB in response to admission. Higher windows still cull. */
        if(bodyCount>bodyCandidate)bodyTiles[bodyCandidate].firstOccluder=count;
        if(hidden){memset(&content,0,sizeof(content));clientSourceIndex[i]=ASYNC_SOURCE_NOT_DRAWN;}
        if(blurEnabled && !hidden)for(unsigned slot=clientSourceIndex[i];slot<count;++slot){
            const uint64_t generation=direct?direct->packet.identity.commit:l->generation;
            blurKeys[slot]=quad_backdrop_mix(l->incarnation,generation?generation:frame);
        }
        if(!hidden)clientBytes+=client[i].size;
        struct DesktopTrackWindow *trackWindow=&track->windows[i];
        *trackWindow=(struct DesktopTrackWindow){.window=l->window,.incarnation=l->incarnation,.direct=direct!=NULL,
            .commit=direct?direct->packet.identity.commit:0};
        if(shadowShown){trackWindow->shadowAlpha=surface->shadowAlpha;trackWindow->shadowCorner=surface->shadowCorner;
            trackWindow->shadowTile=brook_chrome_shadow_tile_y(surface->shadow,surface->flags);
            trackWindow->shadowX=(int32_t)shadowBounds.left;
            trackWindow->shadowY=(int32_t)shadowBounds.top;trackWindow->shadowWidth=(uint32_t)(shadowBounds.right-shadowBounds.left);
            trackWindow->shadowHeight=(uint32_t)(shadowBounds.bottom-shadowBounds.top);}
        memcpy(trackWindow->layer,&content,sizeof(content));
        if(trackOk && !direct && !hidden){
            struct DesktopClientHeld *held=&ctx->clientHeld[i];
            /* Kept pixels are unchanged: reuse their band hashes. */
            if((keptMask&(1u<<i)) && desktop_client_bands_match(held,content.sourceStrideWords,content.sourceX,content.sourceY,
                                                                content.sourceWidthUsed,content.sourceHeightUsed)){
                trackWindow->content=held->bands;++g_clientStats.bandReuses;
            }else if(g_nvGlass && !(keptMask&(1u<<i)) && client[i].size>=DESKTOP_NV_UNTRACKED_BYTES){
                /* A large layer that was just recopied has changed, and NV Glass
                 * redraws the whole frame: hashing every pixel of a 4K game frame
                 * buys nothing. Without a track the next frame is drawn in full;
                 * once the window stops publishing its kept pixels are hashed once. */
                trackOk=0;
            }else if(!desktop_track_bands(&trackWindow->content,client[i].map,client[i].size/4,content.sourceStrideWords,
                    content.sourceX,content.sourceY,content.sourceWidthUsed,content.sourceHeightUsed,NULL))trackOk=0;
            else desktop_client_store_bands(held,&trackWindow->content,content.sourceStrideWords,content.sourceX,content.sourceY,
                                            content.sourceWidthUsed,content.sourceHeightUsed);
        }
        struct BrookDesktopLayers decor={.version=BROOK_DESKTOP_LAYERS_VERSION};decor.layers[0].window=l->window;
        struct BrookDesktopLayer *c=&decor.layers[0];
        struct DesktopChromeHeld *held=&ctx->chromeHeld[i];
        int keptChrome=0;
        /* Unchanged chrome: keep the pixels this context's buffer already
         * holds instead of having the kernel re-render and copy the whole
         * outer window surface every frame. */
        if(g_chromeKeep && desktop_chrome_can_keep(held,l->window,l->incarnation,chrome[i].serial)){
            desktop_chrome_keep_request(held,&decor);
            if(!syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_CHROME_TRACKED_KEEP,&decor,sizeof(decor),0,0,0)){
                keptChrome=1;c->pixels=(uintptr_t)chrome[i].map;c->capacity=chrome[i].size;++g_chromeStats.keeps;
                if(g_nvGlass)chrome[i].lastUseNs=monotonic_ns();
            }else{
                ++g_chromeStats.keepMisses;desktop_chrome_forget(held);
                decor=(struct BrookDesktopLayers){.version=BROOK_DESKTOP_LAYERS_VERSION};decor.layers[0].window=l->window;
            }
        }
        if(!keptChrome){
            desktop_chrome_forget(held);
            if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_CHROME_QUERY,&decor,sizeof(decor),0,0,0))goto done;
            if(c->bytes){
                if(source_ensure_owned(drm,c->bytes,&chrome[i],ctx->quad))goto done;
                c->pixels=(uintptr_t)chrome[i].map;c->capacity=chrome[i].size;
            }
            decor.reserved=0;
            /* Span-only capture writes only the frame strips; zero the client
             * interior of this buffer once per allocation and geometry, so
             * a whole-layer fallback never samples stale pixels. */
            const int spanCapture=g_chromeKeep && g_chromeSpanCapture && c->bytes;
            if(spanCapture){const struct DesktopTrackHole interior=desktop_track_chrome_hole(l,c);
                struct DesktopTrackHole *zeroed=&ctx->chromeInterior[i];
                if(ctx->chromeInteriorSerial[i]!=chrome[i].serial || memcmp(zeroed,&interior,sizeof(interior))){
                    for(uint32_t row=0;row<interior.height;++row)
                        memset((uint32_t*)chrome[i].map+(uint64_t)(interior.y+row)*c->width+interior.x,0,(size_t)interior.width*4);
                    *zeroed=interior;ctx->chromeInteriorSerial[i]=chrome[i].serial;++g_surfaceStats.interiorClears;}}
            long keyedOp=spanCapture?BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS:
                g_chromeKeep?BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED:BROOK_DESKTOP_CHROME_TRACKED_CAPTURE;
            const struct BrookDesktopLayers decorRequest=decor;
            long captured=syscall(BROOK_SYS_DESKTOP_LAYERS,keyedOp,&decor,sizeof(decor),0,0,0);
            if(captured && keyedOp==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS && errno==EINVAL){
                /* Older kernel: no span capture. Keyed full capture for good. */
                g_chromeSpanCapture=0;decor=decorRequest;keyedOp=BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED;
                captured=syscall(BROOK_SYS_DESKTOP_LAYERS,keyedOp,&decor,sizeof(decor),0,0,0);
            }
            if(captured){
                /* Older kernel: no keyed chrome. Fall back for good. */
                if(keyedOp!=BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED || errno!=EINVAL)goto done;
                g_chromeKeep=0;decor.reserved=0;
                if(syscall(BROOK_SYS_DESKTOP_LAYERS,BROOK_DESKTOP_CHROME_TRACKED_CAPTURE,&decor,sizeof(decor),0,0,0))goto done;
            }
            if(keyedOp==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS && c->bytes)++g_surfaceStats.spanCaptures;
            if(c->bytes){++g_chromeStats.captures;g_chromeStats.bytesCopied+=c->bytes;}
            if(g_chromeKeep && c->bytes)desktop_chrome_hold(held,&decor,chrome[i].serial);
        }
        if(c->bytes){
            uint32_t opacity=0;if(!desktop_layer_opacity(l,&opacity))goto done;
            /* Chrome pixels follow the keyed capture's render key (hover,
             * focus, title, theme), not the content generation; without
             * one, every frame is new. */
            const uint64_t chromeBlurKey=quad_backdrop_mix(l->incarnation,decor.reserved?decor.reserved:frame);
            /* The OS leaves the client interior of the chrome transparent. */
            const struct DesktopTrackHole hole=desktop_track_chrome_hole(l,c);
            const struct QuadRect screenHole=hole.width && hole.height?(struct QuadRect){
                (int32_t)((int64_t)c->clientX+hole.x),(int32_t)((int64_t)c->clientY+hole.y),
                (int32_t)((int64_t)c->clientX+hole.x+hole.width),(int32_t)((int64_t)c->clientY+hole.y+hole.height)}:(struct QuadRect){0};
            trackWindow->hasChrome=1;trackWindow->chromeOpacity=opacity;trackWindow->chromeX=c->clientX;trackWindow->chromeY=c->clientY;
            trackWindow->chromeWidth=c->width;trackWindow->chromeHeight=c->height;
            if(trackOk && !desktop_track_bands(&trackWindow->chrome,chrome[i].map,chrome[i].size/4,c->stride,0,0,c->width,c->height,&hole))trackOk=0;
            struct BrookVkSceneLayer layer={0,c->stride,c->width,c->height,0,0,c->width,c->height,
                c->clientX,c->clientY,c->width,c->height,0,0,width,height,opacity|BROOK_VK_STRAIGHT_ALPHA};
            struct DesktopChromeSpan spans[4];
            unsigned n=g_chromeSpans && sharedOk?desktop_chrome_spans(l,c,spans):0;
            /* The frame strips, sampled in place from the chrome surface (no
             * copy); an opaque frame's strips replace what lies beneath.
             * Reserve the worst case for later clients/chrome and overlays;
             * otherwise retain the existing full-chrome path. */
            if(n && count+n+2*(layers.count-i-1)+BROOK_DESKTOP_OVERLAY_MAX_BANDS+1<=BROOK_VK_MAX_LAYERS){
                const uint32_t flags=desktop_surface_frame_opaque(surface,opacity)?BROOK_VK_OPAQUE_SOURCE:0u;
                for(unsigned j=0;j<n;++j){const struct DesktopChromeSpan *s=&spans[j];
                    struct BrookVkSceneLayer span={0,c->stride,c->width,c->height,s->x,s->y,s->width,s->height,
                        (int32_t)((int64_t)c->clientX+s->x),(int32_t)((int64_t)c->clientY+s->y),s->width,s->height,
                        0,0,width,height,opacity|BROOK_VK_STRAIGHT_ALPHA|flags};
                    if(blurEnabled && count<BROOK_VK_MAX_LAYERS){
                        const struct QuadRect r={span.x,span.y,span.x+(int32_t)span.width,span.y+(int32_t)span.height};
                        desktop_glass_frame(&blur,edges,surface,screenHole,r,count,belowWindow);
                        blurKeys[count]=chromeBlurKey;
                    }
                    if(count<BROOK_VK_MAX_LAYERS)blur.chromeClass[count]=QUAD_GPU_FRAME;
                    if(push(scene,&count,sources,&chrome[i],&span))goto done;
                    ++g_surfaceStats.spanLayers;if(flags)++g_surfaceStats.opaqueSpans;
                }
                sharedUsed=1;
                chromeBytes+=chrome[i].size;
            }else{
                /* A whole caption block in the opaque material replaces the client's title area beneath it. */
                if(surface && surface->kind==BROOK_DESKTOP_SURFACE_CAPTION_BLOCK && desktop_surface_frame_opaque(surface,opacity)){
                    layer.opacity|=BROOK_VK_OPAQUE_SOURCE;++g_surfaceStats.opaqueSpans;}
                if(g_chromeHoles && count<BROOK_VK_MAX_LAYERS)holes[count]=screenHole;
                if(blurEnabled && count<BROOK_VK_MAX_LAYERS){
                    const struct QuadRect r={layer.x,layer.y,layer.x+(int32_t)layer.width,layer.y+(int32_t)layer.height};
                    desktop_glass_frame(&blur,edges,surface,screenHole,r,count,belowWindow);
                    blurKeys[count]=chromeBlurKey;
                }
                if(count<BROOK_VK_MAX_LAYERS)blur.chromeClass[count]=QUAD_GPU_FRAME;
                if(push(scene,&count,sources,&chrome[i],&layer))goto done;
                chromeBytes+=chrome[i].size;
            }
            desktop_damage_add(&footprint,(struct DesktopDamageRect){
                c->clientX,c->clientY,(int64_t)c->clientX+c->width,(int64_t)c->clientY+c->height},width,height);
        }
        snowAfter[i]=count;
    }
    chromeEndNs=monotonic_ns();
    track->count=layers.count;track->valid=trackOk;
    struct DesktopFocusInfo focus;focus_query(&focus);
    if(!neutral && !protectedRefresh && !g_nvDirectReplacement && (nv_fullscreen_copy_on() || g_nvDirectScanout) && (focus.state&BROOK_WINDOW_STATE_FULLSCREEN)){
        fullscreenObserved=1;
        fullscreenSource.window=focus.window;
        fullscreenSource.incarnation=focus.incarnation;
        for(unsigned i=0;i<layers.count;++i){
            if(layers.layers[i].window!=focus.window || layers.layers[i].incarnation!=focus.incarnation)continue;
            fullscreenLayer=(int)i;
            if(layerOffer[i])fullscreenSource.commit=layerOffer[i]->packet.identity.commit;
            break;
        }
        for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i){
            const struct DesktopGpuOffer *o=&g_gpuChannel.offers[i];
            const struct BrookGpuWindowIdentity *id=&o->packet.identity;
            if(o->state==1 && o->latchArmed && id->window==focus.window &&
               id->incarnation==focus.incarnation && id->commit>fullscreenSource.commit){
                fullscreenLatchDeferred=1;
                break;
            }
        }
    }

    stage="overlay_capture";
    /* Recapture only when the kernel's overlay content generation changed. */
    const uint64_t overlayGeneration=overlay_generation();
    if(!desktop_overlay_cache_valid(ctx->overlayGeneration,ctx->overlayWidth,ctx->overlayHeight,overlayGeneration,width,height) &&
       !overlay_adopt(drm,ctx,overlayGeneration,width,height) &&
       (g_app.direct==DIRECT_MODE_ON || !overlay_capture_deferred(drm,ctx,width,height))){
        uint64_t captured=0;ctx->overlayGeneration=0;g_lastOverlayCaptureNs=monotonic_ns();
        const int overlayResult=capture_overlay(drm,overlay,width,height,&ctx->overlayBands,&ctx->overlayOpaque,ctx->overlayKeys,
                                                &captured,&ctx->overlaySurfaces);
        if(overlayResult==-2 && ctx->overlayWidth==width && ctx->overlayHeight==height){
            /* Capture refused (protected prompt fence). Draw with the overlay captured
             * before the refusal, which therefore holds no protected content, so the
             * neutral cleanup frames can still be presented and the fence can retire.
             * Generation 0 retries the capture on the next frame. */
            ++g_overlayCaptureHeld;
            if(!g_overlayHeldEpisode){g_overlayHeldEpisode=1;fprintf(stderr,"DESKTOP_RENDERER_OVERLAY_HELD begin\n");}
        }else if(overlayResult)goto done;
        else{
            if(g_overlayHeldEpisode){g_overlayHeldEpisode=0;
                fprintf(stderr,"DESKTOP_RENDERER_OVERLAY_HELD end frames=%llu\n",(unsigned long long)g_overlayCaptureHeld);}
            ctx->overlayGeneration=captured;ctx->overlayWidth=width;ctx->overlayHeight=height;
        }
    }
    const struct BrookDesktopOverlayBands bands=ctx->overlayBands;
    struct DesktopOverlayFrameState frameOverlay={1,width,height,ctx->overlayGeneration,bands,{0},ctx->overlayOpaque,{0}};
    memcpy(frameOverlay.keys,ctx->overlayKeys,sizeof(frameOverlay.keys));
    stage="overlay_cursor";
    uint64_t cursorEpoch=0;
    if(overlay_cursor(drm,ctx,&frameOverlay.cursor,&cursorEpoch))goto done;
    timing[3]=monotonic_ns();
    const unsigned belowShell=count;
    /* The shell captures pack material pixels into bands. Draw panel
     * shadows beneath those bands, but exclude them from the glass sample. */
    unsigned panelCount=0;
    for(unsigned i=ctx->overlaySurfaces.count;i>0;--i)
        if(ctx->overlaySurfaces.surfaces[i-1].shadow==BROOK_DESKTOP_SHADOW_PANEL)++panelCount;
    for(unsigned i=0;i<ctx->overlaySurfaces.count;++i){
        const struct BrookDesktopSurface *surface=&ctx->overlaySurfaces.surfaces[i];
        if(surface->shadow!=BROOK_DESKTOP_SHADOW_PANEL)continue;
        if(panelCount-- > DESKTOP_SHADOW_PANELS)continue;
        struct BrookVkSceneLayer pieces[DESKTOP_SHADOW_PIECES];
        const unsigned n=desktop_surface_shadow_layers(surface,width,height,pieces);
        if(!n)continue;
        if(count+n+bands.count+1>BROOK_VK_MAX_LAYERS){++g_surfaceStats.shadowSkips;continue;}
        if(push_shadow(drm,ctx,DESKTOP_SHADOW_WINDOWS+i,surface,pieces,n,scene,&count,sources,&blur,blurKeys,QUAD_GPU_SHELL))
            goto done;
        struct DesktopDamageRect bounds;
        if(desktop_surface_shadow_bounds(surface,&bounds)){
            desktop_damage_add(&footprint,bounds,width,height);
            desktop_damage_add(&track->shellShadowDamage,bounds,width,height);
        }
        track->shellShadowKey=quad_backdrop_mix(track->shellShadowKey,brook_chrome_shadow_tile_y(surface->shadow,surface->flags));
        for(unsigned k=0;k<n;++k){
            uint32_t words[BROOK_VK_LAYER_WORDS];
            memcpy(words,&pieces[k],sizeof(words));
            for(unsigned word=0;word<BROOK_VK_LAYER_WORDS;++word)
                track->shellShadowKey=quad_backdrop_mix(track->shellShadowKey,words[word]);
        }
    }
    for(uint32_t i=0;i<bands.count;++i){const struct BrookDesktopOverlayBand *b=&bands.bands[i];
        struct BrookVkSceneLayer layer={0,b->width,b->width,b->height,0,0,b->width,b->height,
            b->x,b->y,b->width,b->height,0,0,width,height,255|BROOK_VK_STRAIGHT_ALPHA};
        /* An opaque band (an opaque shell surface) replaces what lies beneath:
         * the planner culls the game under it and draws it without reading. */
        if((ctx->overlayOpaque>>i)&1u)layer.opacity|=BROOK_VK_OPAQUE_SOURCE;
        if(blurEnabled && !(layer.opacity&BROOK_VK_OPAQUE_SOURCE))
            desktop_glass_shell(&blur,&ctx->overlaySurfaces,&layer,count,belowShell);
        if(count<BROOK_VK_MAX_LAYERS)blur.chromeClass[count]=QUAD_GPU_SHELL;
        if(push(scene,&count,sources,&overlay[i],&layer))goto done;
    }
    const unsigned belowCursor=count;
    if(frameOverlay.cursor.visible){const struct DesktopOverlayCursorState *c=&frameOverlay.cursor;
        struct BrookVkSceneLayer layer={0,c->stride,c->width,c->height,0,0,c->width,c->height,
            c->x,c->y,c->width,c->height,0,0,width,height,255|BROOK_VK_STRAIGHT_ALPHA};
        if(push(scene,&count,sources,&ctx->cursor,&layer))goto done;
    }
    desktop_overlay_damage(overlayBase,&frameOverlay,&footprint);
    scene[2]=count;
    const unsigned edgeCount=(focus.state&BROOK_WINDOW_STATE_FULLSCREEN)?0:frameEdges.count;
    if((blur.count || edgeCount || bodyCount) &&
       !quad_backdrop_layout_materials(&blur,scene,holes,blurKeys,frameEdges.tiles,edgeCount,bodyTiles,bodyCount)){
        ++g_backdropSkips;
        disable_backdrop();
    }
    const uint64_t blurRevision=g_glassPolicy.blur_revision;
    const bool frameBlur=(g_rendererCapsAccepted & BROOK_DESKTOP_CAP_BACKDROP_BLUR)!=0;
    const bool matchingBlur=desktop_glass_policy_provable(&g_glassPolicy,g_rendererCapsKnown,frameBlur,frameBlur);
    const bool policyAwaiting=glass_policy_waiting();
    const bool supportsPolicyContinuation=(g_glassPolicyKernel.configured&BROOK_GPU_GLASS_POLICY_FULL_CONTINUATION)!=0;
    const bool policyContinuing=(g_glassPolicyKernel.configured&BROOK_GPU_GLASS_POLICY_CONTINUING)!=0;
    const uint64_t policyMarker=(policyAwaiting || policyContinuing) &&
        g_glassPolicyKernel.active==BROOK_GPU_GLASS_POLICY_BLUR &&
        g_glassPolicyKernel.display==identity.display && matchingBlur && (!frameBlur || !g_backdropUnavailable)?g_glassPolicyKernel.revision:0;
    const bool policyFull=g_nvGlass && ((policyAwaiting && policyMarker) ||
        desktop_glass_policy_full_draw(&g_glassPolicy,frameBlur));
    if(neutral || protectedRefresh || policyFull || g_nvDirectReplacement)fullscreenObserved=0;
    track->glassKey=bodyKey?quad_backdrop_mix(blur.damageKey,bodyKey):blur.damageKey;
    track->glassDamage=track->bodyDamage;
    for(unsigned n=0;n<blur.count;++n){
        const struct QuadBackdropTile *tile=&blur.tiles[n];
        const struct QuadRect r=tile->screen;
        desktop_damage_add(&track->glassDamage,(struct DesktopDamageRect){r.x0,r.y0,r.x1,r.y1},width,height);
        if(tile->bodyIndex){
            const unsigned i=tile->bodyIndex-1;
            bodies.admitted|=1u<<i;
            track->glassKey=quad_backdrop_mix(track->glassKey,tile->bodyOpacity);
        }
    }
    g_bodyStats.atlasRejected+=bodyCount-(unsigned)__builtin_popcount(bodies.admitted);
    /* Rain: redraw the visible glass at most at 30 Hz while it rains, once
     * more when it stops, and never while no glass is on screen. */
    const uint64_t rainNow=monotonic_ns();
    weather_poll(rainNow);
    if (snow_enable_step(ctx,rainNow) && (g_weather.kind==BROOK_WEATHER_SNOW ||
        (g_snow && (g_snow->snowing || g_snow->leaving || g_snow->owed.count)))){
        if (!g_snow) g_snow=calloc(1,sizeof(*g_snow));
        if (!g_snowPlan) g_snowPlan=calloc(1,sizeof(*g_snowPlan));
        if (g_snow && g_snowPlan) {
            struct DesktopSnowLedgeInput snowLedges[BROOK_DESKTOP_LAYER_LIMIT+14];
            struct QuadRect snowCovers[BROOK_DESKTOP_LAYER_LIMIT+14];
            unsigned coverLayers[BROOK_DESKTOP_LAYER_LIMIT+14];
            unsigned ledges=0,covers=0;
            for(unsigned i=0;i<layers.count;++i) {
                const struct BrookDesktopLayer *layer=&layers.layers[i];
                const struct BrookDesktopSurface *surface=desktop_surface_find(&g_frameSurfaces,layer->window,layer->incarnation);
                if (!snowAfter[i]) continue;
                struct QuadRect cover={layer->clientX,layer->clientY,
                    layer->clientX+(int32_t)layer->clientWidth,layer->clientY+(int32_t)layer->clientHeight};
                if (surface && desktop_surface_valid(surface)) {
                    const struct QuadRect outer={surface->x,surface->y,surface->x+(int32_t)surface->width,
                        surface->y+(int32_t)surface->height};
                    if (outer.x0<cover.x0) cover.x0=outer.x0;
                    if (outer.y0<cover.y0) cover.y0=outer.y0;
                    if (outer.x1>cover.x1) cover.x1=outer.x1;
                    if (outer.y1>cover.y1) cover.y1=outer.y1;
                    if (glass_snow_ledge_kind(surface->kind) && !(surface->flags&BROOK_DESKTOP_SURFACE_MAXIMIZED) &&
                        !(focus.window==layer->window &&
                        focus.incarnation==layer->incarnation && (focus.state&BROOK_WINDOW_STATE_MAXIMIZED))) {
                        struct BrookDesktopSurface ledge=*surface;
                        if (ledge.kind==BROOK_DESKTOP_SURFACE_CAPTION_BLOCK) {
                            ledge.x=cover.x0;ledge.y=cover.y0;
                            ledge.width=(uint32_t)(cover.x1-cover.x0);ledge.height=(uint32_t)(cover.y1-cover.y0);
                        }
                        snowLedges[ledges++]=(struct DesktopSnowLedgeInput){ledge,snowAfter[i]};
                    }
                }
                snowCovers[covers]=cover;
                coverLayers[covers++]=snowAfter[i]-1;
            }
            for(unsigned i=0;i<ctx->overlaySurfaces.count && i<14;++i) {
                const struct BrookDesktopSurface *surface=&ctx->overlaySurfaces.surfaces[i];
                if (!desktop_surface_valid(surface)) continue;
                snowCovers[covers]=(struct QuadRect){surface->x,surface->y,
                    surface->x+(int32_t)surface->width,surface->y+(int32_t)surface->height};
                const int ledge=glass_snow_ledge_kind(surface->kind);
                coverLayers[covers++]=ledge?belowCursor-1:belowCursor;
                if (ledge) snowLedges[ledges++]=(struct DesktopSnowLedgeInput){*surface,belowCursor};
            }
            const int fullscreen=(focus.state&BROOK_WINDOW_STATE_FULLSCREEN)!=0;
            const uint64_t started=frame_thread_cpu_ns();
            if (!fullscreen && !g_snowThrottled) {
                struct brook_outputs_header header;
                struct brook_output_desc outputs[BROOK_OUTPUTS_MAX];
                const long n=brook_wm_get_outputs(&header,outputs,BROOK_OUTPUTS_MAX);
                desktop_snow_set_outputs(g_snow,outputs,n>0 && n<=BROOK_OUTPUTS_MAX?(unsigned)n:0,width,height);
            }
            if (g_snowThrottled && !fullscreen) snowFrame=desktop_snow_throttle(g_snow,width,height);
            else {
                snowFrame=desktop_snow_prepare(g_snow,g_snowPlan,&g_weather,&g_snowStyle,snowLedges,ledges,snowCovers,coverLayers,
                    covers,width,height,belowShell,rainNow,fullscreen,ctx->snowTier==1,g_weatherFile.prefill,snow_lifecycle);
                /* Head-scoped GPU timing: the quad pass splits each batch at these edges. */
                for (unsigned h=0;h<BROOK_OUTPUTS_MAX;++h) g_snowPlan->heads[h]=g_snow->heads[h].rect;
                g_snowPlan->head_count=BROOK_OUTPUTS_MAX;
                snowHeads=desktop_snow_plan_heads(g_snowPlan);
                snowPlan=g_snowPlan;
            }
            const uint64_t ended=frame_thread_cpu_ns();
            if (ended>=started && ended!=UINT64_MAX)g_snow->cpu_ns+=ended-started;
            if (!fullscreen && !g_snowThrottled)track->snowFootprint=g_snow->footprint;
            for(unsigned i=0;i<track->snowFootprint.count;++i)
                desktop_damage_add(&footprint,track->snowFootprint.rects[i],width,height);
        }
    }
    const int rainAllowed=g_weather.kind==BROOK_WEATHER_RAIN && !(g_snow && g_snow->leaving);
    glass_rain_poll(rainNow);
    glass_rain_tune_poll(rainNow);
    g_rain.paused=(focus.state&BROOK_WINDOW_STATE_FULLSCREEN)!=0;
    for(unsigned n=0;n<blur.count;++n){
        struct QuadBackdropTile *tile=&blur.tiles[n];
        const unsigned row=tile->bodyIndex;
        const int optedIn=row && (bodies.bodies[row-1].flags&BROOK_GLASS_BODY_RAIN);
        tile->rainDisabled=!rainAllowed || !glass_rain_tile_eligible(&g_rain,row!=0,optedIn);
        if(!tile->rainDisabled){
            const struct QuadRect r=tile->screen;
            desktop_damage_add(&track->rainDamage,(struct DesktopDamageRect){r.x0,r.y0,r.x1,r.y1},width,height);
        }
    }
    rainVisible=ctx->quad && blurEnabled && track->rainDamage.count!=0;
    rainFrame=glass_rain_frame(&g_rain,rainNow,rainVisible);
    {   /* The pointer nudges drops where it passes over rainy glass (glass_rain_cursor). */
        const struct DesktopOverlayCursorState *c=&frameOverlay.cursor;
        int overGlass=0;
        for(unsigned n=0;n<blur.count && !overGlass;++n){const struct QuadRect r=blur.tiles[n].screen;
            overGlass=!blur.tiles[n].rainDisabled && c->x>=r.x0 && c->x<r.x1 && c->y>=r.y0 && c->y<r.y1;}
        const struct GlassRainPointer pointer={(float)c->x,(float)c->y,fmaxf(1.0f,(float)height/1080.0f),
            c->width && c->height,overGlass,(focus.state&BROOK_WINDOW_STATE_FULLSCREEN)!=0};
        (void)glass_rain_cursor(&g_rain,rainNow,&pointer,&g_rainTune);
    }
    if(g_rain.drawn>0.0f){
        for(unsigned n=0;n<blur.count;++n)if(!blur.tiles[n].rainDisabled)
            track->rainKey=quad_backdrop_mix_rect(quad_backdrop_mix(track->rainKey,blur.tiles[n].layer),blur.tiles[n].screen);
    }
    if(ctx->quad){
        uint32_t tune[4];
        glass_rain_tune_pack(&g_rainTune,tune);
        brook_vk_quad_pass_set_rain_tune(ctx->quad,tune);
        brook_vk_quad_pass_set_rain(ctx->quad,g_rain.time,g_rain.drawn);
        static struct GlassRainNudgeBlock nudges;
        glass_rain_nudge_pack(&g_rain,&nudges);
        brook_vk_quad_pass_set_rain_nudges(ctx->quad,&nudges,sizeof(nudges));
    }
    /* A cursor handoff needs a clean scanout image even if cached damage
     * says the desktop was idle or the previous cursor was hidden. */
    const int cursorHandoff=cursorEpoch && ctx->scanoutCount;
    enum DesktopAppReason appReason=DESKTOP_APP_NO_FOCUS_INFO;
    const int dominant=desktop_app_dominant(layers.layers,layers.count,&focus,width,height,DESKTOP_APP_THRESHOLD_PERCENT,&appReason);
    g_app.dominant=dominant>=0?layers.layers[dominant].window:0;
    /* A pending neutral ticket (RTX pairing) needs a composed full frame
     * now; a direct client scanout would leave it unanswered. */
    if(!cursorHandoff && !policyFull && !neutral && !protectedRefresh && g_app.direct==DIRECT_MODE_ON){
        struct DesktopDirectBuffer layout={0};
        struct DesktopGpuOffer *offer=dominant>=0?layerOffer[dominant]:NULL;
        struct BrookGpuScanoutStatus scanout={0};
        const int ring=ctx->scanoutCount && (g_clientScanoutCap?direct_scanout_ring_active(&scanout):g_scanoutActive);
        const int ringBusy=scanout.armed!=UINT32_MAX || scanout.queued!=UINT32_MAX;
        if(direct_scanout_evaluate(dominant,&layers,track,offer,offer && desktop_gpu_offer_retained(offer),
                                   &frameOverlay,focus.shell,ring,0,0,width,height,0,&layout,NULL) &&
           quiescent && !g_directMachine.fullDrawOwed && direct_scanout_frame(offer,&layout,frame,ringBusy)){
            result=2;stage="client_scanout";goto done;
        }
    }
    g_directRingWaitSince=0;
    if(g_directMachine.held){
        direct_scanout_leave();
        result=2;stage="client_scanout_restore";goto done;
    }
    const int forceFull=cursorHandoff || g_directMachine.fullDrawOwed || policyFull || g_nvDirectReplacement || neutral || protectedRefresh;
    if(g_directMachine.fullDrawOwed)baselineTicket=0;
    struct DesktopDamageSet damage=forceFull?(struct DesktopDamageSet){1,{{0,0,width,height}}}:
        desktop_damage_current(ctx->damage,identity.display,identity.generation,width,height,footprint);
    /* Change-based damage against the displayed frame, when that frame is
     * known and no other frame can present first; pipelined, against the
     * latest submitted frame (its in-flight regions are carried below). */
    int tracked=0,pointerOnly=0;
    const int baselineOk=ctx->damage.display==identity.display && ctx->damage.backdrop==identity.generation &&
        ctx->damage.width==width && ctx->damage.height==height;
    if(!forceFull && (pipe || (quiescent && !baselineTicket)) && track->valid && trackBase && baselineOk){
        struct DesktopDamageSet changes={0};
        if(desktop_track_diff(trackBase,track,&changes)){
            desktop_overlay_clip_opaque(overlayBase,&frameOverlay,&changes);
            if(trackBase->glassKey!=track->glassKey){
                for(unsigned n=0;n<trackBase->glassDamage.count;++n)
                    desktop_damage_add(&changes,trackBase->glassDamage.rects[n],width,height);
                for(unsigned n=0;n<track->glassDamage.count;++n)
                    desktop_damage_add(&changes,track->glassDamage.rects[n],width,height);
            }
            if(trackBase->rainKey!=track->rainKey)
                for(unsigned n=0;n<trackBase->rainDamage.count;++n)
                    desktop_damage_add(&changes,trackBase->rainDamage.rects[n],width,height);
            if(rainFrame || trackBase->rainKey!=track->rainKey)
                for(unsigned n=0;n<track->rainDamage.count;++n)
                    desktop_damage_add(&changes,track->rainDamage.rects[n],width,height);
            if(snowFrame && g_snow)
                for(unsigned n=0;n<g_snow->owed.count;++n)
                    desktop_damage_add(&changes,g_snow->owed.rects[n],width,height);
            if(trackBase->shellShadowKey!=track->shellShadowKey){
                for(unsigned n=0;n<trackBase->shellShadowDamage.count;++n)
                    desktop_damage_add(&changes,trackBase->shellShadowDamage.rects[n],width,height);
                for(unsigned n=0;n<track->shellShadowDamage.count;++n)
                    desktop_damage_add(&changes,track->shellShadowDamage.rects[n],width,height);
            }
            const uint32_t sceneChanges=changes.count;
            desktop_overlay_damage(overlayBase,&frameOverlay,&changes);
            damage=changes;tracked=1;
            /* Pointer-only: no scene change, the same overlay capture, and
             * only the pointer moved or changed (stats "pointer_only"). */
            pointerOnly=!sceneChanges && changes.count && overlayBase->generation==frameOverlay.generation &&
                !desktop_overlay_cursor_equal(&overlayBase->cursor,&frameOverlay.cursor);
            /* The kernel overlay carries the compositor cadence graph, which
             * changes with every present: a frame whose only change is the
             * overlay would cause the next one forever. Present such frames
             * at most every DESKTOP_OVERLAY_ONLY_NS (clock and indicators
             * still update); scene, client and cursor changes are immediate.
             * Not while a shell popup is open: the launcher and volume popup
             * animate and scroll at the display rate (Ian, gen 459: launcher
             * scrolling stuttered at 4 fps unless an app was presenting). */
            const int overlayOnly=!sceneChanges && changes.count && !focus.shell &&
                desktop_overlay_cursor_equal(&overlayBase->cursor,&frameOverlay.cursor);
            if(overlayOnly){const uint64_t now=monotonic_ns();
                if(g_lastOverlayOnlyNs && now>=g_lastOverlayOnlyNs && now-g_lastOverlayOnlyNs<DESKTOP_OVERLAY_ONLY_NS){
                    ++g_stats.idleSkips;++g_overlayOnlySkips;fullscreenReason=DESKTOP_DIRECT_OVERLAY_THROTTLED;result=2;stage="idle";deferReason="overlay_throttle";goto done;}
                g_lastOverlayOnlyNs=now;}
        }
    }
    /* Nothing new relative to an in-flight frame: it will present on its
     * own and keeps the lease, so stay idle. */
    if(tracked && !damage.count && pipe && pipe->carry){
        ++g_stats.idleSkips;fullscreenReason=DESKTOP_DIRECT_NO_DAMAGE;result=2;stage="idle";deferReason="inflight";goto done;
    }
    /* App-driven cadence: while a focused window covers most of the output,
     * damage it did not cause (pointer, overlay, other windows, popups)
     * waits for its next commit, at most the deferral (desktop_app_present.h). */
    if(!damage.count)desktop_app_cadence_idle(&g_appCadence);
    else {
        ++g_app.dominance[appReason];
        if(g_app.app && tracked){
            struct DesktopAppFrame af={.dominant=dominant>=0,.window=g_app.dominant,.now=monotonic_ns(),.deferNs=g_app.deferNs};
            if(dominant>=0){const struct BrookDesktopLayer *dl=&layers.layers[dominant];
                af.incarnation=dl->incarnation;af.appChanged=desktop_app_window_changed(trackBase,&track->windows[dominant]);
                /* A shell popup open, or any overlay band over the window
                 * (launcher, tooltip, toast, boot summary): it must animate
                 * at the display rate, not the app's. */
                struct DesktopDamageRect client;(void)desktop_app_client_area(dl,width,height,&client);
                af.shellOpen=focus.shell!=0;
                for(uint32_t b=0;!af.shellOpen && b<bands.count && b<BROOK_DESKTOP_OVERLAY_MAX_BANDS;++b){const struct BrookDesktopOverlayBand *ob=&bands.bands[b];
                    af.shellOpen=ob->width && ob->height && ob->x<client.right && client.left<(int64_t)ob->x+ob->width &&
                        ob->y<client.bottom && client.top<(int64_t)ob->y+ob->height;}
                af.windowAbove=desktop_app_window_above(layers.layers,layers.count,dominant,width,height);
                /* Without the pointer position (version 1 kernel) assume it is
                 * outside: never defer on a guess. */
                af.pointerOutside=!focus.hasPointer || !desktop_app_point_inside(dl,width,height,focus.pointerX,focus.pointerY);
            }
            uint64_t wake=0;
            const enum DesktopAppAction action=desktop_app_cadence(&g_appCadence,&af,&wake);
            ++g_app.actions[action];
            if(action==DESKTOP_APP_DEFER){fullscreenReason=DESKTOP_DIRECT_APP_CADENCE;g_appWakeNs=wake;result=2;stage="idle";deferReason="app_cadence";goto done;}
        }
    }
    if(tracked && !damage.count){
        const uint64_t now=monotonic_ns();
        if(!g_neverIdle && g_lastPresentNs && now>=g_lastPresentNs && now-g_lastPresentNs<DESKTOP_KEEPALIVE_NS){
            ++g_stats.idleSkips;fullscreenReason=DESKTOP_DIRECT_NO_DAMAGE;result=2;stage="idle";deferReason="no_damage";goto done;
        }
        fullscreenReason=DESKTOP_DIRECT_KEEPALIVE;
        /* Renew the presentation lease with a minimal, exact partial frame. */
        damage.count=1;damage.rects[0]=(struct DesktopDamageRect){0,0,width<16?width:16,1};++g_stats.keepalives;
    }
    /* The in-flight frame's writes may land after this frame is reserved;
     * cover them (the kernel's dependent reservation verifies it). */
    const struct DesktopDamageSet own=damage;int rebased=0;
    if(pipe && pipe->carry){
        if(!desktop_pipeline_carry(&damage,pipe->carry,width,height)){errno=EINVAL;goto done;}
        carried=1;
    }
    uint64_t damagePixels=0;for(uint32_t i=0;i<damage.count;++i){const struct DesktopDamageRect *r=&damage.rects[i];
        damagePixels+=(uint64_t)(r->right-r->left)*(uint64_t)(r->bottom-r->top);}
    const uint64_t wantPixels=damagePixels;
    if(getenv("BROOK_RENDER_TIMING")){
        uint64_t overlayBytes=0;
        for(unsigned i=0;i<bands.count;++i)overlayBytes+=overlay[i].size;
        fprintf(stderr,"DESKTOP_RENDERER_BUFFERS layers=%u background=%lu client=%lu chrome=%lu overlay=%lu output=%lu metadata=%lu\n",
            count,(unsigned long)background->size,(unsigned long)clientBytes,(unsigned long)chromeBytes,
            (unsigned long)overlayBytes,(unsigned long)((uint64_t)width*height*4),
            (unsigned long)(words*sizeof(*scene)));
        fprintf(stderr,"DESKTOP_RENDERER_DAMAGE rectangles=%u pixels=%lu\n",damage.count,(unsigned long)damagePixels);
    }
    attemptPartial=(!getenv("BROOK_RENDER_GRAPHICS_SCENE") || getenv("BROOK_RENDER_GRAPHICS_PARTIAL")) &&
        (!pending || asyncPartial) && ctx->batchRenderer && ctx->damage.display==identity.display && ctx->damage.backdrop==identity.generation &&
        ctx->damage.width==width && ctx->damage.height==height && damage.count && damagePixels<(uint64_t)width*height;
    if(attemptPartial && pending && ctx->graphics && getenv("BROOK_RENDER_GRAPHICS_PARTIAL")){
        struct DesktopDamageSet aligned;
        if(desktop_graphics_damage(&damage,width,height,&aligned)){
            damage=aligned;damagePixels=0;
            for(uint32_t i=0;i<damage.count;++i){const struct DesktopDamageRect *r=&damage.rects[i];
                damagePixels+=(uint64_t)(r->right-r->left)*(uint64_t)(r->bottom-r->top);}
        }
    }
    BrookVkResult status=BROOK_VK_REJECTED;int testArmed=0,graphicsUsed=0;uint32_t traceLayers=count;
    /* Even a successful timestamp pair is not attributable to renderer work
     * if a client fence can delay a later stage of the measured submission. */
    int sourcesReady=1;
    if(!g_nvGlass)for(unsigned i=0;i<count;++i)if(sources[i].syncFd>=0 && !DESKTOP_GPU_FENCE_SIGNALLED(sources[i].syncFd)){
        sourcesReady=0;break;
    }
    uint32_t statsDraws=0;uint64_t statsShaded=0,statsDamage=0;
    struct BrookGpuPresentRegions regionBatch={0},kernelRegions={0};int hasKernelRegions=0;
    /* Zero-copy ring: draw into a free image; it must end up complete, so
     * the draw covers this frame's damage plus every change since the image
     * last held a frame (buffer age). Presents still name only this frame's
     * damage, which is exact for the kernel's copy fallback. */
    int ringImage=-1,ringDrawPartial=0;struct DesktopDamageSet ringDraw={0};
    if(ctx->scanoutCount){
        desktop_buffer_age_bind(&g_ring.age,identity.display,identity.generation,width,height);
        stage="scanout_pick";ringImage=scanout_pick();
        if(ringImage<0){
            if(errno==EAGAIN){g_appWakeNs=monotonic_ns()+2000000ull;result=2;}
            goto done;
        }
        ctx->scanoutImage=ringImage;ctx->output=g_ringFds[ringImage];
    }
    if(fullscreenObserved){
        const int focused=fullscreenLayer;
        struct brook_outputs_header header={0};
        struct brook_output_desc outputs[BROOK_OUTPUTS_MAX];
        const long reported=focused<0?0:brook_wm_get_outputs(&header,outputs,BROOK_OUTPUTS_MAX);
        if(fullscreenReason!=DESKTOP_DIRECT_KEEPALIVE)
            fullscreenReason=focused<0?DESKTOP_DIRECT_NO_DOMINANT:DESKTOP_DIRECT_OUTPUTS;
        for(long i=0;i<reported && i<BROOK_OUTPUTS_MAX;++i){
            const struct brook_output_desc *head=&outputs[i];
            const struct BrookDesktopLayer *layer=&layers.layers[focused];
            if(!(head->flags&BROOK_OUTPUT_ENABLED) || layer->clientX!=head->x || layer->clientY!=head->y ||
               layer->clientWidth!=head->width || layer->clientHeight!=head->height)continue;
            const int wholeDesktop=!head->x && !head->y && head->width==width && head->height==height;
            enum DesktopDirectReason copyBlocked=DESKTOP_DIRECT_OK;
            if(!wholeDesktop){
                if(!g_nvRegionalDraw)copyBlocked=DESKTOP_DIRECT_REGIONAL_OFF;
                else if(!g_nvPresentedSequence)copyBlocked=DESKTOP_DIRECT_NO_BASELINE;
                else if(!tracked)copyBlocked=DESKTOP_DIRECT_UNTRACKED_DAMAGE;
                else if(!desktop_direct_damage_within(&damage,head->x,head->y,head->width,head->height))
                    copyBlocked=DESKTOP_DIRECT_SIBLING_DAMAGE;
            }
            /* Light present lifts the sibling-damage blocker (97.5% of refused
             * handoffs in int30s FR2): the sibling head is composed on its own
             * after the copy. It needs a valid output BO baseline and
             * per-head rects; otherwise the frame is composed as before. */
            const int lightSibling=g_nvLight.on && copyBlocked==DESKTOP_DIRECT_SIBLING_DAMAGE &&
                g_nvRegionalRects && ctx->nvOutputReady && !g_nvDirect.token;
            if(lightSibling)copyBlocked=DESKTOP_DIRECT_OK;
            if(!g_nvDirectScanout && copyBlocked!=DESKTOP_DIRECT_OK){
                if(fullscreenReason!=DESKTOP_DIRECT_KEEPALIVE || copyBlocked!=DESKTOP_DIRECT_SIBLING_DAMAGE)
                    fullscreenReason=copyBlocked;
                continue;
            }
            struct DesktopGpuOffer *offer=layerOffer[focused];
            struct DesktopDirectBuffer layout={0};
            const uint64_t modifier=desktop_gpu_offer_modifier(offer,0);
            if(!offer){fullscreenReason=DESKTOP_DIRECT_CPU_SOURCE;continue;}
            if(!desktop_gpu_offer_retained(offer)){fullscreenReason=DESKTOP_DIRECT_UNRETAINED;continue;}
            if(desktop_gpu_offer_tiled(offer) && !brook_gpu_window_nv_layer_flags(modifier)){
                fullscreenReason=DESKTOP_DIRECT_MODIFIER;continue;
            }
            if(!direct_scanout_evaluate(focused,&layers,track,offer,1,&frameOverlay,
                   focus.shell,1,head->x,head->y,head->width,head->height,1,&layout,&fullscreenReason))continue;
            if(!direct_scanout_fence_ready(offer->fence)){fullscreenReason=DESKTOP_DIRECT_FENCE_NOT_READY;continue;}
            const struct BrookGpuWindowIdentity *id=&offer->packet.identity;
            const struct BrookGpuNvFullscreenHeadCopy request={.copy={
                .display=identity.display,.incarnation=id->incarnation,.primeFd=offer->buffer,
                .providerSocket=g_gpuChannel.peer,.window=id->window,
                .width=head->width,.height=head->height,.stride=layout.stride*4u},
                .output=head->id,.baseline=g_nvPresentedSequence};
            if(g_nvDirectScanout && (wholeDesktop || (g_nvRegionalRects && ctx->nvOutputReady && g_nvPresentedSequence)) &&
               nv_direct_present(offer,frame,&request,modifier)){
                struct DesktopDamageRect siblingHeads[DESKTOP_HEAD_DAMAGE_MAX];
                unsigned siblings=0;
                for(long j=0;j<reported && j<BROOK_OUTPUTS_MAX && siblings<DESKTOP_HEAD_DAMAGE_MAX;++j){
                    const struct brook_output_desc *o=&outputs[j];
                    if(j==i || !(o->flags&BROOK_OUTPUT_ENABLED))continue;
                    siblingHeads[siblings++]=(struct DesktopDamageRect){o->x,o->y,(int64_t)o->x+o->width,(int64_t)o->y+o->height};
                }
                if(fullscreenReason!=DESKTOP_DIRECT_KEEPALIVE)
                    (void)desktop_head_damage(&damage,siblingHeads,siblings,&siblingDraw);
                fullscreenScanned=1;
                frameDirect=1;
                if(siblingDraw.count)break;
                for(unsigned o=0;o<DESKTOP_GPU_OFFERS;++o)
                    desktop_gpu_channel_unselect(&g_gpuChannel,&g_gpuChannel.offers[o],frame);
                timing[4]=monotonic_ns();
                goto presented_frame;
            }
            if(!nv_fullscreen_copy_on() || g_nvDirect.token)continue;
            if(copyBlocked!=DESKTOP_DIRECT_OK){
                if(fullscreenReason!=DESKTOP_DIRECT_KEEPALIVE || copyBlocked!=DESKTOP_DIRECT_SIBLING_DAMAGE)
                    fullscreenReason=copyBlocked;
                continue;
            }
            const struct BrookGpuNvFullscreenBlockCopy blockRequest={.head=request,.modifier=modifier};
            const int fullscreenOp=modifier?BROOK_GPU_HANDOFF_NV_FULLSCREEN_BLOCK_COPY:
                wholeDesktop?BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY:BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY;
            const void *wire=modifier?(const void *)&blockRequest:
                wholeDesktop?(const void *)&request.copy:(const void *)&request;
            const uint64_t copyStart=monotonic_ns();
            const long copied=syscall(BROOK_SYS_GPU_HANDOFF_CTL,fullscreenOp,wire,0,0,0,0);
            stats_wait_end(DESKTOP_WAIT_HANDOFF,copyStart);
            if(!copied){
                const uint64_t copyNs=monotonic_ns()-copyStart;
                frameDirect=1;
                fullscreenCopied=1;
                if(g_nvLight.on){
                    /* The output BO still holds every other head: keep it as the
                     * baseline and repaint fully only when leaving (g_nvLight.active). */
                    ++g_nvLight.copies;g_nvLight.copyNs+=copyNs;
                    if(copyNs>g_nvLight.copyMaxNs)g_nvLight.copyMaxNs=copyNs;
                    g_nvLight.active=1;
                }else ctx->nvOutputReady=0;
                if(lightSibling){
                    struct DesktopDamageRect siblingHeads[DESKTOP_HEAD_DAMAGE_MAX];
                    unsigned siblings=0;
                    for(long j=0;j<reported && j<BROOK_OUTPUTS_MAX && siblings<DESKTOP_HEAD_DAMAGE_MAX;++j){
                        const struct brook_output_desc *o=&outputs[j];
                        if(j==i || !(o->flags&BROOK_OUTPUT_ENABLED))continue;
                        siblingHeads[siblings++]=(struct DesktopDamageRect){o->x,o->y,(int64_t)o->x+o->width,(int64_t)o->y+o->height};
                    }
                    (void)desktop_head_damage(&damage,siblingHeads,siblings,&siblingDraw);
                    if(siblingDraw.count){
                        /* Other offers may be drawn on the sibling head: keep them selected. */
                        lightSiblingDraw=1;lightOutput=head->id;lightWindow=id->window;lightIncarnation=id->incarnation;
                        ++g_nvLight.siblingFrames;
                        break;
                    }
                }
                for(unsigned o=0;o<DESKTOP_GPU_OFFERS;++o)
                    if(&g_gpuChannel.offers[o]!=offer)
                        desktop_gpu_channel_unselect(&g_gpuChannel,&g_gpuChannel.offers[o],frame);
                timing[4]=monotonic_ns();
                goto presented_frame;
            }
            if(errno==EAGAIN) {
                fullscreenReason=DESKTOP_DIRECT_HANDOFF_BUSY;
                g_appWakeNs=monotonic_ns()+1000000ull;
                result=2;stage="nv_fullscreen_wait";goto done;
            }
            if(errno==EIO){
                fullscreenReason=DESKTOP_DIRECT_HANDOFF_IO;
                presentFailed=1;stage=kNvPresentStage;goto done;
            }
            fullscreenReason=DESKTOP_DIRECT_HANDOFF_REJECTED;
        }
    }
    if(g_nvGlass){
        if(!fullscreenScanned && g_nvDirect.token){
            /* The compositor BO missed the direct head's frames. Its first
             * regular flip must repaint the whole output before reuse. */
            g_nvDirect.token=0;
            ctx->nvOutputReady=0;
        }
        if(!lightSiblingDraw && g_nvLight.active){
            /* Same for light present: the BO's game head is older than the copy. */
            g_nvLight.active=0;++g_nvLight.leaves;
            ctx->nvOutputReady=0;
        }
        struct DesktopDamageSet draw={1,{{0,0,width,height}}};
        if(fullscreenScanned || lightSiblingDraw)draw=siblingDraw;
        else if(!neutral && !g_nvDirectReplacement && g_nvRegionalDraw && ctx->nvOutputReady && tracked && damage.count && damagePixels<(uint64_t)width*height){
            struct DesktopDamageRect bounds=damage.rects[0];
            for(uint32_t i=1;i<damage.count;++i){
                const struct DesktopDamageRect *r=&damage.rects[i];
                if(r->left<bounds.left)bounds.left=r->left;
                if(r->top<bounds.top)bounds.top=r->top;
                if(r->right>bounds.right)bounds.right=r->right;
                if(r->bottom>bounds.bottom)bounds.bottom=r->bottom;
            }
            draw.rects[0]=bounds;
            /* One box per output: damage on one head never widens the other's
             * draw or CE copy, and an unchanged head copies nothing. */
            struct brook_outputs_header outputsHeader={0};
            struct brook_output_desc outputs[BROOK_OUTPUTS_MAX];
            const long reported=g_nvRegionalRects?brook_wm_get_outputs(&outputsHeader,outputs,BROOK_OUTPUTS_MAX):0;
            struct DesktopDamageRect heads[DESKTOP_HEAD_DAMAGE_MAX];unsigned headCount=0;
            for(long i=0;i<reported && i<BROOK_OUTPUTS_MAX && headCount<DESKTOP_HEAD_DAMAGE_MAX;++i){
                const struct brook_output_desc *o=&outputs[i];
                if(o->flags&BROOK_OUTPUT_ENABLED)
                    heads[headCount++]=(struct DesktopDamageRect){o->x,o->y,(int64_t)o->x+o->width,(int64_t)o->y+o->height};
            }
            struct DesktopDamageSet perHead={0};
            if(headCount>1 && headCount<=BROOK_GPU_NV_REGIONAL_MAX_RECTS &&
               desktop_head_damage(&damage,heads,headCount,&perHead))draw=perHead;
        }
        struct DesktopDamageRect area=draw.rects[0];
        uint64_t drawPixels=0;
        for(uint32_t i=0;i<draw.count;++i){
            const struct DesktopDamageRect *r=&draw.rects[i];
            drawPixels+=(uint64_t)(r->right-r->left)*(uint64_t)(r->bottom-r->top);
            if(i)area=desktop_damage_union(area,*r);
        }
        uint64_t base=ctx->nvOutputReady && !policyFull && !g_nvDirectReplacement && !neutral?g_nvPresentedSequence:0;
        if(lightSiblingDraw && !base){
            /* A sibling-only draw needs a regional baseline. Compose the
             * whole desktop instead (the game head gets the same frame). */
            lightSiblingDraw=0;g_nvLight.active=0;++g_nvLight.abandoned;
            draw=(struct DesktopDamageSet){1,{{0,0,width,height}}};
            area=draw.rects[0];drawPixels=(uint64_t)width*height;
        }
        /* The retained BO is only a valid baseline after its frame presents.
         * A failed submission or handoff can leave the desktop and BO unequal. */
        ctx->nvOutputReady=0;
        struct BrookVkQuadSource inputs[BROOK_VK_MAX_LAYERS];
        for(unsigned i=0;i<count;++i){
            const uint32_t *l=scene+BROOK_VK_SCENE_HEADER+i*BROOK_VK_LAYER_WORDS;
            inputs[i]=(struct BrookVkQuadSource){{sources[i].fd,sources[i].syncFd,l[2],l[3],l[0],l[1],
                (uint64_t)sources[i].words*4u},i==0?BROOK_VK_QUAD_SOURCE_IMMUTABLE:
                    directSource[i]?(g_nvImportCache?BROOK_VK_QUAD_SOURCE_SHARED:0):1};
        }
        // The context owns one stable output BO. CE consumes it synchronously.
        const struct BrookVkQuadSource output={{ctx->output,-1,width,height,0,width,ctx->outputBytes},1};
        int fullRedraw=0;
nv_quad_replan:
        stage="nv_quad_plan";
        if(!quad_plan_build_auto(scene,words,holes,&draw,g_quadOcclusion,ctx->plan)){
            if(!fullRedraw && desktop_glass_full_redraw(&draw,width,height)){
                if(fullscreenScanned){fullscreenScanned=0;g_nvDirect.token=0;base=0;}
                if(lightSiblingDraw){lightSiblingDraw=0;g_nvLight.active=0;++g_nvLight.abandoned;base=0;}
                fullRedraw=1;
                if(!(g_nvRegionalFallbacks++%100))
                    fprintf(stderr,"DESKTOP_NV_GLASS_REGIONAL_FALLBACK stage=%s count=%llu\n",stage,
                        (unsigned long long)g_nvRegionalFallbacks);
                area=draw.rects[0];drawPixels=(uint64_t)width*height;
                goto nv_quad_replan;
            }
            errno=ENOTSUP;goto done;
        }
        stage="nv_quad_submit";
        statsSubmitStart=monotonic_ns();
        struct BrookVkQuadSnapshot snapshots[BROOK_VK_MAX_LAYERS]={0};
        for(unsigned i=0;i<layers.count;++i){
            const unsigned source=clientSourceIndex[i];
            if(source<count && !directSource[source])
                snapshots[source]=(struct BrookVkQuadSnapshot){client[i].map,client[i].snapshotVersion};
        }
        if(!brook_vk_quad_pass_set_source_modifiers(ctx->quad,sourceModifier,count)){errno=ENOTSUP;goto done;}
        unsigned syncPending=0;
        for(unsigned i=0;i<count;++i)syncPending+=inputs[i].buffer.syncFd>=0 && !DESKTOP_GPU_FENCE_SIGNALLED(inputs[i].buffer.syncFd);
        status=brook_vk_quad_pass_set_snow(ctx->quad,snowPlan)?
            brook_vk_quad_pass_submit_snapshots(ctx->quad,scene,words,inputs,count,&output,ctx->plan,&blur,holes,snapshots):
            BROOK_VK_REJECTED;
        const uint64_t waitStart=monotonic_ns();
        GLASS_STAMP("{\"ev\":\"submit\",\"t0\":%llu,\"t\":%llu,\"frame\":%llu,\"sync_pending\":%u,\"inputs\":%u}",
            (unsigned long long)statsSubmitStart,(unsigned long long)waitStart,(unsigned long long)frame,syncPending,count);
        struct DesktopNvFenceWait nvWait={0};
        if(status==BROOK_VK_PENDING){
            stage="nv_quad_wait";
            status=brook_vk_quad_pass_wait(ctx->quad,DESKTOP_NV_FENCE_INITIAL_NS);
            while(status==BROOK_VK_PENDING){
                const uint64_t next=desktop_nv_fence_retry_ns(&nvWait,monotonic_ns());
                if(nvWait.timeouts==1)fprintf(stderr,"DESKTOP_NV_GLASS_FENCE_LATE stage=%s\n",stage);
                if(!next)break;
                // Hold inputs and the output buffer until the same fence
                // retires. The scanout lease can expire while waiting.
                status=brook_vk_quad_pass_wait(ctx->quad,next);
            }
            const struct BrookVkQuadCpuTiming cpu=brook_vk_quad_pass_cpu_timing(ctx->quad);
            desktop_stats_duration(&g_stats.waits[DESKTOP_WAIT_FENCE],cpu.fenceNs);
            statsFenceCpuNs=cpu.fenceCpuNs;
        }
        if(g_glassStamps.on){const uint64_t fenceNs=monotonic_ns();
            GLASS_STAMP("{\"ev\":\"fence\",\"t\":%llu,\"frame\":%llu,\"wait_us\":%llu,\"status\":%d}",
                (unsigned long long)fenceNs,(unsigned long long)frame,(unsigned long long)((fenceNs-waitStart)/1000u),(int)status);}
        if(status==BROOK_VK_PENDING || status==BROOK_VK_UNCERTAIN){
            // Do not release device objects through userspace while work is uncertain.
            fprintf(stderr,"DESKTOP_NV_GLASS_REARM stage=%s state=%s vk_result=%d elapsed_ms=%llu timeouts=%u\n",
                stage,status==BROOK_VK_PENDING?"pending":"uncertain",brook_vk_quad_pass_last_result(ctx->quad),
                (unsigned long long)((monotonic_ns()-statsSubmitStart)/1000000ull),nvWait.timeouts);
            _exit(status==BROOK_VK_PENDING?DESKTOP_NV_COOLDOWN:DESKTOP_NV_RETRY);
        }
        if(status!=BROOK_VK_COMPLETE){
            // No GPU submission occurred. Retire the rejected imports so
            // the provider can paint the tagged CPU fallback and try again.
            for(unsigned i=0;i<count;++i)if(directOffer[i]){
                directOffer[i]->retire=1;directOffer[i]->current=0;
            }
            for(unsigned i=0;i<count;++i)if(directOffer[i]){
                result=2;g_appWakeNs=monotonic_ns()+2000000ull;goto done;
            }
            if(!fullRedraw && desktop_glass_full_redraw(&draw,width,height)){
                if(fullscreenScanned){fullscreenScanned=0;g_nvDirect.token=0;base=0;}
                if(lightSiblingDraw){lightSiblingDraw=0;g_nvLight.active=0;++g_nvLight.abandoned;base=0;}
                fullRedraw=1;
                /* A rejected regional plan becomes a full Glass frame (same
                 * serial and base), not a software-presenter frame. */
                if(!(g_nvRegionalFallbacks++%100))
                    fprintf(stderr,"DESKTOP_NV_GLASS_REGIONAL_FALLBACK stage=%s count=%llu\n",stage,
                        (unsigned long long)g_nvRegionalFallbacks);
                area=draw.rects[0];
                drawPixels=(uint64_t)width*height;
                goto nv_quad_replan;
            }
            fprintf(stderr,"DESKTOP_NV_GLASS_QUAD_REJECTED result=%d\n",brook_vk_quad_pass_last_result(ctx->quad));
            errno=ENOTSUP;
            goto done;
        }
        if(nvWait.timeouts){
            // The resources are safe to release now. This scene is stale.
            fprintf(stderr,"DESKTOP_NV_GLASS_FENCE_RETIRED drop=1 timeouts=%u waited_ms=%llu\n",
                nvWait.timeouts,(unsigned long long)((monotonic_ns()-waitStart)/1000000ull));
            ++g_nvTiming.dropped;
            ctx->damage=(struct DesktopDamageState){0};
            if(g_trackDisplayed)g_trackDisplayed->valid=0;
            result=3; // recovered fence, no frame presented
            goto done;
        }
        /* nv-glass-fast-release: the composite has completed, so this frame no
         * longer reads any client buffer (the CE copies Glass's own output BO).
         * Publish it to the provider now: superseded sources get SAFE (their
         * wl_buffer.release, Xwayland's PresentIdleNotify, a game's next
         * vkAcquireNextImageKHR) and the composed offers PRESENTED, without
         * waiting for a scanout slot, the CE copy and the flip. A present that
         * then fails or is dropped leaves the newest offers current and
         * retained, so the next frame redraws the same content. */
        if(!fullscreenScanned)
            desktop_nv_report_occlusion(scene,holes,directOffer,ctx->plan->used,count,blur.count,NULL,frame);
        if(g_nvFastRelease){desktop_gpu_channel_composited(&g_gpuChannel,frame);++g_nvTiming.earlyReleases;}
        desktop_nv_settle();
        timing[4]=monotonic_ns();
        stage=kNvPresentStage;
        presentStartNs=timing[4];
        const struct BrookGpuNvPresent request={identity.display,ctx->output,width,height,width*4u};
        const struct BrookGpuNvRegionalPresent regional={
            .frame=request,.serial=g_nvRegionalDraw?++g_nvPresentSequence:0,.base=base,
            .x=area.left,.y=area.top,.width=area.right-area.left,.height=area.bottom-area.top};
        struct BrookGpuNvRegionalRectsPresent regionalRects={.frame=request,.serial=regional.serial,.base=base};
        const int useRects=fullscreenScanned || lightSiblingDraw || (g_nvRegionalDraw && g_nvRegionalRects && draw.count>1 && draw.count<=BROOK_GPU_NV_REGIONAL_MAX_RECTS);
        if(draw.count && draw.count<=BROOK_GPU_NV_REGIONAL_MAX_RECTS){
            regionalRects.count=draw.count;
            for(uint32_t i=0;i<draw.count;++i){const struct DesktopDamageRect *r=&draw.rects[i];
                regionalRects.rects[i]=(struct BrookGpuNvRect){(uint32_t)r->left,(uint32_t)r->top,
                    (uint32_t)(r->right-r->left),(uint32_t)(r->bottom-r->top)};}
        }
        const bool drewBlur=brook_vk_quad_pass_drew_blur(ctx->quad);
        const bool policyRendered=desktop_glass_policy_partial_material(
            frameBlur,drewBlur,brook_vk_quad_pass_blur_complete(ctx->quad));
        const bool fullDraw=draw.count==1 && !area.left && !area.top &&
            area.right==width && area.bottom==height;
        const struct BrookGpuGlassPolicyFrame policyFrame={request,
            desktop_glass_policy_frame_marker(&g_glassPolicy,policyMarker,
                fullDraw && policyRendered,g_rendererCapsKnown,frameBlur,drewBlur),drewBlur,0};
        const bool partialProof=policyContinuing && policyMarker && !fullDraw && regional.base &&
            regionalRects.count && (g_glassPolicyKernel.configured&BROOK_GPU_GLASS_POLICY_PARTIAL_CONTINUATION) &&
            policyRendered;
        const struct BrookGpuGlassPolicyPartial policyPartial={regionalRects,policyMarker,frameBlur,
            BROOK_GPU_GLASS_POLICY_PARTIAL_VERSION};
        const struct BrookGpuNvDirectSibling sibling={.regions=regionalRects,.output=g_nvDirect.output,
            .window=g_nvDirect.identity.window,.incarnation=g_nvDirect.identity.incarnation,.offer=g_nvDirect.token};
        const struct BrookGpuNvDirectSibling lightSiblingRequest={.regions=regionalRects,.output=lightOutput,
            .window=lightWindow,.incarnation=lightIncarnation,.offer=0};
        const struct BrookGpuNvDirectReplacement replacement={request,g_nvDirectReplacement};
        const struct BrookGpuNvNeutralFrame neutralFrame={request,neutral};
        // A direct sibling or retirement replacement never supplies a
        // guarded Glass policy witness. A subsequent matched frame can.
        const int presentOp=neutral && fullDraw?BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME:
            replacement.generation?BROOK_GPU_HANDOFF_NV_DIRECT_REPLACEMENT:
            protectedRefresh?BROOK_GPU_HANDOFF_NV_PRESENT:
            fullscreenScanned?BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING:
            lightSiblingDraw?BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING:
            policyFrame.revision?BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME:
            partialProof?BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL:
            useRects?BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS:
            g_nvRegionalDraw?BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL:BROOK_GPU_HANDOFF_NV_PRESENT;
        const void *presentRequest=presentOp==BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME?(const void *)&neutralFrame:
            replacement.generation?(const void *)&replacement:
            protectedRefresh?(const void *)&request:
            fullscreenScanned?(const void *)&sibling:
            lightSiblingDraw?(const void *)&lightSiblingRequest:
            policyFrame.revision?(const void *)&policyFrame:
            partialProof?(const void *)&policyPartial:
            useRects?(const void *)&regionalRects:g_nvRegionalDraw?(const void *)&regional:(const void *)&request;
        const uint64_t policySerial=presentOp==BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME &&
            supportsPolicyContinuation?regional.serial:0;
        /* One head may already have accepted this regional serial. Retry
         * exactly the same pixels and request for the remaining heads. */
        const int moving=nv_cursor_motion(presentOp,overlayBase,&frameOverlay);
        const enum DesktopNvSlotRetry retryMode=nv_slot_retry_mode(presentOp,moving,
            neutral || protectedRefresh || policyAwaiting || policyContinuing || policyFull,neutral || protectedRefresh);
        unsigned presentDelayUs=0;
        int presentError=0;uint64_t retryStartNs=0;unsigned frameRetries=0;
        for(;;){
            if(!syscall(BROOK_SYS_GPU_HANDOFF_CTL,presentOp,presentRequest,policySerial,0,0,0)){
                presentError=0;break;
            }
            presentError=errno;
            if(presentError==ESTALE && (presentOp==BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME ||
                                         presentOp==BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL)){
                // Policy can change after recording. Drop those pixels and
                // rebuild against the next matched renderer policy.
                g_glassPolicyPollNs=0;
                result=2;stage="nv_glass_policy_changed";goto done;
            }
            const uint64_t now=monotonic_ns();
            if(!desktop_nv_slot_retry_allowed(presentError,presentStartNs,now))break;
            ++g_nvTiming.retries;++frameRetries;
            if(!retryStartNs)retryStartNs=now;
            // The output BO is already complete. Retry the handoff without
            // repeating GPU work. Bound the lifetime of this captured scene.
            presentDelayUs=desktop_nv_slot_retry_next_us(presentDelayUs,retryMode);
            usleep(presentDelayUs);
        }
        if(g_glassStamps.on){
            const uint64_t stampNow=monotonic_ns();
            GLASS_STAMP("{\"ev\":\"present\",\"t0\":%llu,\"t\":%llu,\"frame\":%llu,\"serial\":%llu,\"err\":%d,\"retries\":%u,"
                        "\"retry_us\":%llu,\"op\":%d,\"poll\":%d,\"pace_delay_us\":%llu}",
                (unsigned long long)presentStartNs,(unsigned long long)stampNow,(unsigned long long)frame,
                (unsigned long long)regional.serial,presentError,frameRetries,
                (unsigned long long)(retryStartNs && stampNow>retryStartNs?(stampNow-retryStartNs)/1000ull:0),presentOp,
                retryMode==DESKTOP_NV_SLOT_FAST,(unsigned long long)(g_presentPace.delayNs/1000ull));
            glass_flip_drain();
        }
        {const uint64_t end=monotonic_ns(),retryNs=retryStartNs && end>retryStartNs?end-retryStartNs:0;
         g_nvTiming.retryWaitNs+=retryNs;if(retryNs>g_nvTiming.retryWaitMaxNs)g_nvTiming.retryWaitMaxNs=retryNs;
         if(retryMode==DESKTOP_NV_SLOT_REGIONAL){
             ++g_nvTiming.regionalRetryFrames;
             g_nvTiming.regionalRetrySleeps+=frameRetries;
         }
         if(moving)nv_cursor_timing(frameRetries,retryNs,retryMode);
         ++g_nvTiming.retryHist[desktop_nv_retry_bin(retryNs)];}
        if(!g_nvTiming.frames)g_nvTiming.firstNs=timing[0];
        const struct BrookVkQuadCpuTiming cpu=brook_vk_quad_pass_cpu_timing(ctx->quad);
        g_nvTiming.cpu.queueNs+=cpu.queueNs;
        g_nvTiming.cpu.fenceNs+=cpu.fenceNs;
        g_nvTiming.cpu.retireNs+=cpu.retireNs;
        g_nvTiming.cpu.outputImports+=cpu.outputImports;
        g_nvTiming.cpu.uploadBytes+=cpu.uploadBytes;
        for(unsigned i=0;i<count;++i)g_nvTiming.syncInputs+=inputs[i].buffer.syncFd>=0;
        g_nvTiming.syncPending+=syncPending;
        ++g_nvTiming.frames;
        g_nvTiming.dropped+=presentError!=0;
        g_nvTiming.backdropUploads+=!reuseBackdrop;
        g_nvTiming.client+=timing[1]-timing[0];
        g_nvTiming.backdrop+=timing[2]-timing[1];
        g_nvTiming.chrome+=chromeEndNs-timing[2];
        g_nvTiming.overlay+=timing[3]-chromeEndNs;
        g_nvTiming.submit+=waitStart-timing[3];
        g_nvTiming.wait+=timing[4]-waitStart;
        const uint64_t presentEnd=monotonic_ns();
        g_nvTiming.present+=presentEnd-timing[4];
        struct BrookVkQuadFrameTiming gpu;
        const int gpuValid=brook_vk_quad_pass_frame_timing(ctx->quad,&gpu);
        /* A TOP_OF_PIPE report can precede a producer semaphore wait. */
        if(!syncPending)statsGpuValid=brook_vk_quad_pass_gpu_timestamp_ns(ctx->quad,&statsGpuNs);
        desktop_stats_span(&g_stats.waits[DESKTOP_WAIT_HANDOFF],presentStartNs,presentEnd);
        if(!presentError)glass_frame_time_add(presentEnd-timing[0],gpuValid,
            gpuValid?gpu.uploadNs+gpu.atlasNs+gpu.drawNs+gpu.outputNs:0,gpuValid?gpu.atlasNs:0,gpuValid?gpu.drawNs:0);
        if(gpuValid){
            ++g_nvTiming.gpuFrames;
            g_nvTiming.gpu.uploadNs+=gpu.uploadNs;
            g_nvTiming.gpu.atlasNs+=gpu.atlasNs;
            g_nvTiming.gpu.drawNs+=gpu.drawNs;
            g_nvTiming.gpu.outputNs+=gpu.outputNs;
            g_nvTiming.gpu.outputPixels+=gpu.outputPixels;
            if(gpu.outputMode<3)++g_nvTiming.outputModeFrames[gpu.outputMode];
            glass_frame_stamp(waitStart,&gpu);
            /* Frame stamps "gpu": this frame's Glass job on the GPU timestamp
             * clock (PTIMER, the kernel glass timeline's clock), with the
             * CLOCK_MONOTONIC submit time for alignment. */
            GLASS_STAMP("{\"ev\":\"gpu\",\"t\":%llu,\"frame\":%llu,\"submit_t\":%llu,\"gpu_start\":%llu,\"gpu_end\":%llu,"
                        "\"upload_us\":%llu,\"draw_us\":%llu,\"output_us\":%llu,\"mode\":%u}",
                (unsigned long long)presentEnd,(unsigned long long)frame,(unsigned long long)waitStart,
                (unsigned long long)gpu.startNs,(unsigned long long)gpu.endNs,(unsigned long long)(gpu.uploadNs/1000u),
                (unsigned long long)(gpu.drawNs/1000u),(unsigned long long)(gpu.outputNs/1000u),gpu.outputMode);
        }
        nv_timing_report(width,height,presentEnd);
        /* nv-glass-present-pace: the measured slot wait sets the next frame's
         * pre-latch delay, applied by the render loop only while pace is on
         * (the counters run either way, for the A/B). A light-present or
         * direct-scanout sibling frame is not the game's stream: the next
         * frame there is a kernel copy, which must not be held back. */
        if(presentError || fullscreenScanned || lightSiblingDraw)desktop_present_pace_dropped(&g_presentPace);
        else desktop_present_pace_presented(&g_presentPace,presentEnd,
            retryStartNs && presentEnd>retryStartNs?presentEnd-retryStartNs:0);
        if(presentError){
            if(presentOp==BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME && presentError==ESTALE){
                g_nvPresentedSequence=0;
                if(g_trackDisplayed)g_trackDisplayed->valid=0;
                result=2;
                goto done;
            }
            if(fullscreenScanned || lightSiblingDraw){
                /* Untracked next frame: the copy is refused and the whole
                 * desktop is composed (and the light baseline is dropped). */
                if(lightSiblingDraw){g_nvLight.active=0;++g_nvLight.abandoned;}
                result=2;g_appWakeNs=monotonic_ns()+2000000ull;
                if(g_trackDisplayed)g_trackDisplayed->valid=0;
                goto done;
            }
            presentFailed=1;
            errno=presentError;
            goto done;
        }
        graphicsUsed=1;
        quadUsed=1;
        ++g_quadSubmitted;
        for(unsigned i=0;i<layers.count;++i)frameDirect+=layerOffer[i]!=NULL;
        ctx->nvOutputReady=1;
        const bool neutralPresented=presentOp==BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME;
        if(g_nvRegionalDraw)g_nvPresentedSequence=neutralPresented || protectedRefresh?0:regional.serial;
        attemptPartial=drawPixels<(uint64_t)width*height;
        if(!neutralPresented)desktop_glass_policy_handoff(&g_glassPolicy,blurRevision,!attemptPartial,
                                      g_rendererCapsKnown,frameBlur,
                                      brook_vk_quad_pass_drew_blur(ctx->quad),presentEnd);
        statsShaded=g_nvRegionalDraw?ctx->plan->pixelsShaded:drawPixels;
        statsDamage=drawPixels;
        goto presented_frame;
    }
    /* Default path: per-layer quads limited to the (16-pixel aligned)
     * damage, drawn into the full-size output; present only those regions.
     * Rejection falls back to the compute paths below. */
    if(pending && ctx->quad && !getenv("BROOK_RENDER_TEST_BLOCKED_FENCE")){
        const int partialEligible=(!pending || asyncPartial) && ctx->damage.display==identity.display &&
            ctx->damage.backdrop==identity.generation && ctx->damage.width==width && ctx->damage.height==height &&
            damage.count && damagePixels<(uint64_t)width*height;
        struct DesktopDamageSet qdamage={1,{{0,0,width,height}}};int qpartial=0;
        if(partialEligible && desktop_graphics_damage(&damage,width,height,&qdamage)){
            uint64_t pixels=0;for(uint32_t i=0;i<qdamage.count;++i){const struct DesktopDamageRect *r=&qdamage.rects[i];
                pixels+=(uint64_t)(r->right-r->left)*(uint64_t)(r->bottom-r->top);}
            qpartial=pixels<(uint64_t)width*height;
        }
        if(!qpartial)qdamage=(struct DesktopDamageSet){1,{{0,0,width,height}}};
        struct DesktopDamageSet drawDamage=qdamage;
        if(ringImage>=0){
            ringDrawPartial=qpartial && desktop_buffer_age_damage(&g_ring.age,(unsigned)ringImage,&qdamage,&drawDamage);
            if(!ringDrawPartial)drawDamage=(struct DesktopDamageSet){1,{{0,0,width,height}}};
            ringDraw=drawDamage;
        }
        struct QuadPlan *plan=ctx->plan;
        stage="quad_plan";
        const int planned=quad_plan_build_auto(scene,words,holes,&drawDamage,g_quadOcclusion,plan);
        uint8_t sampled[BROOK_VK_MAX_LAYERS]={0};
        if(planned)for(unsigned i=0;i<count;++i)sampled[i]=plan->used[i] || blur.used[i];
        if(planned &&
           async_sources_mark_omitted(frameSources,layers.count,clientSourceIndex,desktop_offer_used_merge(directOffer,sampled,count,mergedUsed),count)){
            stage="quad_reserve";
            ticket=reserve_output(ctx->output,qpartial?baselineTicket:0,pipe,&rebased);
            if(ticket<=0){result=scanout_reserve_wait(ringImage);goto done;}
            struct BrookVkQuadSource inputs[BROOK_VK_MAX_LAYERS];
            for(unsigned i=0;i<count;++i){const uint32_t *l=scene+BROOK_VK_SCENE_HEADER+i*BROOK_VK_LAYER_WORDS;
                inputs[i]=(struct BrookVkQuadSource){{sources[i].fd,sources[i].syncFd,l[2],l[3],l[0],l[1],(uint64_t)sources[i].words*4u},
                    directSource[i]?(g_nvImportCache?BROOK_VK_QUAD_SOURCE_SHARED:0):1};}
            const int modifiersSet=brook_vk_quad_pass_set_source_modifiers(ctx->quad,sourceModifier,count);
            /* Ring images are imported for the frame only (see quad_pass.h). */
            const struct BrookVkQuadSource output={{ctx->output,-1,width,height,0,width,ctx->outputBytes},ctx->scanoutCount?0:1};
            stage="quad_submit";
            statsSubmitStart=monotonic_ns();
            if(getenv("BROOK_RENDER_TIMELINE"))traceSubmitStart=statsSubmitStart;
            status=modifiersSet && brook_vk_quad_pass_set_snow(ctx->quad,snowPlan)?brook_vk_quad_pass_submit_backdrop(ctx->quad,scene,words,inputs,count,&output,plan,&blur,holes):
                BROOK_VK_REJECTED;
            if(status==BROOK_VK_UNCERTAIN){fprintf(stderr,"DESKTOP_QUAD_UNCERTAIN stage=submit vk_result=%d (the kernel refused the submission or the device is lost)\n",
                brook_vk_quad_pass_last_result(ctx->quad));
                {uint64_t inodes[8];const unsigned n=brook_vk_quad_pass_target_imports(ctx->quad,inodes,8);
                 struct stat target;const int known=!fstat(ctx->output,&target);
                 fprintf(stderr,"DESKTOP_QUAD_TARGET_IMPORTS count=%u target_ino=%llu imports=",n,known?(unsigned long long)target.st_ino:0ull);
                 for(unsigned k=0;k<n && k<8;++k)fprintf(stderr,"%s%llu",k?",":"",(unsigned long long)inodes[k]);
                 fprintf(stderr,"\n");}renderer_exit_for_restart("quad_submit",brook_vk_quad_pass_last_result(ctx->quad));}
            if(status==BROOK_VK_PENDING){
                quadUsed=1;++g_quadSubmitted;attemptPartial=qpartial;damage=qdamage;damagePixels=plan->damagePixels;
                traceLayers=plan->layersDrawn;statsDraws=plan->drawCount;statsShaded=plan->pixelsShaded;
                /* Only content actually sampled advances commit barriers;
                 * release culled (for example occluded) direct offers. */
                for(unsigned i=0;i<count;++i){frameDirect+=directSource[i] && sampled[i];
                    if(!directOffer[i] || sampled[i] || desktop_offer_slot_used(directOffer,sampled,count,directOffer[i]))continue;
                    const struct BrookGpuWindowIdentity *id=&directOffer[i]->packet.identity;
                    for(unsigned j=0;j<layers.count;++j)if(frameSources[j].window==id->window &&
                        frameSources[j].incarnation==id->incarnation && frameSources[j].commit==id->commit)frameSources[j].commit=0;
                    desktop_gpu_channel_unselect(&g_gpuChannel,directOffer[i],frame);
                }
                /* Rebased: the carried frame is already on screen and no
                 * younger write can precede this one, so present only this
                 * frame's own (aligned) changes; they were drawn too. */
                struct DesktopDamageSet presentDamage=damage,ownAligned;
                if(rebased && own.count && desktop_graphics_damage(&own,width,height,&ownAligned))presentDamage=ownAligned;
                if(qpartial){regionBatch.count=presentDamage.count;
                    for(uint32_t i=0;i<presentDamage.count;++i){const struct DesktopDamageRect *r=&presentDamage.rects[i];
                        regionBatch.regions[i]=(struct BrookGpuPresentRegion){((uint64_t)r->top*width+(uint64_t)r->left)*4u,
                            (uint32_t)r->left,(uint32_t)r->top,(uint32_t)(r->right-r->left),(uint32_t)(r->bottom-r->top),width,0};}
                    /* Zero-copy: the kernel is told every region drawn into the
                     * image (own damage plus buffer-age repair) so its "flush"
                     * mode writes them all back. regionBatch keeps the frame's
                     * own damage: the pipeline carries it as the next frame's
                     * damage, and carrying the repair (or a full draw) made
                     * every other frame full (gen 380). */
                    if(ringImage>=0 && g_scanoutActive){
                        const struct DesktopDamageSet drawn=ringDrawPartial?ringDraw:(struct DesktopDamageSet){1,{{0,0,width,height}}};
                        kernelRegions.count=drawn.count;hasKernelRegions=1;
                        for(uint32_t i=0;i<drawn.count;++i){const struct DesktopDamageRect *r=&drawn.rects[i];
                            kernelRegions.regions[i]=(struct BrookGpuPresentRegion){((uint64_t)r->top*width+(uint64_t)r->left)*4u,
                                (uint32_t)r->left,(uint32_t)r->top,(uint32_t)(r->right-r->left),(uint32_t)(r->bottom-r->top),width,0};}
                    }
                }
            }else{
                ++g_quadFallback;
                if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RELEASE,ticket,0,0,0,0)){
                    fprintf(stderr,"DESKTOP_QUAD_RELEASE_UNCERTAIN resources retained\n");renderer_exit_for_restart("quad_release_uncertain",0);}
                ticket=-1;
                if(getenv("BROOK_RENDER_DIAGNOSTIC"))fprintf(stderr,"DESKTOP_QUAD_REJECTED compute fallback\n");
            }
        }else ++g_quadFallback;
        if(!quadUsed)for(unsigned i=0;i<layers.count;++i)frameSources[i].omitted=0;
    }
    if(!quadUsed && sharedUsed){
        g_sharedLayersHoldNs=monotonic_ns()+1000000000ull;++g_sharedLayerFallbacks;stage="shared_fallback";goto done;}
    if(!quadUsed){
        /* Only the quad pass samples tiled sources. Retire such offers to the
         * provider's detiled CPU source and redraw next frame. */
        int tiled=0;
        for(unsigned i=0;i<count;++i)if(directSource[i] && sourceModifier[i] && directOffer[i]){
            if(!directOffer[i]->failed){static unsigned logged;if(logged++<8)fprintf(stderr,
                "DESKTOP_GPU_SOURCE_TILED_FALLBACK window=%u commit=%llu modifier=0x%llx (quad pass did not draw it; CPU source)\n",
                directOffer[i]->packet.identity.window,(unsigned long long)directOffer[i]->packet.identity.commit,(unsigned long long)sourceModifier[i]);}
            directOffer[i]->failed=directOffer[i]->retire=1;directOffer[i]->current=0;tiled=1;}
        if(tiled){stage="tiled_fallback";goto done;}
    }
    // Keep an active ring's fallback on a complete registered image.
    // A packed partial buffer would make the kernel leave zero-copy.
    if(!quadUsed && ringImage>=0 && (g_scanoutActive || g_scanoutRequested))attemptPartial=0;
    if(quadUsed){}
    else if(attemptPartial){
        stage="batch_prepare";
        const uint64_t bytes=(damagePixels+(uint64_t)(damage.count-1)*(DESKTOP_TILE_ALIGNMENT_WORDS-1))*4;
        size_t sourceWords[BROOK_VK_MAX_LAYERS],culledWords[BROOK_VK_MAX_LAYERS];
        struct DesktopPackedTile tiles[BROOK_VK_MAX_TILES];struct BrookVkExternalSource batchSources[BROOK_VK_MAX_LAYERS];
        uint32_t culledScene[SCENE_HEADER],selected[BROOK_VK_MAX_LAYERS];size_t batchCount=0;
        for(unsigned i=0;i<count;++i)sourceWords[i]=sources[i].words;
        if(!desktop_tile_cull_policy(scene,words,sourceWords,count,&damage,culledScene,SCENE_HEADER,selected,&batchCount,
                                     getenv("BROOK_RENDER_OCCLUSION")!=NULL))goto done;
        traceLayers=(uint32_t)batchCount;
        if(getenv("BROOK_RENDER_TIMING"))fprintf(stderr,"DESKTOP_RENDERER_CULL input=%u retained=%zu\n",count,batchCount);
        if(getenv("BROOK_RENDER_TRACE_OCCLUSION")){
            uint32_t ignored[SCENE_HEADER],referenceIndices[BROOK_VK_MAX_LAYERS];size_t referenceCount=0;
            if(!desktop_tile_cull_policy(scene,words,sourceWords,count,&damage,ignored,SCENE_HEADER,referenceIndices,&referenceCount,0))goto done;
            if(referenceCount>batchCount)fprintf(stderr,"DESKTOP_RENDERER_OCCLUDED input=%u retained=%zu baseline=%zu\n",count,batchCount,referenceCount);
        }
        uint8_t used[BROOK_VK_MAX_LAYERS]={0};
        for(size_t i=0;i<batchCount;++i){batchSources[i]=sources[selected[i]];culledWords[i]=sourceWords[selected[i]];
            used[selected[i]]=1;frameDirect+=directSource[selected[i]];}
        // A partial frame must only advance commit barriers for content that
        // was actually sampled by at least one submitted tile.
        if(!async_sources_mark_omitted(frameSources,layers.count,clientSourceIndex,desktop_offer_used_merge(directOffer,used,count,mergedUsed),count))goto done;
        for(unsigned i=0;i<count;++i)if(directOffer[i] && !used[i] && !desktop_offer_slot_used(directOffer,used,count,directOffer[i])){
            const struct BrookGpuWindowIdentity *id=&directOffer[i]->packet.identity;
            if(getenv("BROOK_RENDER_TRACE_OCCLUSION"))fprintf(stderr,"DESKTOP_RENDERER_CULLED_DIRECT window=%u incarnation=%llu commit=%llu\n",
                id->window,(unsigned long long)id->incarnation,(unsigned long long)id->commit);
            for(unsigned j=0;j<layers.count;++j)if(frameSources[j].window==id->window &&
                frameSources[j].incarnation==id->incarnation && frameSources[j].commit==id->commit)
                frameSources[j].commit=0;
            desktop_gpu_channel_unselect(&g_gpuChannel,directOffer[i],frame);
        }
        status=BROOK_VK_REJECTED;statsDraws=damage.count;
        if(pending && ctx->graphics && getenv("BROOK_RENDER_GRAPHICS_PARTIAL") && !(width&15u) &&
           batchCount<=BROOK_VK_GRAPHICS_MAX_LAYERS && !getenv("BROOK_RENDER_TEST_BLOCKED_FENCE")){
            struct BrookVkGraphicsBuffer inputs[BROOK_VK_GRAPHICS_MAX_LAYERS];
            struct BrookVkGraphicsRegion regions[BROOK_VK_GRAPHICS_MAX_REGIONS];int validInputs=1;
            for(size_t i=0;i<batchCount;++i){
                struct BrookVkSceneLayer l;memcpy(&l,culledScene+BROOK_VK_SCENE_HEADER+i*BROOK_VK_LAYER_WORDS,sizeof(l));
                if(batchSources[i].words>UINT64_MAX/4u)validInputs=0;
                inputs[i]=(struct BrookVkGraphicsBuffer){batchSources[i].fd,batchSources[i].syncFd,l.sourceWidth,l.sourceHeight,
                    l.sourceOffsetWords,l.sourceStrideWords,(uint64_t)batchSources[i].words*4u};
            }
            regionBatch.count=damage.count;
            for(uint32_t i=0;i<damage.count;++i){const struct DesktopDamageRect *r=&damage.rects[i];
                regions[i]=(struct BrookVkGraphicsRegion){(uint32_t)r->left,(uint32_t)r->top,
                    (uint32_t)(r->right-r->left),(uint32_t)(r->bottom-r->top)};
                const uint64_t offset=((uint64_t)r->top*width+(uint64_t)r->left)*4u;
                regionBatch.regions[i]=(struct BrookGpuPresentRegion){offset,(uint32_t)r->left,(uint32_t)r->top,
                    (uint32_t)(r->right-r->left),(uint32_t)(r->bottom-r->top),width,0};
                if(offset&63u)validInputs=0;
            }
            if(validInputs){
                stage="graphics_partial_reserve";
                ticket=syscall(BROOK_SYS_GPU_HANDOFF_CTL,baselineTicket?BROOK_GPU_HANDOFF_RESERVE_DEPENDENT:BROOK_GPU_HANDOFF_RESERVE,
                    ctx->output,baselineTicket,0,0,0);if(ticket<=0)goto done;
                struct BrookVkGraphicsBuffer output={ctx->output,-1,width,height,0,width,(uint64_t)width*height*4u};
                statsSubmitStart=monotonic_ns();
                if(getenv("BROOK_RENDER_TIMELINE"))traceSubmitStart=statsSubmitStart;
                status=brook_vk_graphics_pass_submit_regions(ctx->graphics,culledScene,SCENE_HEADER,inputs,batchCount,&output,regions,damage.count);
                if(status==BROOK_VK_PENDING){graphicsUsed=1;++g_graphicsSubmitted;}
                else if(status==BROOK_VK_UNCERTAIN){fprintf(stderr,"DESKTOP_GRAPHICS_PARTIAL_UNCERTAIN resources retained\n");renderer_exit_for_restart("graphics_partial_uncertain",0);}
                else {
                    ++g_graphicsFallback;
                    if(syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RELEASE,ticket,0,0,0,0)){
                        fprintf(stderr,"DESKTOP_GRAPHICS_RELEASE_UNCERTAIN resources retained\n");renderer_exit_for_restart("graphics_release_uncertain",0);}
                    ticket=-1;
                }
            }
        }
        if(!graphicsUsed){
        if(source_ensure(drm,bytes,&ctx->batchBackdrop) || batch_output_ensure(ctx,bytes))goto done;
        if(!desktop_tile_pack(culledScene,SCENE_HEADER,culledWords,batchCount,&damage,background->map,ctx->batchBackdrop.map,ctx->batchBackdrop.size/4,
                              ctx->batchScenes,(size_t)BROOK_VK_MAX_TILES*BROOK_VK_TILE_STRIDE,tiles,BROOK_VK_MAX_TILES))goto done;
        if(getenv("BROOK_RENDER_TEST_EXPIRE_ONCE") && !ctx->expiryInjected){
            ctx->expiryInjected=1;fprintf(stderr,"DESKTOP_RENDERER_INJECT_LEASE_EXPIRY\n");usleep(650000);
        }
        batchSources[0]=(struct BrookVkExternalSource){ctx->batchBackdrop.fd,ctx->batchBackdrop.size/4,-1};
        regionBatch.count=damage.count;
        for(uint32_t i=0;i<damage.count;++i){const struct DesktopPackedTile *t=&tiles[i];
            regionBatch.regions[i]=(struct BrookGpuPresentRegion){t->offsetBytes,t->x,t->y,t->width,t->height,t->width,0};}
        stage="batch_reserve";ticket=reserve_output(ctx->batchOutput,baselineTicket,pipe,&rebased);if(ticket<=0)goto done;
        stage="batch_test_arm";testArmed=arm_test_block(ticket);if(testArmed<0)goto done;
        stage="batch_compose";
        statsSubmitStart=monotonic_ns();
        if(pending && getenv("BROOK_RENDER_TIMELINE"))traceSubmitStart=statsSubmitStart;
        status=pending?brook_vk_renderer_submit_batch_output(ctx->batchRenderer,ctx->batchScenes,(size_t)damage.count*BROOK_VK_TILE_STRIDE,
                   damage.count,batchSources,batchCount,ctx->batchOutput,ctx->batchOutputBytes/4):
            brook_vk_renderer_compose_batch_output(ctx->batchRenderer,ctx->batchScenes,(size_t)damage.count*BROOK_VK_TILE_STRIDE,
                   damage.count,batchSources,batchCount,ctx->batchOutput,ctx->batchOutputBytes/4,testArmed?100000000ULL:10000000000ULL);
        }
    }else{
        for(unsigned i=0;i<count;++i)frameDirect+=directSource[i];
        statsDraws=1;
        stage="full_reserve";ticket=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RESERVE,ctx->output,0,0,0,0);
        if(ticket<=0){result=scanout_reserve_wait(ringImage);goto done;}
        stage="full_test_arm";testArmed=arm_test_block(ticket);if(testArmed<0)goto done;
        stage="full_compose";
        statsSubmitStart=monotonic_ns();
        if(pending && getenv("BROOK_RENDER_TIMELINE"))traceSubmitStart=statsSubmitStart;
        status=BROOK_VK_REJECTED;
        if(pending && ctx->graphics && !testArmed && count<=BROOK_VK_GRAPHICS_MAX_LAYERS){
            struct BrookVkGraphicsBuffer inputs[BROOK_VK_GRAPHICS_MAX_LAYERS];
            int validInputs=1;
            for(unsigned i=0;i<count;++i){
                struct BrookVkSceneLayer l;memcpy(&l,scene+BROOK_VK_SCENE_HEADER+i*BROOK_VK_LAYER_WORDS,sizeof(l));
                if(sources[i].words>UINT64_MAX/4u)validInputs=0;
                inputs[i]=(struct BrookVkGraphicsBuffer){sources[i].fd,sources[i].syncFd,l.sourceWidth,l.sourceHeight,
                    l.sourceOffsetWords,l.sourceStrideWords,(uint64_t)sources[i].words*4u};
            }
            struct BrookVkGraphicsBuffer output={ctx->output,-1,width,height,0,width,(uint64_t)width*height*4u};
            if(validInputs)status=brook_vk_graphics_pass_submit_scene(ctx->graphics,scene,words,inputs,count,&output);
            if(status==BROOK_VK_PENDING){graphicsUsed=1;++g_graphicsSubmitted;}
            else if(status==BROOK_VK_REJECTED)++g_graphicsFallback;
            if(status==BROOK_VK_UNCERTAIN){fprintf(stderr,"DESKTOP_GRAPHICS_SUBMIT_UNCERTAIN resources retained\n");renderer_exit_for_restart("graphics_submit_uncertain",0);}
            if(status==BROOK_VK_REJECTED && getenv("BROOK_RENDER_DIAGNOSTIC"))fprintf(stderr,"DESKTOP_GRAPHICS_REJECTED compute fallback\n");
        }
        if(status==BROOK_VK_REJECTED)
            status=pending?brook_vk_renderer_submit_batch_output(ctx->renderer,scene,words,1,sources,count,ctx->output,(size_t)width*height):
                brook_vk_renderer_compose_multi_output(ctx->renderer,scene,words,sources,count,ctx->output,(size_t)width*height,testArmed?100000000ULL:10000000000ULL);
    }
    if(blur.count && !quadUsed)disable_backdrop();
    if(ringImage>=0 && (status==BROOK_VK_PENDING || status==BROOK_VK_COMPLETE)){
        if(quadUsed || !attemptPartial){
            /* The image was written: complete for this frame. */
            desktop_buffer_age_commit(&g_ring.age,(unsigned)ringImage,&damage,!(quadUsed && attemptPartial));
            if(pending && status==BROOK_VK_PENDING)desktop_scanout_ring_begin(&g_ring,(unsigned)ringImage);
            else ringImage=-1; /* synchronous: retired below, not in flight */
            if(quadUsed && ringDrawPartial){++g_scanoutPartialDraws;
                for(uint32_t i=0;i<ringDraw.count;++i)g_scanoutRepairPixels+=(uint64_t)(ringDraw.rects[i].right-ringDraw.rects[i].left)*
                    (uint64_t)(ringDraw.rects[i].bottom-ringDraw.rects[i].top);}
            else ++g_scanoutFullDraws;
        }else{desktop_buffer_age_reset(&g_ring.age);ringImage=-1;} /* a non-image frame: the images missed its damage */
    }
    /* Compute shades every layer at every damaged pixel. */
    statsDamage=attemptPartial?damagePixels:(uint64_t)width*height;
    if(!quadUsed)statsShaded=statsDamage*traceLayers;
    if(pending && status==BROOK_VK_PENDING){
        desktop_stats_submitted(&g_stats,pipe && pipe->carry?1u:pipe?0u:quiescent?0u:1u,carried,
            desktop_pipeline_full_reason(!attemptPartial,baselineOk,!pending || asyncPartial,wantPixels,(uint64_t)width*height));
        uint32_t skipped=0;uint64_t skippedBytes=0;
        for(unsigned i=0;i<layers.count;++i)if(skipMask&~dropMask&(1u<<i)){++skipped;skippedBytes+=layers.layers[i].bytes;}
        uint64_t now=monotonic_ns();
        /* Own damage as it would be presented (aligned) against what this
         * frame presents, the difference being carried from older frames. */
        uint64_t ownPixels=0,regionPixels=0;
        {struct DesktopDamageSet ownAligned;const struct DesktopDamageSet *o=&own;
         if(own.count && desktop_graphics_damage(&own,width,height,&ownAligned))o=&ownAligned;
         for(uint32_t i=0;i<o->count;++i)ownPixels+=(uint64_t)(o->rects[i].right-o->rects[i].left)*(uint64_t)(o->rects[i].bottom-o->rects[i].top);
         for(uint32_t i=0;i<regionBatch.count;++i)regionPixels+=(uint64_t)regionBatch.regions[i].width*regionBatch.regions[i].height;}
        *pending=(struct PendingDesktopFrame){.ticket=ticket,.frame=frame,.started=now,.traceStart=timing[0],
            .traceSubmitStart=traceSubmitStart,.statsSubmitStart=statsSubmitStart,.traceReceived=traceReceived,.traceWindow=traceWindow,.traceIncarnation=traceIncarnation,.traceCommit=traceCommit,
            .traceChannel=traceChannel,.traceQuery=traceQuery,.traceClients=timing[1],.traceBackdrop=timing[2],.traceChrome=chromeEndNs,.traceOverlay=timing[3],
            .tracePixels=attemptPartial?damagePixels:(uint64_t)width*height,.traceLayers=traceLayers,.traceRegions=attemptPartial?damage.count:1,
            .nextReport=now && now<=UINT64_MAX-30000000000ull?now+30000000000ull:0,
            .skippedBytes=skippedBytes,.width=width,.height=height,.visible=layers.count,.skippedLayers=skipped,.direct=frameDirect,
            .partial=attemptPartial,.graphics=graphicsUsed,.quad=quadUsed,.regions=regionBatch,.ringImage=ringImage+1,
            .kernelRegions=kernelRegions,.hasKernelRegions=hasKernelRegions,.cursorEpoch=cursorEpoch,
            .drawPixels=quadUsed?plan_draw_pixels(ctx->plan):0,.drawPartial=ringImage>=0?ringDrawPartial:attemptPartial,
            .statsLayers=traceLayers,.statsDraws=statsDraws,.statsShaded=statsShaded,.statsDamage=statsDamage,
            .rainRevision=rainFrame,.snowRevision=quadUsed?snowFrame:0,
            .snowHeads=quadUsed?snowHeads:0,.drawHeads=quadUsed && snowHeads?
                desktop_snow_draw_heads(g_snowPlan->heads,g_snowPlan->head_count,ctx->plan->regions,ctx->plan->regionCount):0,.rainEligible=quadUsed && rainVisible,.bodies=bodies,
            .rainApplied=quadUsed?brook_vk_quad_pass_rain_applied(ctx->quad):0.0f,
            .damage={identity.display,identity.generation,width,height,footprint},.overlay=frameOverlay,
            .carryExcess=attemptPartial && desktop_pipeline_carry_excess(ownPixels,regionPixels,desktop_pipeline_carry_slack(g_carrySlack,width,height))};
        glass_rain_submitted(&g_rain,rainFrame);
        desktop_snow_submit(g_snow,pending->snowRevision);
        memcpy(pending->sources,frameSources,sizeof(frameSources));
        /* The dominant app's frame is on its way: release its frame
         * callbacks now rather than after the OS present. */
        if(g_app.app && dominant>=0 && frameSources[dominant].commit &&
           desktop_gpu_channel_notify_early(&g_gpuChannel,frame,layers.layers[dominant].window))++g_app.earlyNotifies;
        if(pointerOnly){++g_app.pointerOnly;if(dominant>=0)++g_app.pointerOnlyDriven;}
        if(g_app.direct==DIRECT_MODE_SHADOW)
            (void)direct_scanout_evaluate(dominant,&layers,track,dominant>=0?layerOffer[dominant]:NULL,
                dominant>=0 && frameSources[dominant].commit,&frameOverlay,focus.shell,ctx->scanoutCount && g_scanoutActive,0,0,width,height,0,NULL,NULL);
        pending->statsCpuNs=frame_thread_cpu_add(0,statsCpuStart,frame_thread_cpu_ns());
        pending->statsGpuReady=sourcesReady;
        return 1;
    }
    if(status==BROOK_VK_UNCERTAIN){
        struct BrookVkFailure failure=brook_vk_renderer_failure(attemptPartial?ctx->batchRenderer:ctx->renderer);
        fprintf(stderr,"DESKTOP_RENDERER_UNCERTAIN stage=%d vk_result=%d resources retained\n",failure.stage,failure.result);
        // A timeout is not completion. Keep all GPU resources untouched until
        // both the kernel handoff fence and the Vulkan fence confirm success.
        struct PendingDesktopFence pending={.ticket=ticket,.renderer=attemptPartial?&ctx->batchRenderer:&ctx->renderer};
        const struct DesktopFenceRecoveryOps ops={&pending,pending_observe,pending_retire,pending_release};
        const uint64_t reportDelay=testArmed?1000000000ull:30000000000ull;
        uint64_t started=monotonic_ns(),nextReport=started && started<=UINT64_MAX-reportDelay?started+reportDelay:0;
        for(;;){
            enum DesktopFenceRecovery recovery=desktop_fence_recovery_step(&ops);
            if(recovery==DESKTOP_FENCE_RECOVERED){
                ticket=-1;context_close(drm,ctx);
                fprintf(stderr,"DESKTOP_RENDERER_LATE_FENCE_RECOVERED\n");
                goto done;
            }
            if(recovery==DESKTOP_FENCE_RETAIN){
                fprintf(stderr,"DESKTOP_RENDERER_RELEASE_UNCERTAIN result=%ld errno=%d resources retained\n",pending.released,pending.releaseErrno);
                renderer_exit_for_restart("renderer_release_uncertain",0);
            }
            uint64_t now=monotonic_ns();
            if(nextReport && now>=nextReport){
                failure=brook_vk_renderer_failure(*pending.renderer);
                long cancelled=-1;int cancelErrno=0;
                if(pending.observed==0){
                    struct BlockedRecovery attempt={.ticket=ticket};
                    const struct DesktopBlockedRecoveryOps recover={&attempt,blocked_begin,blocked_status,blocked_abort,blocked_wait};
                    const enum DesktopBlockedRecovery outcome=desktop_blocked_recovery(&recover,40);
                    fprintf(stderr,"DESKTOP_BLOCKED_RECOVERY begin=%ld status=%ld abort=%ld outcome=%d\n",attempt.begin,attempt.status,attempt.abort,outcome);
                    if(outcome==DESKTOP_BLOCKED_EXIT){fflush(stderr);_exit(75);}
                    cancelled=attempt.begin;if(cancelled<0)cancelErrno=(int)-cancelled;
                }
                fprintf(stderr,"DESKTOP_RENDERER_STILL_UNCERTAIN elapsed_s=%lu vk_stage=%d vk_result=%d vk_fence_valid=%d vk_fence=%d handoff=%ld errno=%d cancel=%ld cancel_errno=%d resources retained\n",
                        (unsigned long)((now-started)/1000000000ull),failure.stage,failure.result,failure.fence_status_valid,failure.fence_status,
                        pending.observed,pending.observeErrno,cancelled,cancelErrno);
                nextReport=now<=UINT64_MAX-60000000000ull?now+60000000000ull:0;
            }
            stats_sleep(DESKTOP_WAIT_FENCE,250000);
        }
    }
    if(status!=BROOK_VK_COMPLETE)goto done;
    {
        BrookVkRenderer *measured=attemptPartial?ctx->batchRenderer:ctx->renderer;
        const uint64_t fenceWait=brook_vk_renderer_fence_wait_ns(measured);
        desktop_stats_duration(&g_stats.waits[DESKTOP_WAIT_FENCE],fenceWait);
        statsFenceCpuNs=brook_vk_renderer_fence_cpu_ns(measured);
        if(sourcesReady)statsGpuValid=brook_vk_renderer_gpu_timestamp_ns(measured,&statsGpuNs);
    }
    stage="observe";
    long observed=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_OBSERVE,ticket,0,0,0,0);
    if(observed!=1){
        const int observeErrno=observed<0?errno:0;
        fprintf(stderr,"DESKTOP_RENDERER_FENCE_UNKNOWN result=%ld errno=%d resources retained\n",observed,observeErrno);renderer_exit_for_restart("renderer_fence_unknown",0);
    }
    timing[4]=monotonic_ns();
    stage=attemptPartial?"region_present":"full_present";
    presentStartNs=monotonic_ns();
    int presentResult;
    if(attemptPartial){regionBatch.ticket=(uint64_t)ticket;
        if(hasKernelRegions)kernelRegions.ticket=(uint64_t)ticket;
        presentResult=(int)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_PRESENT_REGIONS,hasKernelRegions?&kernelRegions:&regionBatch,0,0,0,0);
    }else presentResult=present_full((uint64_t)ticket,width,height);
    stats_wait_end(DESKTOP_WAIT_HANDOFF,presentStartNs);
    if(presentResult){presentFailed=1;goto done;}
presented_frame:
    direct_scanout_repainted();
    if(ctx->scanoutCount)cursor_presented(cursorEpoch);
    *presentedNs=monotonic_ns();ctx->lastPresentNs=*presentedNs;timing[5]=*presentedNs;ticket=-1;*visible=layers.count;result=0;
    desktop_stats_presented(&g_stats,&(struct DesktopStatsFrame){frameSources,layers.count,frameDirect,attemptPartial,graphicsUsed,
        *presentedNs,timing[0],statsSubmitStart,timing[4],statsGpuNs,statsGpuValid,
        graphicsUsed?DESKTOP_STATS_PATH_GRAPHICS:DESKTOP_STATS_PATH_COMPUTE,
        traceLayers,statsDraws,statsShaded,statsDamage});
    g_lastPresentNs=*presentedNs;
    if((fullscreenCopied && !lightSiblingDraw) || (fullscreenScanned && !siblingDraw.count))
        desktop_nv_report_occlusion(scene,holes,directOffer,NULL,count,blur.count,
            fullscreenLayer>=0?layerOffer[fullscreenLayer]:NULL,frame);
    desktop_gpu_channel_presented(&g_gpuChannel,frame);
    if(getenv("BROOK_RENDER_TRACE_OCCLUSION"))for(unsigned i=0;i<count;++i){
        const struct DesktopGpuOffer *offer=directOffer[i];if(!offer || offer->state!=2)continue;
        const struct BrookGpuWindowIdentity *id=&offer->packet.identity;
        fprintf(stderr,"DESKTOP_RENDERER_PRESENTED_DIRECT window=%u incarnation=%llu commit=%llu\n",
            id->window,(unsigned long long)id->incarnation,(unsigned long long)id->commit);
    }
    g_gpuDirectLayers+=frameDirect;
    for(unsigned i=0;i<layers.count;++i)if(skipMask&~dropMask&(1u<<i)){
        ++g_gpuSkippedLayers;g_gpuSkippedBytes+=layers.layers[i].bytes;
    }
    if(getenv("BROOK_RENDER_GPU_SOURCE_TRACE"))for(unsigned i=0;i<count;++i){
        const struct DesktopGpuOffer *offer=directOffer[i];
        if(!offer || offer->state!=2)continue;
        const struct BrookGpuWindowIdentity *id=&offer->packet.identity;
        if(id->window && id->window<=BROOK_DESKTOP_LAYER_LIMIT && g_gpuDirectTraced[id->window-1]!=id->incarnation){
            g_gpuDirectTraced[id->window-1]=id->incarnation;
            fprintf(stderr,"DESKTOP_RENDERER_DIRECT_WINDOW window=%u incarnation=%llu\n",id->window,(unsigned long long)id->incarnation);
        }
    }
#ifdef BROOK_RENDER_TEST_SOURCE_CRASH
    if(frameDirect){
        int marker=open("/tmp/brook-source-crash-once",O_WRONLY|O_CREAT|O_EXCL,0600);
        if(marker>=0){close(marker);fprintf(stderr,"DESKTOP_RENDERER_TEST_SOURCE_CRASH after present before ACK\n");kill(getpid(),SIGKILL);}
    }
#endif
    desktop_damage_commit(&ctx->damage,identity.display,identity.generation,width,height,footprint);
    if(g_trackDisplayed){
        if(track->valid){struct DesktopTrackState *shown=g_trackDisplayed;g_trackDisplayed=ctx->track;ctx->track=shown;}
        else g_trackDisplayed->valid=0;
    }
    desktop_overlay_presented(&g_overlayDisplayed,&g_overlayDisplayedTicket,&frameOverlay,0);
    ctx->lastPartial=attemptPartial;
    if(getenv("BROOK_RENDER_TIMING_AGGREGATE") && timing[0] && timing[5]>=timing[4]){
        const uint64_t stageNs[6]={timing[1]-timing[0],timing[2]-timing[1],chromeEndNs-timing[2],
            timing[3]-chromeEndNs,timing[4]-timing[3],timing[5]-timing[4]};
        for(unsigned i=0;i<6;++i)g_stageTiming.sum[i]+=stageNs[i];
        uint64_t total=timing[5]-timing[0];if(total>g_stageTiming.maxTotal)g_stageTiming.maxTotal=total;
        if(++g_stageTiming.frames==120){
            struct BrookVkTiming full=brook_vk_renderer_take_timing(ctx->renderer);
            struct BrookVkTiming batch=brook_vk_renderer_take_timing(ctx->batchRenderer);
            uint64_t samples=full.samples+batch.samples;
            if(samples)fprintf(stderr,"DESKTOP_VK_TIMING_AVG samples=%llu import_ms=%llu compose_ms=%llu cleanup_ms=%llu\n",
                (unsigned long long)samples,(unsigned long long)((full.import_ns+batch.import_ns)/samples/1000000ull),
                (unsigned long long)((full.compose_ns+batch.compose_ns)/samples/1000000ull),
                (unsigned long long)((full.cleanup_ns+batch.cleanup_ns)/samples/1000000ull));
            if(full.cache_hits+batch.cache_hits+full.cache_inserts+batch.cache_inserts)
                fprintf(stderr,"DESKTOP_VK_IMPORT_CACHE hits=%llu inserts=%llu evictions=%llu\n",
                    (unsigned long long)(full.cache_hits+batch.cache_hits),(unsigned long long)(full.cache_inserts+batch.cache_inserts),
                    (unsigned long long)(full.cache_evictions+batch.cache_evictions));
            fprintf(stderr,"DESKTOP_RENDERER_TIMING_AVG frames=120 client_ms=%llu backdrop_ms=%llu chrome_ms=%llu overlay_ms=%llu gpu_ms=%llu present_ms=%llu max_total_ms=%llu\n",
                (unsigned long long)(g_stageTiming.sum[0]/120000000ull),(unsigned long long)(g_stageTiming.sum[1]/120000000ull),
                (unsigned long long)(g_stageTiming.sum[2]/120000000ull),(unsigned long long)(g_stageTiming.sum[3]/120000000ull),
                (unsigned long long)(g_stageTiming.sum[4]/120000000ull),(unsigned long long)(g_stageTiming.sum[5]/120000000ull),
                (unsigned long long)(g_stageTiming.maxTotal/1000000ull));
            memset(&g_stageTiming,0,sizeof(g_stageTiming));
        }
    }
    if(getenv("BROOK_RENDER_TIMING") && timing[0] && timing[5]>=timing[4])
        fprintf(stderr,"DESKTOP_RENDERER_TIMING client_ms=%lu backdrop_ms=%lu chrome_ms=%lu overlay_ms=%lu gpu_ms=%lu present_ms=%lu\n",
            (unsigned long)((timing[1]-timing[0])/1000000ull),(unsigned long)((timing[2]-timing[1])/1000000ull),
            (unsigned long)((chromeEndNs-timing[2])/1000000ull),(unsigned long)((timing[3]-chromeEndNs)/1000000ull),
            (unsigned long)((timing[4]-timing[3])/1000000ull),
            (unsigned long)((timing[5]-timing[4])/1000000ull));
done:
    savedErrno=errno;
    if(fullscreenObserved){
        const enum FullscreenOutcome outcome=result==0?(fullscreenScanned?FULLSCREEN_SCANNED:fullscreenCopied?FULLSCREEN_COPIED:FULLSCREEN_COMPOSED):
            result==2?FULLSCREEN_SKIPPED:FULLSCREEN_FAILED;
        struct FullscreenCounters *stats=&g_fullscreenStats[outcome];
        ++stats->commits[desktop_fullscreen_commit(&g_fullscreenShown,&fullscreenSource)];
        stats->latchDeferred+=fullscreenLatchDeferred;
        ++stats->reasons[fullscreenReason];
    }
    if(result==0 && (nv_fullscreen_copy_on() || g_nvDirectScanout))g_fullscreenShown=fullscreenSource;
    if(result==0){
        if(!fullscreenCopied && !fullscreenScanned)client_bodies_presented(&bodies,quadUsed);
        desktop_snow_retire(g_snow,snowFrame,quadUsed && !fullscreenCopied && !fullscreenScanned);
        if (quadUsed && !fullscreenCopied && !fullscreenScanned && snowHeads)
            desktop_snow_head_presented(g_snowHeads,snowHeads,
                desktop_snow_draw_heads(g_snowPlan->heads,g_snowPlan->head_count,ctx->plan->regions,ctx->plan->regionCount),
                statsGpuValid,statsGpuNs);
        if (statsGpuValid) snow_measure_lite(ctx->snowTier,monotonic_ns(),statsGpuNs);
        glass_rain_record_presented(rainFrame,monotonic_ns(),quadUsed && rainVisible,
            quadUsed?brook_vk_quad_pass_rain_applied(ctx->quad):0.0f);
    }
    if(result==2 && g_nvGlass)
        GLASS_STAMP("{\"ev\":\"defer\",\"t0\":%llu,\"t\":%llu,\"frame\":%llu,\"reason\":\"%s\"}",
            (unsigned long long)timing[0],(unsigned long long)brook_frame_stamps_now(),
            (unsigned long long)frame,deferReason?deferReason:stage);
    if(result<0)g_failStage=stage;
    if(result<0){
        if(presentFailed){
            if(ctx->scanoutCount)desktop_buffer_age_reset(&g_ring.age);
            if(ctx->scanoutCount && savedErrno==EAGAIN)++g_scanoutPresentDefers;
            else {++g_stats.presentFailures;if(savedErrno==ESTALE)++g_stats.presentStale;}
        }else ++g_stats.prepareFailures;
    }
    /* A failed present may have changed what is on screen. */
    if(result<0 && presentFailed && g_trackDisplayed)g_trackDisplayed->valid=0;
    if(result<0 && g_directMachine.held)direct_scanout_leave();
    if(frame!=g_directPending.frame)desktop_gpu_channel_finish(&g_gpuChannel,frame);
    if(ticket>0)(void)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RELEASE,ticket,0,0,0,0);
    if(attemptPartial && result<0)ctx->damage=(struct DesktopDamageState){0};
    if(result<0 && getenv("BROOK_RENDER_DIAGNOSTIC")){
        uint64_t now=monotonic_ns(),age=ctx->lastPresentNs && now>=ctx->lastPresentNs?(now-ctx->lastPresentNs)/1000000ull:0;
        uint64_t startAge=ctx->lastPresentNs && presentStartNs>=ctx->lastPresentNs?
            (presentStartNs-ctx->lastPresentNs)/1000000ull:0;
        fprintf(stderr,"DESKTOP_RENDERER_FAILURE stage=%s errno=%d age_ms=%lu present_start_age_ms=%lu\n",
                stage,savedErrno,(unsigned long)age,(unsigned long)startAge);
    }
    if(!result)desktop_stats_cpu_frame(&g_stats,desktop_stats_cpu_without_wait(
        frame_thread_cpu_add(0,statsCpuStart,frame_thread_cpu_ns()),statsFenceCpuNs));
    errno=savedErrno;
    return result;
}
static int composition_ready(struct RenderContext *ctx,BrookVkRenderer *renderer,struct PendingDesktopFrame *p){
    if(p->compositionReady)return 1;
    BrookVkResult status=p->quad?brook_vk_quad_pass_poll(ctx->quad):p->graphics?brook_vk_graphics_pass_poll(ctx->graphics):
        brook_vk_renderer_poll(renderer);
    if(status==BROOK_VK_PENDING){
        uint64_t now=monotonic_ns();
        if(!g_presentingTicket && p->nextReport && now>=p->nextReport){
            struct BlockedRecovery attempt={.ticket=p->ticket};
            const struct DesktopBlockedRecoveryOps recover={&attempt,blocked_begin,blocked_status,blocked_abort,blocked_wait};
            enum DesktopBlockedRecovery outcome=desktop_blocked_recovery(&recover,40);
            fprintf(stderr,"DESKTOP_ASYNC_BLOCKED_RECOVERY ticket=%ld begin=%ld status=%ld abort=%ld outcome=%d\n",
                    p->ticket,attempt.begin,attempt.status,attempt.abort,outcome);
            if(outcome==DESKTOP_BLOCKED_EXIT){fflush(stderr);_exit(75);}
            p->nextReport=now<=UINT64_MAX-60000000000ull?now+60000000000ull:0;
        }
        return 0;
    }
    if(status!=BROOK_VK_COMPLETE){
        if(p->graphics || p->quad){fprintf(stderr,"DESKTOP_%s_UNCERTAIN stage=fence result=%d vk_result=%d\n",p->quad?"QUAD":"GRAPHICS",status,
            p->quad?brook_vk_quad_pass_last_result(ctx->quad):0);renderer_exit_for_restart("quad_or_graphics_uncertain",0);}
        struct BrookVkFailure failure=brook_vk_renderer_failure(renderer);
        fprintf(stderr,"DESKTOP_ASYNC_UNCERTAIN stage=%d vk_result=%d resources retained\n",failure.stage,failure.result);
        renderer_exit_for_restart("async_uncertain",0);
    }
    p->compositionReady=1;p->statsFence=monotonic_ns();
    p->traceCompleted=getenv("BROOK_RENDER_TIMELINE")?monotonic_ns():0;
    return 1;
}

static int submit_present(struct PendingDesktopFrame *p){
    long observed=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_OBSERVE,p->ticket,0,0,0,0);
    if(observed!=1){fprintf(stderr,"DESKTOP_ASYNC_FENCE_UNKNOWN result=%ld errno=%d resources retained\n",observed,errno);renderer_exit_for_restart("async_fence_unknown",0);}
    if(!async_sources_presentable(g_asyncSourceBarriers,p->sources,p->visible)){
        if(getenv("BROOK_RENDER_ASYNC_TRACE"))fprintf(stderr,"DESKTOP_ASYNC_STALE_CPU ticket=%ld\n",p->ticket);
        ++g_stats.presentStaleSources;errno=ESTALE;return -1;
    }
    p->regions.ticket=(uint64_t)p->ticket;p->kernelRegions.ticket=(uint64_t)p->ticket;p->presentCallNs=monotonic_ns();
    if(p->partial){
        const long op=g_asyncPresent?BROOK_GPU_HANDOFF_QUEUE_REGIONS:BROOK_GPU_HANDOFF_PRESENT_REGIONS;
        return (int)syscall(BROOK_SYS_GPU_HANDOFF_CTL,op,p->hasKernelRegions?&p->kernelRegions:&p->regions,0,0,0,0);
    }
    if(!g_asyncPresent)return present_full((uint64_t)p->ticket,p->width,p->height);
    struct BrookGpuPresentFrame frame={(uint64_t)p->ticket,p->width,p->height,p->width,0};
    return (int)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_QUEUE_FRAME,&frame,0,0,0,0);
}

/* A submitted frame owns its context, sources, ticket and producer offers
 * until both Vulkan and the OS handoff report completion. */
static int retire_async_frame(struct RenderContext *ctx,struct PendingDesktopFrame *p,uint64_t *presented,struct DesktopDamageState *displayedDamage,uint64_t lastPresentedTicket){
    BrookVkRenderer *renderer=p->partial?ctx->batchRenderer:ctx->renderer;
    if(!composition_ready(ctx,renderer,p))return 0;
    int result;
    if(g_presentingTicket){
        if(g_presentingTicket!=p->ticket)return 0;
        const long status=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_PRESENT_RESULT,p->ticket,0,0,0,0);
        if(!status)return 0;
        if(status<0){
            fprintf(stderr,"DESKTOP_ASYNC_PRESENT_UNKNOWN ticket=%ld errno=%d resources retained\n",p->ticket,errno);
            renderer_exit_for_restart("async_present_unknown",0);
        }
        g_presentingTicket=0;
        result=status==1?0:-1;
        if(result)errno=(int)(status-1);
    }else {
        const uint64_t handoffStart=monotonic_ns();
        result=submit_present(p);
        stats_wait_end(DESKTOP_WAIT_HANDOFF,handoffStart);
        if(g_asyncPresent){
            if(!result){g_presentingTicket=p->ticket;return 0;}
            if(errno==EBUSY){++g_stats.presentBusy;return 0;}
        }
    }
    int savedErrno=errno;
    if(!result){
        if(!p->partial)direct_scanout_repainted();
        if(p->ringImage)cursor_presented(p->cursorEpoch);
        *presented=monotonic_ns();ctx->lastPresentNs=*presented;ctx->lastPartial=p->partial;
        client_bodies_presented(&p->bodies,p->quad);
        glass_rain_record_presented(p->rainRevision,*presented,p->rainEligible,p->rainApplied);
        desktop_snow_retire(g_snow,p->snowRevision,p->quad);
        desktop_async_damage_retire(displayedDamage,p->damage,p->partial,1);
        /* Gaps near the kernel's 500 ms present lease (a refused streak):
         * the software compositor may have shown a frame meanwhile. */
        if(g_lastPresentNs && *presented>g_lastPresentNs){const uint64_t gap=(*presented-g_lastPresentNs)/1000000ull;
            if(gap>g_stats.presentGapMaxMs)g_stats.presentGapMaxMs=gap;
            if(gap>=400)++g_stats.presentLeaseGaps;}
        g_lastPresentNs=*presented;
        if(g_trackDisplayed){
            if(ctx->track->valid && !p->tainted && (!lastPresentedTicket || (uint64_t)p->ticket>lastPresentedTicket)){
                struct DesktopTrackState *shown=g_trackDisplayed;g_trackDisplayed=ctx->track;ctx->track=shown;
            }else g_trackDisplayed->valid=0;
        }
        desktop_overlay_presented(&g_overlayDisplayed,&g_overlayDisplayedTicket,&p->overlay,(uint64_t)p->ticket);
        async_sources_committed(g_asyncSourceBarriers,p->sources,p->visible);
        desktop_gpu_channel_presented(&g_gpuChannel,p->frame);
        g_gpuDirectLayers+=p->direct;g_gpuSkippedLayers+=p->skippedLayers;g_gpuSkippedBytes+=p->skippedBytes;
        uint64_t gpuNs=0;const int gpuValid=p->statsGpuReady && (p->quad?brook_vk_quad_pass_gpu_timestamp_ns(ctx->quad,&gpuNs):
            p->graphics?brook_vk_graphics_pass_gpu_timestamp_ns(ctx->graphics,&gpuNs):brook_vk_renderer_gpu_timestamp_ns(renderer,&gpuNs));
        if (gpuValid) snow_measure_lite(ctx->snowTier,*presented,gpuNs);
        if (p->quad && p->snowHeads) desktop_snow_head_presented(g_snowHeads,p->snowHeads,p->drawHeads,gpuValid,gpuNs);
        desktop_stats_presented(&g_stats,&(struct DesktopStatsFrame){p->sources,p->visible,p->direct,p->partial,p->graphics,
            *presented,p->traceStart,p->statsSubmitStart,p->statsFence,gpuNs,gpuValid,
            p->quad?DESKTOP_STATS_PATH_QUAD:p->graphics?DESKTOP_STATS_PATH_GRAPHICS:DESKTOP_STATS_PATH_COMPUTE,
            p->statsLayers,p->statsDraws,p->statsShaded,p->statsDamage});
        if(getenv("BROOK_RENDER_ASYNC_TRACE"))for(unsigned i=0;i<p->visible;++i){const struct AsyncWindowSource *s=&p->sources[i];
            fprintf(stderr,"DESKTOP_ASYNC_SOURCE ticket=%ld window=%u incarnation=%llu generation=%llu source=%s commit=%llu snapshot_commit=%llu omitted=%u\n",
                p->ticket,s->window,(unsigned long long)s->incarnation,(unsigned long long)s->generation,
                s->commit?"gpu":"cpu",(unsigned long long)s->commit,(unsigned long long)s->snapshotCommit,s->omitted);}
    }else {
        glass_rain_retired(&g_rain,p->rainRevision,0,0);
        desktop_snow_retire(g_snow,p->snowRevision,0);
        if(p->ringImage)desktop_buffer_age_reset(&g_ring.age);
        if(p->ringImage && savedErrno==EAGAIN)++g_scanoutPresentDefers;
        else {++g_stats.presentFailures;if(savedErrno==ESTALE)++g_stats.presentStale;}
        /* An older ticket refused behind a newer accepted one left the
         * screen alone (pipelined frames never present out of order). */
        if(g_trackDisplayed && !(g_pipeline>1 && lastPresentedTicket && (uint64_t)p->ticket<lastPresentedTicket))g_trackDisplayed->valid=0;
        if(!lastPresentedTicket || (uint64_t)p->ticket>lastPresentedTicket)
            desktop_async_damage_retire(displayedDamage,p->damage,p->partial,0);
        (void)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_RELEASE,p->ticket,0,0,0,0);}
    desktop_gpu_channel_finish(&g_gpuChannel,p->frame);
    if(!result){struct DesktopTimelineRow *t=&g_timeline[g_timelineCount++%DESKTOP_TIMELINE];
        *t=(struct DesktopTimelineRow){p->traceStart,p->statsSubmitStart,p->statsFence,p->presentCallNs,*presented,
            p->direct?p->traceCommit:0,p->drawPixels,p->ringImage-1,p->drawPartial};}
    if(p->ringImage){desktop_scanout_ring_end(&g_ring,(unsigned)(p->ringImage-1));p->ringImage=0;}
    if(!result && p->graphics && getenv("BROOK_RENDER_GRAPHICS_TIMING") && p->traceStart && p->traceSubmitStart &&
       p->traceSubmitStart>=p->traceStart && p->started>=p->traceSubmitStart && p->traceCompleted>=p->started && *presented>=p->traceCompleted){
        static unsigned samples;
        if(samples++<128){
            uint64_t gpuNs=0;const int valid=brook_vk_graphics_pass_gpu_timestamp_ns(ctx->graphics,&gpuNs);
            fprintf(stderr,"DESKTOP_GRAPHICS_TIMING prepare_ns=%llu submit_ns=%llu wait_ns=%llu present_ns=%llu gpu_ns=%llu gpu_valid=%d direct=%u\n",
                (unsigned long long)(p->traceSubmitStart-p->traceStart),(unsigned long long)(p->started-p->traceSubmitStart),
                (unsigned long long)(p->traceCompleted-p->started),(unsigned long long)(*presented-p->traceCompleted),
                (unsigned long long)gpuNs,valid,p->direct);
        }
    }
    const int timelineAll=getenv("BROOK_RENDER_TIMELINE_ALL")!=NULL;
    if(timelineAll && !result && p->direct==1 && p->traceReceived)g_asyncTimelineAllArmed=1;
    if(!result && p->traceSubmitStart && p->traceCompleted &&
       ((p->direct==1 && p->traceReceived) || (timelineAll && g_asyncTimelineAllArmed))){
        const uint64_t finish=monotonic_ns();
        uint64_t gpuNs=0;const int gpuValid=p->quad?brook_vk_quad_pass_gpu_timestamp_ns(ctx->quad,&gpuNs):
            p->graphics?brook_vk_graphics_pass_gpu_timestamp_ns(ctx->graphics,&gpuNs):brook_vk_renderer_gpu_timestamp_ns(renderer,&gpuNs);
        const unsigned limit=timelineAll?512:64;
        if(g_asyncTimelineCount<limit)g_asyncTimeline[g_asyncTimelineCount++]=(struct AsyncTimelineRow){
            p->frame,(uint64_t)p->ticket,p->traceWindow,p->traceIncarnation,p->traceCommit,p->traceReceived,
            p->traceStart,p->traceSubmitStart,p->started,p->traceCompleted,*presented,finish,gpuNs,(uint64_t)gpuValid,
            p->traceChannel,p->traceQuery,p->traceClients,p->traceBackdrop,p->traceChrome,p->traceOverlay,p->tracePixels,p->traceLayers,p->traceRegions,
            p->quad?2u:(uint32_t)p->graphics,(uint32_t)p->partial};
        else ++g_asyncTimelineDropped;
    }
    *p=(struct PendingDesktopFrame){0};errno=savedErrno;return result?-1:1;
}
static int retire_async_frame_timed(struct RenderContext *ctx,struct PendingDesktopFrame *p,uint64_t *presented,
        struct DesktopDamageState *displayedDamage,uint64_t lastPresentedTicket){
    const uint64_t previous=p->statsCpuNs,start=frame_thread_cpu_ns();
    const int result=retire_async_frame(ctx,p,presented,displayedDamage,lastPresentedTicket);
    const uint64_t total=frame_thread_cpu_add(previous,start,frame_thread_cpu_ns());
    if(!result)p->statsCpuNs=total;
    else if(result>0)desktop_stats_cpu_frame(&g_stats,total);
    return result;
}
/* Publish the counters as JSON: write a sibling temporary file and rename it
 * over the target, at most about once per second, on SIGUSR1, and at exit.
 * BROOK_RENDER_STATS_PATH overrides the path; an empty value disables it. */
static struct {const char *path;char temporary[256];uint64_t seq,startedNs,lastNs,failures;unsigned depth;int ready,enabled;} g_statsOutput;
static char g_statsJson[49152];
static void stats_init(unsigned depth){
    const char *path=getenv("BROOK_RENDER_STATS_PATH");if(!path)path="/tmp/brook-desktop-stats.json";
    g_statsOutput.path=path;g_statsOutput.depth=depth;g_statsOutput.startedNs=monotonic_ns();g_statsOutput.ready=1;
    const int n=snprintf(g_statsOutput.temporary,sizeof(g_statsOutput.temporary),"%s.tmp",path);
    g_statsOutput.enabled=*path && n>0 && (size_t)n<sizeof(g_statsOutput.temporary);
    struct sigaction request={0};request.sa_handler=stats_request_signal;request.sa_flags=SA_RESTART;sigemptyset(&request.sa_mask);
    (void)sigaction(SIGUSR1,&request,NULL);
}
static struct BrookVkBackdropStats desktop_backdrop_stats(void){
    struct BrookVkBackdropStats total=g_backdropRetired;
    for(unsigned i=0;i<g_contextCount;++i)
        backdrop_stats_merge(&total,brook_vk_quad_pass_backdrop_stats(g_contexts[i].quad));
    return total;
}
static void stats_publish(uint64_t now){
    const struct DesktopStatsMeta meta={++g_statsOutput.seq,now,g_statsOutput.startedNs,g_statsOutput.failures,(long)getpid(),
        g_statsOutput.depth,g_asyncPresent,getenv("BROOK_RENDER_GPU_TIMESTAMPS")!=NULL,g_pipeline};
    size_t length=desktop_stats_format(&g_stats,&meta,g_statsJson,sizeof(g_statsJson));
    /* Zero-copy ring counters and the frame timeline, spliced in before the
     * closing brace. */
    if(length){
        size_t end=length;while(end && g_statsJson[end-1]!='}')--end;
        if(end){char tail[4800],intensity[32]="null",snowHeadsJson[4*320]="";
            if(g_rainPresented.known)snprintf(intensity,sizeof(intensity),"%.3f",g_rainPresented.intensity);
            const struct BrookVkBackdropStats blur=desktop_backdrop_stats();
            /* Head-scoped snow (G4): per output, presented snow frames, snow GPU time
             * clipped to the head, and whole-frame GPU time of snow frames drawing there
             * ("solo": frames that drew on no other head). The aggregate fields above are
             * unchanged. */
            {size_t used=0;
             for(unsigned h=0;h<SNOW_HEAD_MAX && h<BROOK_OUTPUTS_MAX && g_snow;++h){
                 const struct QuadRect r=g_snow->heads[h].rect;const struct DesktopSnowHeadStats *s=&g_snowHeads[h];
                 if(quad_rect_empty(r) && !s->frames)continue;
                 const int k=snprintf(snowHeadsJson+used,sizeof(snowHeadsJson)-used,
                     "%s{\"index\":%u,\"id\":%u,\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"frames\":%llu,"
                     "\"gpu_ns\":%llu,\"gpu_timed_frames\":%u,\"frame_gpu_ns\":%llu,\"frame_timed\":%llu,"
                     "\"solo_frame_gpu_ns\":%llu,\"solo_timed\":%llu}",used?",":"",h,g_snow->heads[h].id,r.x0,r.y0,
                     r.x1-r.x0,r.y1-r.y0,(unsigned long long)s->frames,(unsigned long long)blur.snowHeadNs[h],
                     blur.snowHeadTimedFrames[h],(unsigned long long)s->frame_ns,(unsigned long long)s->frame_timed,
                     (unsigned long long)s->solo_ns,(unsigned long long)s->solo_timed);
                 if(k<0 || (size_t)k>=sizeof(snowHeadsJson)-used){snowHeadsJson[used]=0;break;}
                 used+=(size_t)k;}}
            const int n=snprintf(tail,sizeof(tail),",\"scanout\":{\"images\":%u,\"picks\":%llu,\"waits\":%llu,\"starved\":%llu,\"present_defers\":%llu,"
                "\"full_draws\":%llu,\"partial_draws\":%llu,\"repair_pixels\":%llu},\"overlay_only_skips\":%llu,\"overlay_bands_kept\":%llu,"
                "\"chrome\":{\"keep\":%d,\"keeps\":%llu,\"keep_misses\":%llu,\"captures\":%llu,\"bytes_copied\":%llu,"
                "\"spans\":%d,\"span_capture\":%d,\"span_captures\":%llu,\"span_layers\":%llu,\"opaque_spans\":%llu,\"interior_clears\":%llu},"
                "\"surfaces\":{\"records\":%d,\"queries\":%llu,\"shadows\":%llu,\"shadow_layers\":%llu,\"shadow_skips\":%llu,"
                "\"overlay_records\":%d,\"overlay_record_captures\":%llu,\"shared_fallbacks\":%llu},"
                "\"blur\":{\"enabled\":%d,\"capable\":%u,\"unavailable\":%d,\"rebuilds\":%llu,\"reuses\":%llu,\"layout_skips\":%llu,"
                "\"atlas_gpu_ns\":%llu,\"glass_gpu_ns\":%llu,\"frame_gpu_ns\":%llu,\"shell_gpu_ns\":%llu,\"timed_frames\":%u,"
                "\"atlas_timed_frames\":%u,\"tile_rebuilds\":%llu,\"tile_reuses\":%llu},"
                "\"gpu_channel\":{\"listening\":%d,\"connected\":%d,\"accept_blocked\":%d,\"accepted\":%llu,\"disconnected\":%llu,\"occluded_offers\":%llu},"
                "\"client\":{\"keep\":%d,\"keeps\":%llu,\"keep_misses\":%llu,\"captures\":%llu,\"bytes_copied\":%llu,\"bytes_kept\":%llu,\"band_reuses\":%llu,\"occluded\":%llu,\"dropped\":%llu,\"drop_frames\":%llu,\"cull\":%d},"
                "\"glass_bodies\":{\"requested\":%llu,\"admitted\":%llu,\"fallback\":%llu,\"stale\":%llu,\"atlas_rejected\":%llu},"
                "\"rain\":{\"mode\":\"%s\",\"driver\":\"%s\",\"scale_percent\":%u,\"status\":\"%s\",\"override\":\"%s\","
                "\"override_active\":%d,\"enabled\":%d,\"paused\":%d,\"source_available\":%d,"
                "\"eligible_presented\":%d,\"intensity\":%s,\"frames\":%llu},"
                "\"snow\":{\"kind\":\"%s\",\"amount\":%u,\"status\":\"%s\",\"phase\":\"%s\","
                "\"flakes\":%u,\"ledges\":%u,\"particles\":%u,\"frames\":%llu,\"gpu_ns\":%llu,"
                "\"gpu_timed_frames\":%u,\"cpu_ns\":%llu,\"height_steps\":%llu,\"height_cpu_ns\":%llu,\"height_cpu_max_ns\":%llu,"
                "\"enables\":%llu,\"heads\":[%s]}}\n",g_ring.count,
                (unsigned long long)g_scanoutPicks,(unsigned long long)g_scanoutWaits,(unsigned long long)g_scanoutStarved,
                (unsigned long long)g_scanoutPresentDefers,
                (unsigned long long)g_scanoutFullDraws,(unsigned long long)g_scanoutPartialDraws,(unsigned long long)g_scanoutRepairPixels,
                (unsigned long long)g_overlayOnlySkips,(unsigned long long)g_overlayBandsKept,g_chromeKeep,g_chromeStats.keeps,g_chromeStats.keepMisses,
                g_chromeStats.captures,g_chromeStats.bytesCopied,
                g_chromeSpans,g_chromeSpanCapture,g_surfaceStats.spanCaptures,g_surfaceStats.spanLayers,g_surfaceStats.opaqueSpans,
                g_surfaceStats.interiorClears,g_surfaceRecords,g_surfaceStats.queries,g_surfaceStats.shadows,g_surfaceStats.shadowLayers,
                g_surfaceStats.shadowSkips,g_overlayRecords,g_overlayRecordCaptures,g_sharedLayerFallbacks,
                g_backdropBlur,g_rendererCapsAccepted,g_backdropUnavailable,(unsigned long long)blur.rebuilds,(unsigned long long)blur.reuses,(unsigned long long)g_backdropSkips,
                (unsigned long long)blur.atlasNs,(unsigned long long)blur.glassNs,
                (unsigned long long)blur.frameNs,(unsigned long long)blur.shellNs,blur.timedFrames,
                blur.atlasTimedFrames,(unsigned long long)blur.tileRebuilds,(unsigned long long)blur.tileReuses,
                g_gpuChannel.listener>=0,g_gpuChannel.peer>=0,g_gpuChannel.blockAccept,
                (unsigned long long)g_gpuChannel.accepted,(unsigned long long)g_gpuChannel.disconnected,
                (unsigned long long)g_nvOccludedOffers,
                g_clientKeep,g_clientStats.keeps,g_clientStats.keepMisses,
                g_clientStats.captures,g_clientStats.bytesCopied,g_clientStats.bytesKept,g_clientStats.bandReuses,
                g_clientStats.occluded,g_clientStats.dropped,g_clientStats.dropFrames,g_cullOccluded,
                (unsigned long long)g_bodyStats.requested,(unsigned long long)g_bodyStats.admitted,
                (unsigned long long)g_bodyStats.fallback,(unsigned long long)g_bodyStats.stale,
                (unsigned long long)g_bodyStats.atlasRejected,
                brook_rain_mode_keys[g_rain.settings.mode],brook_rain_driver_keys[g_rain.settings.driver],g_rain.settings.scale,
                glass_rain_status(&g_rain),glass_rain_override_key(g_rain.override),
                glass_rain_effective_override(&g_rain)!=GLASS_RAIN_OVERRIDE_NONE,g_rain.enabled,g_rain.paused,glass_rain_source_available(&g_rain),g_rainPresented.eligible,intensity,
                (unsigned long long)g_rainFrames,brook_weather_kind_keys[g_weather.kind],g_weather.amount_percent,
                g_weather.kind!=BROOK_WEATHER_SNOW && !(g_snow && g_snow->leaving)?"off":
                    !g_snowRequested?"off":!g_snowCapable?"unsupported":g_snowThrottled?"throttled":
                    !g_snow?"clear":g_snow->paused?"fullscreen-paused":
                    g_snow->shower.falling || g_snow->ending || g_snow->leaving?"falling":"clear",
                g_snow && g_snow->leaving?"weather-fade":g_snow && g_snow->ending?"shower-ending":"steady",
                g_snow && !g_snow->paused?g_snow->flakes:0,g_snow && !g_snow->paused?g_snow->ledge_count:0,
                g_snow && !g_snow->paused?g_snow->particles:0,(unsigned long long)(g_snow?g_snow->frames:0),
                (unsigned long long)blur.snowNs,blur.snowTimedFrames,(unsigned long long)(g_snow?g_snow->cpu_ns:0),
                (unsigned long long)(g_snow?g_snow->cpu_steps:0),(unsigned long long)(g_snow?g_snow->height_cpu_ns:0),
                (unsigned long long)(g_snow?g_snow->height_cpu_max_ns:0),(unsigned long long)g_snowEnables,snowHeadsJson);
            if(n>0 && (size_t)n<sizeof(tail) && end-1+(size_t)n<sizeof(g_statsJson)){memcpy(g_statsJson+end-1,tail,(size_t)n);length=end-1+(size_t)n;}
            /* "timeline":[[start,submit,fence,present_call,presented (us), image, partial, draw_pixels, commit],...] */
            char rows[DESKTOP_TIMELINE*120+640+2560];size_t used=0;
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,",\"timeline\":[");
            const uint64_t first=g_timelineCount>DESKTOP_TIMELINE?g_timelineCount-DESKTOP_TIMELINE:0;
            for(uint64_t k=first;k<g_timelineCount && used<sizeof(rows)-640;++k){const struct DesktopTimelineRow *t=&g_timeline[k%DESKTOP_TIMELINE];
                used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s[%llu,%llu,%llu,%llu,%llu,%d,%d,%llu,%llu]",k>first?",":"",
                    (unsigned long long)(t->start/1000),(unsigned long long)(t->submit/1000),(unsigned long long)(t->fence/1000),
                    (unsigned long long)(t->presentCall/1000),(unsigned long long)(t->presented/1000),t->image,t->partial,
                    (unsigned long long)t->drawPixels,(unsigned long long)t->commit);}
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"],\"gpu_select\":{");
            for(unsigned r=0;r<DESKTOP_GPU_SELECT_REASONS;++r)
                used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s\"%s\":%llu",r?",":"",desktop_gpu_select_names[r],
                    (unsigned long long)g_desktopGpuSelect[r]);
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"}");
            /* "app_present": mode, deferral, the dominant window, per-frame
             * dominance reasons (frames with damage, deferred re-evaluations
             * included), cadence actions; "direct_scanout": eligibility of
             * presented frames, by first blocker. */
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,",\"app_present\":{\"mode\":\"%s\",\"focus_query\":%d,\"defer_us\":%llu,"
                "\"dominant\":%u,\"early_notifies\":%llu,\"overlay_capture_skips\":%llu,\"pointer_only\":%llu,"
                "\"pointer_only_driven\":%llu,\"dominance\":{",g_app.app?"on":"off",g_focusSupported,
                (unsigned long long)(g_app.deferNs/1000ull),g_app.dominant,(unsigned long long)g_app.earlyNotifies,
                (unsigned long long)g_app.overlayCaptureSkips,(unsigned long long)g_app.pointerOnly,(unsigned long long)g_app.pointerOnlyDriven);
            for(unsigned r=0;r<DESKTOP_APP_REASONS;++r)used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s\"%s\":%llu",r?",":"",
                desktop_app_reason_names[r],(unsigned long long)g_app.dominance[r]);
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"},\"actions\":{");
            for(unsigned a=0;a<DESKTOP_APP_ACTIONS;++a)used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s\"%s\":%llu",a?",":"",
                desktop_app_action_names[a],(unsigned long long)g_app.actions[a]);
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"}},\"direct_scanout\":{\"mode\":\"%s\",\"evaluated\":%llu,\"eligible\":%llu,"
                "\"frames\":%llu,\"enters\":%llu,\"exits\":%llu,\"latched\":%llu,\"released\":%llu,\"rejected\":%llu,"
                "\"held\":%u,\"full_draw_owed\":%d,\"kernel_status_known\":%d,\"kernel_front\":%llu,"
                "\"kernel_armed\":%llu,\"kernel_queued\":%llu,\"kernel_flags\":%u,\"restores\":%llu,"
                "\"last\":\"%s\",\"reasons\":{",g_directModeNames[g_app.direct],
                (unsigned long long)g_direct.evaluated,(unsigned long long)g_direct.eligible,(unsigned long long)g_directMachine.frames,
                (unsigned long long)(g_app.direct==DIRECT_MODE_SHADOW?g_direct.eligibleEnters:g_directMachine.enters),
                (unsigned long long)(g_app.direct==DIRECT_MODE_SHADOW?g_direct.eligibleExits:g_directMachine.exits),
                (unsigned long long)g_direct.latched,(unsigned long long)g_directMachine.released,(unsigned long long)g_direct.rejected,
                g_directMachine.held,g_directMachine.fullDrawOwed,g_directStatusKnown,
                (unsigned long long)g_directStatus.front,(unsigned long long)g_directStatus.armed,
                (unsigned long long)g_directStatus.queued,g_directStatus.flags,(unsigned long long)g_directStatus.restores,
                desktop_direct_reason_names[g_direct.last]);
            for(unsigned r=1;r<DESKTOP_DIRECT_OUTPUTS;++r)used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s\"%s\":%llu",r>1?",":"",
                desktop_direct_reason_names[r],(unsigned long long)g_direct.reasons[r]);
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"}}}\n");
            /* replace the final "}\n" of the spliced block with the timeline */
            if(length>=2 && g_statsJson[length-2]=='}' && length-2+used<sizeof(g_statsJson)){
                memcpy(g_statsJson+length-2,rows,used);length=length-2+used;}
        }
    }
    if((nv_fullscreen_copy_on() || g_nvDirectScanout || g_nvLight.copies) && length>=2 && g_statsJson[length-2]=='}'){
        static const char *const names[]={"copied","composed","skipped","failed","scanned"};
        char rows[6144];size_t used=0;
        /* light: copies = game frames put on their head by the CE (no
         * composite), sibling_frames = those that also composed the other
         * head; copy_us = the synchronous handoff (CE wait included);
         * fallbacks are the composed/skipped reasons below. */
        used+=(size_t)snprintf(rows+used,sizeof(rows)-used,",\"fullscreen_copy\":{\"light\":{\"on\":%d,\"active\":%d,"
            "\"copies\":%llu,\"sibling_frames\":%llu,\"copy_avg_us\":%llu,\"copy_max_us\":%llu,\"leaves\":%llu,\"abandoned\":%llu},",
            g_nvLight.on,g_nvLight.active,(unsigned long long)g_nvLight.copies,(unsigned long long)g_nvLight.siblingFrames,
            (unsigned long long)(g_nvLight.copies?g_nvLight.copyNs/g_nvLight.copies/1000:0),
            (unsigned long long)(g_nvLight.copyMaxNs/1000),(unsigned long long)g_nvLight.leaves,
            (unsigned long long)g_nvLight.abandoned);
        for(unsigned i=0;i<FULLSCREEN_OUTCOMES && used<sizeof(rows);++i){
            const struct FullscreenCounters *stats=&g_fullscreenStats[i];
            used+=(size_t)snprintf(rows+used,sizeof(rows)-used,
                "%s\"%s\":{\"new_client\":%llu,\"same_client\":%llu,\"unknown_client\":%llu,\"latch_deferred\":%llu,\"reasons\":{",
                i?",":"",names[i],(unsigned long long)stats->commits[DESKTOP_FULLSCREEN_NEW],
                (unsigned long long)stats->commits[DESKTOP_FULLSCREEN_SAME],
                (unsigned long long)stats->commits[DESKTOP_FULLSCREEN_UNKNOWN],(unsigned long long)stats->latchDeferred);
            for(unsigned r=0;r<DESKTOP_DIRECT_REASONS && used<sizeof(rows);++r)
                used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"%s\"%s\":%llu",r?",":"",
                    desktop_direct_reason_names[r],(unsigned long long)stats->reasons[r]);
            if(used<sizeof(rows))used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"}}");
        }
        if(used<sizeof(rows))used+=(size_t)snprintf(rows+used,sizeof(rows)-used,"}}\n");
        if(used<sizeof(rows) && length-2+used<sizeof(g_statsJson)){
            memcpy(g_statsJson+length-2,rows,used);length=length-2+used;
        }
    }
    /* Glass frame time with blur on and off (start of the frame to the present returning;
     * GPU = upload+atlas+draw+output timestamps; hist bounds 4,8,12,16.7,25,33.4,50 ms). */
    if(g_nvGlass && length>=2 && g_statsJson[length-2]=='}'){
        char ft[3072];size_t u=0;
        u+=(size_t)snprintf(ft+u,sizeof(ft)-u,",\"glass_frame_time\":{\"blur_now\":%d",
            (g_rendererCapsAccepted&BROOK_DESKTOP_CAP_BACKDROP_BLUR)?1:0);
        for(int k=1;k>=0 && u<sizeof(ft);--k){const struct GlassFrameTime *t=&g_glassFrameTime[k];
            u+=(size_t)snprintf(ft+u,sizeof(ft)-u,",\"%s\":{\"frames\":%llu,\"mean_us\":%llu,\"max_us\":%llu,\"gpu_frames\":%llu,"
                "\"gpu_mean_us\":%llu,\"atlas_mean_us\":%llu,\"draw_mean_us\":%llu,\"hist\":[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu]}",
                k?"blur_on":"blur_off",(unsigned long long)t->frames,(unsigned long long)(t->frames?t->sumNs/t->frames/1000:0),
                (unsigned long long)(t->maxNs/1000),(unsigned long long)t->gpuFrames,
                (unsigned long long)(t->gpuFrames?t->gpuNs/t->gpuFrames/1000:0),(unsigned long long)(t->gpuFrames?t->atlasNs/t->gpuFrames/1000:0),
                (unsigned long long)(t->gpuFrames?t->drawNs/t->gpuFrames/1000:0),
                (unsigned long long)t->hist[0],(unsigned long long)t->hist[1],(unsigned long long)t->hist[2],(unsigned long long)t->hist[3],
                (unsigned long long)t->hist[4],(unsigned long long)t->hist[5],(unsigned long long)t->hist[6],(unsigned long long)t->hist[7]);}
        {const struct DesktopGpuLatchStats *l=&g_desktopGpuLatch;const uint64_t p50=desktop_gpu_latch_p50_us(l);
         if(u<sizeof(ft))u+=(size_t)snprintf(ft+u,sizeof(ft)-u,"},\"glass_latch\":{\"latch_ready\":%d,\"latched_ready\":%llu,"
            "\"deferred_unsignalled\":%llu,\"latched_after_wait\":%llu,\"wait_mean_us\":%llu,\"wait_p50_us\":%lld,"
            "\"wait_max_us\":%llu,\"unready_first\":%llu,\"unready_selected\":%llu,\"wait_hist\":[",g_desktopGpuLatchReady,
            (unsigned long long)l->latchedReady,(unsigned long long)l->deferred,(unsigned long long)l->latchedAfterWait,
            (unsigned long long)(l->latchedAfterWait?l->waitNs/l->latchedAfterWait/1000ull:0),p50==UINT64_MAX?-1ll:(long long)p50,
            (unsigned long long)(l->waitMaxNs/1000ull),(unsigned long long)l->unreadyFirst,(unsigned long long)l->unreadySelected);
         for(unsigned b=0;b<DESKTOP_GPU_LATCH_BINS && u<sizeof(ft);++b)
            u+=(size_t)snprintf(ft+u,sizeof(ft)-u,"%s%llu",b?",":"",(unsigned long long)l->hist[b]);
         /* wait_mean_us, wait_p50_us (the upper bound of the median's bin) and
          * wait_max_us are cumulative since the renderer started or the last
          * reset: a window mean is the difference of wait_sum_us over the
          * difference of latched_after_wait, never a difference of means. */
         if(u<sizeof(ft))u+=(size_t)snprintf(ft+u,sizeof(ft)-u,"],\"wait_sum_us\":%llu,\"resets\":%llu}",
            (unsigned long long)(l->waitNs/1000ull),(unsigned long long)g_desktopGpuLatchResets);}
        {const struct DesktopPresentPace *pp=&g_presentPace;
         if(u<sizeof(ft))u+=(size_t)snprintf(ft+u,sizeof(ft)-u,",\"present_pace\":{\"poll\":%d,\"pace\":%d,\"delay_us\":%llu,"
            "\"presents\":%llu,\"retried\":%llu,\"retry_sum_us\":%llu,\"paced\":%llu,\"paced_sum_us\":%llu,"
            "\"backoffs\":%llu,\"stream_resets\":%llu",g_nvPresentPoll,g_nvPresentPace,(unsigned long long)(pp->delayNs/1000ull),
            (unsigned long long)pp->presents,(unsigned long long)pp->retried,(unsigned long long)(pp->retryNs/1000ull),
            (unsigned long long)pp->paced,(unsigned long long)(pp->pacedNs/1000ull),
            (unsigned long long)pp->backoffs,(unsigned long long)pp->streamResets);}
        if(u<sizeof(ft)-4){u+=(size_t)snprintf(ft+u,sizeof(ft)-u,"}}\n");
            if(length-2+u<sizeof(g_statsJson)){memcpy(g_statsJson+length-2,ft,u);length=length-2+u;}}
    }
    /* glass_frames rows: [cpu_submit_ns (CLOCK_MONOTONIC), start_ns, end_ns (GPU timestamp clock),
     * upload_us, atlas_us, draw_us, output_us, output_pixels, output_regions, output_mode (0 copy,
     * 1 direct, 2 blit: quad_pass.h BrookVkQuadFrameTiming)], oldest first. */
    if(g_nvGlass && g_glassFramesTotal && length>=2 && g_statsJson[length-2]=='}'){
        char rows[6144];size_t u=0;
        const uint64_t total=g_glassFramesTotal,first=total>GLASS_FRAME_RING?total-GLASS_FRAME_RING:0;
        u+=(size_t)snprintf(rows+u,sizeof(rows)-u,",\"glass_frames\":{\"clock\":\"start/end: GPU timestamp ns (PTIMER, the kernel "
            "glass timeline clock)\",\"total\":%llu,\"rows\":[",(unsigned long long)total);
        for(uint64_t i=first;i<total && u<sizeof(rows);++i){const struct GlassFrameStamp *f=&g_glassFrames[i%GLASS_FRAME_RING];
            u+=(size_t)snprintf(rows+u,sizeof(rows)-u,"%s[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u]",i>first?",":"",
                (unsigned long long)f->cpuSubmitNs,(unsigned long long)f->startNs,(unsigned long long)f->endNs,
                (unsigned long long)(f->uploadNs/1000),(unsigned long long)(f->atlasNs/1000),(unsigned long long)(f->drawNs/1000),
                (unsigned long long)(f->outputNs/1000),(unsigned long long)f->outputPixels,f->outputRegions,f->outputMode);}
        if(u<sizeof(rows)-4){u+=(size_t)snprintf(rows+u,sizeof(rows)-u,"]}}\n");
            if(length-2+u<sizeof(g_statsJson)){memcpy(g_statsJson+length-2,rows,u);length=length-2+u;}}
    }
    if(g_nvGlass && g_glassPolicy.blur_revision && length>=2 && g_statsJson[length-2]=='}'){
        char tail[384],handoff[32]="null";
        if(g_glassPolicy.blur_handoff_ns)
            snprintf(handoff,sizeof(handoff),"%llu",(unsigned long long)g_glassPolicy.blur_handoff_ns);
        const int n=snprintf(tail,sizeof(tail),
            ",\"glass_policy\":{\"renderer_pid\":%ld,\"observed_ns\":%llu,"
            "\"blur_revision\":%llu,\"blur_requested\":%s,\"blur_full_redraw_pending\":%s,"
            "\"blur_matching_full_handoff_ns\":%s,\"latch_selected\":%s}}\n",
            (long)getpid(),(unsigned long long)now,(unsigned long long)g_glassPolicy.blur_revision,
            g_glassPolicy.blur_requested?"true":"false",g_glassPolicy.repaint_owed?"true":"false",
            handoff,g_glassPolicy.latch_requested?"true":"false");
        if(n>0 && (size_t)n<sizeof(tail) && length-2+(size_t)n<sizeof(g_statsJson)){
            memcpy(g_statsJson+length-2,tail,(size_t)n);
            length=length-2+(size_t)n;
        }
    }
    const int fd=length?open(g_statsOutput.temporary,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644):-1;
    int ok=fd>=0;
    for(size_t done=0;ok && done<length;){const ssize_t n=write(fd,g_statsJson+done,length-done);
        if(n>0)done+=(size_t)n;else if(n<0 && errno==EINTR)continue;else ok=0;}
    if(fd>=0 && close(fd))ok=0;
    if(ok && rename(g_statsOutput.temporary,g_statsOutput.path))ok=0;
    if(!ok){++g_statsOutput.failures;if(fd>=0)(void)unlink(g_statsOutput.temporary);}
}
static void stats_tick(int force){
    if(g_nvGlass)glass_blur_poll(monotonic_ns());
    if(!g_statsOutput.ready || !g_statsOutput.enabled)return;
    const uint64_t now=monotonic_ns();
    if(!force && !g_statsRequested && g_statsOutput.lastNs && now>=g_statsOutput.lastNs && now-g_statsOutput.lastNs<1000000000ull)return;
    const int savedErrno=errno;
    g_statsRequested=0;g_statsOutput.lastNs=now;stats_publish(now);errno=savedErrno;
}
/* Wait up to timeoutMs for a producer connection or message. */
static int desktop_channel_wait(const struct DesktopGpuChannel *c,int timeoutMs){
    struct pollfd fds[2];nfds_t n=0;
    if(c->peer>=0)fds[n++]=(struct pollfd){.fd=c->peer,.events=POLLIN};
    else if(c->listener>=0 && !c->blockAccept)fds[n++]=(struct pollfd){.fd=c->listener,.events=POLLIN};
    if(!n){if(timeoutMs>0)usleep((useconds_t)timeoutMs*1000u);return 0;}
    return poll(fds,n,timeoutMs)>0;
}
/* NVIDIA Glass idle wait. While a deferred offer waits for its producer
 * fence (nv-glass-latch-ready), poll that fence every millisecond next to the
 * channel, so the first frame after it signals latches it without spinning
 * render_frame. Brook's poll() does not wake on NVIDIA sync-file signalling. */
static int desktop_channel_wait_latch(struct DesktopGpuChannel *c,uint64_t until){
    for(;;){
        if(desktop_gpu_channel_latch_poll(c))return 1;
        const uint64_t now=monotonic_ns();
        const int ms=until>now?(int)((until-now+999999ull)/1000000ull):0;
        if(!desktop_gpu_channel_latch_armed(c)){
            const int result=desktop_channel_wait(c,ms);
            if(ms)stats_wait_end(DESKTOP_WAIT_PACING,now);
            return result;
        }
        if(!ms)return 0;
        const int result=desktop_channel_wait(c,1);
        stats_wait_end(DESKTOP_WAIT_CLIENT,now);
        if(result)return 1;
    }
}
/* nv-glass-present-pace (desktop_present_pace.h): hold the next latch until
 * the controller's not-before time, so the frame is composed from the newest
 * ready image just before a scanout slot frees instead of waiting composed in
 * the present retry loop. Offers keep arriving and SAFE replies keep going out
 * meanwhile; deferred offers' fences are polled every millisecond. */
static void nv_present_pace_wait(void){
    const uint64_t notBefore=desktop_present_pace_not_before(&g_presentPace);
    uint64_t now=monotonic_ns();
    if(!notBefore || !now || now>=notBefore)return;
    const uint64_t start=now;
    while(now && now<notBefore){
        const uint64_t left=notBefore-now;
        usleep(left>1000000ull?1000u:(useconds_t)(left/1000ull)+1u);
        desktop_gpu_channel_poll(&g_gpuChannel);
        (void)desktop_gpu_channel_latch_poll(&g_gpuChannel);
        now=monotonic_ns();
    }
    stats_wait_end(DESKTOP_WAIT_PACING,start);
    desktop_present_pace_waited(&g_presentPace,now>start?now-start:0);
    GLASS_STAMP("{\"ev\":\"pace\",\"t0\":%llu,\"t\":%llu,\"delay_us\":%llu}",(unsigned long long)start,
        (unsigned long long)now,(unsigned long long)(g_presentPace.delayNs/1000ull));
}
static int run_buffered(int drm,unsigned limit,int crash,unsigned depth){
    struct RenderContext ctx[BROOK_GPU_HANDOFF_MAX_DEPTH];
    struct PendingDesktopFrame pending[BROOK_GPU_HANDOFF_MAX_DEPTH]={{0}};
    struct DesktopDamageState displayedDamage={0};
    struct DesktopRetry retry={0};
    const char *partialGrace=getenv("BROOK_RENDER_ASYNC_PARTIAL_GRACE");
    const int pipelined=g_pipeline>1;
    const int overlapPartial=!pipelined && g_dependentPartial && getenv("BROOK_RENDER_EXPERIMENTAL_OVERLAP_PARTIAL")!=NULL &&
        getenv("BROOK_RENDER_ASYNC_PARTIAL")!=NULL;
    uint64_t lastPresentedTicket=0;
    for(unsigned i=0;i<depth;++i)context_init(&ctx[i]);
    g_contexts=ctx;g_contextCount=depth;
    uint64_t fullWaitNs=0;unsigned fullWaits=0;
    unsigned frames=0,partialFrames=0,retries=0,unsupportedRetries=0,idleBusyRetries=0,active=0,maxActive=0;uint64_t previous=0,maxInterval=0,failureStart=0;unsigned gaps=0;
    uint64_t idleUntil=0;unsigned idlePolls=0;long waitedTicket=0;
    uint64_t stopSince=0;
    while((!g_asyncStop && (!limit || frames<limit)) || active){
        const uint64_t clientPresented=direct_scanout_poll();
        if(clientPresented){
            glass_rain_record_presented(0,clientPresented,0,0.0f);
            ++frames;previous=clientPresented;idleUntil=0;lastPresentedTicket=0;
            displayedDamage=(struct DesktopDamageState){0};
            if(crash && frames==limit){(void)kill(getpid(),SIGKILL);return 3;}
        }
        stats_tick(0);
        /* A stop request drains in-flight frames, but only for a bounded
         * time: a present the kernel never completes must not hold a
         * checked shutdown. Leaving without destroying anything is the
         * same as the tested crash path; the kernel quarantines and
         * releases the owner's GPU work on exit. */
        if(g_asyncStop && active){
            const uint64_t now=monotonic_ns();if(!stopSince)stopSince=now;
            if(desktop_stop_drain_expired(stopSince,now)){
                fprintf(stderr,"DESKTOP_RENDERER_STOP_ABANDON active=%u presenting=%ld\n",active,g_presentingTicket);
                fflush(stderr);_exit(0);
            }
        }
        const uint64_t fullSince=active==depth?monotonic_ns():0;
        int progress=0;
        /* Pipelined frames retire strictly in ticket order: a younger frame
         * waits (its composition may complete) until the older presented. */
        for(unsigned n=0;n<depth;++n){
            unsigned i=n;
            if(pipelined){long tickets[BROOK_GPU_HANDOFF_MAX_DEPTH];
                for(unsigned j=0;j<depth;++j)tickets[j]=pending[j].ticket;
                i=desktop_pipeline_oldest(tickets,depth);if(i>=depth)break;}
            else if(!pending[i].ticket)continue;
            uint64_t presented=0;const int wasPartial=pending[i].partial;const uint64_t retiringTicket=(uint64_t)pending[i].ticket;
            int result=retire_async_frame_timed(&ctx[i],&pending[i],&presented,&displayedDamage,lastPresentedTicket);
            if(!result){
                if(!pipelined)continue;
                /* Record the younger frame's fence time while it waits. */
                for(unsigned j=0;j<depth;++j)if(j!=i && pending[j].ticket)
                    (void)composition_ready(&ctx[j],pending[j].partial?ctx[j].batchRenderer:ctx[j].renderer,&pending[j]);
                break;
            }
            --active;progress=1;desktop_stats_in_flight(&g_stats,active);
            if(result<0){++retries;
                /* Younger frames were compared with the failed one. They
                 * still cover the screen's difference, but must not become
                 * the change-tracking baseline, nor the damage baseline of
                 * a further overlapped frame: admission waits for them, so
                 * the reset baseline (a full frame if the kernel needs one,
                 * e.g. after a window closed) is reached. */
                if(pipelined)for(unsigned j=0;j<depth;++j)if(pending[j].ticket)pending[j].tainted=1;
                continue;}
            lastPresentedTicket=retiringTicket;
            ++frames;if(wasPartial)++partialFrames;uint64_t interval=previous && presented>=previous?(presented-previous)/1000000ull:0;
            if(interval>maxInterval)maxInterval=interval;
            if(interval>250)++gaps;
            if(presented)previous=presented;
            if(limit || (getenv("BROOK_RENDER_PROGRESS") && frames%30==0))
                fprintf(stderr,"DESKTOP_ASYNC_FRAME frame=%u interval_ms=%lu active=%u direct_layers=%llu mode=%s\n",
                    frames,(unsigned long)interval,active,(unsigned long long)g_gpuDirectLayers,wasPartial?"partial":"full");
            if(crash && frames==limit){fprintf(stderr,"DESKTOP_RENDERER_INJECT_CRASH frame=%u\n",frames);(void)kill(getpid(),SIGKILL);return 3;}
        }
        // Frame preparation can be expensive. Check all outstanding fences
        // before starting it, and check again before filling another slot,
        // so a completed frame can release its producer without waiting for
        // an unrelated frame's preparation. Pending frames may still overlap.
        int grace=0;
        if(!pipelined && !overlapPartial && partialGrace && strcmp(partialGrace,"0")){
            const uint64_t now=monotonic_ns();
            for(unsigned i=0;i<depth;++i)if(pending[i].ticket &&
                desktop_async_damage_grace(1,pending[i].partial,pending[i].started,now))grace=1;
        }
        const int retryWaiting=desktop_retry_waiting(&retry,monotonic_ns());
        /* After a poll found nothing to draw, wait for the next poll or a
         * producer offer instead of recapturing the desktop at once. */
        const uint64_t loopNow=monotonic_ns();
        if(idleUntil && (loopNow>=idleUntil || desktop_channel_wait(&g_gpuChannel,0)))idleUntil=0;
        for(unsigned i=0;i<depth && !g_asyncStop && (!limit || frames+active<limit) && !idleUntil &&
            (pipelined || !g_presentingTicket) && !grace && !retryWaiting &&
            (pipelined || overlapPartial || !getenv("BROOK_RENDER_ASYNC_PARTIAL_SERIAL") || !active);++i)if(!pending[i].ticket){
            uint32_t visible=0;uint64_t presented=0;
            if(pipelined){
                struct DesktopPipelineInFlight flights[BROOK_GPU_HANDOFF_MAX_DEPTH];unsigned older=depth;
                for(unsigned j=0;j<depth;++j){flights[j]=(struct DesktopPipelineInFlight){pending[j].ticket,pending[j].partial,
                    pending[j].regions.count,pending[j].ticket && ctx[j].track && ctx[j].track->valid && !pending[j].tainted,
                    pending[j].carryExcess};
                    if(pending[j].ticket)older=j;}
                const enum DesktopPipelineAdmit admit=desktop_pipeline_admit(g_pipeline,flights,depth,lastPresentedTicket);
                /* Count each in-flight frame waited behind once. */
                if(admit==DESKTOP_PIPELINE_WAIT_FULL || admit==DESKTOP_PIPELINE_WAIT_BASELINE || admit==DESKTOP_PIPELINE_WAIT_CARRY){
                    if(older<depth && waitedTicket!=pending[older].ticket){waitedTicket=pending[older].ticket;
                        if(admit==DESKTOP_PIPELINE_WAIT_FULL)++g_stats.pipeline.waitFull;
                        else if(admit==DESKTOP_PIPELINE_WAIT_CARRY)++g_stats.pipeline.waitCarry;
                        else ++g_stats.pipeline.waitBaseline;}
                    break;
                }
                if(admit==DESKTOP_PIPELINE_WAIT_DEPTH)break;
                struct PipelineBase base={g_trackDisplayed,&g_overlayDisplayed,NULL,0};
                if(admit==DESKTOP_PIPELINE_OVERLAP){
                    base=(struct PipelineBase){ctx[older].track,&pending[older].overlay,&pending[older].regions,
                        g_asyncPresent?pending[older].ticket:0};
                    ctx[i].damage=pending[older].damage;
                }else ctx[i].damage=displayedDamage;
                const unsigned before=active;
                /* Reservations are dependent on the last accepted ticket
                 * even when nothing is in flight, so a present still
                 * retiring in the kernel cannot make this frame full-only. */
                int result=render_frame(drm,&ctx[i],&visible,&presented,&pending[i],1,lastPresentedTicket,!before,&base);
                if(result==2){++idlePolls;idleUntil=idle_until();desktop_retry_success(&retry);break;}
                if(result==1){++active;if(active>maxActive)maxActive=active;desktop_stats_in_flight(&g_stats,active);
                    failureStart=0;desktop_retry_success(&retry);progress=1;break;}
                const int failure=errno;const uint64_t now=monotonic_ns();++retries;if(!failureStart)failureStart=now;
                if(failure==ENOTSUP)++unsupportedRetries;
                if(failure==EBUSY && !active)++idleBusyRetries;
                desktop_retry_failure(&retry,failure,active,now);
                if(retries==1 || retries%100==0)fprintf(stderr,"DESKTOP_ASYNC_RETRY errno=%d stage=%s\n",failure,g_failStage);
                break;
            }
            ctx[i].damage=displayedDamage;
            int overlapSafe=overlapPartial && active && lastPresentedTicket;
            for(unsigned j=0;j<depth && overlapSafe;++j)if(pending[j].ticket &&
                !desktop_damage_include_pending(&ctx[i].damage,pending[j].damage))overlapSafe=0;
            if(overlapPartial && active && !overlapSafe)break;
            const int partial=getenv("BROOK_RENDER_ASYNC_PARTIAL")!=NULL && (!active || overlapSafe);
            int result=render_frame(drm,&ctx[i],&visible,&presented,&pending[i],partial,overlapSafe?lastPresentedTicket:0,!active,NULL);
            if(result==2){++idlePolls;idleUntil=idle_until();desktop_retry_success(&retry);break;}
            if(result==1){++active;if(active>maxActive)maxActive=active;desktop_stats_in_flight(&g_stats,active);
                failureStart=0;desktop_retry_success(&retry);progress=1;break;}
            else if(result<0){const int failure=errno;const uint64_t now=monotonic_ns();++retries;if(!failureStart)failureStart=now;
                if(failure==ENOTSUP)++unsupportedRetries;
                if(failure==EBUSY && !active)++idleBusyRetries;
                desktop_retry_failure(&retry,failure,active,now);
                if(retries==1 || retries%100==0)fprintf(stderr,"DESKTOP_ASYNC_RETRY errno=%d stage=%s\n",failure,g_failStage);
                if(failure==ENOTSUP || (failure==EBUSY && !active))break;}
        }
        if(limit && !active && failureStart){uint64_t now=monotonic_ns();
            if(now>=failureStart && now-failureStart>=5000000000ull)break;}
        if(!progress){
            if(!active && idleUntil){const uint64_t t=monotonic_ns();
                (void)desktop_channel_wait(&g_gpuChannel,t<idleUntil?(int)((idleUntil-t+999999ull)/1000000ull):0);
                if(t<idleUntil)stats_wait_end(DESKTOP_WAIT_PACING,t);
            }else{
                int fencePending=0;
                for(unsigned i=0;i<depth;++i)fencePending|=pending[i].ticket && !pending[i].compositionReady;
                enum DesktopStatsWait kind=active?(g_presentingTicket || !fencePending?DESKTOP_WAIT_HANDOFF:DESKTOP_WAIT_FENCE):
                    retryWaiting?DESKTOP_WAIT_HANDOFF:DESKTOP_WAIT_PACING;
                stats_sleep(kind,!active && retryWaiting?10000:1000);
            }
            if(fullSince){
                const uint64_t now=monotonic_ns();
                if(now>=fullSince)fullWaitNs+=now-fullSince;
                ++fullWaits;
            }
        }
    }
    direct_scanout_drain();
    for(unsigned i=0;i<depth;++i)context_close(drm,&ctx[i]);
    g_contexts=NULL;g_contextCount=0;
    stats_tick(1);
    if(getenv("BROOK_RENDER_GRAPHICS_SCENE"))fprintf(stderr,"DESKTOP_GRAPHICS_COUNTS submitted=%llu fallback=%llu\n",
        (unsigned long long)g_graphicsSubmitted,(unsigned long long)g_graphicsFallback);
    fprintf(stderr,"DESKTOP_QUAD_COUNTS submitted=%llu fallback=%llu idle_polls=%u keepalives=%llu\n",(unsigned long long)g_quadSubmitted,
        (unsigned long long)g_quadFallback,idlePolls,(unsigned long long)g_stats.keepalives);
    if(getenv("BROOK_RENDER_TIMELINE")){
        for(unsigned i=0;i<g_asyncTimelineCount;++i){const struct AsyncTimelineRow *r=&g_asyncTimeline[i];
            fprintf(stderr,"DESKTOP_TIMELINE frame=%llu ticket=%llu window=%llu incarnation=%llu commit=%llu received=%llu start=%llu submit_start=%llu submitted=%llu completed=%llu presented=%llu finish=%llu gpu_ns=%llu gpu_valid=%llu\n",
                (unsigned long long)r->frame,(unsigned long long)r->ticket,(unsigned long long)r->window,(unsigned long long)r->incarnation,(unsigned long long)r->commit,
                (unsigned long long)r->received,(unsigned long long)r->start,(unsigned long long)r->submitStart,(unsigned long long)r->submitted,
                (unsigned long long)r->completed,(unsigned long long)r->presented,(unsigned long long)r->finish,
                (unsigned long long)r->gpuNs,(unsigned long long)r->gpuValid);
            fprintf(stderr,"DESKTOP_TIMELINE_DETAIL frame=%llu ticket=%llu channel=%llu query=%llu clients=%llu backdrop=%llu chrome=%llu overlay=%llu pixels=%llu layers=%u regions=%u graphics=%u partial=%u\n",
                (unsigned long long)r->frame,(unsigned long long)r->ticket,(unsigned long long)r->channel,(unsigned long long)r->query,(unsigned long long)r->clients,(unsigned long long)r->backdrop,
                (unsigned long long)r->chrome,(unsigned long long)r->overlay,(unsigned long long)r->pixels,
                r->layers,r->regions,r->graphics,r->partial);}
        fprintf(stderr,"DESKTOP_TIMELINE_SUMMARY rows=%u dropped=%u scope=%s\n",g_asyncTimelineCount,g_asyncTimelineDropped,
            getenv("BROOK_RENDER_TIMELINE_ALL")?"presented_after_first_direct":"selected_single_direct_presented_finish_attempt");
    }
    fprintf(stderr,"DESKTOP_ASYNC_STOP frames=%u partial=%u retries=%u max_active=%u interval_over_250ms=%u max_interval_ms=%lu unsupported_retries=%u idle_busy_retries=%u depth=%u full_waits=%u full_wait_ns=%llu\n",
        frames,partialFrames,retries,maxActive,gaps,(unsigned long)maxInterval,unsupportedRetries,idleBusyRetries,depth,fullWaits,(unsigned long long)fullWaitNs);
    fprintf(stderr,"DESKTOP_PIPELINE_COUNTS pipeline=%u async_present=%d submitted_in_flight=%llu/%llu/%llu carried=%llu rebased=%llu wait_full=%llu wait_baseline=%llu wait_carry=%llu overlay_adopted=%llu full_forced=%llu no_baseline=%llu in_flight=%llu other=%llu\n",
        g_pipeline,g_asyncPresent,(unsigned long long)g_stats.pipeline.submitted[0],(unsigned long long)g_stats.pipeline.submitted[1],
        (unsigned long long)g_stats.pipeline.submitted[2],(unsigned long long)g_stats.pipeline.carried,(unsigned long long)g_stats.pipeline.rebased,
        (unsigned long long)g_stats.pipeline.waitFull,(unsigned long long)g_stats.pipeline.waitBaseline,(unsigned long long)g_stats.pipeline.waitCarry,
        (unsigned long long)g_stats.pipeline.overlayAdopted,(unsigned long long)g_stats.fullForced.total,
        (unsigned long long)g_stats.fullForced.noBaseline,(unsigned long long)g_stats.fullForced.inFlight,(unsigned long long)g_stats.fullForced.other);
    return limit && frames!=limit?1:0;
}
int main(int argc,char **argv){
    unsigned limit=0;int crash=0;if(argc==2 && !strcmp(argv[1],"--watch"))limit=0;
    else if(argc==3 && (!strcmp(argv[1],"--frames") || !strcmp(argv[1],"--crash-after"))){
        char *end=NULL;unsigned long n=strtoul(argv[2],&end,10);if(!end || *end || !n || n>10000)return 2;
        limit=(unsigned)n;crash=!strcmp(argv[1],"--crash-after");
    }
    else {fprintf(stderr,"usage: brook-desktop-renderer --watch | --frames N | --crash-after N\n");return 2;}
    fprintf(stderr,"%s\n",BROOK_DESKTOP_WIRE_MARKER);
    g_nvGlass=getenv("BROOK_RENDER_NV_GLASS")!=NULL;
    const char *snow=getenv("BROOK_RENDER_SNOW");
    g_snowRequested=snow && !strcmp(snow,"1");
    const char *nvTiming=getenv("BROOK_RENDER_NV_GLASS_TIMING");
    g_nvTimingVerbose=nvTiming && !strcmp(nvTiming,"1");
    unsigned depth=getenv("BROOK_RENDER_DOUBLE_BUFFER")?BROOK_GPU_HANDOFF_DEFAULT_DEPTH:0;
    const char *bufferCount=getenv("BROOK_RENDER_BUFFER_COUNT");
    if(bufferCount){
        if(!strcmp(bufferCount,"2"))depth=BROOK_GPU_HANDOFF_DEFAULT_DEPTH;
        else if(!strcmp(bufferCount,"3"))depth=BROOK_GPU_HANDOFF_MAX_DEPTH;
        else {fprintf(stderr,"BROOK_RENDER_BUFFER_COUNT must be 2 or 3\n");return 2;}
    }
    /* Only the kernel's forced termination should report this wait status. */
    struct sigaction ignore_restart_signal={0};
    ignore_restart_signal.sa_handler=SIG_IGN;
    sigemptyset(&ignore_restart_signal.sa_mask);
    if(sigaction(BROOK_GPU_WINDOW_RESTART_SIGNAL,&ignore_restart_signal,NULL))return 1;
    int drm=-1;
    if(g_nvGlass){
        depth=0;
        for(unsigned retry=0;retry<100;++retry){
            if(drm<0)drm=open("/dev/dri/renderD130",O_RDWR|O_CLOEXEC);
            if(drm>=0 && !syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_ATTACH,0,0,0,0,0))break;
            const int error=errno;
            const int unsupported=error==EPERM || error==EACCES || error==EINVAL ||
                error==ENOSYS || error==ENOTSUP || (drm>=0 && error==ENODEV);
            if(retry==99 || unsupported){
                fprintf(stderr,"DESKTOP_NV_GLASS_%s attach errno=%d\n",unsupported?"FALLBACK":"REARM",error);
                if(drm>=0)close(drm);
                return unsupported?DESKTOP_NV_UNSUPPORTED:DESKTOP_NV_RETRY;
            }
            usleep(100000);
        }
        struct BrookGpuNvNeutralQuery probe={0};
        g_nvNeutralSupported=!syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_NEUTRAL_QUERY,&probe,0,0,0,0) ||
            errno==EAGAIN;
        g_nvFullscreenCopy=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_FULLSCREEN_CAP,0,0,0,0,0)==1;
        g_nvDirectProvisioned=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_DIRECT_CAP,0,0,0,0,0)==1;
        nv_direct_poll();
        g_nvRegionalDraw=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP,0,0,0,0,0)==1;
        /* An older kernel rejects the argument: keep one desktop-wide box. */
        g_nvRegionalRects=g_nvRegionalDraw && syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP,
                                                      BROOK_GPU_NV_REGIONAL_CAP_RECTS,0,0,0,0)==1;
        {const char *fast=getenv("BROOK_NV_FAST_RELEASE");g_nvFastRelease=fast && !strcmp(fast,"1");}
        {const char *throttle=getenv("BROOK_NV_GLASS_OCCLUDED_THROTTLE");g_nvOccludedThrottle=throttle && !strcmp(throttle,"1");}
        atexit(glass_stamps_exit);
        {const char *latch=getenv("BROOK_NV_GLASS_LATCH_READY");g_nvLatchReadyBoot=!(latch && !strcmp(latch,"0"));
         g_desktopGpuLatchReady=g_nvLatchReadyBoot;}
        {const char *poll=getenv("BROOK_NV_GLASS_PRESENT_POLL");g_nvPresentPoll=g_nvPresentPollBoot=!(poll && !strcmp(poll,"0"));
         const char *pace=getenv("BROOK_NV_GLASS_PRESENT_PACE");g_nvPresentPace=g_nvPresentPaceBoot=!(pace && !strcmp(pace,"0"));
         fprintf(stderr,"DESKTOP_NV_GLASS_PRESENT_PACE poll=%d pace=%d (boot)\n",g_nvPresentPoll,g_nvPresentPace);}
        fprintf(stderr,"DESKTOP_NV_GLASS_ATTACHED renderD130 fullscreen_copy=%d direct_scanout=%d regional_draw=%d regional_rects=%d fast_release=%d latch_ready=%d\n",
                g_nvFullscreenCopy,g_nvDirectScanout,g_nvRegionalDraw,g_nvRegionalRects,g_nvFastRelease,g_desktopGpuLatchReady);
    }else{
        drm=open("/dev/dri/renderD129",O_RDWR|O_CLOEXEC);
        if(drm<0){perror("desktop render node");return 1;}
    }
    const unsigned attachDepth=depth>BROOK_GPU_HANDOFF_DEFAULT_DEPTH?depth:0;
    if(!g_nvGlass && syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_ATTACH,attachDepth,0,0,0,0)){perror("desktop attach");close(drm);return 1;}
    const long caps=g_nvGlass?0:syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_PRESENT_CAPS,0,0,0,0,0);
    g_presentFrame=caps>0 && (caps&BROOK_GPU_PRESENT_CAP_FRAME);
    g_clientScanoutCap=caps>0 && (caps&BROOK_GPU_PRESENT_CAP_CLIENT_SCANOUT);
    g_dependentPartial=caps>0 && (caps&BROOK_GPU_PRESENT_CAP_DEPENDENT);
    /* Zero-copy ring: only where the kernel can scan out renderer images.
     * Until "gpu zerocopy arm" the kernel copies from the images as before. */
    {const char *ring=getenv("BROOK_RENDER_SCANOUT_IMAGES");
     g_scanoutImages=caps>0 && (caps&BROOK_GPU_PRESENT_CAP_SCANOUT)?4u:0u;
     if(ring && g_scanoutImages){
         if(!strcmp(ring,"0"))g_scanoutImages=0;
         else if(!strcmp(ring,"3"))g_scanoutImages=3;
         else if(strcmp(ring,"4")){fprintf(stderr,"BROOK_RENDER_SCANOUT_IMAGES must be 0, 3 or 4\n");close(drm);return 2;}
     }}
    /* Pipelined admission (the default; BROOK_RENDER_PIPELINE=1 or
     * "serial" opts out) prepares the next frame while the previous one
     * composes or presents. It needs the buffered partial renderer and
     * dependent reservations, and queues presents (unless
     * BROOK_RENDER_ASYNC_PRESENT=0) so preparation overlaps the blit. */
    const char *pipelineEnv=getenv("BROOK_RENDER_PIPELINE");
    const unsigned pipeline=desktop_pipeline_parse(pipelineEnv);
    if(!pipeline){fprintf(stderr,"BROOK_RENDER_PIPELINE must be 1, serial or 2\n");close(drm);return 2;}
    g_pipeline=pipeline>1 && depth && g_dependentPartial && getenv("BROOK_RENDER_ASYNC_PARTIAL")?pipeline:DESKTOP_PIPELINE_SERIAL;
    /* Report only an explicit request that cannot be honoured. */
    if(pipelineEnv && *pipelineEnv && pipeline>1 && g_pipeline<pipeline)fprintf(stderr,"DESKTOP_PIPELINE_UNAVAILABLE depth=%u dependent=%d async_partial=%d serial admission\n",
        depth,g_dependentPartial,getenv("BROOK_RENDER_ASYNC_PARTIAL")!=NULL);
    const char *asyncPresent=getenv("BROOK_RENDER_ASYNC_PRESENT");
    if(!asyncPresent && g_pipeline>1)asyncPresent="1";
    g_asyncPresent=depth && asyncPresent && !strcmp(asyncPresent,"1") &&
        caps>0 && (caps&BROOK_GPU_PRESENT_CAP_ASYNC);
    if(g_pipeline>1)fprintf(stderr,"DESKTOP_PIPELINE depth=%u async_present=%d\n",g_pipeline,g_asyncPresent);
    desktop_gpu_channel_init(&g_gpuChannel);
    stats_init(depth);
    /* Composition: per-layer quads by default (asynchronous frames only);
     * BROOK_RENDER_COMPOSE=compute keeps the compute shader. Damage is
     * change-based unless BROOK_RENDER_FOOTPRINT_DAMAGE is set. */
    const char *compose=getenv("BROOK_RENDER_COMPOSE");
    g_quadMode=g_nvGlass || !(compose && !strcmp(compose,"compute"));
    g_quadOcclusion=!getenv("BROOK_RENDER_QUAD_NO_OCCLUSION");
    const char *blur=getenv("BROOK_RENDER_BLUR");
    g_backdropBlur=blur && !strcmp(blur,"1");
    {const char *rain=getenv("BROOK_RENDER_RAIN");glass_rain_init(&g_rain,!(rain && rain[0]=='0'),monotonic_ns());}
    g_carrySlack=getenv("BROOK_RENDER_CARRY_SLACK");
    g_chromeHoles=!getenv("BROOK_RENDER_CHROME_FULL");
    {const char *keep=getenv("BROOK_RENDER_CHROME_KEEP");g_chromeKeep=!(keep && keep[0]=='0');}
    {const char *spans=getenv("BROOK_RENDER_CHROME_SPANS");g_chromeSpans=!(spans && spans[0]=='0');}
    {const char *records=getenv("BROOK_RENDER_SURFACES");g_surfaceRecords=!(records && records[0]=='0');}
    renderer_report_capabilities(0);
    {const char *keep=getenv("BROOK_RENDER_CLIENT_KEEP");g_clientKeep=!(keep && keep[0]=='0');}
    {const char *cull=getenv("BROOK_RENDER_CULL_OCCLUDED");g_cullOccluded=!(cull && cull[0]=='0');}
    g_trackDamage=!getenv("BROOK_RENDER_FOOTPRINT_DAMAGE");
    const char *idlePoll=getenv("BROOK_RENDER_IDLE_POLL_MS");
    if(idlePoll){char *end=NULL;unsigned long ms=strtoul(idlePoll,&end,10);if(end && !*end && ms && ms<=100)g_idlePollNs=ms*1000000ull;}
    g_trackDisplayed=calloc(1,sizeof(*g_trackDisplayed));
    app_present_env();
    g_neverIdle=limit!=0 && !getenv("BROOK_RENDER_ALLOW_IDLE");
    if(depth){
        struct sigaction stop={0};stop.sa_handler=async_stop_signal;sigemptyset(&stop.sa_mask);
        if(sigaction(SIGTERM,&stop,NULL) || sigaction(SIGINT,&stop,NULL))return 1;
        int result=run_buffered(drm,limit,crash,depth);desktop_gpu_channel_close(&g_gpuChannel);
        (void)syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_DETACH,0,0,0,0,0);close(drm);return result;
    }
    struct RenderContext ctx;context_init(&ctx);
    unsigned frames=0,failures=0,gaps=0,retries=0;uint64_t previous=0,maxInterval=0,failureStart=0;
    unsigned nvPresentDelayUs=0,nvPresentDefers=0;
    int nvFailed=0;
    while(!limit || frames<limit){
        const uint64_t clientPresented=direct_scanout_poll();
        if(clientPresented){
            glass_rain_record_presented(0,clientPresented,0,0.0f);
            ++frames;previous=clientPresented;
            if(crash && frames==limit){(void)kill(getpid(),SIGKILL);return 3;}
            if(limit && frames==limit)break;
        }
        uint32_t visible=0;uint64_t presented=0;
        stats_tick(0);
        if(g_nvGlass){
            const int cache=syscall(BROOK_SYS_GPU_HANDOFF_CTL,BROOK_GPU_HANDOFF_NV_IMPORT_CACHE,0,0,0,0,0)==1;
            if(cache!=g_nvImportCache){
                const struct BrookVkQuadStats stats=brook_vk_quad_pass_stats(ctx.quad);
                fprintf(stderr,"DESKTOP_NV_IMPORT_CACHE enabled=%d imports=%llu shared_imports=%llu shared_hits=%llu\n",
                    cache,(unsigned long long)stats.imports,(unsigned long long)stats.sharedImports,
                    (unsigned long long)stats.sharedHits);
                if(!cache)brook_vk_quad_pass_trim_shared(ctx.quad,UINT64_MAX);
            }
            g_nvImportCache=cache;
        }
        if(g_nvGlass && g_nvPresentPace && !g_nvLight.active && !g_nvDirect.token)nv_present_pace_wait();
        const int rendered=render_frame(drm,&ctx,&visible,&presented,NULL,0,0,1,NULL);
        if(g_nvGlass && rendered>=0)nv_trim_window_sources(drm,&ctx,monotonic_ns());
        if(g_nvGlass && g_flipTrace.start && !rendered)
            desktop_flip_poll(&g_flipTrace,presented,g_nvPresentedSequence?ctx.damage.display:0);
        if(!rendered || (g_nvGlass && rendered>0)){failures=0;failureStart=0;}
        if(rendered==2){
            (void)desktop_channel_wait_latch(&g_gpuChannel,idle_until());
            continue;
        }
        if(rendered==3){
            stats_sleep(DESKTOP_WAIT_PACING,16000);
            continue;
        }
        if(!rendered){
            ++frames;
            if(nvPresentDelayUs){
                fprintf(stderr,"DESKTOP_NV_GLASS_PRESENT_RESUMED defers=%u\n",nvPresentDefers);
                nvPresentDelayUs=nvPresentDefers=0;
            }
            uint64_t interval=previous && presented>=previous?(presented-previous)/1000000ull:0;
            if(interval>maxInterval)maxInterval=interval;
            if(interval>250)++gaps;
            if(presented)previous=presented;
            if(limit || (getenv("BROOK_RENDER_PROGRESS") && frames%30==0))
                fprintf(stderr,"DESKTOP_RENDERER_FRAME frame=%u windows=%u interval_ms=%lu mode=%s direct_layers=%llu skipped_layers=%llu skipped_bytes=%llu\n",frames,visible,(unsigned long)interval,ctx.lastPartial?"partial":"full",(unsigned long long)g_gpuDirectLayers,(unsigned long long)g_gpuSkippedLayers,(unsigned long long)g_gpuSkippedBytes);
            if(crash && frames==limit){
                fprintf(stderr,"DESKTOP_RENDERER_INJECT_CRASH frame=%u\n",frames);
                (void)kill(getpid(),SIGKILL);return 3;
            }
        }
        else {
            const int failure=errno;uint64_t now=monotonic_ns();++retries;
            const unsigned delay=desktop_nv_present_retry_delay_us(
                failure,g_nvGlass && g_failStage==kNvPresentStage,!limit,nvPresentDelayUs);
            if(delay){
                failures=0;failureStart=0;
                if(!nvPresentDelayUs)
                    fprintf(stderr,"DESKTOP_NV_GLASS_PRESENT_BACKPRESSURE errno=%d stage=%s\n",failure,g_failStage);
                ++nvPresentDefers;
                nvPresentDelayUs=delay;
                stats_sleep(DESKTOP_WAIT_HANDOFF,delay);
                continue;
            }
            if(++failures==1){failureStart=now;fprintf(stderr,"DESKTOP_RENDERER_RETRY errno=%d stage=%s\n",failure,g_failStage);}
            else if(failures%100==0)fprintf(stderr,"DESKTOP_RENDERER_RETRY errno=%d stage=%s\n",failure,g_failStage);
            if(g_nvGlass && failures>=DESKTOP_NV_MIN_FAILURES && failureStart &&
               now>=failureStart && now-failureStart>=DESKTOP_NV_FAILURE_NS){
                fprintf(stderr,"DESKTOP_NV_GLASS_REARM stage=%s errno=%d failures=%u\n",g_failStage,failure,failures);
                nvFailed=DESKTOP_NV_COOLDOWN;
                break;
            }
            if(limit && ((failureStart && now>=failureStart && now-failureStart>=5000000000ull) || failures>=500))break;
            stats_sleep(g_failStage==kNvPresentStage?DESKTOP_WAIT_HANDOFF:DESKTOP_WAIT_PACING,desktop_sync_retry_delay_us(failure));
        }
    }
    direct_scanout_drain();
    context_close(drm,&ctx);stats_tick(1);
    if(g_nvGlass){
        // Context destruction succeeded. Advertise that all retained NVIDIA
        // sources are safe before closing the channel and releasing the lease.
        for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i)if(g_gpuChannel.offers[i].state)
            g_gpuChannel.offers[i].state=3;
        desktop_gpu_channel_flush(&g_gpuChannel);
    }
    desktop_gpu_channel_close(&g_gpuChannel);
    (void)syscall(BROOK_SYS_GPU_HANDOFF_CTL,g_nvGlass?BROOK_GPU_HANDOFF_NV_DETACH:BROOK_GPU_HANDOFF_DETACH,0,0,0,0,0);close(drm);
    fprintf(stderr,"DESKTOP_RENDERER_STOP frames=%u failures=%u retries=%u interval_over_250ms=%u max_interval_ms=%lu\n",frames,failures,retries,gaps,(unsigned long)maxInterval);
    if(g_gpuDirectLayers)fprintf(stderr,"DESKTOP_RENDERER_GPU_SOURCE_LAYERS=%llu\n",(unsigned long long)g_gpuDirectLayers);
    return nvFailed?nvFailed:limit && frames!=limit?1:0;
}
