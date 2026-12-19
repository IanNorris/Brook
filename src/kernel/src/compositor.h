#pragma once

struct CursorMotionBatch;

struct BrookGpuGlassPolicy;
struct BrookGpuGlassLatchAck;
struct BrookGpuNvDirectPolicy;
#include "wm_capture_protection.h"
#include "desktop_overlay_regions.h"
#include "../../shared/brook_debug_frame.h"
#include "../../shared/desktop_layers_abi.h"

#include <stdint.h>

namespace brook {
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
void CompositorInitRtxPairingFixture();
#endif

#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
class RtxPairingDesktop;
struct RtxPairingDesktopOps;
struct RtxPairingControllerOps;
RtxPairingDesktopOps CompositorRtxPairingVideo(const RtxPairingControllerOps& worker);
bool CompositorBindRtxPairingDesktop(RtxPairingDesktop* desktop);
bool CompositorApproveRtxPairingWorker(void* context,uint64_t prompt,uint64_t guard,uint64_t now);
#endif


struct Process;
struct AddressSpaceState;
struct CompositorVfbAllocation;
struct MappingBacking;
struct WmCaptureToken;
// Caller owns cancellation protection. Independently leases source through GPU
// completion. 0=published, -116=safely discarded, -5=uncertain (do not release).
int CompositorCaptureExternal(Process*,const WmCaptureToken&,MappingBacking*,
                              int32_t producer,uint32_t source,uint32_t sourceFormat);
// Reserve retirement storage before publishing a native VFB. Retiring cannot
// allocate/fail and waits for compositor epochs without blocking its renderer.
CompositorVfbAllocation* CompositorPrepareVfbRetirement(uint64_t address,uint64_t pages);
void CompositorCancelVfbRetirement(CompositorVfbAllocation* item);
void CompositorRetireVfb(CompositorVfbAllocation* item);

// Initialise the compositor (caches physical FB info).
// Must be called after TtyInit().
void CompositorInit();
bool CompositorInitCheckedStore();
#if defined(BROOK_SSD_GUARDED_DESKTOP)
uint64_t CompositorDesktopPresentCount();
void CompositorRecordDesktopPresent();
#else
inline void CompositorRecordDesktopPresent() {}
#endif
void CompositorBootAssetsPending(bool pending);
uint64_t CompositorDesktopReadyTick();
uint64_t CompositorBootDurationMs();
bool CompositorGpuActive();
// The resolved theme is Glass (latched at the frame boundary): the Glass
// theme is selected and the active backend can blur its backdrop.
bool CompositorGlassActive();
bool CompositorSnowAvailable();
bool CompositorGlassRequested();
// Layers op 18: record the calling renderer's BROOK_DESKTOP_CAP_* bits
// (owner: the present-lease owner identity). Returns the bits recorded.
uint32_t CompositorSetRendererCapabilities(uint64_t owner,uint32_t caps);
bool CompositorRendererHasGlassFrameEdges(uint64_t owner);
// Zero means no matching admitted renderer. A token changes on reattach.
uint64_t CompositorBodyRendererToken(uint64_t owner, bool requireActiveLease);
uint64_t CompositorSceneRevision();
// The active backend can blur (latched at the last frame boundary).
bool CompositorBackendBlurActive();
uint64_t CompositorBackendBlurChanges();
// Which branch of the backend-blur decision produced a latch transition.
enum class CompositorBlurReason : uint32_t {
    Renderer,           // lease holder reported blur (on)
    Gpu,                // kernel GPU compositor can blur (on), or cannot
    WriterUnleased,     // a GOP write with no active lease
    WriterRevoked,      // the writer's lease was released mid-write
    ForeignWriter,      // a GOP writer that is not the lease holder
    CapsOwnerMismatch,  // lease held by a process that did not report caps
    CapsBitClear,       // the lease holder reported no blur
    LeaseLapsed,        // caps registered, but the lease expired
    NoRenderer,         // no attached renderer or no renderer capabilities
    RendererGrace,      // same attached NVIDIA renderer within material-only hysteresis
    Count
};
static constexpr uint32_t COMPOSITOR_BLUR_CHANGE_RING=16;
struct CompositorBlurChange {uint64_t tick,leasedFrameAgeMs;uint32_t reason;bool blur;};
struct CompositorBlurDiagnostics {
    uint64_t changes,reasons[uint32_t(CompositorBlurReason::Count)];
    CompositorBlurChange ring[COMPOSITOR_BLUR_CHANGE_RING];
    uint64_t cpuFramesOverRenderer;   // software flips while renderer caps were registered
    uint64_t leaseLiveRenewals;       // leases extended by a refused-but-reserving renderer
    uint64_t materialFlipsPerMinute; // visible Glass/opaque changes in 60 one-second buckets
    uint64_t materialGraceMs;       // zero without an NVIDIA display build
    bool materialGraceActive;
};
CompositorBlurDiagnostics CompositorReadBlurDiagnostics();
// One compositor path when a GPU is present (glass_cpu_policy.h): CPU-path frames by verdict
// (no_gpu, boot, locked, shutdown, recovery, refused, violation). violations must stay 0.
struct CompositorCpuScanoutReport {
    uint64_t frames[7];
    uint64_t violations, refused, presenterRefused;
    uint32_t verdict;   // the verdict now
};
CompositorCpuScanoutReport CompositorReadCpuScanout();
// Extend the lease of a renderer that is still reserving frames while its
// presents are refused (bounded by COMPOSITOR_PRESENT_LEASE_STALL_MS).
bool CompositorRenewLiveRendererLease(uint64_t owner);
uint32_t CompositorMaterialOpacity();
uint32_t CompositorMaterialBlur();
// Opacity of material shell surfaces (taskbar, launcher, popups) under glass.
uint32_t CompositorShellMaterialOpacity();
void CompositorSetGlassEnabled(bool enabled);
struct CompositorUploadStats { uint64_t calls[4],bytes[4]; };
CompositorUploadStats CompositorReadUploads();

// Get physical framebuffer dimensions.
extern "C" void CompositorGetPhysDims(uint32_t* w, uint32_t* h);
void CompositorSnapshotPhysDims(uint32_t* w, uint32_t* h);

// Display outputs (display_output.h). The physical dimensions above are the
// desktop: the union of the enabled outputs, from 0,0. Output 0 is the
// primary output. Before any backend registers, the framebuffer is the one
// output.
struct OutputLayout;
struct OutputRect;
void CompositorGetOutputs(OutputLayout& out);
bool CompositorGetOutputRect(uint32_t index, OutputRect* rect);
OutputRect CompositorPrimaryOutputRect();

// Primary-output presenter override (D2: the NVIDIA window-0 flip backend). While set,
// the primary output's present hands the damage (desktop coordinates; output 0 is at
// 0,0) and the compositor back buffer to `present` instead of copying into the GOP
// framebuffer. Return >0 = presented, 0 = nothing changed, kPresenterBusy = try again
// next frame (the compositor repaints fully), <0 = failed: the override is dropped and
// the GOP copy takes over with a full frame (the presenter has put the GOP surface back
// on screen). The forced periodic full repaint is skipped while it is set.
struct DamageRects;
struct CompositorDirectHole { uint32_t slot; uint64_t identity; int32_t x0, y0, x1, y1; };
struct CompositorPrimaryPresenter {
    int (*present)(const uint32_t* src, uint32_t srcStride, uint32_t width, uint32_t height, const DamageRects& damage);
    // Called once per compositor loop (completes flips, arms the queued frame). Returns the
    // longest the compositor may sleep before the next call, in ms: the flip backend paces
    // the loop to just after each vblank load.
    uint32_t (*poll)();
    // Zero-copy step 2 (optional; nv-disp head 0 with CE present). directAvailable: the
    // presenter can fill a hole from a window's NVK layer (nv_layer.h). setHole, called before
    // every present (nullptr = none): the back buffer holds no valid pixels in that output-local
    // rectangle; the presenter copies window `slot`'s layer there on every flip. captureHole:
    // overwrite the current hole in a captured frame with what the front buffer shows.
    bool (*directAvailable)() = nullptr;
    void (*setHole)(const CompositorDirectHole* hole) = nullptr;
    void (*captureHole)(uint32_t* dst, uint32_t dstStride, uint32_t width, uint32_t height) = nullptr;
};
inline constexpr int kPresenterBusy = -1000;
void CompositorSetPrimaryPresenter(const CompositorPrimaryPresenter* presenter);
// The desktop back buffer (union of the outputs, from 0,0) and its stride in pixels. Only
// valid inside an OutputBackendOps::Present call (compositor thread, scanout lock held):
// a flip backend for a non-primary output copies its damage from here (D3).
const uint32_t* CompositorPresentSource(uint32_t* stridePixels);
// D3 frame cost: a window-state change (move, resize, raise, focus, decoration, title):
// the next frame repaints only what changed instead of the whole scene.
void CompositorMarkSceneChanged();
// Per-frame cost and why frames escalated (bridge `nv-disp driver desktop stats`).
// Times are compositor-thread ns; hist bins <2,<4,<8,<12,<17,>=17 ms.
struct CompositorFrameStats {
    uint64_t loops, composeNs, presentNs;
    uint32_t composeMaxUs, presentMaxUs, loopMaxUs;
    uint32_t composeHist[6], presentHist[6], loopHist[6];
    uint64_t flips, damagePixels;
    uint32_t fullFlips, allMarks;               // scanout repair / lease frames; whole-desktop marks
    uint32_t fullForce, fullRequested, fullGlobal, fullGpu, fullHover, sceneUnexplained;
    uint32_t sceneLocalized, shellLocalized, hoverLocalized;
};
CompositorFrameStats CompositorReadFrameStats(bool reset);
// Drag probe: move window slot `slot` back and forth every frame (on), or put it back (off).
bool CompositorSetDragProbe(int slot, bool on);
// Pacing probe: a moving square on every output, redrawn each compositor frame.
void CompositorSetPacingProbe(bool on);
bool CompositorPacingProbe();

// Get physical framebuffer pointer and stride (for kernel threads that
// need direct FB access, e.g. clock overlay).
volatile uint32_t* CompositorGetPhysFb(uint32_t* stride);

// Smoothed compositor present rate (frames per second), for the taskbar readout.
uint32_t CompositorGetFps();

// Recent compositor intervals, not app render times or physical scanout fences.
struct CompositorTiming {
    uint32_t count, p50Ms, p90Ms, p95Ms, maxMs;
    uint64_t tick;
};
CompositorTiming CompositorGetTiming();
// Debug captures are copied only after presentation, then leased unchanged.
// The caller must release its token. A timeout/status mismatch invalidates it.
enum class DebugFrameState : uint32_t { Idle, Pending, Ready, Failed, Busy, Expired };
struct DebugFrameSnapshot {
    uint32_t token, width, height, stride;
    uint64_t address, tick, epoch;
    DebugFrameState state;
    uint32_t source,presentationMode;
    uint64_t overlayGeneration; // overlay captures: content generation (pointer excluded)
    // BROOK_DEBUG_FRAME_PLANE_* and INFO_* (brook_debug_frame.h).
    uint32_t plane,planeSurface,planeControl,planeStride,infoFlags,windowId,windowScale,copyUs,head;
};
// An overlay request with overlayCursor=false omits the pointer image.
// The screenshot overlay's debug command ("bridge snip ..."); false: not one.
bool CompositorSnipDebugCommand(const char* cmd);
DebugFrameSnapshot CompositorRequestDebugFrame(uint64_t owner=0,bool overlay=false,bool overlayCursor=true,uint32_t flags=0,
                                              uint32_t windowId=0,uint64_t windowIncarnation=0);
// Root debug capture with options (BROOK_DEBUG_FRAME_FLAG_*). A window-buffer
// request is filled immediately from the window's CPU buffer. On failure the
// state is Failed (or Busy) and *error is a negative errno.
DebugFrameSnapshot CompositorRequestDebugFrameOptions(uint64_t owner,uint32_t flags,uint32_t windowId,
                                                      uint64_t windowIncarnation,int* error);
// Block (no locks held) while the owner's capture is pending, at most
// timeoutMs. Returns -116 for an unknown/expired token, else 0 with status.
int CompositorWaitDebugFrame(uint32_t token,uint64_t owner,uint32_t timeoutMs,DebugFrameSnapshot& out);
// Overlay content generation, pointer excluded. Also arms change detection.
uint64_t CompositorOverlayGeneration();
// Latest compositor pointer image/visibility; position is sampled live.
// Pixels are written only when knownSerial differs from the current serial.
void CompositorOverlayCursor(struct ::BrookDesktopOverlayCursor& out,uint64_t knownSerial,struct ::CursorMotionBatch* timing = nullptr);
void CompositorOverlayCursor(struct ::BrookDesktopOverlayCursorLarge& out,uint64_t knownSerial,struct ::CursorMotionBatch* timing = nullptr);
void CompositorOverlayCursor(struct ::BrookDesktopOverlayCursorFrame& out,uint64_t knownSerial,struct ::CursorMotionBatch* timing = nullptr);
DebugFrameSnapshot CompositorDebugFrameStatus(uint32_t token,uint64_t owner=0);
int CompositorOverlayBands(uint32_t token,uint64_t owner,DesktopOverlayBands& bands);
// Shell surface records of the same capture lease (overlay op 10).
int CompositorOverlaySurfaces(uint32_t token,uint64_t owner,BrookDesktopOverlaySurfaces& surfaces);
bool CompositorReleaseDebugFrame(uint32_t token,uint64_t owner=0);
// Destination must be kernel memory. Copies under the lease lock; callers
// must copy to userspace only after this returns and releases that lock.
int64_t CompositorReadDebugFrame(uint32_t token,uint64_t owner,uint64_t offset,void* destination,uint32_t bytes,
                                 bool trustedOverlay = false);

// Allocate a per-process virtual framebuffer of size vfbWidth × vfbHeight.
// The process sees this as its screen. The compositor blits it 1:1 at
// (destX, destY) on the physical framebuffer, clipping to screen bounds.
// vfbWidth=0 or vfbHeight=0 means no compositing.
bool CompositorSetupProcess(Process* proc, int16_t destX, int16_t destY,
                             uint32_t vfbWidth, uint32_t vfbHeight, uint8_t scale = 1);

// Resize an existing process VFB to newWidth x newHeight.
// Allocates a new buffer, waits for the compositor to finish the current
// frame, swaps the pointer atomically, then leaks the old VFB pages
// (acceptable for rare resize events — PmmKillPid will reclaim on exit).
// The associated WM window is left untouched; caller should also call
// WmResizeWindow() to update on-screen dimensions.
bool CompositorResizeVfb(Process* proc, uint32_t newWidth, uint32_t newHeight);

// Start the compositor kernel thread. Must be called after CompositorInit()
// and after all processes have been spawned (or at least after SchedulerInit).
void CompositorStartThread();

// Halt the compositor — called during panic to prevent overwriting the QR code.
void CompositorHalt();

// Wake the compositor thread immediately (e.g. when a process signals a dirty frame).
extern "C" void CompositorWake();

// Mark the backbuffer as dirty so the next compositor loop copies it to MMIO.
// Called by the TTY after rendering text into the backbuffer.
void CompositorMarkDirty();
// One-shot probe from a completed, retained renderer output. The compositor
// retains the display and schedules a full software repaint after this copy.
// Copy must be nonblocking and read only the caller-pinned completed source.
// A nonzero expectedDisplay rejects output for a remapped display before any
// writes. Zero retains the diagnostic probe's untracked behavior.
// Region mode is internal-only: callers must additionally establish that the
// retained base and region cover all scene changes before exposing it.
uint64_t CompositorDisplayGeneration();
uint64_t CompositorPublishedDisplayGeneration();
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
int64_t CompositorNvDirectPolicy(int mode, uint64_t observer, struct ::BrookGpuNvDirectPolicy& status);
#endif
struct CompositorBackdropInfo {uint64_t display,generation;uint32_t width,height;};
bool CompositorGetBackdropInfo(CompositorBackdropInfo* out);
bool CompositorReadBackdropSpan(const CompositorBackdropInfo& expected,uint32_t y,uint32_t left,uint32_t count,uint32_t* out);
constexpr uint32_t COMPOSITOR_MAX_REGIONS=32;
struct CompositorPresentRegion {uint32_t x,y,width,height,stride;uint64_t offset;};
// A write reservation for the fixed firmware framebuffer. The caller holds
// the scene lock for admission, and pins the completed source until finish.
struct CompositorGopWrite {
    uint64_t token=0,display=0,backdrop=0,owner=0;
    uint32_t minY=0,maxY=0;
    bool partial=false;
};
int CompositorReserveGopWrite(CompositorGopWrite& write,const CompositorPresentRegion* regions,
                              uint32_t count,uint64_t sourceBytes,uint64_t display,uint64_t backdrop,
                              uint64_t owner,bool partial);
int CompositorFinishGopWrite(const CompositorGopWrite& write,int result,bool touched,
                             const CapturePrivacy& privacy,bool wroteGop);
int CompositorCopyGopWrite(const CompositorGopWrite& write,const CompositorPresentRegion* regions,
                           uint32_t count,void* source,bool (*copy)(void*,uint64_t,void*,uint64_t));
void CompositorSampleGopWrite(const CompositorGopWrite& write,uint32_t samples[4]);
struct CompositorSoftwareTakeoverStats {uint64_t count,lastAgeMs;};
// Idle-cost counters (cumulative since boot or the last reset).
struct CompositorIdleStats {
    uint64_t loops;               // compositor thread frames (wakes)
    uint64_t softwareFlips;       // software flips that had rows to consider
    uint64_t fullFlips;           // of which copied a complete frame
    uint64_t rowsDirty,rowsCopied,rowsSkipped; // software flip rows
    uint64_t bytesCopied;         // bytes written to the firmware framebuffer
    uint64_t shadowInvalidations; // framebuffer touched by another writer
    uint64_t shadowUnavailable;   // flips without a shadow (allocation failed)
    uint64_t cpuOverlayDraws;     // CPU-path taskbar/launcher draws
    uint64_t cpuOverlaySkips;     // skipped: a renderer holds the present lease
    uint64_t overlayRenders;      // renderer overlay capture renders
    uint64_t overlayBumps;        // overlay generation changes (keys, rectangles or kinds)
    uint64_t overlaySurfaceDraws; // shell surfaces rasterised by overlay captures
    uint64_t overlaySurfaceKeeps; // unchanged surfaces a capture kept (no raster)
    uint64_t overlayKeyChecks;    // key-only change checks (no raster)
    uint64_t cpuSceneSkips;       // loops that skipped the CPU scene raster under a lease
    uint64_t leaseActiveLoops;    // loops while a renderer held the lease
};
CompositorIdleStats CompositorReadIdleStats(bool reset);
CompositorSoftwareTakeoverStats CompositorReadSoftwareTakeoverStats();
void CompositorLockScanoutForDisplayChange();
void CompositorUnlockScanoutForDisplayChange();
int CompositorPresentProbe(uint32_t x,uint32_t y,uint32_t width,uint32_t height,uint32_t stride,
                           void* source,bool (*copy)(void*,uint64_t,void*,uint64_t),uint32_t samples[4],
                           uint64_t expectedDisplay=0,uint64_t expectedBackdrop=0,uint64_t leaseOwner=0,bool region=false,
                           const CapturePrivacy& privacy={});
// Internal only. The caller pins a completed source and holds scene identity
// stable. The display lock serializes the entire batch against other writers;
// it does not guarantee tear-free physical scanout.
int CompositorPresentRegions(const CompositorPresentRegion* regions,uint32_t count,uint64_t sourceBytes,
                             void* source,bool (*copy)(void*,uint64_t,void*,uint64_t),
                             uint64_t display,uint64_t backdrop,uint64_t owner,const CapturePrivacy& privacy={});
void CompositorReleasePresentLease(uint64_t owner);
#if defined(BROOK_NV_DISPLAY)
struct NvGlassDamageUpdate;
struct NvGlassClientUpdate;
inline constexpr uint32_t NvGlassAnyOutput=~uint32_t{0};
bool CompositorNvGlassAttachReady();
enum class NvGlassPolicyAction { Read, Negotiate, Set, Restore, Reserve };
int CompositorNvGlassPolicy(NvGlassPolicyAction action,uint64_t owner,uint32_t bit,bool value,
                            ::BrookGpuGlassPolicy& policy);
int CompositorNvGlassLatchAck(uint64_t owner,const ::BrookGpuGlassLatchAck& ack);
int CompositorSealGlassKeep(uint64_t token);
bool CompositorFinishGlassKeep(uint64_t token,bool kept);
bool CompositorGlassKeepApplied(uint64_t token);
int64_t CompositorPresentNvGlass(uint64_t owner, uint64_t display, void* prime,
                                 uint32_t width, uint32_t height, uint32_t stride,
                                 uint32_t fullscreenWindow = 0, uint64_t incarnation = 0,
                                 const NvGlassDamageUpdate* damage = nullptr,
                                 uint32_t fullscreenOutput = NvGlassAnyOutput, uint64_t fullscreenBaseline = 0,
                                 uint64_t fullscreenModifier=0,uint64_t policyMarker=0,bool drewBlur=false,
                                 uint64_t policySerial=0,const NvGlassClientUpdate* client=nullptr,
                                 uint32_t skipOutput=NvGlassAnyOutput,uint64_t replacementGeneration=0
#if defined(BROOK_RTX_PAIRING_RUNTIME)
                                 ,uint64_t neutralTicket=0
#endif
                                 );
#if defined(BROOK_RTX_PAIRING_RUNTIME)
uint64_t CompositorRequestNvNeutral(uint64_t owner,uint64_t display);
int CompositorReadNvNeutral(uint64_t owner,uint64_t& display,uint64_t& ticket);
struct RtxPairingDesktopLayout;
bool CompositorAttachNvPairingInert(uint64_t display,uint64_t ticket,const RtxPairingDesktopLayout& layout);
// Renderer-loss recovery (WP2). Revoked is called once the departing owner
// has been cleared; it returns true while protected pairing slots must keep
// the CPU presenter off scanout. Adopt runs on the successor's neutral query.
bool CompositorRtxPairingRendererRevoked(uint64_t departed);
bool CompositorAdoptNvPairingCleanup(uint64_t owner,bool bootRenderer);
#endif
#endif
bool CompositorRefreshClientScanoutLease(uint64_t owner);

// Begin a WM drag operation for a window at the current mouse position.
// Used by Wayland clients via xdg_toplevel.move when they draw their own chrome.
bool CompositorBeginWindowMove(int windowIdx);

// Begin an interactive WM resize using the current pointer position.
bool CompositorBeginWindowResize(int windowIdx, bool left, bool right,
                                 bool top, bool bottom);

// Unregister a process from the compositor (called before the Process is freed).
void CompositorUnregisterProcess(Process* proc);

// Wait until any in-progress compositor frame completes.
// Used by ProcessDestroy to ensure VFB pages aren't freed mid-blit.
void CompositorWaitFrame();

// Defer freeing compositor-read kernel pages until any in-flight frame that may
// have snapshotted the pointer has retired.
void CompositorDeferFreePages(uint64_t virtAddr, uint64_t pageCount);
// Called after AS leaves are detached and their TLB shootdown acknowledged.
void CompositorReleaseAddressSpaceBuffers(AddressSpaceState* space);

// Hot-swap the physical framebuffer (called by display driver on mode change).
// Must be called AFTER TtyRemap (uses TtyGetFramebuffer to get the new mapping).
// stridePixels is the row stride in pixels (not bytes).
// Prepare storage before changing the shared framebuffer and TTY geometry.
// Only supports a physical framebuffer with an existing direct mapping.
extern "C" void CompositorLockLinearDisplayFrame();
void CompositorUnlockLinearDisplayFrame();
// Caller holds DisplayBeginFramebufferChange(true, nullptr). The presenter
// owns this alias for the lifetime of the boot, including software fallback.
bool CompositorInstallResidentPrimary(uint64_t physical, volatile uint32_t* pixels,
                                      uint32_t width, uint32_t height, uint32_t stridePixels);
// Caller owns the managed display transaction, including the frame lock
// and the closed TTY reader gate, from device programming through rollback.
bool CompositorRemapLinearDisplay(uint64_t fbPhys, uint32_t w, uint32_t h,
                                               uint32_t stridePixels);
extern "C" void CompositorRemap(uint64_t fbPhys, uint32_t w, uint32_t h,
                                uint32_t stridePixels);

// Set wallpaper pixel data. Takes ownership of the pointer (caller must not free).
// Pixel format is XRGB (0x00RRGGBB), row-major, w pixels per row.
void CompositorSetWallpaper(uint32_t* pixels, uint32_t w, uint32_t h);

// Input "grabber" — a userspace display server (e.g. waylandd) registers
// itself as the global input sink so it sees every keyboard/mouse event,
// regardless of which window the kernel WM thinks owns the click.  This
// is what lets a Wayland compositor route input to its own clients via
// wl_pointer / wl_keyboard.  enable=1 sets ProcessCurrent() as grabber;
// enable=0 clears it (only succeeds if caller is the current grabber).
// Returns true on success.
bool CompositorSetInputGrabber(Process* proc, bool enable);
// Cleared automatically when the grabber process exits.
void CompositorClearInputGrabberIfMatches(Process* proc);

// Hide/show the compositor-owned default mouse cursor. This is intentionally
// only visibility state; Wayland cursor surface pixels are a separate concern.
bool CompositorSetCursorVisible(Process* proc, bool visible);

// Upload a custom ARGB8888 cursor image. Pixels are copied into a
// kernel-side buffer. Max CursorCapacity². hotX/hotY are the click-point offset.
// Pass w=0 to reset to the built-in arrow cursor.
// Pixels must be kernel-owned through return; userspace stages before publication.
// `owner` is the creation identity of the window the image belongs to: it is
// shown only while that window's client area is hovered (0: everywhere).
bool CompositorSetCursorImage(const uint32_t* pixels, uint32_t w, uint32_t h,
                              int32_t hotX, int32_t hotY, uint64_t owner = 0, bool nativeSize = false);

// --- Scanout interface (Phase 1 of usermode compositor migration) ---
// These allow a privileged userspace process to take over compositing duties.

// Map the compositor backbuffer into the calling process's address space.
// Returns the user-space virtual address, or 0 on failure.
// Also writes screen dimensions and stride to the output struct.
struct ScanoutMapResult {
    uint64_t userAddr;    // mapped address in caller's page table
    uint32_t width;       // screen width in pixels
    uint32_t height;      // screen height in pixels
    uint32_t stride;      // row stride in pixels
    uint32_t bufferBytes; // total buffer size
};
uint64_t CompositorScanoutMap(Process* proc, ScanoutMapResult* out);

// Flip dirty rows from the (userspace-written) backbuffer to MMIO framebuffer.
// Only copies rows in [minY, maxY). Returns 0 on success.
int CompositorScanoutFlip(uint32_t minY, uint32_t maxY);

// --- Phase 2: Window state query interface for usermode compositor ---

// Descriptor returned by WM_GET_WINDOWS syscall (523).
// Packed for user-space consumption.
struct WmWindowDesc {
    uint32_t wmId;
    int16_t  x, y;
    uint16_t clientW, clientH;
    uint32_t zOrder;
    uint32_t flags;       // bit 0=focused, 1=visible, 2=minimized, 3=noChrome, 4=focusable
    uint64_t vfbUserAddr; // user-mapped VFB address (in compositor's address space)
    uint32_t vfbStride;   // pixels per row
    uint32_t vfbBytes;    // total VFB size
    uint16_t pid;       // caller-visible TID, or zero if it cannot fit
    char     title[64];
};

static constexpr uint32_t WM_DESC_FOCUSED    = (1u << 0);
static constexpr uint32_t WM_DESC_VISIBLE    = (1u << 1);
static constexpr uint32_t WM_DESC_MINIMIZED  = (1u << 2);
static constexpr uint32_t WM_DESC_NO_CHROME  = (1u << 3);
static constexpr uint32_t WM_DESC_FOCUSABLE  = (1u << 4);

// Fill an array of window descriptors for the userspace compositor.
// Maps each window's VFB into the calling process if not already mapped.
// Returns the number of windows written.
uint32_t CompositorGetWindows(Process* caller, WmWindowDesc* out, uint32_t maxCount);

// Map a specific window's VFB into the compositor process (read-only).
// Returns user-space address, or 0 on failure.
uint64_t CompositorMapWindowVfb(Process* caller, uint32_t wmId);

// Opt-in bare-metal probe: bounded frame/key counters in kernel console.
void CompositorSetHardwareProbe(bool enabled);

} // namespace brook
