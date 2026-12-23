#include "session_lock.h"
#include "platform/quirks.h"
#include "nv_dark_capture.h"
#include "rtc.h"
#include "boot_timing_runtime.h"
#include "chrome_material.h"
#include "chrome_alpha.h"
#include "keyboard.h"
#include "keyboard_layout.h"
#include "kprintf.h"
#include "compositor_wake_sequence.h"
#include "apic.h"
#include "scene_damage.h"
#include "desktop_backdrop.h"
#include "compositor_present_lease.h"
#include "glass_material_hold.h"
#include "compositor_row_filter.h"
#include "desktop_pointer_route.h"
#include "global_shortcuts.h"
#include "compositor.h"
#include "kernel_constinit.h"
#include "rtx_pairing_capture_fence.h"
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
#include "nv_disp_live.h"
#include "boot_features.h"
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
#include "rtx_pairing_fixture.h"
inline void* operator new(__SIZE_TYPE__,void* storage) noexcept { return storage; }
#endif
#include "nv_glass_layout.h"
#include "nv_glass_light.h"
#include "desktop_present_policy.h"
#include "nv_glass_policy_transaction.h"
#include "glass_cpu_policy.h"
#include "klog.h"
#include "desktop_capture_access.h"
#include "nv_glass_vblank_control.h"
#endif
#include "wm_capture_protection.h"
#include "pid_namespace.h"
#include "input_grab_policy.h"
#include "../../shared/brook_debug_frame.h"
#include "boot_logo.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "compositor_scene.h"
#include "cursor_artwork.h"
#include "spinlock.h"
#include "memory/mapping_fault_test.h"
#include "process.h"
#include "scheduler.h"
#include "tty.h"
#include "serial.h"
#include "memory/virtual_memory.h"
#include "memory/user_mapping.h"
#include "memory/heap.h"
#include "memory/physical_memory.h"
#include "memory/address.h"
#include "mouse.h"
#include "window.h"
#include "nv_layer.h"
#include "desktop_shell_surfaces.h"
#include "debug_pairing_desktop.h"
#include "system_notification.h"
#include "agent_status.h"
#include "desktop_disk_popup.h"
#include "desktop_stats_popup.h"
#include "shell_service.h"
#include "chrome_media.h"
#include "desktop_overlay_surfaces.h"
#include "chrome_surface.h"
#include "debug_ui.h"
#include "shutdown.h"
#include "terminal.h"
#include "input.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
#include "rtx_pairing_desktop.h"
#include "rtx_neutral_refresh.h"
#include "nv_drm.h"
#if !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
#include "rtx_pairing_runtime_kernel.h"
#endif
#endif
#include "net.h"
#include "klog.h"
#include "display.h"
#include "display_power.h"
#include "display_output.h"
#include "shell_output_layout.h"
#include "restart_modal_layout.h"
#if (defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)) || defined(BROOK_TEST_LIVE_CAPTURE)
#include "intel_bdw_scanout_target.h"
#endif
#include "gpu_compositor.h"
#include "gpu_quad_math.h"
#include "frame_timing.h"
#include "profiler.h"
#include "fw_cfg.h"
#include "font_atlas.h"
#include "debug_overlay.h"
#include "snip.h"
#include "vfs.h"
#include "vfs_path.h"
#include "snip_state.h"
#include "snip_render.h"
#include "chrome_snip.h"
#ifdef BROOK_HOST_TEST
#include <cstring>
#else
#include "string.h"
#endif

namespace brook {

// The screenshot overlay (compositor_snip.inc).
static bool SnipOwnsScreen();
static bool SnipFreezing();
static bool SnipConsumeEvent(const InputEvent& ev);
static CursorShape SnipCursorShape();
static bool SnipToastSurface(uint32_t sw, uint32_t sh, WmShellSurface& out, uint64_t* key);
static void SnipDrawToast(uint32_t* base, uint32_t stride, uint32_t w, uint32_t h, int32_t mx, int32_t my);
static bool SnipToastPointer(DesktopPointerEvent kind, uint32_t button, int32_t x, int32_t y);
static void CompositorSnipTick(uint64_t now);
static void CompositorSnipFrame();
static void SnipRequestOverlay();
static void SnipRequestFullScreen();
static void SnipNoteShellRects(const DesktopOverlaySurfaceSlot* slots, uint32_t count);
// Kernel-owned screens that renderers may not present over: the lock screen
// and the screenshot overlay.
static bool CompositorKernelScreen() { return SessionLocked() || SnipOwnsScreen(); }

#if defined(BROOK_SSD_GUARDED_DESKTOP)
static uint64_t g_desktopPresents = 0;
uint64_t CompositorDesktopPresentCount() {
    return __atomic_load_n(&g_desktopPresents, __ATOMIC_ACQUIRE);
}
void CompositorRecordDesktopPresent() {
    __atomic_add_fetch(&g_desktopPresents, uint64_t{1}, __ATOMIC_RELEASE);
}
#endif

static KMutex g_scanoutMappingLock{};
// Linear device geometry must change between frames. The scanout lock alone
// protects copy-out, while scene raster also snapshots dimensions and stride.
static KMutex g_linearDisplayFrameLock{};
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
static RtxPairingDesktop* g_rtxPairingDesktop=nullptr;
static void CompositorServicePairingCleanupLocked();
// Renderer-loss recovery (WP2): true while a protected pairing overlay holds
// private NV slots. Read without the frame lock by the CPU scanout policy.
static bool g_rtxPairingScanoutHold=false;
static void CompositorServicePairingRendererLossLocked();
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
static bool PairingFixtureSeat(const InputEvent&,bool);
static bool PairingFixtureService();
#else
static bool PairingRuntimeSeat(const InputEvent&,bool);
static bool PairingRuntimeService();
static void CompositorInitRtxPairingRuntime();
#endif

RtxPairingDesktopOps CompositorRtxPairingVideo(const RtxPairingControllerOps& worker)
{
    return {worker,nullptr,
        [](void*,const RtxPairingNvLease& lease) { return NvGlassReadPairingPrompt(lease); }};
}

// Private lifetime handoff for a future checked bootstrap. The controller
// must outlive this registration and clear it only after protected retirement.
bool CompositorBindRtxPairingDesktop(RtxPairingDesktop* desktop)
{
    KMutexLock(&g_linearDisplayFrameLock);
    const bool changed=!g_rtxPairingDesktop || (!desktop && g_rtxPairingDesktop->Drained());
    if(changed)g_rtxPairingDesktop=desktop;
    KMutexUnlock(&g_linearDisplayFrameLock);
    return changed;
}

bool CompositorApproveRtxPairingWorker(void* context,uint64_t prompt,uint64_t guard,uint64_t now)
{
    // Called with worker IPC already locked and fenced. Never wait for the
    // frame lock or call back into a worker service while holding both.
    if(!KMutexTryLock(&g_linearDisplayFrameLock))return false;
    // A panel whose renderer has gone is orphaned on the next service pass;
    // refuse approval in between (renderer-loss recovery, WP2).
    const bool accepted=g_rtxPairingDesktop && context==g_rtxPairingDesktop &&
        !g_rtxPairingDesktop->Orphaned() && DesktopNvRendererOwnedBy(g_rtxPairingDesktop->Owner()) &&
        g_rtxPairingDesktop->ApproveFromFencedWorker({prompt,guard},now);
    KMutexUnlock(&g_linearDisplayFrameLock);
    return accepted;
}
#endif

static CompositorPresentLease g_presentLease{};
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static bool g_nvGlassPrimaryPresented;
static NvGlassLeases g_nvGlassLeases;
// The scanout mapping lock serializes the material/lease incarnation.
static uint64_t g_glassFrontMaterial=1,g_glassLegacyRoute=0;
static GlassMaterialHold g_nvGlassMaterial;
#endif
// Compositor progress and guest time when the most recent leased image was
// published. Protected by the scanout mapping lock, like the image itself.
static uint64_t g_leasedFrameEpoch=0, g_leasedFrameTick=0;
static uint64_t g_leasedFrameDisplay=0, g_leasedFrameBackdrop=0;
static uint64_t g_leasedFrameOwner=0; // the renderer that last took or renewed the present lease
static uint32_t g_leasedFrameMode=BROOK_DEBUG_FRAME_PRESENT_NONE;
// Valid only for the renderer's pixels in the firmware framebuffer.
// Flipped images carry their own record under the device scanout lock.
static CapturePrivacy g_leasedFramePrivacy{};
// A released/expired lease leaves its last complete image on screen until the
// software flip. A failed or partial probe must not be reported as a frame.
static bool g_scanoutContainsLeasedFrame=false, g_scanoutNeedsRepair=false;
// D2 flip presenter for the primary output (CompositorSetPrimaryPresenter).
static const CompositorPrimaryPresenter* volatile g_primaryPresenter=nullptr;
// Zero-copy step 2: the window shown straight from its NVK layer (its client rectangle is a
// hole in the back buffer that the presenter fills), as last told to the presenter.
// Compositor thread only.
struct CompositorDirect { bool on=false; uint32_t slot=0; uint64_t identity=0; SceneRect hole{}; };
static CompositorDirect g_direct{};
static uint64_t g_directFrames=0,g_directTransitions=0,g_directCursorExits=0;
static CompositorSoftwareTakeoverStats g_softwareTakeover{};
// Zero means generation tracking has exhausted its unique identifiers.
// Protected by g_scanoutMappingLock, together with the display mapping.
static uint64_t g_displayGeneration=1;
// Writer ownership survives expiry of the renewable presentation lease.
static uint64_t g_gopWriter=0,g_nextGopWriter=0,g_gopWriterOwner=0;
static bool g_gopWriterRevoked=false;
struct CompositorMutexGuard {
    KMutex* mutex;
    explicit CompositorMutexGuard(KMutex* value):mutex(value) { KMutexLock(mutex); }
    ~CompositorMutexGuard() { KMutexUnlock(mutex); }
};


static bool g_hardwareProbe=false;
void CompositorSetHardwareProbe(bool enabled) {
    __atomic_store_n(&g_hardwareProbe,enabled,__ATOMIC_RELEASE);
    if(enabled) KPuts("HWPROBE: press plain A several times; key events need no terminal app\n");
}

// Cached physical framebuffer info.
static volatile uint32_t* g_physFb       = nullptr;
static uint32_t           g_physFbWidth  = 0;
static uint32_t           g_physFbHeight = 0;
// The desktop: the union of the enabled outputs from 0,0, which is the back buffer's
// extent. It is the firmware framebuffer's size until a second output joins (D3: the
// RTX head 1 at x = primary width), when the back buffer grows to the union.
static uint32_t           g_deskWidth  = 0;
static uint32_t           g_deskHeight = 0;
// Geometry-only readers need a coherent pair without waiting for scanout copies.
// g_publishedPhysDims is the desktop; g_publishedGopDims the firmware framebuffer.
static uint64_t           g_publishedPhysDims = 0;
static uint64_t           g_publishedGopDims = 0;
// Pacing needs the identity only, without taking the scanout-copy mutex.
static uint64_t           g_publishedDisplayGeneration = 0;
static uint32_t           g_physFbStride = 0; // in pixels

// Double-buffer: compose into cached RAM, then bulk-copy to MMIO FB.
// MMIO writes are 10-100× slower than cached RAM; sequential bulk copy
// via memcpy is much faster than scattered pixel writes.
static uint32_t* g_backBuffer     = nullptr;
static uint32_t  g_backBufStride  = 0; // in pixels (matches physFb stride)
// The framebuffer-sized back buffer (the TTY draws into it). While the desktop spans
// several outputs g_backBuffer is a separate union-sized buffer and this one is idle.
static uint32_t* g_baseBackBuffer = nullptr;
static uint32_t* g_unionBackBuffer = nullptr;
static uint64_t  g_unionBackBufferPages = 0;
// Kernel-owned page span for the current managed linear backbuffer. No legacy
// GPU raw texture or unversioned scanout map may take ownership of these pages.
static uint64_t g_managedBackBufferPages = 0;

// Cached copy of what the software path last wrote to the firmware framebuffer
// (compositor_row_filter.h). Only trusted after a complete software frame; any
// other framebuffer writer invalidates it. Guarded by g_scanoutMappingLock.
static uint32_t* g_gopShadow=nullptr;
static uint64_t  g_gopShadowPages=0;
static uint32_t  g_gopShadowWidth=0,g_gopShadowHeight=0;
static bool      g_gopShadowValid=false;
static CompositorIdleStats g_idleStats{};
// Set while this frame's back buffer was drawn without the CPU overlay (a
// renderer held the lease); software scanout waits for the full repaint that
// lease expiry or release triggers.
static bool g_backBufferOverlayOmitted=false;
static void GopShadowInvalidate(){g_gopShadowValid=false;++g_idleStats.shadowInvalidations;}

// Dirty-region tracking: only copy scanlines that changed to MMIO.
// At 1920×1080×4, a full flip is ~8MB of MMIO writes.  With dirty tracking
// we typically copy only the DOOM windows + cursor region (~1-2MB).
static uint32_t g_dirtyMinY = 0xFFFFFFFFu; // inclusive
static uint32_t g_dirtyMaxY = 0;          // exclusive

// D3: the same damage as a rectangle list (display_output.h), so a change on one output
// does not make another output copy full-width rows, and a narrow change copies narrow
// rects. The row span stays for the GOP row filter and the GPU path. g_dirtyAll: the whole
// desktop (MarkAllDirty), kept as a flag rather than a rect so it never merges.
static DamageRects g_dirtyRects{};
static bool g_dirtyAll=false;
static inline void MarkDirtyRect(int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > int64_t(g_deskWidth)) x1 = g_deskWidth;
    if (y1 > int64_t(g_deskHeight)) y1 = g_deskHeight;
    if (x1 <= x0 || y1 <= y0) return;
    if (uint32_t(y0) < g_dirtyMinY) g_dirtyMinY = uint32_t(y0);
    if (uint32_t(y1) > g_dirtyMaxY) g_dirtyMaxY = uint32_t(y1);
    g_dirtyRects.Add({int32_t(x0), int32_t(y0), int32_t(x1), int32_t(y1)});
}
static inline void MarkDirtyRows(uint32_t minY, uint32_t maxY)
{
    MarkDirtyRect(0, minY, g_deskWidth, maxY);
}

static inline void MarkAllDirty()
{
    g_dirtyMinY = 0;
    g_dirtyMaxY = g_deskHeight;
    g_dirtyAll = true;
}
static inline void ClearDirty()
{
    g_dirtyMinY = 0xFFFFFFFFu;
    g_dirtyMaxY = 0;
    g_dirtyRects = DamageRects{};
    g_dirtyAll = false;
}

// Full-repaint flag: set when the scene structure changes (window moved,
// closed, resized, z-order changed).  When false, only dirty window VFBs
// need re-blitting — we skip the costly wallpaper redraw and full-screen
// MMIO flush.
static volatile bool g_needsFullRepaint = true;

// Registered process slots for compositing.
static constexpr uint32_t MAX_COMPOSITED = 64;
static Process* g_compositedProcs[MAX_COMPOSITED] = {};
static uint32_t g_compositedCount = 0;

// Frame epoch — incremented at the START of each compositor frame.
// ProcessDestroy uses this to wait until any in-progress blit has finished.
static volatile uint64_t g_compositorEpoch = 0;
#ifdef BROOK_MAPPING_TEST_HOOKS
uint64_t MappingRendererTestEpoch() { return __atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE); }
#endif

struct CompositorVfbAllocation {
    VirtualAddress address;
    uint64_t pages;
    uint64_t readyEpoch;
    CompositorVfbAllocation* next;
};
static CompositorVfbAllocation* g_retiredVfbs;

struct DeferredPageFree {
    uint64_t virtAddr;
    uint64_t pageCount;
    uint64_t readyEpoch;
};

static constexpr uint32_t MAX_DEFERRED_PAGE_FREES = 128;
static DeferredPageFree g_deferredPageFrees[MAX_DEFERRED_PAGE_FREES] = {};
static volatile uint32_t g_deferredFreeLock = 0;

static uint64_t DeferredFreeLockAcquire()
{
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_exchange_n(&g_deferredFreeLock, 1u, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause" ::: "memory");
    return flags;
}

static void DeferredFreeLockRelease(uint64_t flags)
{
    __atomic_store_n(&g_deferredFreeLock, 0u, __ATOMIC_RELEASE);
    if (flags & 0x200)
        __asm__ volatile("sti" ::: "memory");
}

static void DrainDeferredPageFrees(uint64_t epoch)
{
    uint64_t freeVirt[MAX_DEFERRED_PAGE_FREES];
    uint64_t freePages[MAX_DEFERRED_PAGE_FREES];
    uint32_t freeCount = 0;

    uint64_t flags = DeferredFreeLockAcquire();
    for (uint32_t i = 0; i < MAX_DEFERRED_PAGE_FREES; ++i)
    {
        DeferredPageFree& item = g_deferredPageFrees[i];
        uint64_t virt = item.virtAddr;
        if (!virt || epoch < item.readyEpoch)
            continue;

        uint64_t pages = item.pageCount;
        item.pageCount = 0;
        item.readyEpoch = 0;
        item.virtAddr = 0;
        if (pages)
        {
            freeVirt[freeCount] = virt;
            freePages[freeCount] = pages;
            ++freeCount;
        }
    }
    CompositorVfbAllocation* ready = nullptr;
    auto** cursor = &g_retiredVfbs;
    while (*cursor) {
        auto* item = *cursor;
        if (epoch < item->readyEpoch) { cursor = &item->next; continue; }
        *cursor = item->next;
        item->next = ready;
        ready = item;
    }
    DeferredFreeLockRelease(flags);

    for (uint32_t i = 0; i < freeCount; ++i)
        VmmFreePages(VirtualAddress(freeVirt[i]), freePages[i]);
    while (ready) {
        auto* next = ready->next;
        VmmFreePages(ready->address,ready->pages);
        kfree(ready);
        ready = next;
    }
}

CompositorVfbAllocation* CompositorPrepareVfbRetirement(uint64_t address,uint64_t pages) {
    auto* item=static_cast<CompositorVfbAllocation*>(kmalloc(sizeof(CompositorVfbAllocation)));
    if (item) *item={VirtualAddress(address),pages,0,nullptr};
    return item;
}
void CompositorCancelVfbRetirement(CompositorVfbAllocation* item) { kfree(item); }
void CompositorRetireVfb(CompositorVfbAllocation* item) {
    if (!item) return;
    item->readyEpoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE)+2;
    uint64_t flags=DeferredFreeLockAcquire();
    item->next=g_retiredVfbs;g_retiredVfbs=item;
    DeferredFreeLockRelease(flags);CompositorWake();
}

void CompositorDeferFreePages(uint64_t virtAddr, uint64_t pageCount)
{
    if (!virtAddr || pageCount == 0)
        return;

    uint64_t readyEpoch = __atomic_load_n(&g_compositorEpoch, __ATOMIC_ACQUIRE) + 2;
    uint64_t flags = DeferredFreeLockAcquire();
    for (uint32_t i = 0; i < MAX_DEFERRED_PAGE_FREES; ++i)
    {
        if (g_deferredPageFrees[i].virtAddr == 0)
        {
            g_deferredPageFrees[i].pageCount = pageCount;
            g_deferredPageFrees[i].readyEpoch = readyEpoch;
            g_deferredPageFrees[i].virtAddr = virtAddr;
            DeferredFreeLockRelease(flags);
            CompositorWake();
            return;
        }
    }
    DeferredFreeLockRelease(flags);

    // Queue full — free immediately rather than leak. The deferred queue
    // exists to avoid freeing pages mid-blit, but an immediate free is
    // safer than a permanent leak. Worst case: one frame of visual glitch.
    SerialPrintf("COMPOSITOR: deferred page-free queue full; immediate free 0x%lx (%lu pages)\n",
                 virtAddr, pageCount);
    VmmFreePages(VirtualAddress(virtAddr), pageCount);
}

// Global input "grabber" — set by waylandd via sys_brook_input_grab so it
// receives every keyboard/mouse event in addition to (or instead of) the
// kernel WM's per-window routing. NULL means no grabber registered.
static Process* g_inputGrabber = nullptr;
static Process* g_cursorVisibilityOwner = nullptr;
static uint32_t g_defaultCursorVisible = 1;

bool CompositorSetInputGrabber(Process* proc, bool enable)
{
    if (!proc) return false;
    if (enable) {
        if (!InputGrabTakeoverAllowed(__atomic_load_n(&g_inputGrabber, __ATOMIC_ACQUIRE), proc))
            return false;
        __atomic_store_n(&g_inputGrabber, proc, __ATOMIC_RELEASE);
        SerialPrintf("COMPOSITOR: input grabber set pid=%u '%s'\n",
                     proc->pid, proc->name);
        return true;
    }
    Process* cur = __atomic_load_n(&g_inputGrabber, __ATOMIC_ACQUIRE);
    if (cur != proc) return false;
    __atomic_store_n(&g_inputGrabber, static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
    SerialPrintf("COMPOSITOR: input grabber cleared (was pid=%u)\n", proc->pid);
    return true;
}

void CompositorClearInputGrabberIfMatches(Process* proc)
{
    if (!proc) return;
    Process* cur = __atomic_load_n(&g_inputGrabber, __ATOMIC_ACQUIRE);
    if (cur == proc) {
        __atomic_store_n(&g_inputGrabber, static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
        SerialPrintf("COMPOSITOR: input grabber pid=%u exited, cleared\n", proc->pid);
    }
    Process* cursorOwner = __atomic_load_n(&g_cursorVisibilityOwner, __ATOMIC_ACQUIRE);
    if (cursorOwner == proc) {
        __atomic_store_n(&g_cursorVisibilityOwner, static_cast<Process*>(nullptr),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&g_defaultCursorVisible, 1u, __ATOMIC_RELEASE);
        SerialPrintf("COMPOSITOR: cursor visibility owner pid=%u exited, reset visible\n",
                     proc->pid);
        CompositorWake();
    }
}

bool CompositorSetCursorVisible(Process* proc, bool visible)
{
    if (!proc) return false;
    __atomic_store_n(&g_cursorVisibilityOwner, proc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_defaultCursorVisible, visible ? 1u : 0u, __ATOMIC_RELEASE);
    CompositorWake();
    return true;
}

static inline void RouteToGrabber(const InputEvent& ev)
{
    Process* g = __atomic_load_n(&g_inputGrabber, __ATOMIC_ACQUIRE);
    if (g && g->state != ProcessState::Terminated)
        ProcessInputPush(g, ev);
}

// Compositor fallback interval: if no event-driven wakeup arrives within
// this many ms, the compositor wakes anyway (for cursor updates, etc.).
static constexpr uint32_t COMPOSITE_INTERVAL = 16; // ~60 Hz fallback

// Force-blit all processes every N ms regardless of dirty flag,
// so we see output even during init before DOOM signals dirty.
static constexpr uint32_t FORCE_BLIT_INTERVAL_MS = 500;
static uint64_t g_lastForceBlitTick = 0;

// Present-timing telemetry: ring buffer of recent frame periods (ms) and
// per-frame loop durations (ms).  Emitted on serial every 5s.  Additive;
// no rendering effect.  Useful for diagnosing invisible hitches that an
// app-level overlay (e.g. Q2's) wouldn't catch because they happen in the
// compositor itself or in scheduling between wakeups.
static constexpr uint32_t PRESENT_STATS_WINDOW = 256; // ~4s @ 60Hz
static uint32_t g_presentPeriodMs[PRESENT_STATS_WINDOW] = {};
static uint32_t g_presentLoopMs  [PRESENT_STATS_WINDOW] = {};
static uint32_t g_presentStatsIdx      = 0;
static uint32_t g_presentStatsFilled   = 0;
static SpinLock g_presentStatsLock;
static uint64_t g_presentStatsTick = 0;
static uint64_t g_presentLastLoopTick  = 0;
static uint64_t g_presentLastReportTick= 0;
// Taskbar compositor-loop rate over complete windows of at least one second.
// This measures compositor cadence, not application FPS or physical scanout.
static bool g_fpsWindowStarted = false;
static uint64_t g_fpsWindowStartTick = 0;
static uint32_t g_fpsWindowFrames = 0;
static volatile uint32_t g_compositorFps = 0;

CompositorTiming CompositorGetTiming()
{
    uint32_t periods[PRESENT_STATS_WINDOW];
    SpinLockAcquire(&g_presentStatsLock);
    uint32_t n = g_presentStatsFilled;
    for (uint32_t i = 0; i < n; ++i) periods[i] = g_presentPeriodMs[i];
    uint64_t tick = g_presentStatsTick;
    SpinLockRelease(&g_presentStatsLock);
    for (uint32_t i = 1; i < n; ++i) {
        uint32_t v = periods[i], j = i;
        while (j && periods[j-1] > v) { periods[j] = periods[j-1]; --j; }
        periods[j] = v;
    }
    if (!n) return {0, 0, 0, 0, 0, tick};
    return {n, periods[(n*50+99)/100-1], periods[(n*90+99)/100-1],
            periods[(n*95+99)/100-1], periods[n-1], tick};
}


bool CompositorGpuActive();
static KMutex g_debugFrameLock{};
static DebugFrameSnapshot g_debugFrame{};
static uint32_t g_debugFrameNextToken;
static uint64_t g_debugFrameDeadline;
static uint64_t g_debugFrameOwner;
// Set by TryCaptureNvFrameLocked: this capture composes while the display is
// dark (nv_dark_capture.h); cleared with every new request.
static bool g_debugFrameComposeDark;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static uint64_t g_nvCaptureNeedsCompositeUntil;
#endif
static uint32_t g_debugFrameWindowId;
static uint64_t g_debugFrameWindowIncarnation;
static uint64_t g_debugFrameProtectionEpoch;
static RtxPairingSceneCapture g_debugFramePairingCapture;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
static uint64_t g_debugFramePairingOwner, g_debugFramePairingDisplay;
#endif
static uint64_t g_captureSceneRevision=1;
static uint64_t g_debugFrameSessionEpoch;
static bool g_debugFrameOverlay=false;
static bool g_debugFrameOverlayCursor=true;
static uint32_t g_debugFrameFlags; // BROOK_DEBUG_FRAME_FLAG_* of the pending root capture
static uint32_t g_debugFrameRequestedHead;
static bool g_debugFrameWindowFill; // a window-buffer lease is being filled outside the lock
static DesktopOverlayBands g_debugOverlayBands{};
static BrookDesktopOverlaySurfaces g_debugOverlaySurfaces{};
static VirtualAddress g_debugFrameBuffer{};
static uint64_t g_debugFramePages;
// One blocked op-7 waiter (referenced), woken when its capture leaves Pending.
static Process* g_debugFrameWaiter;
// Overlay content generation, pointer excluded: bumped whenever the shell
// surfaces' kinds, rectangles or content keys change (stage 1.4: keys, not a
// pixel hash). Writers hold g_debugFrameLock; readers load it atomically.
static uint64_t g_overlayGeneration=1;
static DesktopOverlaySurfaceSlot g_overlaySignature[DESKTOP_OVERLAY_SURFACE_LIMIT];
static uint32_t g_overlaySignatureCount;
static bool g_overlaySignatureValid;
// Last op-6 query; change detection runs only while a renderer is polling.
static uint64_t g_overlayQueryTick;
static constexpr uint64_t OVERLAY_SUBSCRIPTION_MS=3000;
// While its address and geometry match (a full debug screenshot invalidates
// this), g_debugFrameBuffer holds exactly the cached shell surfaces on zero,
// so overlay captures redraw only changed surfaces and full-image reads stay
// exact.
static uint64_t g_debugFrameCleanAddress;
static uint32_t g_debugFrameCleanWidth,g_debugFrameCleanHeight;
static DesktopOverlaySurfaceCache g_overlaySurfaceCache;
static constexpr uint64_t DEBUG_FRAME_LEASE_MS=30000;

static bool DebugPairingCaptureCurrent()
{
    const auto& capture=g_debugFramePairingCapture;
    if(!RtxPairingCaptureSceneCurrent(capture))return false;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(capture.exact)
        return g_debugFramePairingOwner && g_debugFramePairingDisplay && DesktopNvRendererOwnedBy(g_debugFramePairingOwner) &&
               !WmCaptureProtectionEpoch() &&
               g_debugFramePairingDisplay==__atomic_load_n(&g_publishedDisplayGeneration,__ATOMIC_ACQUIRE);
#endif
    return !capture.exact;
}

static void ExpireDebugFrameLocked()
{
    if (g_debugFrame.token && (ApicTickCount()>=g_debugFrameDeadline ||
        g_debugFrameSessionEpoch!=SessionLockCaptureEpoch() ||
        !DebugPairingCaptureCurrent()))
        g_debugFrame={};
}

DebugFrameSnapshot CompositorRequestDebugFrame(uint64_t owner,bool overlay,bool overlayCursor,uint32_t flags,
                                               uint32_t windowId,uint64_t windowIncarnation)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if (g_debugFrame.token || g_debugFrameWindowFill) {
        DebugFrameSnapshot busy{};busy.state=DebugFrameState::Busy;return busy;
    }
    const bool exact=!overlay && (!flags || flags==BROOK_DEBUG_FRAME_FLAG_HEAD) &&
                     (!windowId || flags==BROOK_DEBUG_FRAME_FLAG_HEAD) && !WmCaptureProtectionEpoch();
    if (!RtxPairingCaptureTryScene(g_debugFramePairingCapture,exact)) {
        DebugFrameSnapshot denied{};denied.state=DebugFrameState::Failed;return denied;
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(g_debugFramePairingCapture.exact) {
        g_debugFramePairingOwner=DesktopNvRendererCurrentOwner();
        g_debugFramePairingDisplay=__atomic_load_n(&g_publishedDisplayGeneration,__ATOMIC_ACQUIRE);
        if(!DebugPairingCaptureCurrent()) {
            DebugFrameSnapshot denied{};denied.state=DebugFrameState::Failed;return denied;
        }
    }
#endif
    // Never recycle a token within this boot, including wraparound.
    if (g_debugFrameNextToken==0xffffffffU) {
        DebugFrameSnapshot failed{};failed.state=DebugFrameState::Failed;return failed;
    }
    g_debugFrame={};g_debugOverlayBands={};g_debugOverlaySurfaces={};g_debugFrame.token=++g_debugFrameNextToken;
    g_debugFrameOwner=owner;
    g_debugFrameRequestedHead=0;
    if (flags & BROOK_DEBUG_FRAME_FLAG_HEAD) {
        g_debugFrameRequestedHead=windowId;
        windowId=0;
    }
    g_debugFrameWindowId=windowId;
    g_debugFrameWindowIncarnation=windowIncarnation;
    g_debugFrameSessionEpoch=SessionLockCaptureEpoch();
    g_debugFrameOverlay=overlay;g_debugFrameOverlayCursor=overlayCursor;g_debugFrameFlags=flags;g_debugFrameComposeDark=false;
    g_debugFrame.state=DebugFrameState::Pending;
    g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (!overlay && windowId) __atomic_store_n(&g_nvCaptureNeedsCompositeUntil,g_debugFrameDeadline,__ATOMIC_RELEASE);
#endif
    CompositorWake();
    return g_debugFrame;
}

static bool EnsureDebugFrameBufferLocked(uint64_t bytes)
{
    const uint64_t pages=(bytes+4095)/4096;
    if (pages<=g_debugFramePages) return true;
    if (g_debugFrameWindowFill) return false; // being written outside the lock
    auto buffer=VmmAllocPages(pages,VMM_WRITABLE,MemTag::Device,0);
    if (!buffer) return false;
    if (g_debugFramePages) VmmFreePages(g_debugFrameBuffer,g_debugFramePages);
    g_debugFrameBuffer=buffer;g_debugFramePages=pages;
    return true;
}

DebugFrameSnapshot CompositorRequestDebugFrameOptions(uint64_t owner,uint32_t flags,uint32_t windowId,
                                                      uint64_t windowIncarnation,int* error)
{
    if(error)*error=0;
    if (flags & BROOK_DEBUG_FRAME_FLAG_HEAD) {
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if (flags == BROOK_DEBUG_FRAME_FLAG_HEAD && windowId < BROOK_DEBUG_FRAME_HEADS && !windowIncarnation)
            return CompositorRequestDebugFrame(owner, false, false, flags, windowId);
        if (error) *error = -22;
#else
        if (error) *error = -95;
#endif
        return {};
    }
    if(SessionLocked() && windowId){if(error)*error=-13;return {};}
    if (!(flags & BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER)) {
        const int result = windowId ? WmCheckWindowCapture(windowId, windowIncarnation) : 0;
        if (result) {
            if (error) *error = result;
            DebugFrameSnapshot failed{};
            failed.state = DebugFrameState::Failed;
            return failed;
        }
        return CompositorRequestDebugFrame(owner, false, true, flags, windowId, windowIncarnation);
    }
    // The window's CPU buffer is copied now; the lease then behaves exactly
    // like a completed screen capture. When both locks are held, acquire
    // g_debugFrameLock before the WM buffer lock. Reserve the lease first,
    // then copy under the WM lock alone to avoid blocking frame status reads.
    DebugFrameSnapshot failed{};failed.state=DebugFrameState::Failed;
    uint32_t width=0,height=0,scale=1;
    int result=WmCopyDebugWindowBuffer(windowId,windowIncarnation,nullptr,0,&width,&height,&scale);
    if(!result && (!width || !height || width>4096 || height>2160))result=-95;
    if(result){if(error)*error=result;return failed;}
    uint32_t token=0;uint32_t* pixels=nullptr;uint64_t capacity=0;
    {
        CompositorMutexGuard guard(&g_debugFrameLock);
        ExpireDebugFrameLocked();
        if (g_debugFrame.token || g_debugFrameWindowFill) {failed.state=DebugFrameState::Busy;return failed;}
        if (!RtxPairingCaptureTryScene(g_debugFramePairingCapture,false)) {
            if(error)*error=-13;
            return failed;
        }
        if (g_debugFrameNextToken==0xffffffffU || !EnsureDebugFrameBufferLocked(uint64_t(width)*height*4)) {
            if(error)*error=-12;return failed;
        }
        g_debugFrame={};g_debugOverlayBands={};g_debugOverlaySurfaces={};g_debugFrame.token=token=++g_debugFrameNextToken;
        g_debugFrameOwner=owner;
        g_debugFrameWindowId=windowId;g_debugFrameWindowIncarnation=windowIncarnation;
        g_debugFrameSessionEpoch=SessionLockCaptureEpoch();
        g_debugFrameOverlay=false;g_debugFrameOverlayCursor=false;g_debugFrameFlags=flags;g_debugFrameComposeDark=false;
        g_debugFrame.state=DebugFrameState::Pending;g_debugFrameWindowFill=true;
        g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
        g_debugFrameCleanAddress=0; // overlay must clear fully next time
        pixels=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());capacity=g_debugFramePages*1024;
    }
    const uint64_t protectionEpoch = WmCaptureProtectionEpoch();
    const uint64_t started=ElapsedClockNs();
    result=WmCopyDebugWindowBuffer(windowId,windowIncarnation,pixels,capacity,&width,&height,&scale);
    const uint64_t elapsed=ElapsedClockNs();
    CompositorMutexGuard guard(&g_debugFrameLock);
    g_debugFrameWindowFill=false;
    if(g_debugFrame.token!=token || g_debugFrameOwner!=owner){if(error)*error=-116;return failed;}
    if (!DebugPairingCaptureCurrent()) {
        g_debugFrame={};
        if(error)*error=-13;
        return failed;
    }
    if(result){g_debugFrame={};if(error)*error=result;return failed;}
    g_debugFrame.width=width;g_debugFrame.height=height;g_debugFrame.stride=width;
    g_debugFrame.address=g_debugFrameBuffer.raw();g_debugFrame.tick=ApicTickCount();
    g_debugFrame.epoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);
    g_debugFrame.source=BROOK_DEBUG_FRAME_SOURCE_WINDOW_BUFFER;g_debugFrame.windowId=windowId;g_debugFrame.windowScale=scale;
    g_debugFrame.copyUs=elapsed>started?uint32_t((elapsed-started)/1000):0;
    g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
    g_debugFrameProtectionEpoch = protectionEpoch;
    g_debugFrame.state=DebugFrameState::Ready;
    return g_debugFrame;
}

DebugFrameSnapshot CompositorDebugFrameStatus(uint32_t token,uint64_t owner)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if (!token || token!=g_debugFrame.token || owner!=g_debugFrameOwner ||
        g_debugFrameSessionEpoch!=SessionLockCaptureEpoch()) {
        DebugFrameSnapshot expired{};expired.token=token;expired.state=DebugFrameState::Expired;return expired;
    }
    if (!g_debugFrameOverlay && g_debugFrame.state == DebugFrameState::Ready &&
        (g_debugFrameProtectionEpoch != WmCaptureProtectionEpoch() ||
         (g_debugFrameWindowId && WmCheckWindowCapture(g_debugFrameWindowId, g_debugFrameWindowIncarnation)))) {
        DebugFrameSnapshot revoked{};
        revoked.token = token;
        revoked.state = DebugFrameState::Failed;
        return revoked;
    }
    return g_debugFrame;
}

int CompositorOverlayBands(uint32_t token,uint64_t owner,DesktopOverlayBands& bands)
{
    CompositorMutexGuard guard(&g_debugFrameLock);ExpireDebugFrameLocked();
    if(!token || token!=g_debugFrame.token || owner!=g_debugFrameOwner)return -116;
    if(!g_debugFrameOverlay || g_debugFrame.state!=DebugFrameState::Ready)return -11;
    bands=g_debugOverlayBands;return 0;
}

int CompositorOverlaySurfaces(uint32_t token,uint64_t owner,BrookDesktopOverlaySurfaces& surfaces)
{
    CompositorMutexGuard guard(&g_debugFrameLock);ExpireDebugFrameLocked();
    if(!token || token!=g_debugFrame.token || owner!=g_debugFrameOwner)return -116;
    if(!g_debugFrameOverlay || g_debugFrame.state!=DebugFrameState::Ready)return -11;
    surfaces=g_debugOverlaySurfaces;return 0;
}

int CompositorWaitDebugFrame(uint32_t token,uint64_t owner,uint32_t timeoutMs,DebugFrameSnapshot& out)
{
    Process* self=ProcessCurrent();
    const uint64_t deadline=ApicTickCount()+timeoutMs;
    for(;;){
        bool registered=false;
        {
            CompositorMutexGuard guard(&g_debugFrameLock);
            ExpireDebugFrameLocked();
            const bool valid=token && token==g_debugFrame.token && owner==g_debugFrameOwner;
            const bool done=!valid || g_debugFrame.state!=DebugFrameState::Pending || !self || ApicTickCount()>=deadline;
            if(done){
                if(g_debugFrameWaiter==self && self){g_debugFrameWaiter=nullptr;ProcessUnref(self);}
                if(!valid)return -116;
                out=g_debugFrame;return 0;
            }
            if(!g_debugFrameWaiter){ProcessRef(self);g_debugFrameWaiter=self;}
            registered=g_debugFrameWaiter==self;
        }
        // No lock is held while blocked. Another waiter in the slot falls back
        // to 1 ms sleeps; the completion wake is latched if it arrives early.
        const uint64_t now=ApicTickCount();
        self->wakeupTick=registered?deadline:(now+1<deadline?now+1:deadline);
        SchedulerBlock(self);
        self->wakeupTick=0;
    }
}

bool CompositorReleaseDebugFrame(uint32_t token,uint64_t owner)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if (!token || token!=g_debugFrame.token || owner!=g_debugFrameOwner) return false;
    g_debugFrame={};return true;
}
int64_t CompositorReadDebugFrame(uint32_t token,uint64_t owner,uint64_t offset,void* destination,uint32_t bytes,
                                 bool trustedOverlay)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if(!token || token!=g_debugFrame.token || owner!=g_debugFrameOwner)return -116;
    if(g_debugFrame.state!=DebugFrameState::Ready)return -11;
    if(g_debugFrameSessionEpoch!=SessionLockCaptureEpoch())return -13;
    if (g_debugFrameOverlay ? (!trustedOverlay && WmPairingPrivacyArmed()) :
        g_debugFrameProtectionEpoch != WmCaptureProtectionEpoch()) return -13;
    if (g_debugFrameWindowId) {
        const int result = WmCheckWindowCapture(g_debugFrameWindowId, g_debugFrameWindowIncarnation);
        if (result) return result;
    }
    const uint64_t length=uint64_t(g_debugFrame.width)*g_debugFrame.height*4;
    if(!destination || bytes>65536 || offset>length || bytes>length-offset)return -22;
    if(bytes)memcpy(destination,reinterpret_cast<const uint8_t*>(g_debugFrame.address)+offset,bytes);
    if (g_debugFrameSessionEpoch!=SessionLockCaptureEpoch() ||
        !DebugPairingCaptureCurrent() ||
        (g_debugFrameOverlay ? (!trustedOverlay && WmPairingPrivacyArmed()) :
         g_debugFrameProtectionEpoch != WmCaptureProtectionEpoch())) {
        if (bytes) memset(destination, 0, bytes);
        return -13;
    }
    return bytes;
}

// Sole writer: compositor, after a complete presentation. The debug command
// never waits for a frame: it can itself be dispatched on this same thread.
struct DebugFrameGeometry {
    const volatile uint32_t* pixels;
    uint32_t width,height,stride;
};
struct BdwScanoutCaptureInfoCompat {uint32_t surface,control,stride,copyUs;};
static void ApplyFramePrivacy(uint32_t* destination,uint32_t width,uint32_t height,const CapturePrivacy& privacy)
{
    for (uint32_t i = 0; i < privacy.count; ++i)
        CaptureMaskPixels(destination, width, height, width, privacy.masks[i]);
}
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
// The linear-display frame lock is held. Capture retained pixels before the
// software fallback can reclaim a slot. Requesting this copy does not force
// direct scanout to stop; only the existing live/composed fallback does.
static bool TryCaptureNvFrameLocked(bool allowLiveFallback,bool noFramebuffer)
{
    const bool explicitHead=(g_debugFrameFlags & BROOK_DEBUG_FRAME_FLAG_HEAD)!=0;
    const uint32_t head=explicitHead ? g_debugFrameRequestedHead : 0;
    // A deliberately dark head (standby/idle) holds a stale retained slot:
    // compose the frame in software instead, without waking the panel.
    const bool pairingExact=g_debugFramePairingCapture.exact;
    const auto dark=DarkCaptureDecision(explicitHead ? (head<NvGlassHeads ? 1u<<head : 0u) : (1u<<NvGlassHeads)-1u,
                                        NvGlassBlankedHeadMask(),explicitHead,pairingExact);
    g_debugFrameComposeDark=dark==DarkCapture::Compose;
    if (dark==DarkCapture::Refuse) {
        g_debugFrame.state=DebugFrameState::Failed;
        return true;
    }
    if (dark==DarkCapture::Compose) {
        // Declines client direct scanout so the compositor's own frame is current.
        if (allowLiveFallback)
            __atomic_store_n(&g_nvCaptureNeedsCompositeUntil,g_debugFrameDeadline,__ATOMIC_RELEASE);
        return false;
    }
    NvGlassCaptureView retained{};
    auto read=[&](uint32_t* pixels) {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(g_debugFramePairingCapture.exact)
            return NvGlassReadPairingFront(head,g_debugFramePairingCapture,retained,pixels,retained.width);
#endif
        return NvGlassReadRetained(head,retained,pixels,explicitHead);
    };
    auto result=read(nullptr);
    if (result==NvGlassCaptureResult::Busy) return true;
    if (result==NvGlassCaptureResult::Ready) {
        if (!EnsureDebugFrameBufferLocked(uint64_t(retained.width)*retained.height*4)) {
            g_debugFrame.state=DebugFrameState::Failed;
            return true;
        }
        auto* destination=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());
        g_debugFrameCleanAddress=0;
        result=read(destination);
        if (result==NvGlassCaptureResult::Ready) {
            if (SessionLocked() || g_debugFrameSessionEpoch!=SessionLockCaptureEpoch() ||
                WmCaptureProtectionEpoch() || !DebugPairingCaptureCurrent()) return true;
            g_debugFrame.width=retained.width;
            g_debugFrame.height=retained.height;
            g_debugFrame.stride=retained.width;
            g_debugFrame.address=g_debugFrameBuffer.raw();
            g_debugFrame.tick=retained.tick;
            g_debugFrame.epoch=retained.epoch;
            g_debugFrame.source=BROOK_DEBUG_FRAME_SOURCE_NV_RETAINED;
            if (explicitHead) {
                g_debugFrame.head=head;
                g_debugFrame.infoFlags=BROOK_DEBUG_FRAME_INFO_HEAD;
            }
            g_debugFrame.presentationMode=BROOK_DEBUG_FRAME_PRESENT_NONE;
            g_debugFrame.plane=BROOK_DEBUG_FRAME_PLANE_UNREAD;
            g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
            g_debugFrameProtectionEpoch=0;
            g_debugFrame.state=DebugFrameState::Ready;
            return true;
        }
        if (result==NvGlassCaptureResult::Busy) return true;
    }
    if (explicitHead || g_debugFramePairingCapture.exact) {
        g_debugFrame.state=DebugFrameState::Failed;
        return true;
    }
    if (result==NvGlassCaptureResult::Live && allowLiveFallback)
        __atomic_store_n(&g_nvCaptureNeedsCompositeUntil,g_debugFrameDeadline,__ATOMIC_RELEASE);
    if (result==NvGlassCaptureResult::Missing && (noFramebuffer || g_nvGlassPrimaryPresented)) {
        g_debugFrame.state=DebugFrameState::Failed;
        return true;
    }
    return false;
}
#endif

static void CaptureCompletedDebugFrame(uint64_t epoch,const DebugFrameGeometry& presented,
                                       bool softwareFrame = false, uint64_t captureScene = 0)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if (SessionLocked() || g_debugFrame.state!=DebugFrameState::Pending ||
        g_debugFrameOverlay || g_debugFrameWindowFill) return;
    if (g_debugFrameWindowId &&
        WmCheckWindowCapture(g_debugFrameWindowId, g_debugFrameWindowIncarnation)) {
        g_debugFrame.state = DebugFrameState::Failed;
        return;
    }
    const uint64_t protectionEpoch = WmCaptureProtectionEpoch();
    const bool protectedScene = protectionEpoch != 0;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (!softwareFrame && !protectedScene && !g_debugFrameWindowId &&
        TryCaptureNvFrameLocked(true,!presented.pixels)) return;
#endif
    if (g_debugFramePairingCapture.exact) return; // No software, legacy GPU or GOP provenance.
    if (g_debugFrameFlags & BROOK_DEBUG_FRAME_FLAG_HEAD) {
        // An explicit head may use only the exact NVIDIA copy.
        if (protectedScene) g_debugFrame.state=DebugFrameState::Failed;
        return;
    }
    if (!presented.pixels) return;
    static CapturePrivacy softwarePrivacy;
    softwarePrivacy.count = protectedScene && captureScene ? WmGetCaptureMasks(softwarePrivacy.masks) : 0;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    // Reject a runtime remap since frame start rather than tagging a new,
    // unpresented buffer with this frame's epoch.
    if (presented.pixels!=g_physFb || presented.width!=g_physFbWidth ||
        presented.height!=g_physFbHeight || presented.stride!=g_physFbStride) {
        if(!g_gopWriter && !g_scanoutNeedsRepair)g_debugFrame.state=DebugFrameState::Failed;
        return;
    }
    uint32_t width=presented.width,height=presented.height,stride=presented.stride;
    const bool gpuFrame = !softwareFrame && CompositorGpuActive();
    // The legacy GPU interface cannot attest which scene is in its readback.
    if (protectedScene && gpuFrame) return;
    const bool cursor=(g_debugFrameFlags&BROOK_DEBUG_FRAME_FLAG_CURSOR)!=0;
    uint32_t plane=BROOK_DEBUG_FRAME_PLANE_UNREAD,infoFlags=0;
    BdwScanoutCaptureInfoCompat planeInfo{};
#if (defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)) || defined(BROOK_TEST_LIVE_CAPTURE)
    // Read what the panel shows: zero-copy renderer images, kernel flip
    // buffers and direct client buffers replace the GOP on primary plane A.
    if (!gpuFrame && width<=4096 && height<=2160) {
        if (!EnsureDebugFrameBufferLocked(uint64_t(width)*height*4)) {g_debugFrame.state=DebugFrameState::Failed;return;}
        auto* destination=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());
        BdwScanoutCaptureInfo live{};
        const auto kind=BdwScanoutCaptureLive(destination,width,height,live,protectionEpoch);
        g_debugFrameCleanAddress=0; // full-image write: overlay must clear fully next time
        plane=live.plane;planeInfo={live.surface,live.control,live.stride,live.copyUs};infoFlags=live.flags;
        if (kind==BdwScanoutCaptureKind::Busy) return; // image left the panel mid-copy: next frame
        if (kind==BdwScanoutCaptureKind::Copied) {
            if (cursor && BdwScanoutCaptureCursor(destination,width,height))
                infoFlags|=BROOK_DEBUG_FRAME_INFO_CURSOR_COMPOSITED|BROOK_DEBUG_FRAME_INFO_CURSOR_PLANE_VISIBLE;
            if (!live.privacy.permits(protectionEpoch)) return;
            if (protectedScene) ApplyFramePrivacy(destination, width, height, live.privacy);
            if (WmCaptureProtectionEpoch() != protectionEpoch) return;
            g_debugFrame.width=width;g_debugFrame.height=height;g_debugFrame.stride=width;
            g_debugFrame.address=g_debugFrameBuffer.raw();g_debugFrame.tick=ApicTickCount();g_debugFrame.epoch=epoch;
            g_debugFrame.source=plane==BROOK_DEBUG_FRAME_PLANE_FLIP?BROOK_DEBUG_FRAME_SOURCE_FLIP:
                plane==BROOK_DEBUG_FRAME_PLANE_ZERO_COPY?BROOK_DEBUG_FRAME_SOURCE_ZERO_COPY:BROOK_DEBUG_FRAME_SOURCE_DIRECT_CLIENT;
            g_debugFrame.presentationMode=BROOK_DEBUG_FRAME_PRESENT_NONE;
            g_debugFrame.plane=plane;g_debugFrame.planeSurface=planeInfo.surface;g_debugFrame.planeControl=planeInfo.control;
            g_debugFrame.planeStride=planeInfo.stride;g_debugFrame.infoFlags=infoFlags;g_debugFrame.copyUs=planeInfo.copyUs;
            g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
            g_debugFrameProtectionEpoch = protectionEpoch;
            g_debugFrame.state=DebugFrameState::Ready;
            return;
        }
        // An unrecognized live surface has no trusted mask provenance.
        if (protectedScene && kind!=BdwScanoutCaptureKind::Gop) return;
    }
#endif
    // A GOP repair or writer blocks only the GOP fallback. A pinned live
    // hardware plane is independent and has its own capture validation.
    if (g_gopWriter || g_scanoutNeedsRepair) return;
    const bool leased=g_scanoutContainsLeasedFrame;
    if (protectedScene && (leased ? !g_leasedFramePrivacy.permits(protectionEpoch) :
        (!captureScene || captureScene != __atomic_load_n(&g_captureSceneRevision, __ATOMIC_ACQUIRE)))) return;
    g_debugFrame.state=DebugFrameState::Failed;
    if (leased) epoch=g_leasedFrameEpoch;
    // Read the presented CPU front buffer, not the mutable backbuffer (which
    // can also be written by legacy TTY/scanout aliases outside the renderer).
    const uint32_t* source=const_cast<const uint32_t*>(presented.pixels);
    if (protectedScene && !leased) {
        source = g_backBuffer;
        stride = g_backBufStride;
    }
    uint32_t sourceKind=leased?BROOK_DEBUG_FRAME_SOURCE_LEASED:BROOK_DEBUG_FRAME_SOURCE_FRONT;
    if (gpuFrame) {
        const auto* gpu=GpuCompositorGet();
        if (!gpu || !gpu->CaptureFull) return;
        source=gpu->CaptureFull(&width,&height);stride=width;
        if (width!=presented.width || height!=presented.height) return;
        sourceKind=BROOK_DEBUG_FRAME_SOURCE_LEGACY_GPU;
    }
    if (!source || !width || !height || width>4096 || height>2160 || stride<width || stride>8192) return;
    if (!EnsureDebugFrameBufferLocked(static_cast<uint64_t>(width)*height*4)) return;
    auto* destination=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());
    g_debugFrameCleanAddress=0; // full-image copy: overlay must clear fully next time
    uint64_t glassEpoch=0;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (g_debugFrameComposeDark && !gpuFrame) sourceKind=BROOK_DEBUG_FRAME_SOURCE_COMPOSED_DARK;
    // The Glass front is not updated while the display is dark; use the composed frame.
    if (g_nvGlassPrimaryPresented && !g_debugFrameComposeDark &&
        (!NvGlassReadFront(protectedScene?nullptr:destination,width,height,&glassEpoch) ||
         (protectedScene && glassEpoch))) {
        // Glass does not yet publish protected-scene provenance.
        g_debugFrame.state=DebugFrameState::Pending;
        return;
    }
#endif
    if (glassEpoch) {
        epoch=glassEpoch;
        sourceKind=BROOK_DEBUG_FRAME_SOURCE_LEASED;
    } else for (uint32_t y=0;y<height;++y)
        memcpy(destination+static_cast<uint64_t>(y)*width,source+static_cast<uint64_t>(y)*stride,width*4);
    // A direct window's pixels are only in VRAM: read its hole back from the front buffer.
    if (g_direct.on && !gpuFrame && !glassEpoch)
        if (const auto* presenter=g_primaryPresenter; presenter && presenter->captureHole)
            presenter->captureHole(destination,width,width,height);
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
    if (cursor && sourceKind!=BROOK_DEBUG_FRAME_SOURCE_LEGACY_GPU && BdwScanoutCaptureCursor(destination,width,height))
        infoFlags|=BROOK_DEBUG_FRAME_INFO_CURSOR_COMPOSITED|BROOK_DEBUG_FRAME_INFO_CURSOR_PLANE_VISIBLE;
#else
    (void)cursor;
#endif
    if (protectedScene) {
        ApplyFramePrivacy(destination, width, height, leased ? g_leasedFramePrivacy : softwarePrivacy);
        if (!leased && captureScene != __atomic_load_n(&g_captureSceneRevision, __ATOMIC_ACQUIRE)) {
            g_debugFrame.state = DebugFrameState::Pending;
            return;
        }
    }
    if (WmCaptureProtectionEpoch() != protectionEpoch) {
        g_debugFrame.state = DebugFrameState::Pending;
        return;
    }
    g_debugFrame.width=width;g_debugFrame.height=height;g_debugFrame.stride=width;
    g_debugFrame.address=g_debugFrameBuffer.raw();g_debugFrame.tick=leased?g_leasedFrameTick:ApicTickCount();g_debugFrame.epoch=epoch;g_debugFrame.source=sourceKind;
    g_debugFrame.presentationMode=sourceKind==BROOK_DEBUG_FRAME_SOURCE_LEASED?g_leasedFrameMode:BROOK_DEBUG_FRAME_PRESENT_NONE;
    g_debugFrame.plane=plane;g_debugFrame.planeSurface=planeInfo.surface;g_debugFrame.planeControl=planeInfo.control;
    g_debugFrame.planeStride=planeInfo.stride;g_debugFrame.infoFlags=infoFlags;
    g_debugFrameDeadline=ApicTickCount()+DEBUG_FRAME_LEASE_MS;
    g_debugFrameProtectionEpoch = protectionEpoch;
    g_debugFrame.state=DebugFrameState::Ready;
}

static void PresentStatsReport()
{
    uint64_t now = ApicTickCount();
    if (g_presentLastReportTick == 0) g_presentLastReportTick = now;
    if (now - g_presentLastReportTick < 50000) return;
    g_presentLastReportTick = now;

    uint32_t n = g_presentStatsFilled;
    if (n < 8) return; // need a real sample

    // Period: min, mean, p99, max.  Simple insertion-based threshold
    // counts (we don't sort the whole array to keep this cheap).
    uint64_t sumP = 0, sumL = 0;
    uint32_t minP = 0xFFFFFFFFu, maxP = 0, minL = 0xFFFFFFFFu, maxL = 0;
    // p99 estimate: count frames exceeding 33ms (missed 30Hz) and 50ms.
    uint32_t over33 = 0, over50 = 0, over100 = 0;
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t p = g_presentPeriodMs[i];
        uint32_t l = g_presentLoopMs[i];
        sumP += p; sumL += l;
        if (p < minP) minP = p; if (p > maxP) maxP = p;
        if (l < minL) minL = l; if (l > maxL) maxL = l;
        if (p >= 33)  ++over33;
        if (p >= 50)  ++over50;
        if (p >= 100) ++over100;
    }
    uint32_t meanP = static_cast<uint32_t>(sumP / n);
    uint32_t meanL = static_cast<uint32_t>(sumL / n);
    uint32_t fps   = meanP ? (1000u / meanP) : 0;

    if (!g_hotLogQuiet)
        SerialPrintf("COMPOSITOR stats[%u]: period min=%u mean=%u max=%u ms "
                     "(%u fps); loop min=%u mean=%u max=%u ms; "
                     "frames>33ms=%u >50ms=%u >100ms=%u\n",
                     n, minP, meanP, maxP, fps, minL, meanL, maxL,
                     over33, over50, over100);
}

// Wallpaper: raw XRGB pixel data loaded from disk, or solid color fallback.
static bool g_bootAssetsPending=false;
static uint64_t g_desktopReadyTick=0,g_bootDurationMs=0;
void CompositorBootAssetsPending(bool pending){__atomic_store_n(&g_bootAssetsPending,pending,__ATOMIC_RELEASE);CompositorWake();}
uint64_t CompositorDesktopReadyTick(){return __atomic_load_n(&g_desktopReadyTick,__ATOMIC_ACQUIRE);}
uint64_t CompositorBootDurationMs(){return __atomic_load_n(&g_bootDurationMs,__ATOMIC_ACQUIRE);}
static uint32_t* g_wallpaper       = nullptr;
static uint32_t  g_wallpaperWidth  = 0;
static uint32_t  g_wallpaperHeight = 0;
// Modified under g_scanoutMappingLock. Wallpaper storage published through
// CompositorSetWallpaper must remain immutable while installed.
static uint64_t g_backdropGeneration=1;
static uint64_t g_backdropStyleVersion=0;
// Called under the scanout mapping lock. Never reuse an identity on overflow.
static bool RefreshBackdropStyle(){
    const uint64_t version=WmBackdropStyleVersion();
    if(!version || (version&1))return false;
    if(version!=g_backdropStyleVersion){
        if(!g_backdropGeneration || g_backdropGeneration==~uint64_t{0}){g_backdropGeneration=0;return false;}
        ++g_backdropGeneration;g_backdropStyleVersion=version;
    }
    return true;
}

// ---------------------------------------------------------------------------
// GPU composition (BLIT-based). When enabled (BROOK_COMPOSITE=gpu via fw_cfg)
// and a 3D display driver has registered GpuCompositorOps, window content is
// composited on the GPU instead of CPU-blitted into g_backBuffer:
//   - the CPU still renders wallpaper + chrome + taskbar into g_backBuffer
//     (the "desktop" layer), but SKIPS the per-window content blits;
//   - g_backBuffer is uploaded as a desktop texture; each window VFB is a
//     GPU texture; the cursor is an ARGB texture;
//   - each frame is composed with BLITs into the scanout render-target:
//     desktop, then window content (z-order), then chrome frames (z-order),
//     then taskbar, then cursor. No CPU memcpy of window pixels into the FB.
// Default off → CPU path unchanged.
// ---------------------------------------------------------------------------
static bool      g_gpuComposite   = false;   // BROOK_COMPOSITE=gpu requested
static bool      g_gpuDrawReady   = false;   // GL DRAW pipeline available (set in CompositorInit)
static uint32_t  g_gpuTestOpacity = 0;       // BROOK_GPU_OPACITY: demo opacity for all windows (0 = off)
static uint32_t  g_gpuTestBlur    = 0;       // BROOK_GPU_BLUR: demo blur radius for all windows (0 = off)
// Resolved at each frame boundary (WmResolvedAppearance); opaque until then.
static uint32_t g_materialFrame = BROOK_APPEARANCE_DEFAULT | BROOK_APPEARANCE_PERFORMANCE;
static bool      g_gpuThumbDump   = false;   // BROOK_GPU_THUMB: base64 thumbnail over serial
static uint64_t  g_lastThumbTick  = 0;
static bool      g_fullDump       = false;   // BROOK_GPU_FULL: one-shot full-res frame dump
static bool      g_fullDumpDone   = false;   // full dump already emitted
static GpuTexId  g_desktopTex     = 0;       // g_backBuffer as a texture
static uint32_t* g_desktopTexPtr  = nullptr; // backing pointer the tex was made for
static bool      g_desktopTexNeedsFull = true; // force a full desktop upload
// GPU DRAW path only: per-window chrome is rendered into a SEPARATE full-screen
// RGBA layer (transparent gaps, decoration rects alpha=0xFF) so the base desktop
// texture is wallpaper + taskbar only. This lets chrome blend over whatever is
// behind a window (wallpaper / lower windows) at the window's opacity, which a
// chrome baked into the opaque base desktop structurally cannot do.
static CompositorUploadStats g_layerUploads{};
CompositorUploadStats CompositorReadUploads(){
    CompositorUploadStats out{};for(unsigned i=0;i<4;++i){
        out.calls[i]=__atomic_load_n(&g_layerUploads.calls[i],__ATOMIC_RELAXED);
        out.bytes[i]=__atomic_load_n(&g_layerUploads.bytes[i],__ATOMIC_RELAXED);
    }return out;
}
static void UploadLayerTexture(const GpuCompositorOps* gpu,GpuTexId texture,
                               uint32_t x,uint32_t y,uint32_t w,uint32_t h,unsigned layer){
    __atomic_fetch_add(&g_layerUploads.calls[layer],uint64_t(1),__ATOMIC_RELAXED);
    __atomic_fetch_add(&g_layerUploads.bytes[layer],uint64_t(w)*h*4,__ATOMIC_RELAXED);
    gpu->UpdateTexture(texture,x,y,w,h);
}
static uint32_t* g_chromeBuffer   = nullptr; // full-screen, per-window chrome only
static GpuTexId  g_shadowTex = 0;
static GpuTexId  g_bodyFallbackTex = 0;
alignas(4096) static uint32_t g_bodyFallbackPixel = 0;
alignas(4096) static uint32_t g_shadowPixels[BROOK_CHROME_SHADOW_SIZE * BROOK_CHROME_SHADOW_ATLAS_HEIGHT]{};
static GpuTexId  g_chromeTex      = 0;       // g_chromeBuffer as an alpha texture
static bool      g_chromeTexNeedsFull = true; // force a full chrome upload
// GPU DRAW path only: taskbar + launcher are rendered into a SEPARATE full-screen
// alpha overlay (transparent gaps) composited ON TOP of all windows, so they can
// honour an opacity and the launcher popup is no longer hidden behind windows
// (previously it was only drawn into the base desktop layer).
static uint32_t* g_overlayBuffer  = nullptr; // full-screen: taskbar + launcher only
static GpuTexId  g_overlayTex     = 0;       // g_overlayBuffer as an alpha texture
static bool      g_overlayTexNeedsFull = true; // force a full overlay upload
static uint32_t  g_overlayOpacity = 255;     // opt/gpuoverlayopacity (255 = opaque)
static DesktopOverlaySurfaceCache g_localShellCache;
static BrookDesktopSurface g_localShellRecords[WM_SHELL_SURFACE_LIMIT];
static uint32_t g_shellUploadMinY = ~uint32_t(0), g_shellUploadMaxY = 0;
static uint32_t  g_lastHoverSig   = 0xFFFFFFFFu; // last hovered caption-button signature
static bool      g_gpuLaunchDemo  = false;   // opt/gpulaunch: auto-open launcher for capture
static bool      g_gpuMouseDemo   = false;   // opt/gpumouse: warp cursor once for capture
static int32_t   g_gpuMouseDemoX  = 0;
static int32_t   g_gpuMouseDemoY  = 0;
// Zero size (not CursorImage's 12x16 default) keeps it in .bss; it is read
// only once g_cursorUploadValid is set.
static CursorFrame g_cursorUploaded{0, 0};
static bool g_cursorUploadValid=false;
static GpuTexId  g_cursorTex      = 0;       // ARGB cursor sprite
// Per-window-slot content texture tracking (recreated when the VFB changes).
struct WinTexEntry {
    GpuTexId tex; uint32_t* vfb; uint32_t w,h; bool alpha,owned;
    uint64_t incarnation,generation;
    GpuTexId staging; uint32_t stagingW,stagingH;
    bool premultiplied,stagingAlpha;
};
static WinTexEntry g_winTex[WM_MAX_WINDOWS] = {};

// Requests never borrow a syscall stack or Process pointer. Caller and worker
// own independent references; uncertain GPU completion retains the worker lease.
enum class CaptureState { Queued,Running,Publishing,Done };
struct CaptureRequest {
    CaptureRequest* next;
    WmCaptureToken token;
    MappingBacking* sourceLease;
    int32_t producer;uint32_t source,sourceFormat,references;
    CaptureState state;bool canceled;int result;
};
static KMutex g_captureLock{};
static CaptureRequest* g_captureHead;
static CaptureRequest* g_captureTail;
static CaptureRequest* g_captureQuarantine;
static uint32_t g_captureCount;
static constexpr uint32_t MAX_CAPTURE_REQUESTS=64;
static void CaptureUnref(CaptureRequest* request)
{
    if (__atomic_fetch_sub(&request->references,1,__ATOMIC_ACQ_REL)!=1) return;
    MappingBackingUnref(request->sourceLease);kfree(request);
}
int CompositorCaptureExternal(Process* caller,const WmCaptureToken& token,
                              MappingBacking* lease,int32_t producer,uint32_t source,uint32_t sourceFormat)
{
    if (SessionLocked()) return -13;
    if (!CompositorGpuActive() || !lease) return -95;
    if (!GpuCaptureFormatSupported(sourceFormat)) return -22;
    auto* request=static_cast<CaptureRequest*>(kmalloc(sizeof(CaptureRequest)));
    if (!request) return -12;
    *request={nullptr,token,lease,producer,source,sourceFormat,2,CaptureState::Queued,false,-5};
    MappingBackingRef(lease);
    KMutexLock(&g_captureLock);
    if (g_captureCount>=MAX_CAPTURE_REQUESTS) {
        KMutexUnlock(&g_captureLock);request->references=1;CaptureUnref(request);return -11;
    }
    ++g_captureCount;
    if (g_captureTail) g_captureTail->next=request;else g_captureHead=request;
    g_captureTail=request;KMutexUnlock(&g_captureLock);
    CompositorWake();
    const uint64_t deadline=ApicTickCount()+5000;
    int result;
    for (;;) {
        KMutexLock(&g_captureLock);
        if (request->state==CaptureState::Done) {
            result=request->result;KMutexUnlock(&g_captureLock);break;
        }
        const bool cancel=ApicTickCount()>=deadline ||
            (caller && __atomic_load_n(&caller->terminalPending,__ATOMIC_ACQUIRE));
        if (cancel && request->state==CaptureState::Queued) {
            CaptureRequest* previous=nullptr;
            for (auto* item=g_captureHead;item;item=item->next) {
                if (item==request) {
                    if (previous) previous->next=item->next;else g_captureHead=item->next;
                    if (g_captureTail==item) g_captureTail=previous;
                    --g_captureCount;break;
                }
                previous=item;
            }
            request->state=CaptureState::Done;request->result=-110;
            KMutexUnlock(&g_captureLock);CaptureUnref(request);result=-110;break;
        }
        // Running cancellation suppresses publication, but must wait for the
        // bounded GPU operation to finish. It never turns a timeout into reuse
        // permission while the host might still be reading the source.
        if (cancel && request->state==CaptureState::Running) request->canceled=true;
        KMutexUnlock(&g_captureLock);
        SchedulerSleepMs(1);
    }
    CaptureUnref(request);return result;
}
static void DestroyWindowTexture(const GpuCompositorOps* gpu,WinTexEntry& entry)
{
    if (entry.tex) {
        if (entry.owned) gpu->DestroyOwnedTexture(entry.tex);
        else gpu->DestroyTexture(entry.tex);
    }
    if (entry.staging) gpu->DestroyOwnedTexture(entry.staging);
    entry={};
}
static void DrainOwnedCaptures()
{
    const auto* gpu=GpuCompositorGet();
    // Retire dead/reused/SHM slots even when invisible or minimized.
    if (gpu) for (uint32_t slot=0;slot<WM_MAX_WINDOWS;++slot) {
        auto& entry=g_winTex[slot];auto snapshot=WmSnapshotContent(slot);
        if ((entry.tex || entry.staging) && (!snapshot.live || entry.incarnation!=snapshot.incarnation ||
            (entry.owned && !snapshot.externalCaptured))) DestroyWindowTexture(gpu,entry);
    }
    // Bound one drain: new submissions are handled by the next wake/frame.
    for (uint32_t count=0;count<MAX_CAPTURE_REQUESTS;++count) {
        KMutexLock(&g_captureLock);
        auto* request=g_captureHead;
        if (!request) { KMutexUnlock(&g_captureLock);break; }
        g_captureHead=request->next;if (!g_captureHead) g_captureTail=nullptr;
        request->next=nullptr;request->state=CaptureState::Running;
        KMutexUnlock(&g_captureLock);
        int result=-116;bool uncertain=false;
        if (CompositorGpuActive() && gpu && gpu->CaptureExternal &&
            WmCaptureCurrent(request->token)) {
            auto& entry=g_winTex[request->token.wmId-1];
            const auto& token=request->token;
            if (entry.staging && (entry.stagingW!=token.w || entry.stagingH!=token.h || entry.stagingAlpha)) {
                gpu->DestroyOwnedTexture(entry.staging);entry.staging=0;
            }
            if (!entry.staging) {
                entry.staging=gpu->CreateOwnedTexture(token.w,token.h,false);
                entry.stagingW=token.w;entry.stagingH=token.h;
                entry.stagingAlpha=false;
            }
            if (!entry.staging) result=-12;
            else {
                const auto captured=gpu->CaptureExternal(entry.staging,request->producer,
                    request->source,request->sourceFormat,token.w,token.h);
                if (captured==GpuCaptureResult::Uncertain) {
                    // The driver quarantines this handle. Keep source lifetime
                    // and queue capacity reserved until device reset, too.
                    uncertain=true;entry.staging=0;result=-5;
                } else if (captured==GpuCaptureResult::Complete) {
                    KMutexLock(&g_captureLock);
                    const bool publish=!request->canceled;
                    request->state=CaptureState::Publishing;
                    KMutexUnlock(&g_captureLock);
                    if (publish && WmCompleteCapture(token)) {
                        const GpuTexId old=entry.tex;
                        const bool reusable=entry.owned && !entry.alpha && entry.w==token.w && entry.h==token.h;
                        if (old && !reusable) {
                            if (entry.owned) gpu->DestroyOwnedTexture(old);else gpu->DestroyTexture(old);
                        }
                        entry.tex=entry.staging;entry.w=token.w;entry.h=token.h;
                        entry.vfb=nullptr;entry.alpha=false;entry.owned=true;
                        entry.premultiplied=false;
                        entry.incarnation=token.incarnation;entry.generation=token.generation;
                        entry.staging=reusable?old:0;
                        result=0;
                    }
                }
            }
        }
        KMutexLock(&g_captureLock);
        request->result=result;request->state=CaptureState::Done;
        if (uncertain) { request->next=g_captureQuarantine;g_captureQuarantine=request; }
        else --g_captureCount;
        KMutexUnlock(&g_captureLock);
        if (!uncertain) CaptureUnref(request);
    }
}

GpuCaptureResult CompositorBuildSceneRoot(const WmCaptureToken& token,const GpuSceneLayer* layers,uint32_t count)
{
    const auto* gpu=GpuCompositorGet();
    if (!CompositorGpuActive() || !gpu || !gpu->ComposeOwnedLayers || !WmCaptureCurrent(token))
        return GpuCaptureResult::Rejected;
    auto& entry=g_winTex[token.wmId-1];
    if (entry.staging && (entry.stagingW!=token.w || entry.stagingH!=token.h || !entry.stagingAlpha)) {
        gpu->DestroyOwnedTexture(entry.staging);entry.staging=0;
    }
    if (!entry.staging) {
        entry.staging=gpu->CreateOwnedTexture(token.w,token.h,true);
        entry.stagingW=token.w;entry.stagingH=token.h;entry.stagingAlpha=true;
    }
    if (!entry.staging) return GpuCaptureResult::Rejected;
    const auto result=gpu->ComposeOwnedLayers(entry.staging,layers,count);
    if (result==GpuCaptureResult::Uncertain) entry.staging=0;
    return result;
}
bool CompositorPublishSceneRoot(const WmCaptureToken& token,SceneRetiredRoot& retired)
{
    retired={};auto& entry=g_winTex[token.wmId-1];
    if (!entry.staging || !WmCompleteCapture(token)) return false;
    const auto old=entry.tex;
    const bool reuse=entry.owned && entry.alpha && entry.w==token.w && entry.h==token.h;
    if (old && !reuse) retired={old,entry.owned};
    entry.tex=entry.staging;entry.w=token.w;entry.h=token.h;entry.vfb=nullptr;
    entry.owned=entry.alpha=entry.premultiplied=true;
    entry.incarnation=token.incarnation;entry.generation=token.generation;
    entry.staging=reuse?old:0;entry.stagingW=token.w;entry.stagingH=token.h;entry.stagingAlpha=true;
    return true;
}
void CompositorRetireSceneRoot(const SceneRetiredRoot& retired)
{
    const auto* gpu=GpuCompositorGet();if (!gpu || !retired.texture) return;
    if (retired.owned) gpu->DestroyOwnedTexture(retired.texture);else gpu->DestroyTexture(retired.texture);
}

bool CompositorGpuActive()
{
    // GPU composition is active only when requested AND the GL DRAW pipeline is
    // available. The DRAW path is the sole GPU compose path (it is required for
    // per-window/overlay opacity); when no 3D acceleration is present the CPU
    // compositor path is the fallback. g_gpuDrawReady is resolved in
    // CompositorInit, which runs after the driver registers its ops.
    return g_gpuComposite && g_gpuDrawReady && GpuCompositorGet() != nullptr;
}

bool CompositorGlassRequested(){return !(WmGetAppearance()&BROOK_APPEARANCE_PERFORMANCE);}
void CompositorSetGlassEnabled(bool enabled){
    WmSetPerformanceMode(!enabled);
}
uint32_t CompositorMaterialOpacity(){return brook_appearance_opacity(__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE))*255/100;}
uint32_t CompositorMaterialBlur(){return brook_appearance_blur_strength(__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE));}
uint32_t CompositorShellMaterialOpacity(){
    return (__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE)&BROOK_APPEARANCE_PERFORMANCE)?255:g_overlayOpacity;
}
// Stage 1.5: the material is resolved before any backend sees it. The WM
// resolves the theme against the active backend's backdrop-blur capability
// (WmSetBackendBlur, below); the frame-boundary latch g_materialFrame holds
// the result, with BROOK_APPEARANCE_PERFORMANCE set whenever the resolved
// theme is opaque (an Opaque theme, or Glass's Opaque stand-in).
bool CompositorGlassActive(){
    return !(__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE)&BROOK_APPEARANCE_PERFORMANCE);
}
// Renderer capabilities (layers op 18). Guarded by g_scanoutMappingLock, as
// the present lease they apply to.
static uint64_t g_rendererCapsOwner=0;
static uint32_t g_rendererCaps=0;
static uint64_t g_bodyRendererToken=0;
// Whether the screen still shows the capable renderer's last frame, although
// its present lease may have lapsed. A late frame ends the lease, but on its
// own it replaces no pixels: the Glass that frame drew is still on screen, so
// withdrawing it made applications repaint opaque and back within about 0.1 s
// (Brook Music during a library scan, RTX, 22 Dec 2026). The admission really
// ends when the renderer exits or drops the capability, another renderer or
// the CPU compositor draws the screen, the display layout changes, or no frame
// arrives for the hold the window frames use as well. A scanout marked for
// repair does not end it: a lapsed head lease alone sets that mark.
static bool GlassBodyFrameShownLocked(uint64_t tick)
{
    return g_rendererCapsOwner && g_leasedFrameOwner == g_rendererCapsOwner &&
           g_scanoutContainsLeasedFrame && g_leasedFrameDisplay == g_displayGeneration &&
           tick >= g_leasedFrameTick && tick - g_leasedFrameTick < GlassMaterialHold::DurationMs;
}
// The same process may acquire a new lease after an expiry. Its previous
// frame's body admission cannot survive the handoff back from a fallback.
static bool AcquireDesktopPresentLeaseLocked(uint64_t owner, uint64_t tick)
{
    const bool newLease = g_presentLease.owner != owner || !g_presentLease.Active(tick);
    const bool bodyContinues = owner == g_rendererCapsOwner && GlassBodyFrameShownLocked(tick);
    if (!g_presentLease.Acquire(owner, tick, COMPOSITOR_PRESENT_LEASE_MS)) return false;
    g_leasedFrameOwner = owner;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if(newLease)++g_glassFrontMaterial;
#endif
    if (newLease && !bodyContinues && owner == g_rendererCapsOwner && (g_rendererCaps & BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY))
        ++g_bodyRendererToken;
    return true;
}
static bool g_backendBlurLatched=false;
static uint64_t g_backendBlurChanges=0; // latch transitions (gpu glass status)
static MaterialFlipRate g_materialFlipRate;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static bool CompositorNvMaterialGraceLocked(uint64_t tick)
{
    return !g_gopWriter && !g_presentLease.Active(tick) &&
           (g_rendererCaps & BROOK_DESKTOP_CAP_BACKDROP_BLUR) &&
           DesktopNvRendererOwnedBy(g_rendererCapsOwner) &&
           g_nvGlassMaterial.Covers(g_rendererCapsOwner, g_displayGeneration, tick);
}
#endif
uint32_t CompositorSetRendererCapabilities(uint64_t owner,uint32_t caps){
    if(!owner)return 0;
    caps&=BROOK_DESKTOP_CAP_KNOWN;
    if (!(caps & BROOK_DESKTOP_CAP_BACKDROP_BLUR))
        caps &= ~(BROOK_DESKTOP_CAP_GLASS_FRAME_EDGES | BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY);
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        const auto nextOwner = caps ? owner : 0;
        if (g_rendererCapsOwner != nextOwner ||
            ((g_rendererCaps ^ caps) & BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY))
            ++g_bodyRendererToken;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if(g_rendererCapsOwner!=nextOwner || ((g_rendererCaps^caps)&BROOK_DESKTOP_CAP_BACKDROP_BLUR))
            ++g_glassFrontMaterial;
#endif
        g_rendererCapsOwner = nextOwner;
        g_rendererCaps = caps;
    }
    CompositorWake();
    return caps;
}
bool CompositorSnowAvailable(){
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    return g_rendererCapsOwner && (g_rendererCaps & BROOK_DESKTOP_CAP_SNOW);
}
bool CompositorRendererHasGlassFrameEdges(uint64_t owner){
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    return owner && owner==g_rendererCapsOwner && (g_rendererCaps&BROOK_DESKTOP_CAP_GLASS_FRAME_EDGES);
}
uint64_t CompositorBodyRendererToken(uint64_t owner, bool requireActiveLease)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if (!g_rendererCapsOwner || (owner && owner != g_rendererCapsOwner) ||
        !(g_rendererCaps & BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY)) return 0;
    if (requireActiveLease) {
        const uint64_t tick = ApicTickCount();
        const bool leased = g_presentLease.Active(tick);
        if (!CompositorGlassActive() ||
            (leased ? g_presentLease.owner != g_rendererCapsOwner : !GlassBodyFrameShownLocked(tick))) return 0;
    }
    return g_bodyRendererToken;
}
// Which compositor shows the desktop decides backdrop blur: a renderer
// holding the present lease reports it (op 18); otherwise the kernel GPU
// path (virgl) has it when its driver can blur; the CPU path never does.
// For NVIDIA Glass, the same attached renderer may retain the material
// briefly after expiry. This changes neither the physical scanout lease nor
// CPU presenter admission. Release, exit and foreign writers still win.
// The lease holder's own present (g_gopWriter held across the BCS copy or
// flip, several milliseconds per frame) does not: it is writing the frame
// it rendered with blur. Treating it as a loss made a compositor loop that
// ran mid-present flip the theme to the Opaque stand-in and back (each flip
// a chrome epoch, so every in-flight present failed ESTALE).
static bool CompositorBackendBlur(uint64_t now,CompositorBlurReason* reason=nullptr){
    CompositorBlurReason why=CompositorBlurReason::Gpu;bool blur=false;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        const bool leased=g_presentLease.Active(now);
        if(g_gopWriter && !leased)why=CompositorBlurReason::WriterUnleased;
        else if(g_gopWriter && g_gopWriterRevoked)why=CompositorBlurReason::WriterRevoked;
        else if(g_gopWriter && g_gopWriterOwner!=g_presentLease.owner)why=CompositorBlurReason::ForeignWriter;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        else if(g_nvGlassMaterial.owner &&
                (g_nvGlassMaterial.owner==g_rendererCapsOwner ||
                 (leased && g_nvGlassMaterial.owner==g_presentLease.owner)) &&
                !DesktopNvRendererOwnedBy(g_nvGlassMaterial.owner))why=CompositorBlurReason::NoRenderer;
        else if(CompositorNvMaterialGraceLocked(now)){why=CompositorBlurReason::RendererGrace;blur=true;}
#endif
        else if(leased){
            if(g_rendererCapsOwner!=g_presentLease.owner)why=CompositorBlurReason::CapsOwnerMismatch;
            else if(!(g_rendererCaps&BROOK_DESKTOP_CAP_BACKDROP_BLUR))why=CompositorBlurReason::CapsBitClear;
            else {why=CompositorBlurReason::Renderer;blur=true;}
        }else why=g_rendererCapsOwner?CompositorBlurReason::LeaseLapsed:CompositorBlurReason::NoRenderer;
    }
    if(why==CompositorBlurReason::LeaseLapsed || why==CompositorBlurReason::NoRenderer){
        const auto* gpu=GpuCompositorGet();
        if(CompositorGpuActive() && gpu && gpu->BlurSupported && gpu->BlurSupported()){why=CompositorBlurReason::Gpu;blur=true;}
    }
    if(reason)*reason=why;
    return blur;
}
bool CompositorBackendBlurActive(){return __atomic_load_n(&g_backendBlurLatched,__ATOMIC_ACQUIRE);}
// Say which Glass path the desktop is on, and why: once at the first frame,
// then on each change of path or reason (capped, so a flapping lease cannot
// flood the log). Glass needs backdrop blur from a renderer that holds the
// present lease (the Vulkan desktop renderer) or from the kernel GPU (virgl)
// compositor; otherwise the Glass theme resolves to its Opaque stand-in
// (square, opaque chrome).
static void CompositorLogGlassPath(bool blur,CompositorBlurReason why){
    static const char* const reasons[uint32_t(CompositorBlurReason::Count)]={
        "renderer-reported-blur","kernel-gpu","gop-writer-unleased","gop-writer-revoked","foreign-gop-writer",
        "caps-owner-mismatch","renderer-caps-without-blur","renderer-lease-lapsed","no-renderer","renderer-grace"};
    static uint32_t lastKey=~0u,logged=0;
    const uint32_t key=(uint32_t(why)<<1)|(blur?1u:0u);
    if(key==lastKey || logged>=32)return;
    lastKey=key;++logged;
#if (defined(BROOK_BDW_OFFSCREEN_RENDERER) || defined(BROOK_NV_DISPLAY)) && !defined(BROOK_HOST_TEST)
    constexpr unsigned rendererSupport=1;
#else
    constexpr unsigned rendererSupport=0; // desktop-layer/renderer syscalls compiled out
#endif
    const auto* gpu=GpuCompositorGet();
    const char* path=blur?(why==CompositorBlurReason::Gpu?"kernel-gpu":"renderer"):"software-opaque-stand-in";
    KLog("glass: path=%s reason=%s requested=%u renderer_support=%u kernel_gpu=%u gpu_blur=%u",
         path,uint32_t(why)<uint32_t(CompositorBlurReason::Count)?reasons[uint32_t(why)]:"?",
         CompositorGlassRequested()?1u:0u,rendererSupport,CompositorGpuActive()?1u:0u,
         (gpu && gpu->BlurSupported && gpu->BlurSupported())?1u:0u);
}
// Latch transitions with the branch that decided each, newest last
// (compositor thread writes; the debug reader tolerates a torn entry).
static CompositorBlurChange g_blurChangeRing[COMPOSITOR_BLUR_CHANGE_RING]{};
static uint64_t g_blurChangeReasons[uint32_t(CompositorBlurReason::Count)]{};
static uint64_t g_cpuFramesOverRenderer=0,g_leaseLiveRenewals=0;
static void CompositorNoteBlurChange(bool blur,CompositorBlurReason why,uint64_t tick){
    const uint64_t n=__atomic_add_fetch(&g_backendBlurChanges,1,__ATOMIC_RELAXED);
    ++g_blurChangeReasons[uint32_t(why)];
    uint64_t age=0;
    {CompositorMutexGuard geometry(&g_scanoutMappingLock);age=g_leasedFrameTick && tick>=g_leasedFrameTick?tick-g_leasedFrameTick:0;}
    g_blurChangeRing[(n-1)%COMPOSITOR_BLUR_CHANGE_RING]={tick,age,uint32_t(why),blur};
}
CompositorBlurDiagnostics CompositorReadBlurDiagnostics(){
    CompositorBlurDiagnostics d{};
    d.changes=__atomic_load_n(&g_backendBlurChanges,__ATOMIC_RELAXED);
    for(uint32_t i=0;i<uint32_t(CompositorBlurReason::Count);++i)d.reasons[i]=g_blurChangeReasons[i];
    for(uint32_t i=0;i<COMPOSITOR_BLUR_CHANGE_RING;++i)d.ring[i]=g_blurChangeRing[i];
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    d.cpuFramesOverRenderer=g_cpuFramesOverRenderer;d.leaseLiveRenewals=g_leaseLiveRenewals;
    const uint64_t tick=ApicTickCount();
    d.materialFlipsPerMinute=g_materialFlipRate.PerMinute(tick);
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    d.materialGraceActive=CompositorNvMaterialGraceLocked(tick);
    d.materialGraceMs=GlassMaterialHold::DurationMs;
#endif
    return d;
}
// A renderer whose presents are refused (a stale source, a moved baseline)
// still proves it is alive by reserving its next frame. While its own frame
// is on screen and intact, that keeps the lease (and its Glass blur) for up
// to COMPOSITOR_PRESENT_LEASE_STALL_MS after its last accepted present:
// letting the 500 ms lease lapse in such a retry streak showed a CPU frame
// and flipped the theme to the Opaque stand-in and back. A renderer that
// stops reserving, or stays refused longer, still loses the display.
bool CompositorRenewLiveRendererLease(uint64_t owner){
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const uint64_t tick=ApicTickCount();
    if(!owner || g_gopWriter || g_scanoutNeedsRepair || !g_scanoutContainsLeasedFrame ||
       !g_presentLease.Active(tick) || g_presentLease.owner!=owner || g_rendererCapsOwner!=owner ||
       tick<g_leasedFrameTick || tick-g_leasedFrameTick>=COMPOSITOR_PRESENT_LEASE_STALL_MS)return false;
    uint64_t duration=COMPOSITOR_PRESENT_LEASE_STALL_MS-(tick-g_leasedFrameTick);
    if(duration>COMPOSITOR_PRESENT_LEASE_MS)duration=COMPOSITOR_PRESENT_LEASE_MS;
    if(g_presentLease.deadline>=tick+duration)return false;
    if(!g_presentLease.Renew(owner,tick,duration))return false;
    ++g_leaseLiveRenewals;return true;
}
uint64_t CompositorBackendBlurChanges(){return __atomic_load_n(&g_backendBlurChanges,__ATOMIC_RELAXED);}

static void PublishPhysDims(uint32_t width, uint32_t height)
{
    const uint64_t packed = (uint64_t(height) << 32) | width;
    __atomic_store_n(&g_publishedPhysDims, packed, __ATOMIC_RELEASE);
    __atomic_store_n(&g_publishedDisplayGeneration, g_physFb ? g_displayGeneration : 0, __ATOMIC_RELEASE);
}
// The firmware framebuffer, which is also the desktop until a second output joins.
static void PublishFramebufferDims(uint32_t width, uint32_t height)
{
    __atomic_store_n(&g_publishedGopDims, (uint64_t(height) << 32) | width, __ATOMIC_RELEASE);
    PublishPhysDims(width, height);
}

static void CompositorRegisterOutputs();
static void CompositorSyncPointerOutputs();

static bool CompositorInitFramebuffer(bool checkedStore)
{
    // Get the physical framebuffer address so we can map the real MMIO,
    // not the backbuffer that TtyGetFramebuffer() might return if a
    // display driver (bochs) has already called CompositorRemap.
    uint64_t fbPhysBase;
    uint32_t w, h, strideBytes;
    if (!TtyGetFramebufferPhys(&fbPhysBase, &w, &h, &strideBytes))
    {
        SerialPuts("COMPOSITOR: no framebuffer available\n");
        return false;
    }

    auto* mmio = TtyGetFramebufferMmio();
    const uint32_t stride = strideBytes / 4;
    const uint64_t bbSizeBytes = uint64_t(stride) * h * 4;
    const uint64_t bbPages = (bbSizeBytes + 4095) / 4096;
    VirtualAddress bbAddr{};
    if (checkedStore && (!mmio || !w || !h || stride < w || g_managedBackBufferPages))
        return false;
    if (!g_managedBackBufferPages)
        bbAddr = VmmAllocPages(bbPages, VMM_WRITABLE, MemTag::Device, 0);
    if (checkedStore) {
        if (!bbAddr)
            return false;
        if (!TtyTryAdoptBootBackbuffer(reinterpret_cast<uint32_t*>(bbAddr.raw()), fbPhysBase, w, h, stride)) {
            VmmFreePages(bbAddr, bbPages);
            return false;
        }
    }

    g_physFb = mmio;
    g_physFbWidth = g_deskWidth = w;
    g_physFbHeight = g_deskHeight = h;
    g_physFbStride = g_backBufStride = stride;
    PublishFramebufferDims(w, h);
    if (g_managedBackBufferPages) {
        SerialPrintf("COMPOSITOR: adopting managed backbuffer at 0x%lx\n",
                     reinterpret_cast<uint64_t>(g_backBuffer));
    }
    else if (bbAddr)
    {
        g_backBuffer = reinterpret_cast<uint32_t*>(bbAddr.raw());
        if (!checkedStore) {
            // BSP startup preserves the current boot logo in the backbuffer.
            for (uint32_t y = 0; y < h; ++y) {
                __builtin_memcpy(g_backBuffer + y * g_backBufStride,
                                 const_cast<uint32_t*>(g_physFb + y * g_physFbStride), w * 4);
            }
            TtyRedirectToBackbuffer(g_backBuffer);
        }
        SerialPrintf("COMPOSITOR: backbuffer %lu KB at 0x%lx\n",
                     bbSizeBytes / 1024, bbAddr.raw());
    }
    else
    {
        SerialPuts("COMPOSITOR: WARNING — backbuffer alloc failed, direct MMIO path\n");
    }

    g_baseBackBuffer = g_backBuffer;
    // The framebuffer is the first (primary) output.
    CompositorRegisterOutputs();
    // Set mouse cursor bounds to match screen resolution.
    CompositorSyncPointerOutputs();

    SerialPrintf("COMPOSITOR: initialised, %ux%u stride=%u\n",
                 g_deskWidth, g_deskHeight, g_physFbStride);

    // GPU composition opt-in: fw_cfg file opt/composite == "gpu". The GPU
    // compositor ops are registered later (when the virtio-gpu driver's 3D path
    // is proven), so CompositorGpuActive() also gates on their presence.
    char composite[16] = {};
    uint32_t n = FwCfgReadFile("opt/composite", composite, sizeof(composite) - 1);
    if (n >= 3 && composite[0] == 'g' && composite[1] == 'p' && composite[2] == 'u')
    {
        g_gpuComposite = true;
        SerialPuts("COMPOSITOR: GPU composition requested (BROOK_COMPOSITE=gpu)\n");
    }

    // Optional: dump a base64 thumbnail of the GPU-composited scanout over serial
    // every few seconds, for in-guest visual verification (no host display).
    char glass[8] = {};
    if(FwCfgReadFile("opt/glass",glass,sizeof(glass)-1) && (glass[0]=='0' || (glass[0]=='o' && glass[1]=='f')))
        CompositorSetGlassEnabled(false);
    char thumb[8] = {};
    if (FwCfgReadFile("opt/gputhumb", thumb, sizeof(thumb) - 1) >= 1 && thumb[0] == '1')
    {
        g_gpuThumbDump = true;
        SerialPuts("COMPOSITOR: GPU thumbnail serial dump enabled (BROOK_GPU_THUMB=1)\n");
    }

    // Optional: one-shot full-resolution frame dump (GPU + CPU) for text-fidelity
    // parity. Emitted once after the desktop settles. opt/gpufull == "1".
    char full[8] = {};
    if (FwCfgReadFile("opt/gpufull", full, sizeof(full) - 1) >= 1 && full[0] == '1')
    {
        g_fullDump = true;
        SerialPuts("COMPOSITOR: full-res frame dump enabled (BROOK_GPU_FULL=1)\n");
    }

    // The GL DRAW path is the only GPU composition path (required for opacity).
    // Resolve its availability here: if the driver's draw pipeline is up, GPU
    // composition runs via DRAW; otherwise CompositorGpuActive() stays false and
    // the CPU compositor path handles everything. The driver registers its ops
    // before CompositorInit runs, so DrawSupported() is reliable here.
    if (g_gpuComposite)
    {
        const GpuCompositorOps* gpu = GpuCompositorGet();
        if (gpu && gpu->DrawSupported && gpu->DrawSupported() && gpu->DrawQuad)
        {
            g_gpuDrawReady = true;
            SerialPuts("COMPOSITOR: GPU DRAW composition active\n");
        }
        else
        {
            SerialPuts("COMPOSITOR: GPU composition requested but DRAW pipeline unavailable — using CPU compositor\n");
        }
    }

    // Verification/demo hook: opt/gpuopacity == "<0-255>" makes every normal
    // window render at that opacity, so per-window translucency can be observed
    // in a headless capture. Only meaningful when GPU composition is active.
    char gop[8] = {};
    uint32_t gn = FwCfgReadFile("opt/gpuopacity", gop, sizeof(gop) - 1);
    if (gn >= 1)
    {
        uint32_t v = 0;
        for (uint32_t i = 0; i < gn && gop[i] >= '0' && gop[i] <= '9'; ++i)
            v = v * 10 + (uint32_t)(gop[i] - '0');
        if (v > 255) v = 255;
        g_gpuTestOpacity = v;
        if (v) SerialPuts("COMPOSITOR: GPU per-window opacity demo enabled (opt/gpuopacity)\n");
    }

    // opt/gpublur == "<radius>" makes every normal window full-window glass (the
    // blurred backdrop shows through the whole window, not just the titlebar), so
    // a translucent terminal etc. can be observed in a headless capture.
    char gbl[8] = {};
    uint32_t gbn = FwCfgReadFile("opt/gpublur", gbl, sizeof(gbl) - 1);
    if (gbn >= 1)
    {
        uint32_t v = 0;
        for (uint32_t i = 0; i < gbn && gbl[i] >= '0' && gbl[i] <= '9'; ++i)
            v = v * 10 + (uint32_t)(gbl[i] - '0');
        if (v > 255) v = 255;
        g_gpuTestBlur = v;
        if (v) SerialPuts("COMPOSITOR: GPU full-window glass demo enabled (opt/gpublur)\n");
    }

    // opt/gpuoverlayopacity == "<0-255>" sets the opacity of the taskbar + launcher
    // overlay (255 = opaque, the default).
    char gov[8] = {};
    uint32_t govn = FwCfgReadFile("opt/gpuoverlayopacity", gov, sizeof(gov) - 1);
    if (govn >= 1)
    {
        uint32_t v = 0;
        for (uint32_t i = 0; i < govn && gov[i] >= '0' && gov[i] <= '9'; ++i)
            v = v * 10 + (uint32_t)(gov[i] - '0');
        if (v > 255) v = 255;
        g_overlayOpacity = v;
        SerialPuts("COMPOSITOR: GPU overlay (taskbar/launcher) opacity set (opt/gpuoverlayopacity)\n");
    }

    // Verification/demo hook: opt/gpulaunch == "1" auto-opens the app launcher
    // shortly after boot, so the GPU-composited launcher overlay can be observed
    // in a headless capture (no mouse).
    char glc[8] = {};
    if (FwCfgReadFile("opt/gpulaunch", glc, sizeof(glc) - 1) >= 1 && glc[0] == '1')
    {
        g_gpuLaunchDemo = true;
        SerialPuts("COMPOSITOR: GPU launcher auto-open demo enabled (opt/gpulaunch)\n");
    }

    // Verification/demo hook: opt/gpumouse == "<x>,<y>" warps the cursor once
    // after boot, so hover states (e.g. caption-button highlight) can be observed
    // in a headless capture.
    char gmc[16] = {};
    uint32_t gmn = FwCfgReadFile("opt/gpumouse", gmc, sizeof(gmc) - 1);
    if (gmn >= 3)
    {
        int32_t mx = 0, my = 0; uint32_t i = 0;
        for (; i < gmn && gmc[i] >= '0' && gmc[i] <= '9'; ++i) mx = mx * 10 + (gmc[i] - '0');
        while (i < gmn && (gmc[i] < '0' || gmc[i] > '9')) ++i;   // skip separator
        for (; i < gmn && gmc[i] >= '0' && gmc[i] <= '9'; ++i) my = my * 10 + (gmc[i] - '0');
        g_gpuMouseDemoX = mx; g_gpuMouseDemoY = my; g_gpuMouseDemo = true;
        SerialPrintf("COMPOSITOR: GPU cursor warp demo enabled (opt/gpumouse=%d,%d)\n", mx, my);
    }
    return true;
}

void CompositorInit() { (void)CompositorInitFramebuffer(false); }

bool CompositorInitCheckedStore() { return CompositorInitFramebuffer(true); }

void CompositorGetPhysDims(uint32_t* w, uint32_t* h)
{
    if (w) *w = g_physFbWidth;
    if (h) *h = g_physFbHeight;
}

void CompositorSnapshotPhysDims(uint32_t* w, uint32_t* h)
{
    const uint64_t packed = __atomic_load_n(&g_publishedPhysDims, __ATOMIC_ACQUIRE);
    if (w) *w = static_cast<uint32_t>(packed);
    if (h) *h = static_cast<uint32_t>(packed >> 32);
}

volatile uint32_t* CompositorGetPhysFb(uint32_t* stride)
{
    if (stride) *stride = g_physFbStride;
    return g_physFb;
}

uint32_t CompositorGetFps()
{
    return __atomic_load_n(&g_compositorFps, __ATOMIC_RELAXED);
}

// Superseded buffers remain alive until their owning AS has detached all
// borrowed leaves and completed shootdown, then until compositor readers retire.
// This explicit ownership also survives exec and PID reuse.
static VirtualAddress AllocateProcessVfb(Process* proc, uint64_t pages) {
    auto* item = static_cast<CompositorVfbAllocation*>(kmalloc(sizeof(CompositorVfbAllocation)));
    if (!item) return {};
    VirtualAddress address = VmmAllocPages(pages, VMM_WRITABLE, MemTag::Device, proc->pid);
    if (!address) { kfree(item); return {}; }
    item->address = address;
    item->pages = pages;
    CompositorVfbAllocation* previous;
    do {
        previous = __atomic_load_n(&proc->addressSpace->fbAllocations, __ATOMIC_ACQUIRE);
        item->next = previous;
    } while (!__atomic_compare_exchange_n(&proc->addressSpace->fbAllocations, &previous, item,
                                          false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
    return address;
}
void CompositorReleaseAddressSpaceBuffers(AddressSpaceState* space) {
    auto* item = __atomic_exchange_n(&space->fbAllocations,
                                    static_cast<CompositorVfbAllocation*>(nullptr), __ATOMIC_ACQ_REL);
    if (!item) return;
    const uint64_t epoch = __atomic_load_n(&g_compositorEpoch, __ATOMIC_ACQUIRE) + 2;
    auto* tail = item;
    for (;;) {
        tail->readyEpoch = epoch;
        if (!tail->next) break;
        tail = tail->next;
    }
    // Reuse the preallocated ownership nodes: teardown cannot fail allocation
    // or overflow the fixed window-free queue and free a buffer mid-frame.
    uint64_t flags = DeferredFreeLockAcquire();
    tail->next = g_retiredVfbs;
    g_retiredVfbs = item;
    DeferredFreeLockRelease(flags);
    CompositorWake();
}

bool CompositorSetupProcess(Process* proc, int16_t destX, int16_t destY,
                             uint32_t vfbWidth, uint32_t vfbHeight, uint8_t scale)
{
    if (!g_physFb || !proc) return false;

    if (vfbWidth == 0 || vfbHeight == 0)
    {
        UserFramebufferPublish(proc,nullptr,nullptr,0,0,0,0);
        CompositorMutexGuard publication(&proc->framebufferLock);
        proc->fbDestX       = 0;
        proc->fbDestY       = 0;
        proc->fbScale       = 0;
        return true;
    }

    uint32_t stride = vfbWidth;
    uint64_t fbSizeBytes = static_cast<uint64_t>(stride) * vfbHeight * 4;
    if (fbSizeBytes>0xFFFFFFFFu) return false;
    uint64_t fbPages     = (fbSizeBytes + 4095) / 4096;

    VirtualAddress vfbAddr = AllocateProcessVfb(proc, fbPages);
    if (!vfbAddr)
    {
        SerialPrintf("COMPOSITOR: failed to alloc %lu pages for vfb %ux%u\n",
                     fbPages, vfbWidth, vfbHeight);
        return false;
    }

    auto* vfbPtr = reinterpret_cast<uint32_t*>(vfbAddr.raw());
    memset(vfbPtr, 0, fbSizeBytes);

    auto* backing=UserMappingBufferSnapshot(vfbAddr.raw(),fbPages*4096);
    if (!backing) return false; // allocation remains owned by the AS
    UserFramebufferPublish(proc,backing,vfbPtr,static_cast<uint32_t>(fbSizeBytes),vfbWidth,vfbHeight,stride);
    MappingBackingUnref(backing);
    {
    CompositorMutexGuard publication(&proc->framebufferLock);
    proc->fbDestX       = destX;
    proc->fbDestY       = destY;
    proc->fbScale       = (scale > 0) ? scale : 1;
    ProcessFramebufferMarkDirty(proc);  // ensure first composite renders
    }

    if (g_compositedCount < MAX_COMPOSITED)
    {
        uint32_t idx = g_compositedCount;
        __atomic_store_n(&g_compositedProcs[idx], proc, __ATOMIC_RELEASE);
        __atomic_store_n(&g_compositedCount, idx + 1, __ATOMIC_RELEASE);
    }
    // BRO-173/175: take a liveness reference on the proc, exactly once per
    // registration (CAS false→true), so the reaper cannot free it while the
    // compositor still holds its VFB.  Released by CompositorUnregisterProcess
    // and the per-frame Terminated-unregister, also exactly once (CAS true→
    // false).  This replaces the old `compositorRegistered`-gated reap-defer,
    // which livelocked if the compositor never unregistered the proc.
    bool wasRegistered = false;
    if (__atomic_compare_exchange_n(&proc->compositorRegistered, &wasRegistered,
                                    true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        ProcessRef(proc);
    }

    DbgPrintf("COMPOSITOR: proc '%s' pid %u → vfb %ux%u at 0x%lx, dest=(%d,%d) scale=%u\n",
                 proc->name, proc->pid, vfbWidth, vfbHeight, vfbAddr.raw(),
                 destX, destY, scale);
    return true;
}

bool CompositorResizeVfb(Process* proc, uint32_t newWidth, uint32_t newHeight)
{
    if (!proc || !g_physFb) return false;
    if (newWidth == 0 || newHeight == 0) return false;

    // Clamp to physical FB so we can't allocate something that wouldn't fit.
    if (newWidth  > g_deskWidth)  newWidth  = g_deskWidth;
    if (newHeight > g_deskHeight) newHeight = g_deskHeight;

    {
        CompositorMutexGuard snapshot(&proc->framebufferLock);
        if (proc->fbVfbWidth == newWidth && proc->fbVfbHeight == newHeight) return true;
    }

    uint32_t stride = newWidth;
    uint64_t fbSizeBytes = static_cast<uint64_t>(stride) * newHeight * 4;
    if (fbSizeBytes>0xFFFFFFFFu) return false;
    uint64_t fbPages     = (fbSizeBytes + 4095) / 4096;

    VirtualAddress vfbAddr = AllocateProcessVfb(proc, fbPages);
    if (!vfbAddr)
    {
        SerialPrintf("COMPOSITOR: resize failed to alloc %lu pages for vfb %ux%u\n",
                     fbPages, newWidth, newHeight);
        return false;
    }

    auto* newVfb = reinterpret_cast<uint32_t*>(vfbAddr.raw());
    memset(newVfb, 0, fbSizeBytes);

    auto* backing=UserMappingBufferSnapshot(vfbAddr.raw(),fbPages*4096);
    if (!backing) return false; // allocation remains owned by the AS
    UserFramebufferPublish(proc,backing,newVfb,static_cast<uint32_t>(fbSizeBytes),newWidth,newHeight,stride);
    MappingBackingUnref(backing);

    // Old VFB pages stay in the AS allocation list: existing user aliases
    // may still refer to them after a resize.
    SerialPrintf("COMPOSITOR: proc '%s' pid %u vfb resized to %ux%u at 0x%lx\n",
                 proc->name, proc->pid, newWidth, newHeight, vfbAddr.raw());
    return true;
}

struct ProcessFramebufferSnapshot {
    const uint32_t* pixels;uint32_t width,height,stride,scale;int x,y;
};
static ProcessFramebufferSnapshot SnapshotProcessFramebuffer(Process* process) {
    CompositorMutexGuard snapshot(&process->framebufferLock);
    return {process->fbVirtual,process->fbVfbWidth,process->fbVfbHeight,
            process->fbVfbStride,process->fbScale?process->fbScale:1u,process->fbDestX,process->fbDestY};
}

// Blit a process's VFB onto the physical FB with optional downscaling.
// If forceAll is true, blit regardless of dirty flag (periodic refresh).
static bool BlitProcess(Process* proc, bool forceAll)
{
    auto snapshot=SnapshotProcessFramebuffer(proc);
    const uint32_t* src=snapshot.pixels;
    if (!src || !snapshot.width || !snapshot.height || snapshot.stride<snapshot.width) return false;
    if (proc->state == ProcessState::Terminated) return false;
    const bool fresh = __atomic_exchange_n(&proc->fbDirty, 0, __ATOMIC_ACQ_REL) != 0;
    if (!forceAll && !fresh) return false;

    // One-time diagnostic: log first blit for each process
    static uint32_t s_blitLogMask = 0;
    uint32_t bit = (proc->pid < 32) ? (1u << proc->pid) : 0;
    if (bit && !(s_blitLogMask & bit)) {
        s_blitLogMask |= bit;
        SerialPrintf("COMPOSITOR: first blit pid %u '%s' vfb=%ux%u dest=(%d,%d) scale=%u fb=0x%lx\n",
                     proc->pid, proc->name, proc->fbVfbWidth, proc->fbVfbHeight,
                     proc->fbDestX, proc->fbDestY, proc->fbScale,
                     reinterpret_cast<uint64_t>(g_physFb));
    }

    // Use the atomically-snapshotted src pointer (don't re-read fbVirtual)
    const uint32_t  srcW = snapshot.width;
    const uint32_t  srcH = snapshot.height;
    const uint32_t  srcStride = snapshot.stride;
    const uint32_t  scale = snapshot.scale;

    const int dstX0 = snapshot.x;
    const int dstY0 = snapshot.y;

    // Destination dimensions after downscale.
    const uint32_t dstW = srcW / scale;
    const uint32_t dstH = srcH / scale;

    // Precompute clipping.
    uint32_t startDy = 0, startDx = 0;
    if (dstY0 < 0) startDy = static_cast<uint32_t>(-dstY0);
    if (dstX0 < 0) startDx = static_cast<uint32_t>(-dstX0);

    uint32_t endDy = dstH;
    uint32_t endDx = dstW;
    if (dstY0 + static_cast<int>(endDy) > static_cast<int>(g_deskHeight))
        endDy = g_deskHeight - static_cast<uint32_t>(dstY0);
    if (dstX0 + static_cast<int>(endDx) > static_cast<int>(g_deskWidth))
        endDx = g_deskWidth - static_cast<uint32_t>(dstX0);

    if (startDx >= endDx || startDy >= endDy) return false;

    // Track the dirty rectangle of this blit.
    MarkDirtyRect(int64_t(dstX0) + startDx, int64_t(dstY0) + startDy, int64_t(dstX0) + endDx, int64_t(dstY0) + endDy);

    // Destination surface: backbuffer (fast cached RAM) or MMIO FB (slow).
    uint32_t*       dstBase   = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    const uint32_t  dstStride = g_backBuffer ? g_backBufStride : g_physFbStride;

    if (scale == 1)
    {
        // Fast path: memcpy entire rows.
        uint32_t copyWidth = (endDx - startDx) * 4;
        for (uint32_t dy = startDy; dy < endDy; ++dy)
        {
            const uint32_t* srcRow = src + dy * srcStride + startDx;
            uint32_t* dstRow = dstBase +
                static_cast<uint32_t>(dstY0 + dy) * dstStride +
                static_cast<uint32_t>(dstX0 + startDx);
            __builtin_memcpy(dstRow, srcRow, copyWidth);
        }
    }
    else
    {
        // Scaled path: sample every `scale` pixels.
        for (uint32_t dy = startDy; dy < endDy; ++dy)
        {
            uint32_t srcY = dy * scale;
            if (srcY >= srcH) break;
            const uint32_t* srcRow = src + srcY * srcStride;

            uint32_t* dstRow = dstBase +
                static_cast<uint32_t>(dstY0 + dy) * dstStride;

            for (uint32_t dx = startDx; dx < endDx; ++dx)
            {
                uint32_t srcX = dx * scale;
                if (srcX >= srcW) break;
                dstRow[dstX0 + dx] = srcRow[srcX];
            }
        }
    }
    return fresh && !proc->isKernelThread;
}

// Blit a process VFB at an explicit destination (for WM-managed windows).
// Supports integer upscaling via nearest-neighbor (for DOOM at 320×200 → 4×).
static bool BlitProcessAt(Process* proc, int dstX0, int dstY0, bool forceAll,
                           uint32_t clientW, uint32_t clientH, uint8_t upscale = 1)
{
    // Snapshot VFB pointer atomically to avoid TOCTOU race with process exit
    // (another CPU may null fbVirtual between check and use).
    auto snapshot=SnapshotProcessFramebuffer(proc);
    const uint32_t* src=snapshot.pixels;
    if (!src || !snapshot.width || !snapshot.height || snapshot.stride<snapshot.width) return false;
    if (proc->state == ProcessState::Terminated) return false;
    const bool fresh = __atomic_exchange_n(&proc->fbDirty, 0, __ATOMIC_ACQ_REL) != 0;
    if (!forceAll && !fresh) return false;

    const uint32_t  srcW = snapshot.width;
    const uint32_t  srcH = snapshot.height;
    const uint32_t  srcStride = snapshot.stride;

    uint32_t*       dstBase   = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    const uint32_t  dstStride = g_backBuffer ? g_backBufStride : g_physFbStride;

    const SceneRect clip=SceneClientBlitRect(dstX0,dstY0,srcW,srcH,clientW,clientH,
                                             upscale,g_deskWidth,g_deskHeight);
    if(clip.empty())return false;
    const uint32_t startDx=static_cast<uint32_t>(clip.left-dstX0);
    const uint32_t startDy=static_cast<uint32_t>(clip.top-dstY0);
    const uint32_t endDx=static_cast<uint32_t>(clip.right-dstX0);
    const uint32_t endDy=static_cast<uint32_t>(clip.bottom-dstY0);

    if (upscale <= 1)
    {
        // 1:1 blit (fast path)
        MarkDirtyRect(int64_t(dstX0) + startDx, int64_t(dstY0) + startDy,
                      int64_t(dstX0) + endDx, int64_t(dstY0) + endDy);

        uint32_t copyWidth = (endDx - startDx) * 4;
        for (uint32_t dy = startDy; dy < endDy; ++dy)
        {
            const uint32_t* srcRow = src + dy * srcStride + startDx;
            uint32_t* dstRow = dstBase +
                static_cast<uint32_t>(dstY0 + dy) * dstStride +
                static_cast<uint32_t>(dstX0 + startDx);
            __builtin_memcpy(dstRow, srcRow, copyWidth);
        }
    }
    else
    {
        // Nearest-neighbor upscale
        MarkDirtyRect(int64_t(dstX0) + startDx, int64_t(dstY0) + startDy,
                      int64_t(dstX0) + endDx, int64_t(dstY0) + endDy);

        for (uint32_t dy = startDy; dy < endDy; ++dy)
        {
            uint32_t srcY = dy / upscale;
            if (srcY >= srcH) break;
            const uint32_t* srcRow = src + srcY * srcStride;
            uint32_t* dstRow = dstBase +
                static_cast<uint32_t>(dstY0 + dy) * dstStride +
                static_cast<uint32_t>(dstX0);

            for (uint32_t dx = startDx; dx < endDx; ++dx)
            {
                uint32_t srcX = dx / upscale;
                if (srcX >= srcW) break;
                dstRow[dx] = srcRow[srcX];
            }
        }
    }
    return fresh && !proc->isKernelThread;
}

static void DeskBackdropSpan(uint32_t* out,uint32_t left,uint32_t right,uint32_t y);
static void BlitWallpaperRegion(const SceneRect& region);

// Blit a kernel-resident VFB at an explicit destination.  Used for
// per-window VFBs (Window::vfb) — separate from the per-process
// `BlitProcessAt` so we don't need to fake a Process struct.
static bool BlitWindowVfb(const uint32_t* src,
                           uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                           int dstX0, int dstY0, const SceneRect* limit, bool restoreBackdrop,
                           bool opaque = false)
{
    if (!src || srcW == 0) return false;
    uint32_t* dstBase = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    const uint32_t dstStride = g_backBuffer ? g_backBufStride : g_physFbStride;

    SceneRect clip=SceneClientBlitRect(dstX0,dstY0,srcW,srcH,srcW,srcH,1,
                                           g_deskWidth,g_deskHeight);
    if (limit) {   // a partial repaint redraws this layer only inside the repainted region
        if (limit->left > clip.left) clip.left = limit->left;
        if (limit->top > clip.top) clip.top = limit->top;
        if (limit->right < clip.right) clip.right = limit->right;
        if (limit->bottom < clip.bottom) clip.bottom = limit->bottom;
    }
    // The first drawn window can replace the backdrop row by row only
    // when its actual, clipped VFB covers the entire damaged region.
    if (restoreBackdrop && !clip.covers(*limit)) {
        BlitWallpaperRegion(*limit);
        restoreBackdrop=false;
    }
    if (clip.empty()) return false;
    const uint32_t sourceX=static_cast<uint32_t>(clip.left-static_cast<int64_t>(dstX0));
    const uint32_t rowLen=static_cast<uint32_t>(clip.right-clip.left);
    MarkDirtyRect(clip.left,clip.top,clip.right,clip.bottom);

    for (int64_t y=clip.top; y<clip.bottom; ++y)
    {
        const uint32_t sourceY=static_cast<uint32_t>(y-static_cast<int64_t>(dstY0));
        const uint32_t* srcRow = src + static_cast<uint64_t>(sourceY) * srcStride + sourceX;
        uint32_t* dstRow = dstBase +
            static_cast<uint64_t>(y) * dstStride + static_cast<uint32_t>(clip.left);

        // An NVK client layer (zero-copy step 2) is XRGB with an undefined X byte: opaque.
        if (opaque) { for (uint32_t x=0;x<rowLen;++x) dstRow[x]=srcRow[x]|0xff000000u; continue; }
        SceneBlitWindowRow(dstRow,srcRow,rowLen,[&] {
            if (restoreBackdrop)
                DeskBackdropSpan(dstRow,uint32_t(clip.left),uint32_t(clip.right),uint32_t(y));
        });
    }
    return true;
}

// Output rectangles of a desktop that spans several outputs (CompositorApplyOutputExtent;
// count 0 = the desktop is the framebuffer). Each output shows the wallpaper fitted to
// itself, so a backdrop span is split at output edges into output-local spans.
static OutputRect g_deskOutputs[OutputMax]{};
static uint32_t g_deskOutputCount=0;
static void DeskBackdropSpan(uint32_t* out,uint32_t left,uint32_t right,uint32_t y)
{
    if(!g_deskOutputCount){
        DesktopBackdropSpan(out,left,right,y,g_deskWidth,g_deskHeight,g_wallpaper,g_wallpaperWidth,g_wallpaperHeight);
        return;
    }
    for(uint32_t x=left;x<right;++x)out[x-left]=BROOK_WALLPAPER_FALLBACK;   // outside every output
    for(uint32_t i=0;i<g_deskOutputCount;++i){
        const OutputRect& o=g_deskOutputs[i];
        if(int64_t(y)<o.y || int64_t(y)>=o.bottom())continue;
        const int64_t a=int64_t(left)>o.x?int64_t(left):o.x,b=int64_t(right)<o.right()?int64_t(right):o.right();
        if(a>=b)continue;
        DesktopBackdropSpan(out+(a-left),uint32_t(a-o.x),uint32_t(b-o.x),uint32_t(y-o.y),o.w,o.h,
                            g_wallpaper,g_wallpaperWidth,g_wallpaperHeight);
    }
}

// Draw wallpaper (or solid background) into backbuffer.
static void BlitWallpaper()
{
    uint32_t*      dstBase   = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    const uint32_t dstStride = g_backBuffer ? g_backBufStride : g_physFbStride;

    for(uint32_t y=0;y<g_deskHeight;++y)
        DeskBackdropSpan(dstBase+uint64_t(y)*dstStride,0,g_deskWidth,y);
    g_desktopTexNeedsFull=true;
    MarkAllDirty();
}

// Restore just the affected CPU scene component. No previously blended window
// pixels are used as the backdrop for the next translucent frame.
static void BlitWallpaperRegion(const SceneRect& region)
{
    const SceneRect clip=region.clipped(g_deskWidth,g_deskHeight);
    if(clip.empty())return;
    uint32_t* dst=g_backBuffer?g_backBuffer:const_cast<uint32_t*>(g_physFb);
    const uint32_t stride=g_backBuffer?g_backBufStride:g_physFbStride;
    for(int64_t y=clip.top;y<clip.bottom;++y) {
        DeskBackdropSpan(dst+y*stride+clip.left,uint32_t(clip.left),uint32_t(clip.right),uint32_t(y));
    }
    MarkDirtyRect(clip.left,clip.top,clip.right,clip.bottom);
}

// ---------------------------------------------------------------------------
// Hardware cursor — software-rendered pointer
// ---------------------------------------------------------------------------

static constexpr uint32_t CURSOR_MAX = CursorCapacity;
// The composed frame (image plus locator ring) is wider than any image.
static constexpr uint32_t CURSOR_FRAME_MAX = CursorFrameCapacity;
// Client updates publish only the base image. The compositor composes one
// bounded frame from it per frame; CPU save/restore, GPU upload, the overlay
// and the hardware planes all use that same frame.
static SpinLock g_cursorSourceLock;
static CursorImage g_cursorSource{0, 0};
static CursorImage g_cursorScaledSource{0, 0};
static uint32_t g_cursorScaledSide;
static CursorFrame g_cursorFrame;
// The base image with the busy badge painted on, when one shows.
static CursorImage g_cursorBusyImage{0, 0};
// A client cursor belongs to the window it was set for (its creation
// identity; 0 means no window, and the image is never shown). Away from
// that window's client area (desktop, taskbar, WM caption buttons, other
// windows) the built-in arrow is shown instead, and the client's image comes
// back when the pointer returns. Wayland clients set cursors only while they
// have pointer focus, so without this the last client cursor (Chromium's
// resize arrow at its edge) stays on screen everywhere.
static CursorOwnership g_cursorOwnership;
static bool g_cursorSourceNative;
static CursorImage g_cursorArtwork{0, 0};
static CursorShape g_cursorShapeLoaded = CursorShape::Arrow;

// Saved pixels under the cursor (for restore before re-blit)
static uint32_t g_cursorSave[CURSOR_FRAME_MAX * CURSOR_FRAME_MAX];
static int32_t  g_cursorSaveX = -1;
static int32_t  g_cursorSaveY = -1;

static CursorShape CompositorCursorShape();

static void CursorPrepareFrame(bool busy, uint64_t now, uint32_t locatorPhase=0)
{
    // Ownership follows the hover except while a button is held, so a drag
    // (selection, WM resize) keeps the cursor it started with.
    const uint64_t hover = WmPointerHoverIdentity();
    const bool buttons = MouseGetButtons() != 0;
    // Away from client areas the built-in cursor takes the WM's shape: the
    // resize arrows over frame edges and the dock's grip.
    const CursorShape shape = CompositorCursorShape();
    // A client drag shows the drag cursor everywhere, over any client's own.
    const bool drag = CursorShapeIsDrag(shape);
    static CursorShape traced = CursorShape::Arrow;
    if (shape != traced && (drag || CursorShapeIsDrag(traced))) {
        SerialPrintf("WM: drag cursor %s\n", drag ? CursorShapeName(shape) : "off");
        traced = shape;
    }
    SpinLockAcquire(&g_cursorSourceLock);
    const bool showClient = g_cursorOwnership.Update(hover, buttons);
    const bool builtin = drag || !g_cursorSource.width || !showClient;
    const uint32_t side=CursorArtworkPixels(WmCursorSize(), WmGetAppliedScale());
    if (builtin && (g_cursorShapeLoaded!=shape || g_cursorArtwork.height!=side)) {
        FillCursorArtwork(shape,side,g_cursorArtwork);
        g_cursorShapeLoaded=shape;
    }
    const CursorImage* image=&g_cursorArtwork;
    if (!builtin && g_cursorSourceNative) image=&g_cursorSource;
    else if (!builtin) {
        if (g_cursorScaledSide != side) {
            ResizeClientCursor(g_cursorSource,side,g_cursorScaledSource);
            g_cursorScaledSide=side;
        }
        image=&g_cursorScaledSource;
    }
    const bool visible=CursorPixelsHaveAlpha(image->pixels,image->width,image->height);
    if (busy && !drag && (builtin || visible)) {
        g_cursorBusyImage=*image;
        PaintCursorBusy(g_cursorBusyImage,side,now,WmCurrentPalette().borderActive);
        image=&g_cursorBusyImage;
    }
    // The ring shows only around a visible pointer.
    const bool shown=visible || image==&g_cursorBusyImage;
    ComposeCursorFrame(*image,shown?locatorPhase:0,side,g_cursorFrame);
    SpinLockRelease(&g_cursorSourceLock);
}
static int32_t  g_cursorSaveW = 0;
static int32_t  g_cursorSaveH = 0;
static bool     g_cursorVisible = false;

static void CursorSaveUnder(int32_t cx, int32_t cy)
{
    uint32_t* buf = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    uint32_t  stride = g_backBuffer ? g_backBufStride : g_physFbStride;
    uint32_t cw = g_cursorFrame.width, ch = g_cursorFrame.height;
    for (uint32_t row = 0; row < ch; row++)
    {
        int32_t sy = cy + static_cast<int32_t>(row);
        if (sy < 0 || static_cast<uint32_t>(sy) >= g_deskHeight) continue;
        for (uint32_t col = 0; col < cw; col++)
        {
            int32_t sx = cx + static_cast<int32_t>(col);
            if (sx < 0 || static_cast<uint32_t>(sx) >= g_deskWidth) continue;
            g_cursorSave[row * cw + col] = buf[sy * stride + sx];
        }
    }
    g_cursorSaveX = cx;
    g_cursorSaveY = cy;
    g_cursorSaveW = static_cast<int32_t>(cw);
    g_cursorSaveH = static_cast<int32_t>(ch);
    g_cursorVisible = true;
}

static void CursorRestore()
{
    if (!g_cursorVisible) return;
    uint32_t* buf = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    uint32_t  stride = g_backBuffer ? g_backBufStride : g_physFbStride;
    int32_t cx = g_cursorSaveX;
    int32_t cy = g_cursorSaveY;
    uint32_t cw = static_cast<uint32_t>(g_cursorSaveW);
    uint32_t ch = static_cast<uint32_t>(g_cursorSaveH);
    for (uint32_t row = 0; row < ch; row++)
    {
        int32_t sy = cy + static_cast<int32_t>(row);
        if (sy < 0 || static_cast<uint32_t>(sy) >= g_deskHeight) continue;
        for (uint32_t col = 0; col < cw; col++)
        {
            int32_t sx = cx + static_cast<int32_t>(col);
            if (sx < 0 || static_cast<uint32_t>(sx) >= g_deskWidth) continue;
            buf[sy * stride + sx] = g_cursorSave[row * cw + col];
        }
    }
    g_cursorVisible = false;
}

static void CursorDraw(int32_t mx, int32_t my)
{
    // Apply hotspot offset
    int32_t cx = mx - g_cursorFrame.hotX;
    int32_t cy = my - g_cursorFrame.hotY;

    CursorSaveUnder(cx, cy);
    uint32_t* buf = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    uint32_t  stride = g_backBuffer ? g_backBufStride : g_physFbStride;
    uint32_t cw = g_cursorFrame.width, ch = g_cursorFrame.height;

    {
        // The base cursor and busy badge share one ARGB frame.
        for (uint32_t row = 0; row < ch; row++)
        {
            int32_t sy = cy + static_cast<int32_t>(row);
            if (sy < 0 || static_cast<uint32_t>(sy) >= g_deskHeight) continue;
            for (uint32_t col = 0; col < cw; col++)
            {
                int32_t sx = cx + static_cast<int32_t>(col);
                if (sx < 0 || static_cast<uint32_t>(sx) >= g_deskWidth) continue;
                uint32_t src = g_cursorFrame.pixels[row * CURSOR_FRAME_MAX + col];
                uint32_t alpha = (src >> 24) & 0xFF;
                if (alpha == 0) continue;
                if (alpha == 255) {
                    buf[sy * stride + sx] = src | 0xFF000000;
                } else {
                    uint32_t dst = buf[sy * stride + sx];
                    uint32_t invA = 255 - alpha;
                    uint32_t r = (((src >> 16) & 0xFF) * alpha + ((dst >> 16) & 0xFF) * invA) / 255;
                    uint32_t g = (((src >>  8) & 0xFF) * alpha + ((dst >>  8) & 0xFF) * invA) / 255;
                    uint32_t b = (((src      ) & 0xFF) * alpha + ((dst      ) & 0xFF) * invA) / 255;
                    buf[sy * stride + sx] = 0xFF000000 | (r << 16) | (g << 8) | b;
                }
            }
        }
    }
}

bool CompositorSetCursorImage(const uint32_t* pixels, uint32_t w, uint32_t h,
                              int32_t hotX, int32_t hotY, uint64_t owner, bool nativeSize)
{
    if (w > CURSOR_MAX || h > CURSOR_MAX || (w && h && !pixels)) return false;
    Process* self = ProcessCurrent();
    if (self) SchedulerKernelRegionEnter(self);
    SpinLockAcquire(&g_cursorSourceLock);
    g_cursorScaledSide=0;
    g_cursorSourceNative=nativeSize;
    if (w == 0 || h == 0) g_cursorSource.width = 0;
    else {
        for (uint32_t row = 0; row < CURSOR_MAX; ++row)
            for (uint32_t col = 0; col < CURSOR_MAX; ++col)
                g_cursorSource.pixels[row * CURSOR_MAX + col] =
                    row < h && col < w ? pixels[row * w + col] : 0;
        g_cursorSource.width = w;
        g_cursorSource.height = h;
        g_cursorSource.hotX = hotX;
        g_cursorSource.hotY = hotY;
    }
    g_cursorOwnership.Set(w && h ? owner : 0, WmPointerHoverIdentity(), MouseGetButtons() != 0);
    SpinLockRelease(&g_cursorSourceLock);
    if (self) SchedulerKernelRegionLeave(self);
    CompositorWake();
    return true;
}

// Global halt flag — set by panic to stop compositing.
static volatile bool g_compositorHalted = false;

// The compositor Process pointer — set once the thread starts.
static Process* g_compositorProcess = nullptr;
static CompositorWakeSequence g_compositorWakeSequence;

// Forward declaration
static void CompositorHandleMouseWM();

// Button latch state — set by input queue event processing, consumed by mouse handler
static volatile bool g_wmBtnLatch        = false;
static volatile bool g_wmBtnReleaseLatch = false;
static bool g_wmLastBtnDown = false;
static bool g_wmPrimaryDown = false;

// GPU DRAW chrome layer: lazily allocate the full-screen chrome buffer (same
// geometry as the backbuffer). Returns false if unavailable (falls back to
// chrome-in-backbuffer behaviour).
static bool EnsureChromeBuffer()
{
    if (g_chromeBuffer) return true;
    if (!g_backBuffer || !g_backBufStride || !g_deskHeight) return false;
    uint64_t bytes = static_cast<uint64_t>(g_backBufStride) * g_deskHeight * 4;
    uint64_t pages = (bytes + 4095) / 4096;
    VirtualAddress addr = VmmAllocPages(pages, VMM_WRITABLE, MemTag::Device, 0);
    if (!addr) return false;
    g_chromeBuffer = reinterpret_cast<uint32_t*>(addr.raw());
    __builtin_memset(g_chromeBuffer, 0, bytes);   // fully transparent
    SerialPrintf("COMPOSITOR: chrome layer %lu KB at 0x%lx\n", bytes / 1024, addr.raw());
    return true;
}

// The painters write straight alpha. The lower-window budget forces a square
// opaque frame, and eligible Glass frames receive the cached corner mask.
static void SetChromeDecorAlpha(const Window& w, bool glass)
{
    if (!g_chromeBuffer) return;
    if (w.noChrome)
    {
        // Overlaid caption buttons are an opaque block over the client.
        const WmRect block = WmCaptionOverlayRect(w);
        const unsigned radius = (w.captionStyle & DesktopCaptionStyleValid) && w.state != WindowState::Maximized ?
            DesktopCaptionStyleRadius(w.captionStyle) : 0;
        ChromeMarkCaptionBlockOpaque(g_chromeBuffer, g_backBufStride, g_deskWidth, g_deskHeight,
                                     {block.x, block.y, block.w, block.h}, radius);
        return;
    }
    int ox = w.x, oy = w.y;
    int ow = (int)w.outerWidth(), oh = (int)w.outerHeight();
    int cx = w.clientX(), cy = w.clientY();
    int cw = (int)w.clientW, ch = (int)w.clientH;
    if (!glass)
    {
        ChromeMarkFrameOpaque(g_chromeBuffer, g_backBufStride, g_deskWidth, g_deskHeight,
                              {ox, oy, ow, oh}, {cx, cy, cw, ch});
        return;
    }
    if(w.state!=WindowState::Maximized && !w.blurRadius)
        ChromeMaskFrameCorners(g_chromeBuffer,g_backBufStride,g_deskWidth,g_deskHeight,
                               {ox,oy,ow,oh},WmChromeMaterial(),w.focused);
}

// GPU DRAW overlay layer (taskbar + launcher): lazily allocate the full-screen
// overlay buffer. Returns false if unavailable (falls back to taskbar/launcher
// in the backbuffer).
static bool EnsureOverlayBuffer()
{
    if (!g_backBuffer || !g_backBufStride || !g_deskHeight) return false;
    static uint32_t width, height, stride;
    static uint64_t allocatedPages;
    const uint64_t bytes = uint64_t(g_backBufStride) * g_deskHeight * 4;
    const uint64_t pages = (bytes + 4095) / 4096;
    if (g_overlayBuffer && width == g_deskWidth && height == g_deskHeight && stride == g_backBufStride)
        return true;
    // The GPU texture owns its original storage and geometry.
    if (g_overlayTex) return false;
    if (g_overlayBuffer && allocatedPages >= pages) {
        g_localShellCache = {};
        width = g_deskWidth; height = g_deskHeight; stride = g_backBufStride;
        return true;
    }
    VirtualAddress addr = VmmAllocPages(pages, VMM_WRITABLE, MemTag::Device, 0);
    if (!addr) return false;
    if (g_overlayBuffer) VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(g_overlayBuffer)), allocatedPages);
    g_overlayBuffer = reinterpret_cast<uint32_t*>(addr.raw());
    allocatedPages = pages;
    g_localShellCache = {};
    width = g_deskWidth; height = g_deskHeight; stride = g_backBufStride;
    SerialPrintf("COMPOSITOR: overlay layer %lu KB at 0x%lx\n", bytes / 1024, addr.raw());
    return true;
}

// Clamp a screen-space rect to the framebuffer, returning false if empty.
static bool ClampScreenRect(int& x, int& y, int& w, int& h)
{
    if (w <= 0 || h <= 0) return false;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_deskWidth)  w = (int)g_deskWidth  - x;
    if (y + h > (int)g_deskHeight) h = (int)g_deskHeight - y;
    return (w > 0 && h > 0);
}

// Overlay rendering into g_debugFrameBuffer. Caller holds g_debugFrameLock and
// g_scanoutMappingLock and has checked that no lease uses the buffer (or that
// it is this thread's pending overlay capture).
static uint32_t* OverlayBufferPrepare(uint32_t width,uint32_t height)
{
    const uint64_t bytes=uint64_t(width)*height*4,pages=(bytes+4095)/4096;
    if(pages>g_debugFramePages){
        auto buffer=VmmAllocPages(pages,VMM_WRITABLE,MemTag::Device,0);
        if(!buffer)return nullptr;
        if(g_debugFramePages)VmmFreePages(g_debugFrameBuffer,g_debugFramePages);
        g_debugFrameBuffer=buffer;g_debugFramePages=pages;
    }
    auto* pixels=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());
    if(g_debugFrameCleanAddress!=g_debugFrameBuffer.raw() || g_debugFrameCleanWidth!=width || g_debugFrameCleanHeight!=height){
        __builtin_memset(pixels,0,bytes);
        g_debugFrameCleanAddress=g_debugFrameBuffer.raw();g_debugFrameCleanWidth=width;g_debugFrameCleanHeight=height;
        g_overlaySurfaceCache={};g_overlaySurfaceCache.valid=true;
    }
    return pixels;
}

static void OverlayZeroRect(uint32_t* pixels,uint32_t stride,uint32_t width,uint32_t height,const DesktopOverlayRect& r)
{
    const int64_t left=r.x<0?0:r.x,top=r.y<0?0:r.y;
    const int64_t right=int64_t(r.x)+r.width>width?width:int64_t(r.x)+r.width;
    const int64_t bottom=int64_t(r.y)+r.height>height?height:int64_t(r.y)+r.height;
    if(right<=left || bottom<=top)return;
    for(int64_t row=top;row<bottom;++row)
        __builtin_memset(pixels+uint64_t(row)*stride+left,0,size_t(right-left)*4);
}

// The shell lays out one output at a time in that output's coordinates
// (shell_output_layout.h). A view is the output's desktop origin and size;
// with one output it is the whole screen at 0,0.
struct ShellView { uint32_t output; int32_t x, y; uint32_t w, h; };
static ShellView ShellViewOf(const OutputLayout& layout, uint32_t output)
{
    const uint32_t index = layout.enabled(output) ? output : 0;
    const OutputRect r = layout.rect(index);
    return {index, r.x, r.y, r.w, r.h};
}
static uint32_t ShellHiddenMask(const OutputLayout& layout)
{
    uint32_t mask = 0;
    for (uint32_t i = 0; i < layout.count; ++i)
        if (WmTaskbarHiddenOn(i)) mask |= 1u << i;
    return mask;
}
// The output's view, or the primary's when it is not enabled.
static ShellView ShellViewFor(uint32_t output)
{
    OutputRect r{};
    if (!CompositorGetOutputRect(output, &r)) { output = 0; (void)CompositorGetOutputRect(0, &r); }
    return {output, r.x, r.y, r.w, r.h};
}
// The shell output: the launcher and the taskbar popups are shown there.
static ShellView ShellOwnerView() { return ShellViewFor(WmShellOutput()); }
// The side dock is on the primary output.
static ShellView ShellPrimaryView() { return ShellViewFor(0); }
// The output whose taskbar holds the pointer, else the shell output. A
// press (select) on another output's taskbar moves the shell there.
static ShellView ShellPointerView(int32_t mx, int32_t my, bool select)
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    if (layout.multi()) {
        const auto hit = ShellTaskbarAt(layout, WmMetric(WM_TASKBAR_HEIGHT), ShellHiddenMask(layout), mx, my);
        if (hit.output >= 0) {
            if (select) WmShellSelectOutput(uint32_t(hit.output));
            return ShellViewOf(layout, uint32_t(hit.output));
        }
    }
    return ShellViewOf(layout, WmShellOutput());
}
// `my >= WmTaskbarTop(screenH)` per output: the pointer is on a taskbar.
static bool ShellTaskbarBand(int32_t mx, int32_t my)
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    if (!layout.multi()) return my >= static_cast<int32_t>(WmTaskbarTop(g_deskHeight));
    return ShellTaskbarAt(layout, WmMetric(WM_TASKBAR_HEIGHT), ShellHiddenMask(layout), mx, my).output >= 0;
}

// The modal restart countdown's views: one per enabled output, of a common
// size, centred (restart_modal_layout.h). Desktop coordinates.
static uint32_t RestartModalViewsNow(const OutputLayout& layout, RestartModalView (&views)[OutputMax])
{
    return RestartModalViews(layout, {0, 0, g_deskWidth, g_deskHeight}, views, OutputMax);
}
// The modal view under the pointer, else the shell output's.
static ShellView RestartModalPointerView(int32_t mx, int32_t my)
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    RestartModalView views[OutputMax];
    const uint32_t count = RestartModalViewsNow(layout, views);
    if (!count) return ShellViewFor(0);
    int at = RestartModalViewAt(views, count, layout, mx, my);
    for (uint32_t i = 0; at < 0 && i < count; ++i)
        if (views[i].output == WmShellOutput()) at = int(i);
    const auto& v = views[at < 0 ? 0 : at];
    return {v.output, v.x, v.y, v.w, v.h};
}

// One compositor-thread snapshot feeds the local layer and renderer capture.
// surfaces[] are in their view's (output's) coordinates; slots and records
// carry desktop coordinates.
// The last prepared primary overlay supplies the prompt identity for hit testing.
static AgentStatusView g_agentStatusPainted;
static bool g_agentStatusButtonDown;

struct ShellFrame {
    uint32_t width, height, count = 0, fallbackColor = 0;
    WmShellSurface surfaces[WM_SHELL_SURFACE_LIMIT];
    BrookDesktopSurface records[WM_SHELL_SURFACE_LIMIT];
    DesktopOverlaySurfaceSlot slots[DESKTOP_OVERLAY_SURFACE_LIMIT];
    ShellView views[WM_SHELL_SURFACE_LIMIT];
    // 0: the shell service's list; n: kernel-built taskbar slot n-1.
    uint8_t detached[WM_SHELL_SURFACE_LIMIT];
    uint32_t fallbackMask = 0;
    AgentStatusView agent;
    PairingSheetLayout pairing;
    int32_t agentMouseX{}, agentMouseY{};
};

static ShellFrame CaptureShellFrame(uint32_t width, uint32_t height, uint64_t now, int32_t mx, int32_t my)
{
    static_assert(WM_SHELL_SURFACE_LIMIT <= DESKTOP_OVERLAY_SURFACE_LIMIT);
    static_assert(OutputMax <= ShellServiceDetachedLimit);
    ShellFrame frame{};
    frame.width = width;
    frame.height = height;
    g_agentStatusPainted = {};
    ShellServiceBeginFrame(now);
    ShellServiceResetMediaFrame();
    WmNotificationVisible(false);
    if (!width || !height) {
        DesktopDiskSetVisible(false);
        DesktopStatsSetVisible(DesktopStatsPanel::None);
        ShellServiceEndCapture(0);
        return frame;
    }
    OutputLayout outputs;
    CompositorGetOutputs(outputs);
    const bool multi = outputs.multi();
    // The shell output carries every surface; other outputs only their own
    // taskbar (and the primary its dock).
    const ShellView owner = multi ? ShellViewOf(outputs, WmShellOutput()) : ShellView{0, 0, 0, width, height};
    const int32_t ownerMx = int32_t(int64_t(mx) - owner.x), ownerMy = int32_t(int64_t(my) - owner.y);
    WmShellSurface surfaces[WM_SHELL_SURFACE_LIMIT];
    WmShellTrayGeometry tray{};
    WmGetShellTrayGeometry(owner.w, owner.h, ownerMx, ownerMy, tray);
    const ShellView primary=multi ? ShellViewOf(outputs,0) : owner;
    // The restart countdown is modal and shown on every output (each in a
    // view of the common size); the pending-restart menu is on the shell
    // output, by its taskbar entry.
    WmShellSurface restart{WmShellSurfaceKind::RestartPrompt,0,0,0,0,true};
    const bool restartModal = WmRestartPromptModal();
    RestartModalView restartViews[OutputMax];
    const uint32_t restartViewCount = restartModal ? RestartModalViewsNow(outputs, restartViews) : 0;
    const ShellView restartView = restartViewCount
        ? ShellView{restartViews[0].output, restartViews[0].x, restartViews[0].y, restartViews[0].w, restartViews[0].h}
        : owner;
    const bool restartVisible=(!restartModal || restartViewCount) &&
        WmRestartPromptRect(restartView.w,restartView.h,&restart.x,&restart.y,&restart.w,&restart.h);
    const bool modal = restartModal && restartVisible;
    frame.agent = AgentStatusSnapshot();
    if (restartVisible) DebugPairingDesktopLocked();
    else frame.pairing = DebugPairingFrame(primary.w,WmDesktopHeight(primary.h),primary.x,primary.y,WmDesktopMetrics(),now);
    WmShellSurface agent{WmShellSurfaceKind::AgentStatus,0,0,0,0,true};
    const auto pairing=frame.pairing.panel;
    if (pairing.w) agent={WmShellSurfaceKind::AgentStatus,pairing.x,pairing.y,uint32_t(pairing.w),uint32_t(pairing.h),false};
    const bool agentVisible = !restartVisible && (pairing.w || (frame.agent.visible &&
        WmAgentStatusRect(frame.agent, primary.w, primary.h, &agent.x, &agent.y, &agent.w, &agent.h)));
    frame.agentMouseX = int32_t(int64_t(mx) - primary.x);
    frame.agentMouseY = int32_t(int64_t(my) - primary.y);
    // While the countdown is modal it and its scrim are the only shell
    // surfaces: the scrim covers the taskbars, and the shared pixel layer
    // needs disjoint rectangles.
    const uint32_t count = modal ? 0 : WmShellSurfaces(owner.w, owner.h, ownerMx, ownerMy, surfaces, tray.popup,
                                                       tray.menu, tray.notice, tray.windowMenu, restartVisible);
    WmShellSurface notification{};
    const bool notificationAvailable = !restartVisible && WmNotificationSurface(owner.w, owner.h, notification);
    uint32_t kindMask = 0;
    bool diskVisible = false;
    auto statsPanel = DesktopStatsPanel::None;
    auto append = [&](WmShellSurface surface, const ShellView& view, uint64_t key, uint8_t detached) {
        const bool lastSurface = surface.kind == WmShellSurfaceKind::RestartPrompt ||
                                 surface.kind == WmShellSurfaceKind::RestartScrim ||
                                 surface.kind == WmShellSurfaceKind::AgentStatus;
        if (frame.count >= WM_SHELL_SURFACE_LIMIT ||
            ((restartVisible || agentVisible) && !lastSurface && frame.count+1==WM_SHELL_SURFACE_LIMIT)) return;
        if (agentVisible && !lastSurface && view.output == 0) {
            const DesktopRect panel{agent.x, agent.y, int(agent.w), int(agent.h)};
            const DesktopRect rect{surface.x, surface.y, int(surface.w), int(surface.h)};
            // The renderer samples one shared atlas. Keep its rectangles disjoint.
            if (panel.x < rect.x + rect.w && rect.x < panel.x + panel.w &&
                panel.y < rect.y + rect.h && rect.y < panel.y + panel.h) return;
        }
        const bool fallback = !key;
        if (fallback) {
            if (surface.kind != WmShellSurfaceKind::Taskbar) return;
            frame.fallbackMask |= 1u << frame.count;
            frame.fallbackColor = WmCurrentPalette().taskbar | 0xff000000u;
            key = frame.fallbackColor;
            surface.material = false;
        }
        WmShellSurface placed = surface;
        placed.x = int32_t(int64_t(surface.x) + view.x);
        placed.y = int32_t(int64_t(surface.y) + view.y);
        auto record = WmShellSurfaceRecord(placed, key);
        // The renderer's generation also covers composition metadata. The
        // cached layer applies alpha and corner coverage after list playback.
        constexpr uint64_t prime = 0x100000001b3ull;
        auto mix = [&](uint64_t word) { key = (key ^ word) * prime; };
        mix(uint64_t(record.material) << 32 | record.level);
        mix(uint64_t(record.opacity) << 32 | record.flags);
        mix(uint64_t(record.radii[0]) << 32 | uint32_t(fallback));
        mix(uint64_t(record.shadow) << 32 | record.shadowAlpha);
        mix(uint64_t(record.shadowSpread) << 32 | record.shadowCorner);
        if (record.material == BROOK_DESKTOP_MATERIAL_GLASS) mix(CompositorMaterialOpacity());
        record.key = key ? key : 1;
        const uint32_t j = frame.count++;
        frame.surfaces[j] = surface;
        frame.records[j] = record;
        frame.slots[j] = {uint32_t(surface.kind), {placed.x, placed.y, surface.w, surface.h}, record.key};
        frame.views[j] = view;
        frame.detached[j] = detached;
        if (!fallback && surface.kind == WmShellSurfaceKind::Taskbar)
            ShellServiceRememberMediaFrame(view.output, view.w, view.h, detached);
    };
    for (uint32_t i = 0; i < count; ++i) {
        const auto& surface = surfaces[i];
        if (notificationAvailable && surface.kind == WmShellSurfaceKind::BootSummary) continue;
        if (multi && owner.output != 0 && surface.kind == WmShellSurfaceKind::Dock) continue;
        kindMask |= 1u << uint32_t(surface.kind);
        diskVisible |= surface.kind == WmShellSurfaceKind::DiskFlyout;
        if (surface.kind == WmShellSurfaceKind::CpuMemoryFlyout)
            statsPanel = DesktopStatsPanel::CpuMemory;
        const auto key = ShellServiceCapture(surface, owner.w, owner.h, now, ownerMx, ownerMy);
        if (!key && surface.kind == WmShellSurfaceKind::Taskbar && ShellServiceMediaTaskbarNeedsSubstitute(owner.output, multi)) {
            const auto local = ShellServiceCaptureDetached(owner.output, surface, owner.w, owner.h,
                                                           now, ownerMx, ownerMy);
            append(surface, owner, local, uint8_t(owner.output + 1));
        } else {
            append(surface, owner, key, 0);
        }
    }
    for (uint32_t i = 0; multi && !modal && i < outputs.count; ++i) {
        if (i == owner.output || !outputs.enabled(i)) continue;
        const ShellView view = ShellViewOf(outputs, i);
        const int32_t localMx = int32_t(int64_t(mx) - view.x), localMy = int32_t(int64_t(my) - view.y);
        const bool hidden = WmTaskbarHiddenOn(i);
        if (i == 0 && !hidden && !restartVisible) {
            WmShellSurface dock{WmShellSurfaceKind::Dock, 0, 0, 0, 0, false};
            if (WmDockSurfaceRect(view.w, view.h, &dock.x, &dock.y, &dock.w, &dock.h, &dock.material)) {
                kindMask |= 1u << uint32_t(WmShellSurfaceKind::Dock);
                append(dock, view, ShellServiceCapture(dock, view.w, view.h, now, localMx, localMy), 0);
            }
        }
        if (hidden) continue;
        const uint32_t top = WmDesktopHeight(view.h);
        const WmShellSurface bar{WmShellSurfaceKind::Taskbar, 0, int32_t(top), view.w, view.h - top, true};
        append(bar, view, ShellServiceCaptureDetached(i, bar, view.w, view.h, now, localMx, localMy), uint8_t(i + 1));
    }
    {
        WmShellSurface toast{};
        uint64_t toastKey = 0;
        if (!restartVisible && SnipToastSurface(primary.w, primary.h, toast, &toastKey)) {
            kindMask |= 1u << uint32_t(toast.kind);
            append(toast, primary, toastKey, 0);
        }
    }
    // System notifications (the pending-restart notice among them) are on
    // the shell output, with the taskbar and its popups.
    if (notificationAvailable) {
        bool free = true;
        for (uint32_t i = 0; i < frame.count; ++i) {
            if (frame.views[i].output != owner.output) continue;
            const auto& other = frame.surfaces[i];
            if (int64_t(notification.x) < int64_t(other.x) + other.w &&
                int64_t(other.x) < int64_t(notification.x) + notification.w &&
                int64_t(notification.y) < int64_t(other.y) + other.h &&
                int64_t(other.y) < int64_t(notification.y) + notification.h) free = false;
        }
        if (free) {
            const uint32_t prevCount = frame.count;
            kindMask |= 1u << uint32_t(notification.kind);
            append(notification,owner,ShellServiceCapture(notification,owner.w,owner.h,now,ownerMx,ownerMy),0);
            WmNotificationVisible(frame.count != prevCount);
        }
    }
    if (modal) {
        // One capture (hover from the view under the pointer) drawn in every
        // output's view, each over its scrim bands. Glass blurs the scrim
        // where the backend blurs; otherwise it only dims.
        const ShellView hover = RestartModalPointerView(mx, my);
        const int32_t x=int32_t(int64_t(mx)-hover.x),y=int32_t(int64_t(my)-hover.y);
        const uint64_t key = ShellServiceCapture(restart,restartView.w,restartView.h,now,x,y);
        const bool blur = CompositorGlassActive() && CompositorMaterialBlur() && CompositorBackendBlurActive();
        const uint64_t scrimKey = 0x5343524d00000000ull | (blur ? 2u : 1u);
        kindMask |= 1u << uint32_t(restart.kind);
        // Every prompt first: with more outputs than surface slots the
        // scrim bands are what is dropped.
        for (uint32_t i = 0; i < restartViewCount; ++i)
            append(restart, {restartViews[i].output, restartViews[i].x, restartViews[i].y,
                             restartViews[i].w, restartViews[i].h}, key, 0);
        for (uint32_t i = 0; i < restartViewCount; ++i) {
            const auto& v = restartViews[i];
            const ShellView view{v.output, v.x, v.y, v.w, v.h};
            const ShellView output = multi ? ShellViewOf(outputs, v.output) : ShellView{0, 0, 0, width, height};
            OutputRect bands[4];
            const uint32_t n = RestartScrimBands({output.x, output.y, output.w, output.h},
                {int32_t(int64_t(view.x) + restart.x), int32_t(int64_t(view.y) + restart.y), restart.w, restart.h},
                bands);
            for (uint32_t b = 0; b < n; ++b) {
                const WmShellSurface scrim{WmShellSurfaceKind::RestartScrim,
                    int32_t(int64_t(bands[b].x) - output.x), int32_t(int64_t(bands[b].y) - output.y),
                    bands[b].w, bands[b].h, blur};
                append(scrim, output, scrimKey, 0);
            }
        }
    } else if (restartVisible) {
        kindMask |= 1u << uint32_t(restart.kind);
        append(restart,owner,ShellServiceCapture(restart,owner.w,owner.h,now,ownerMx,ownerMy),0);
    }
    if (agentVisible && pairing.w) {
        const uint64_t key = (uint64_t{1} << 63) ^ DebugPairingPaintKey() ^ WmBackdropStyleVersion();
        append(agent,primary,key,0);
    } else if (agentVisible) {
        const auto hover = WmAgentStatusButton(frame.agent, primary.w, primary.h,
                                              frame.agentMouseX, frame.agentMouseY);
        const uint64_t key = 1u + (frame.agent.revision << 32) + uint64_t(frame.agent.elapsed) * 16 +
                             uint64_t(hover) + (uint64_t(WmDesktopMetrics().percent) << 24) +
                             WmBackdropStyleVersion();
        append(agent, primary, key, 0);
        g_agentStatusPainted = frame.agent;
    }
    if ((kindMask & (1u << uint32_t(WmShellSurfaceKind::Taskbar))) &&
        !(kindMask & (1u << uint32_t(WmShellSurfaceKind::Launcher))) &&
        ShellServiceWarmLauncher(owner.w, owner.h, now))
        kindMask |= 1u << uint32_t(WmShellSurfaceKind::Launcher);
    DesktopDiskSetVisible(diskVisible);
    DesktopStatsSetVisible(statsPanel);
    ShellServiceEndCapture(kindMask);
    SnipNoteShellRects(frame.slots, frame.count);
    return frame;
}

// Draws in the surface's view: pixels and stride address the desktop.
static void DrawShellFrameSurface(const ShellFrame& frame, uint32_t i, uint32_t* pixels, uint32_t stride)
{
    const auto& surface = frame.surfaces[i];
    const ShellView view = frame.views[i];
    if (view.x < 0 || view.y < 0 || uint64_t(view.x) + view.w > frame.width || uint64_t(view.y) + view.h > frame.height)
        return;
    uint32_t* base = pixels + uint64_t(view.y) * stride + uint32_t(view.x);
    if (surface.kind == WmShellSurfaceKind::AgentStatus) {
        if (frame.pairing.panel.w)
            DebugPairingPaint(frame.pairing,WmChromeStyle(),{base,stride,view.w,view.h});
        else WmDrawAgentStatus(frame.agent, base, stride, view.w, view.h, frame.agentMouseX, frame.agentMouseY);
        return;
    }
    if (surface.kind == WmShellSurfaceKind::SnipToast) {
        SnipDrawToast(base, stride, view.w, view.h, frame.agentMouseX, frame.agentMouseY);
        return;
    }
    if (surface.kind == WmShellSurfaceKind::RestartScrim) {
        // Black at 40% over the blurred backdrop, 55% where it only dims.
        const uint32_t dim = surface.material ? 0x66000000u : 0x8c000000u;
        for (uint32_t y = 0; y < surface.h && uint64_t(surface.y) + y < view.h; ++y) {
            uint32_t* row = base + uint64_t(uint32_t(surface.y) + y) * stride + uint32_t(surface.x);
            for (uint32_t x = 0; x < surface.w && uint64_t(surface.x) + x < view.w; ++x) row[x] = dim;
        }
        return;
    }
    if (!(frame.fallbackMask >> i & 1u)) {
        if (frame.detached[i]) ShellServiceDrawDetached(frame.detached[i] - 1u, surface, base, stride, view.w, view.h);
        else ShellServiceDraw(surface, base, stride, view.w, view.h);
        return;
    }
    for (uint32_t y = surface.y; y < view.h; ++y) {
        uint32_t* row = base + uint64_t(y) * stride;
        for (uint32_t x = 0; x < view.w; ++x) row[x] = frame.fallbackColor;
    }
}

// Bump the content generation when the surfaces differ from the last ones
// seen (kind, rectangle or key). Only the compositor thread writes it.
static void OverlayNoteSignature(const DesktopOverlaySurfaceSlot* slots,uint32_t count)
{
    bool same=g_overlaySignatureValid && count==g_overlaySignatureCount;
    for(uint32_t i=0;i<count && same;++i)same=DesktopOverlaySlotEqual(slots[i],g_overlaySignature[i]);
    if(same)return;
    ++g_idleStats.overlayBumps;
    for(uint32_t i=0;i<count;++i)g_overlaySignature[i]=slots[i];
    g_overlaySignatureCount=count;g_overlaySignatureValid=true;
    __atomic_add_fetch(&g_overlayGeneration,1,__ATOMIC_ACQ_REL);
}

// Rasterise changed shell lists into a cached layer. Captures and the local
// compositor keep separate caches because each owns its own pixel buffer.
static DesktopOverlaySurfacePlan RasterShellLayer(uint32_t* pixels, uint32_t stride,
        const ShellFrame& frame, DesktopOverlaySurfaceCache& cache, bool local)
{
    const uint32_t width = frame.width, height = frame.height, count = frame.count;
    const auto plan = DesktopOverlayPlanSurfaces(cache, frame.slots, count);
    if (plan.wipe) __builtin_memset(pixels, 0, uint64_t(stride) * height * 4);
    for (uint32_t i = 0; i < plan.clearCount; ++i)
        OverlayZeroRect(pixels, stride, width, height, plan.clears[i]);
    for (uint32_t i = 0; i < count; ++i) {
        if (!(plan.draw >> i & 1u)) {
            if (!local) ++g_idleStats.overlaySurfaceKeeps;
            continue;
        }
        // Desktop coordinates: the slot (with one output, the surface itself).
        const auto& placed = frame.slots[i].rect;
        const auto& own = frame.surfaces[i];
        struct SurfaceRect { int32_t x, y; uint32_t w, h; };
        const SurfaceRect s{placed.x, placed.y, placed.width, placed.height};
        DrawShellFrameSurface(frame, i, pixels, stride);
        const auto& record = frame.records[i];
        const ChromeAlphaRect rect{s.x, s.y, s.w, s.h};
        if (own.kind == WmShellSurfaceKind::RestartScrim) {
            // Translucent as drawn: neither material alpha nor opaque.
        } else if (record.material == BROOK_DESKTOP_MATERIAL_GLASS) {
            ChromeFillAlpha(pixels, stride, width, height, rect, CompositorMaterialOpacity());
            const unsigned radius = record.radii[0];
            for (unsigned row = 0; row < radius; ++row) {
                const int inset = ChromeCornerInset(radius, row);
                const int ys[] = {s.y + int(row), s.y + int(s.h - 1 - row)};
                for (int y : ys) {
                    OverlayZeroRect(pixels, stride, width, height, {s.x, y, uint32_t(inset), 1});
                    OverlayZeroRect(pixels, stride, width, height, {s.x + int(s.w) - inset, y, uint32_t(inset), 1});
                }
            }
        } else ChromeMarkOpaque(pixels, stride, width, height, rect);
        if (!local) ++g_idleStats.overlaySurfaceDraws;
    }
    DesktopOverlayCommitSurfaces(cache, frame.slots, count);
    return plan;
}

static uint32_t RenderDesktopOverlay(uint32_t* pixels, const ShellFrame& frame,
                                     DesktopOverlayRect* rects, uint64_t* keys,
                                     BrookDesktopOverlaySurfaces& records, uint32_t& opaqueMask)
{
    opaqueMask = 0;
    records = {};
    static_assert(WM_SHELL_SURFACE_LIMIT <= BROOK_DESKTOP_OVERLAY_MAX_SURFACES);
    RasterShellLayer(pixels, frame.width, frame, g_overlaySurfaceCache, false);
    for (uint32_t i = 0; i < frame.count; ++i) {
        const auto& record = frame.records[i];
        if (record.flags & BROOK_DESKTOP_SURFACE_OPAQUE) opaqueMask |= 1u << i;
        rects[i] = frame.slots[i].rect;
        keys[i] = frame.slots[i].key;
        records.surfaces[records.count++] = record;
    }
    ++g_idleStats.overlayRenders;
    OverlayNoteSignature(frame.slots, frame.count);
    return frame.count;
}

static void NoteOverlayQuery()
{
    const uint64_t now=ApicTickCount();
    const uint64_t previous=__atomic_exchange_n(&g_overlayQueryTick,now?now:1,__ATOMIC_ACQ_REL);
    if(!previous || now<previous || now-previous>OVERLAY_SUBSCRIPTION_MS)CompositorWake();
}

uint64_t CompositorOverlayGeneration()
{
    NoteOverlayQuery();
    return __atomic_load_n(&g_overlayGeneration,__ATOMIC_ACQUIRE);
}

static bool DesktopOverlaySizeAllowed(uint32_t width,uint32_t height)
{
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    return BrookGpuNvGlassFrameFits(width,height);
#else
    return width && height && width<=4096 && height<=2160;
#endif
}

// Renderer polling compares the same surface keys used to rasterise. A
// publication wakes the compositor, so a subscriber sees it this frame.
static void CheckDesktopOverlay(uint64_t now, const ShellFrame& frame)
{
    const uint64_t queried=__atomic_load_n(&g_overlayQueryTick,__ATOMIC_ACQUIRE);
    if (!queried || now < queried || now - queried > OVERLAY_SUBSCRIPTION_MS ||
        !DesktopOverlaySizeAllowed(frame.width,frame.height)) return;
    ++g_idleStats.overlayKeyChecks;
    OverlayNoteSignature(frame.slots, frame.count);
}

// The compositor-thread copy of the pointer image used by op 8; positions are
// read live by the caller. Serial changes whenever the image changes.
static SpinLock g_overlayCursorLock;
static CursorFrame g_overlayCursorImage;
static uint64_t g_overlayCursorSerial;
static bool g_overlayCursorVisible;
static void PublishOverlayCursor(uint64_t now,bool visible)
{
    const uint64_t queried=__atomic_load_n(&g_overlayQueryTick,__ATOMIC_ACQUIRE);
    if(!queried || now<queried || now-queried>OVERLAY_SUBSCRIPTION_MS)return;
    SpinLockAcquire(&g_overlayCursorLock);
    g_overlayCursorVisible=visible;
    if(!g_overlayCursorSerial || !CursorFramesEqual(g_overlayCursorImage,g_cursorFrame)){
        g_overlayCursorImage=g_cursorFrame;++g_overlayCursorSerial;
    }
    SpinLockRelease(&g_overlayCursorLock);
}

template<class Recorder, uint32_t Side>
static void ReadOverlayCursor(Recorder& out, uint64_t knownSerial, CursorMotionBatch* timing)
{
    NoteOverlayQuery();
    int32_t mx=0,my=0;MouseGetPositionTimed(&mx,&my,timing);
    SpinLockAcquire(&g_overlayCursorLock);
    const CursorFrame& image=g_overlayCursorImage;
    const uint32_t largest=image.width>image.height?image.width:image.height;
    const uint32_t denominator=largest>Side?largest:Side;
    const uint32_t w=(image.width*Side+denominator-1)/denominator;
    const uint32_t h=(image.height*Side+denominator-1)/denominator;
    out.visible=g_overlayCursorSerial && g_overlayCursorVisible && w && h;
    out.width=w;out.height=h;out.stride=Side;
    out.x=int32_t(int64_t(mx)-int64_t(image.hotX)*Side/denominator);
    out.y=int32_t(int64_t(my)-int64_t(image.hotY)*Side/denominator);
    out.serial=g_overlayCursorSerial;
    if(knownSerial!=g_overlayCursorSerial) {
        if constexpr (Side==CursorFrameCapacity) {
            __builtin_memcpy(out.pixels,image.pixels,sizeof(out.pixels));
        } else {
            // Older renderers' smaller records: the frame is scaled down to
            // fit when it is larger (the locator ring at large sizes).
            memset(out.pixels,0,sizeof(out.pixels));
            for(uint32_t row=0;row<h;++row)
                for(uint32_t col=0;col<w;++col)
                    out.pixels[row*Side+col]=image.pixels[(row*denominator/Side)*CursorFrameCapacity+col*denominator/Side];
        }
    }
    SpinLockRelease(&g_overlayCursorLock);
}

void CompositorOverlayCursor(BrookDesktopOverlayCursor& out,uint64_t knownSerial,CursorMotionBatch* timing)
{
    ReadOverlayCursor<BrookDesktopOverlayCursor,BROOK_DESKTOP_CURSOR_MAX>(out,knownSerial,timing);
}

void CompositorOverlayCursor(BrookDesktopOverlayCursorLarge& out,uint64_t knownSerial,CursorMotionBatch* timing)
{
    static_assert(CursorCapacity==BROOK_DESKTOP_CURSOR_LARGE_MAX);
    ReadOverlayCursor<BrookDesktopOverlayCursorLarge,BROOK_DESKTOP_CURSOR_LARGE_MAX>(out,knownSerial,timing);
}

void CompositorOverlayCursor(BrookDesktopOverlayCursorFrame& out,uint64_t knownSerial,CursorMotionBatch* timing)
{
    static_assert(CursorFrameCapacity==BROOK_DESKTOP_CURSOR_FRAME_MAX);
    ReadOverlayCursor<BrookDesktopOverlayCursorFrame,BROOK_DESKTOP_CURSOR_FRAME_MAX>(out,knownSerial,timing);
}

// Runs only on the compositor thread, so taskbar/launcher state is sampled at
// the same frame boundary as ordinary software rendering. The debug-frame
// lease prevents replacement while a client copies its pixels.
static void CaptureDesktopOverlay(const ShellFrame& frame,uint64_t now,int32_t mouseX,int32_t mouseY,bool cursorVisible)
{
    Process* waiter=nullptr;
    {
    CompositorMutexGuard capture(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if(g_debugFrame.state!=DebugFrameState::Pending || !g_debugFrameOverlay)return;
    g_debugFrame.state=DebugFrameState::Failed;
    waiter=g_debugFrameWaiter;g_debugFrameWaiter=nullptr;
    [&]{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const uint32_t width=g_deskWidth,height=g_deskHeight;
    if(!g_physFb || !DesktopOverlaySizeAllowed(width,height) ||
       width != frame.width || height != frame.height)return;
    uint32_t* pixels=OverlayBufferPrepare(width,height);if(!pixels)return;
    DesktopOverlayRect rects[WM_SHELL_SURFACE_LIMIT + 1]{};
    uint64_t keys[WM_SHELL_SURFACE_LIMIT + 1]{};
    // RenderDesktopOverlay sets alpha 255 across every opaque surface
    // rectangle it returns; glass surfaces (only for a renderer that can
    // blur) and a composited pointer rectangle appended below are not.
    uint32_t opaqueRects=0;
    uint32_t rectCount=RenderDesktopOverlay(pixels,frame,rects,keys,g_debugOverlaySurfaces,opaqueRects);
    if(cursorVisible && g_debugFrameOverlayCursor){
        const int64_t left=int64_t(mouseX)-g_cursorFrame.hotX,top=int64_t(mouseY)-g_cursorFrame.hotY;
        // Clamp before narrowing so even an invalid off-screen input cannot
        // wrap into a spurious region.
        const int64_t clippedLeft=left<0?0:left,clippedTop=top<0?0:top;
        const int64_t cursorRight=left+(g_cursorFrame.width<CURSOR_FRAME_MAX?g_cursorFrame.width:CURSOR_FRAME_MAX);
        const int64_t cursorBottom=top+(g_cursorFrame.height<CURSOR_FRAME_MAX?g_cursorFrame.height:CURSOR_FRAME_MAX);
        if(clippedLeft<int64_t(width) && clippedTop<int64_t(height) && cursorRight>clippedLeft && cursorBottom>clippedTop){
            const int64_t right=cursorRight>width?width:cursorRight,bottom=cursorBottom>height?height:cursorBottom;
            keys[rectCount]=0; // unkeyed: its bands hash their pixels
            rects[rectCount++]={int32_t(clippedLeft),int32_t(clippedTop),uint32_t(right-clippedLeft),uint32_t(bottom-clippedTop)};
            // The pointer is blended over the cached surfaces: clear it and
            // redraw what lies under it next time.
            DesktopOverlayAddForeign(g_overlaySurfaceCache,rects[rectCount-1]);
        }
        for(uint32_t row=0;row<g_cursorFrame.height && row<CURSOR_FRAME_MAX;++row){
            const int64_t py=top+row;if(py<0 || py>=height)continue;
            for(uint32_t col=0;col<g_cursorFrame.width && col<CURSOR_FRAME_MAX;++col){
                const int64_t px=left+col;if(px<0 || px>=width)continue;
                const uint32_t src=g_cursorFrame.pixels[row*CURSOR_FRAME_MAX+col],a=src>>24;
                if(!a)continue;
                auto& dst=pixels[uint64_t(py)*width+px];
                if(a==255 || !(dst>>24)){dst=src;continue;}
                const uint32_t inv=255-a;
                const uint32_t r=(((src>>16)&255)*a+((dst>>16)&255)*inv)/255;
                const uint32_t g=(((src>>8)&255)*a+((dst>>8)&255)*inv)/255;
                const uint32_t b=((src&255)*a+(dst&255)*inv)/255;
                dst=0xff000000u|(r<<16)|(g<<8)|b;
            }
        }
    }
    // The legacy overlay capture has a fixed band budget: at most four
    // rectangles (seven bands). Merge the pair whose bounding box adds the
    // least area (the cursor with its nearest surface, or the dock with a
    // neighbour while five shell surfaces show), carrying along the
    // transparent space between them. Merged rectangles are unkeyed.
    constexpr uint32_t bandRects = 4;
    while (rectCount > bandRects) {
        uint64_t bestCost = ~uint64_t(0);
        unsigned bestI = 0, bestJ = 1;
        DesktopOverlayRect best{};
        for (unsigned a = 0; a < rectCount; ++a)
            for (unsigned b = a + 1; b < rectCount; ++b) {
                const auto r = rects[a], q = rects[b];
                const int x = r.x < q.x ? r.x : q.x, y = r.y < q.y ? r.y : q.y;
                const int right = r.x + int(r.width) > q.x + int(q.width) ? r.x + int(r.width) : q.x + int(q.width);
                const int bottom = r.y + int(r.height) > q.y + int(q.height) ? r.y + int(r.height) : q.y + int(q.height);
                const uint64_t area = uint64_t(uint32_t(right - x)) * uint32_t(bottom - y);
                const uint64_t parts = uint64_t(r.width) * r.height + uint64_t(q.width) * q.height;
                const uint64_t cost = area > parts ? area - parts : 0;
                if (cost < bestCost) {
                    bestCost = cost; bestI = a; bestJ = b;
                    best = {x, y, uint32_t(right - x), uint32_t(bottom - y)};
                }
            }
        rects[bestI] = best;
        keys[bestI] = 0;
        opaqueRects &= ~(1u << bestI);
        for (unsigned k = bestJ; k + 1 < rectCount; ++k) { rects[k] = rects[k + 1]; keys[k] = keys[k + 1]; }
        const uint32_t low = opaqueRects & ((1u << bestJ) - 1u), high = opaqueRects >> (bestJ + 1);
        opaqueRects = low | (high << bestJ);
        --rectCount;
    }
    if(!DesktopOverlayMakeBands(width,height,rects,rectCount,g_debugOverlayBands,opaqueRects))return;
    DesktopOverlayKeyBandsFromRects(pixels,width,height,g_debugOverlayBands,rects,keys,rectCount);
    g_debugFrame.width=width;g_debugFrame.height=height;g_debugFrame.stride=width;
    g_debugFrame.address=g_debugFrameBuffer.raw();g_debugFrame.tick=now;
    g_debugFrame.epoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);
    g_debugFrame.overlayGeneration=__atomic_load_n(&g_overlayGeneration,__ATOMIC_ACQUIRE);
    g_debugFrameDeadline=now+DEBUG_FRAME_LEASE_MS;g_debugFrame.state=DebugFrameState::Ready;
    }();
    }
    if(waiter){SchedulerUnblock(waiter);ProcessUnref(waiter);}
}

// WM-mode compositor loop: wallpaper → windows (z-ordered) → chrome → cursor.
static void CompositorInputWM();
static bool CompositorWmGestureActive();

#if !defined(BROOK_HOST_TEST)
static uint64_t desktopTraceCycle;
static void TraceDesktopCycle(FrameGpuStage stage,uint64_t tick)
{
    if(ProfilerFrameTraceActive())
        ProfilerTraceGpu(ProcessCurrent()->pid,stage,desktopTraceCycle,tick);
}
#endif
// ---- D3 frame cost (stutter with windows open). A window move, resize, raise, focus or
// decoration change used to request a full scene repaint (CompositorMarkDirty): the
// wallpaper and every window over the whole 7680x2160 desktop, then full copies on both
// heads. Window-state changes now call CompositorMarkSceneChanged; the loop diffs a
// per-window snapshot (geometry and everything the chrome draws from) against the last
// composed frame and repaints only the old and new rectangles of the windows that changed
// (the CPU partial path: wallpaper under the region, then every intersecting layer).
// Global state (desktop size, scale metrics, material, wallpaper, backdrop) changing, or a
// scene request the diff cannot explain, still repaints fully. Shell-surface moves and
// caption-hover changes are localised the same way.
static volatile bool g_sceneChanged=false;
uint64_t CompositorSceneRevision()
{
    return __atomic_load_n(&g_captureSceneRevision, __ATOMIC_ACQUIRE) & ~BROOK_DESKTOP_BODY_PRESENT;
}
void CompositorMarkSceneChanged()
{
    __atomic_add_fetch(&g_captureSceneRevision, 1, __ATOMIC_RELEASE);
    if(!WmIsActive()){CompositorMarkDirty();return;}
    __atomic_store_n(&g_sceneChanged,true,__ATOMIC_RELEASE);
}
struct SceneWindowSnap{bool live;DamageRect rect;uint64_t hash;};
static SceneWindowSnap g_sceneSnap[WM_MAX_WINDOWS]{};
static uint64_t g_sceneGlobal=0;
static bool g_sceneSnapValid=false;
static inline uint64_t SceneMix(uint64_t h,uint64_t v){return (h^v)*0x100000001b3ull+(h>>29);}
static uint64_t SceneMixText(uint64_t h,const char* t,uint32_t cap){for(uint32_t i=0;i<cap&&t[i];++i)h=SceneMix(h,uint8_t(t[i]));return h;}
static uint64_t WindowSceneHash(const Window& w)
{
    uint64_t h=0xcbf29ce484222325ull;
    h=SceneMix(h,reinterpret_cast<uintptr_t>(w.proc));h=SceneMix(h,w.creationIdentity);
    h=SceneMix(h,reinterpret_cast<uintptr_t>(w.metrics));
    h=SceneMix(h,uint64_t(uint16_t(w.x))|uint64_t(uint16_t(w.y))<<16|uint64_t(w.clientW)<<32|uint64_t(w.clientH)<<48);
    h=SceneMix(h,w.zOrder);h=SceneMix(h,uint64_t(w.upscale)|uint64_t(w.opacity)<<8|uint64_t(w.blurRadius)<<16|uint64_t(w.state)<<24);
    h=SceneMix(h,uint64_t(w.focused)|uint64_t(w.noChrome)<<1|uint64_t(w.captionOverlay)<<2|uint64_t(w.fullscreen)<<3|
                 uint64_t(w.docked)<<4|uint64_t(w.focusable)<<5);
    h=SceneMix(h,uint64_t(w.captionInsetRight)|uint64_t(w.captionInsetTop)<<16|uint64_t(w.captionHeight)<<32);
    h=SceneMix(h,w.captionStyle);h=SceneMix(h,w.captionStripRevision);
    h=SceneMix(h,w.glassBodyFlags);
    h=SceneMixText(h,w.title,sizeof(w.title));h=SceneMixText(h,w.webAppTitle,sizeof(w.webAppTitle));
    return h;
}
// Diffs the windows against the last composed frame, adding the old and new outer rects of
// every changed window to `out`. Returns false when global state changed (or there is no
// snapshot yet): the caller repaints fully.
static bool SceneDiffWindows(DamageRects& out,uint32_t& changed)
{
    uint64_t g=0x84222325cbf29ce4ull;
    g=SceneMix(g,uint64_t(g_deskWidth)|uint64_t(g_deskHeight)<<32);g=SceneMix(g,reinterpret_cast<uintptr_t>(&WmDesktopMetrics()));
    g=SceneMix(g,uint64_t(__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE)));g=SceneMix(g,reinterpret_cast<uintptr_t>(g_wallpaper));
    g=SceneMix(g,uint64_t(g_wallpaperWidth)|uint64_t(g_wallpaperHeight)<<32);g=SceneMix(g,g_backdropGeneration);
    g=SceneMix(g,WmBackdropStyleVersion());g=SceneMix(g,g_deskOutputCount);
    const bool same=g_sceneSnapValid && g==g_sceneGlobal;
    changed=0;
    for(uint32_t i=0;i<WM_MAX_WINDOWS;++i){
        const Window* w=WmGetWindow(int(i));
        SceneWindowSnap now{};
        if(w && w->visible && !w->minimized){
            now.live=true;now.hash=WindowSceneHash(*w);
            const SceneRect r=SceneRect{w->x,w->y,int64_t(w->x)+w->outerWidth(),int64_t(w->y)+w->outerHeight()}.clipped(g_deskWidth,g_deskHeight);
            now.rect={int32_t(r.left),int32_t(r.top),int32_t(r.right),int32_t(r.bottom)};
        }
        SceneWindowSnap& was=g_sceneSnap[i];
        if(now.live!=was.live || now.hash!=was.hash || !(now.rect==was.rect)){
            ++changed;
            if(was.live)out.Add(was.rect);
            if(now.live)out.Add(now.rect);
        }
        was=now;
    }
    g_sceneGlobal=g;g_sceneSnapValid=true;
    return same;
}
// Localised shell-surface geometry changes, collected by the shell diff for this frame.
static DamageRects g_shellSceneDamage{};
static CompositorFrameStats g_frameStats{};
static uint64_t FrameNowNs(){return TscClockAvailable()?TscClockReadNs():ApicTickCount()*1000000ull;}
static inline void FrameHist(uint32_t (&h)[6],uint64_t us){++h[us<2000?0:us<4000?1:us<8000?2:us<12000?3:us<17000?4:5];}
static void NoteFrameDamage(const DamageRects& d,bool full,bool all)
{
    auto& f=g_frameStats;++f.flips;f.damagePixels+=d.full?uint64_t(g_deskWidth)*g_deskHeight:d.Pixels();
    if(full)++f.fullFlips;else if(all)++f.allMarks;
}
CompositorFrameStats CompositorReadFrameStats(bool reset)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const auto s=g_frameStats;if(reset)g_frameStats={};return s;
}

// Drag probe (bridge `nv-disp driver desktop drag <slot> on|off`): moves window `slot`
// 12 px per compositor frame back and forth over 480 px through the WM move path, like
// a title-bar drag, for frame-cost measurements without input injection.
static int g_dragProbeSlot=-1;
static int16_t g_dragProbeX=0,g_dragProbeY=0;static uint32_t g_dragProbeFrame=0;
bool CompositorSetDragProbe(int slot,bool on)
{
    const int was=__atomic_load_n(&g_dragProbeSlot,__ATOMIC_ACQUIRE);
    if(was>=0){WmMoveWindow(was,g_dragProbeX,g_dragProbeY);__atomic_store_n(&g_dragProbeSlot,-1,__ATOMIC_RELEASE);}
    if(!on)return true;
    const Window* w=WmGetWindow(slot);
    if(!w || w->state==WindowState::Maximized)return false;
    g_dragProbeX=w->x;g_dragProbeY=w->y;g_dragProbeFrame=0;
    __atomic_store_n(&g_dragProbeSlot,slot,__ATOMIC_RELEASE);CompositorWake();
    return true;
}
static void DragProbeStep()
{
    const int slot=__atomic_load_n(&g_dragProbeSlot,__ATOMIC_ACQUIRE);
    if(slot<0)return;
    const uint32_t k=g_dragProbeFrame++%80;   // 40 steps out, 40 back
    const int off=int(k<40?k:80-k)*12;
    WmMoveWindow(slot,int16_t(g_dragProbeX+off),g_dragProbeY);
}

// Zero-copy step 2: the topmost window with an NVK layer that can be shown directly: 1:1,
// opaque, the layer the size of its client area, inside head 0, and nothing drawn over its
// client area (no higher window, shell surface, caption overlay or software cursor).
static CompositorDirect PickDirectWindow(const int* sorted,uint32_t wcount,const ShellFrame& shell,int32_t mx,int32_t my)
{
    const SceneRect head{0,0,int64_t(g_physFbWidth),int64_t(g_physFbHeight)};
    SceneRect cursor{};
    if (MouseIsAvailable()) {
        const int64_t cx=int64_t(mx)-g_cursorFrame.hotX,cy=int64_t(my)-g_cursorFrame.hotY;
        cursor=SceneRect{cx,cy,cx+g_cursorFrame.width,cy+g_cursorFrame.height};
    }
    for (int32_t i=int32_t(wcount)-1;i>=0;--i) {
        Window* w=WmGetWindow(sorted[i]);
        if (!w || !w->proc || !w->visible || w->minimized) continue;
        NvLayer layer{};
        if (!w->vfb || !NvLayerGet(uint32_t(sorted[i]),w->creationIdentity,&layer,false)) continue;
        if ((w->upscale!=1 && w->upscale!=0) || w->opacity!=255 || w->captionOverlay || w->captureExcluded ||
            layer.w!=w->clientW || layer.h!=w->clientH) continue;
        const SceneRect hole{w->clientX(),w->clientY(),int64_t(w->clientX())+w->clientW,int64_t(w->clientY())+w->clientH};
        if (hole.empty() || !head.covers(hole) || hole.right>g_deskWidth || hole.bottom>g_deskHeight) continue;
        if (hole.intersects(cursor)) continue;
        bool covered=false;
        for (uint32_t j=uint32_t(i)+1;j<wcount && !covered;++j) {
            const Window* h=WmGetWindow(sorted[j]);
            if (!h || !h->proc || !h->visible || h->minimized) continue;
            covered=hole.intersects(SceneRect{h->x,h->y,int64_t(h->x)+h->outerWidth(),int64_t(h->y)+h->outerHeight()});
        }
        for (uint32_t k=0;k<shell.count && !covered;++k) {
            const auto& r=shell.slots[k].rect;
            covered=hole.intersects(SceneRect{r.x,r.y,int64_t(r.x)+r.width,int64_t(r.y)+r.height});
        }
        if (covered) continue;
        return CompositorDirect{true,uint32_t(sorted[i]),w->creationIdentity,hole};
    }
    return CompositorDirect{};
}

static void CompositorLoopWM(bool& clientFrame, uint64_t& captureScene)
{
    // Apply movement/focus/resize before rendering either chrome or content.
    // GPU composition later samples chrome using the current window geometry.
    // Retire tray input ownership before the input loop can route through an
    // open menu left by an exited tray service.
    ShellServiceBeginFrame(ApicTickCount());
    CompositorInputWM();
    if (SessionLocked()) return;
    DragProbeStep();
    // Consume a worker-built launcher only after clicks against the old frame
    // are handled. One snapshot then serves geometry, render and GPU compose.
    const bool scaleChanged=!CompositorWmGestureActive() && WmApplyScalePending();
    if (WmLauncherApplyPending() || scaleChanged) {
        CompositorMarkDirty();
    }
    DebugUiPoll();
    // Reap terminated owners regardless of visibility/minimization. A terminal
    // holds its child alive until cleanup; rendering only visible windows left
    // minimized terminals retaining their process/pipe references indefinitely.
    for(uint32_t n=0;n<WM_MAX_WINDOWS;++n) {
        Process* owner=WmReferenceTerminatedOwner();
        if(!owner)break;
        TerminalCloseForProcess(owner);
        WmDestroyWindowForProcess(owner);
        CompositorUnregisterProcess(owner);
        ProcessUnref(owner);
    }
    uint64_t now = ApicTickCount();
    // The taskbar (drawn every pass, like the clock) reads only this cache.
    WmNetworkIndicatorRefresh(now);
    WmAgentIndicatorRefresh(now);
    WmVolumeIndicatorRefresh();
    WmVolumeFeedbackTick(now);
    int32_t chromeMx = 0, chromeMy = 0;
    MouseGetPosition(&chromeMx, &chromeMy);
    const ShellFrame shell = CaptureShellFrame(g_deskWidth, g_deskHeight, now, chromeMx, chromeMy);
    // Software composition needs a full scene repaint when a shell surface
    // moves or disappears, revealing pixels beneath the old rectangle.
    {
        static DesktopOverlaySurfaceCache shown;
        bool changed = shell.count != shown.count;
        for (uint32_t i = 0; i < shell.count && !changed; ++i) {
            auto previous = shown.slots[i];
            previous.key = shell.slots[i].key;
            changed = !DesktopOverlaySlotEqual(shell.slots[i], previous);
        }
        if (changed) {
            // The pixels under the old and new rectangles need the scene again (D3: only
            // those, not a full repaint).
            for (uint32_t i = 0; i < shown.count; ++i) {
                const auto& r = shown.slots[i].rect;
                g_shellSceneDamage.Add({r.x, r.y, int32_t(r.x + r.width), int32_t(r.y + r.height)});
            }
            for (uint32_t i = 0; i < shell.count; ++i) {
                const auto& r = shell.slots[i].rect;
                g_shellSceneDamage.Add({r.x, r.y, int32_t(r.x + r.width), int32_t(r.y + r.height)});
            }
            ++g_frameStats.shellLocalized;
            DesktopOverlayCommitSurfaces(shown, shell.slots, shell.count);
        }
    }
    // A renderer holding the present lease owns the screen: the back buffer is
    // not scanned out, so the periodic forced CPU repaint and CPU-path overlay
    // drawing are skipped. Expiry or release forces a full repaint first.
    bool rendererLeased=false;
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
    uint64_t cursorLeaseOwner=0;
#endif
    if(!CompositorGpuActive()){
        CompositorMutexGuard lease(&g_scanoutMappingLock);
        rendererLeased=g_presentLease.Active(now) || g_gopWriter;
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
        if(g_presentLease.Active(now) && !g_gopWriter)cursorLeaseOwner=g_presentLease.owner;
#endif
    }
    if(rendererLeased)++g_idleStats.leaseActiveLoops;
    g_backBufferOverlayOmitted=rendererLeased;
    // Stage 1.4: while a renderer holds the lease nothing scans the back
    // buffer out, so windows, their chrome and the wallpaper are not
    // rasterised into it either (the renderer captures them itself). The
    // first loop without the lease repaints everything once (Ian accepted
    // the one-off ~15 ms at 3200x1800).
    static bool cpuSceneStale=false;
    const bool skipCpuScene=rendererLeased && !CompositorGpuActive();
    bool sceneRepair=false;
    if(skipCpuScene){cpuSceneStale=true;++g_idleStats.cpuSceneSkips;}
    else if(cpuSceneStale){cpuSceneStale=false;sceneRepair=true;}
    // A flip presenter owns private buffers nothing else writes: no periodic full repaint.
    bool forceAll = !CompositorGpuActive() && !rendererLeased &&
                    (sceneRepair || (!g_primaryPresenter && now - g_lastForceBlitTick >= FORCE_BLIT_INTERVAL_MS));
    if (forceAll) g_lastForceBlitTick = now;

    // Determine if we need a full scene repaint (wallpaper + all windows)
    // or can get away with only re-blitting windows whose VFB content changed.
    const bool requested = __atomic_exchange_n(&g_needsFullRepaint, false, __ATOMIC_ACQ_REL);
    const bool sceneRequested = __atomic_exchange_n(&g_sceneChanged, false, __ATOMIC_ACQ_REL);
    DamageRects sceneDamage = g_shellSceneDamage;
    g_shellSceneDamage = DamageRects{};
    uint32_t windowsChanged = 0;
    const bool sceneGlobalSame = SceneDiffWindows(sceneDamage, windowsChanged);
    const bool canLocalise = !CompositorGpuActive() && !skipCpuScene;
    // Capture from one freshly composed CPU frame. Repainting prevents stale
    // protected footprints surviving a move, hide, or slot reuse.
    if (WmCaptureProtectionEpoch() && canLocalise) {
        CompositorMutexGuard capture(&g_debugFrameLock);
        if (g_debugFrame.state == DebugFrameState::Pending && !g_debugFrameOverlay && !g_debugFrameWindowFill)
            captureScene = __atomic_load_n(&g_captureSceneRevision, __ATOMIC_ACQUIRE);
    }
    bool fullRepaint = forceAll || requested || captureScene;
    if (forceAll) ++g_frameStats.fullForce;
    else if (requested) ++g_frameStats.fullRequested;
    else if (!sceneGlobalSame) { fullRepaint = true; ++g_frameStats.fullGlobal; }
    else if (!canLocalise && (sceneRequested || !sceneDamage.empty())) { fullRepaint = true; ++g_frameStats.fullGpu; }
    else if (sceneRequested && !windowsChanged && sceneDamage.empty()) { fullRepaint = true; ++g_frameStats.sceneUnexplained; }
    else if (windowsChanged) ++g_frameStats.sceneLocalized;

    // Caption-button hover: when the pointer moves onto/off a titlebar button (or
    // to a different button/window), the chrome must be redrawn so the hovered
    // button shows its hover colour. Detect a change in the hovered (window,zone)
    // signature and force a full repaint for this frame. Hover changes are rare,
    // so the extra repaint is cheap.
    {
        int32_t hmx = 0, hmy = 0;
        MouseGetPosition(&hmx, &hmy);
        WmHitResult hh = WmHitTest(hmx, hmy);
        bool overButton = (hh.zone == WmHitZone::CloseButton ||
                           hh.zone == WmHitZone::MaximizeButton ||
                           hh.zone == WmHitZone::MinimizeButton ||
                           hh.zone == WmHitZone::DockButton);
        // Signature: window index + zone when over a button, else a sentinel.
        uint32_t sig = overButton
            ? ((static_cast<uint32_t>(hh.windowIndex) << 8) | static_cast<uint32_t>(hh.zone))
            : 0xFFFFFFFFu;
        if (sig != g_lastHoverSig)
        {
            // Repaint the windows whose caption buttons change (old and new), not the scene.
            const uint32_t before = g_lastHoverSig;
            g_lastHoverSig = sig;
            bool localised = canLocalise;
            const uint32_t sigs[2] = {before, sig};
            for (const uint32_t v : sigs) {
                if (v == 0xFFFFFFFFu) continue;
                const Window* hw = WmGetWindow(int(v >> 8));
                if (!hw) continue;
                const SceneRect r = SceneRect{hw->x, hw->y, int64_t(hw->x) + hw->outerWidth(),
                                              int64_t(hw->y) + hw->outerHeight()}.clipped(g_deskWidth, g_deskHeight);
                sceneDamage.Add({int32_t(r.left), int32_t(r.top), int32_t(r.right), int32_t(r.bottom)});
            }
            if (localised) ++g_frameStats.hoverLocalized;
            else { fullRepaint = true; ++g_frameStats.fullHover; }
        }
    }

    // GPU path: per-window chrome is composited from a separate alpha layer
    // (g_chromeBuffer) rather than baked into the opaque base desktop, so chrome
    // can honour per-window opacity. Clear the layer on a full repaint (mirrors
    // the wallpaper redraw of g_backBuffer) so stale chrome from moved/closed
    // windows does not linger.
    const bool hadChromeLayer = g_chromeBuffer != nullptr;
    const bool drawChromeLayer = CompositorGpuActive() && EnsureChromeBuffer();
    if (drawChromeLayer && !hadChromeLayer) fullRepaint = true;
    if (drawChromeLayer && fullRepaint){
        __builtin_memset(g_chromeBuffer, 0,
                         static_cast<uint64_t>(g_backBufStride) * g_deskHeight * 4);
        g_chromeTexNeedsFull=true;
    }


    // 1. Draw wallpaper only when the scene structure changed
    if (fullRepaint && !skipCpuScene)
        BlitWallpaper();

    // 2. Get windows in z-order (back to front) and blit their VFBs
    int sorted[WM_MAX_WINDOWS];
    uint32_t wcount = WmGetZOrder(sorted, WM_MAX_WINDOWS);

    WmObserveDesktopTick(now);
#if !defined(BROOK_HOST_TEST)
    TraceDesktopCycle(FrameDesktopCadence,now);
#endif
    {   // Zero-copy step 2: choose the direct window. Leaving (or moving) a hole redraws its old
        // rectangle from the scene; the presenter rewrites it in every buffer (nv_disp_hole.h).
        CompositorDirect direct{};
        const auto* presenter=g_primaryPresenter;
        if (presenter && presenter->setHole && presenter->directAvailable && !CompositorGpuActive() &&
            !skipCpuScene && !rendererLeased && !CompositorPacingProbe() && presenter->directAvailable())
            direct=PickDirectWindow(sorted,wcount,shell,chromeMx,chromeMy);
        const auto& was=g_direct;
        const bool same=direct.on==was.on && (!direct.on || (direct.slot==was.slot && direct.identity==was.identity &&
            direct.hole.left==was.hole.left && direct.hole.top==was.hole.top && direct.hole.right==was.hole.right &&
            direct.hole.bottom==was.hole.bottom));
        if (!same) {
            ++g_directTransitions;
            if (was.on) {
                sceneDamage.Add({int32_t(was.hole.left),int32_t(was.hole.top),int32_t(was.hole.right),int32_t(was.hole.bottom)});
                MarkDirtyRect(was.hole.left,was.hole.top,was.hole.right,was.hole.bottom);
            }
            if (direct.on) MarkDirtyRect(direct.hole.left,direct.hole.top,direct.hole.right,direct.hole.bottom);
        }
        g_direct=direct;
        if (direct.on) ++g_directFrames;
    }
    SceneRect cpuDamage;
    const bool cpuPartial=!CompositorGpuActive() && !fullRepaint && !skipCpuScene;
    // Partial repaint: which layers must be redrawn whole (expand) and which can be
    // redrawn clipped to the region (a CSD client surface; its caption overlay joins
    // whole when reached). Clipped layers keep a maximised client from making every
    // move over it re-blit 31 MB (live f87b5864: 9-12 ms compose).
    bool layerExpand[WM_MAX_WINDOWS]{};
    SceneRect layerOverlay[WM_MAX_WINDOWS]{};
    if(cpuPartial) {
        SceneRect layers[WM_MAX_WINDOWS]{};
        for(uint32_t i=0;i<wcount;++i) {
            Window* w=WmGetWindow(sorted[i]);
            if(!w || !w->proc || !w->visible || w->minimized)continue;
            layers[i]=SceneRect{w->x,w->y,static_cast<int64_t>(w->x)+w->outerWidth(),
                                      static_cast<int64_t>(w->y)+w->outerHeight()}.clipped(g_deskWidth,g_deskHeight);
            const bool windowBuffer=__atomic_load_n(&w->vfb,__ATOMIC_ACQUIRE)!=nullptr;
            layerExpand[i]=!windowBuffer || !w->noChrome;
            if(windowBuffer && w->noChrome && w->captionOverlay){
                const WmRect o=WmCaptionOverlayRect(*w);
                layerOverlay[i]=SceneRect{o.x,o.y,int64_t(o.x)+o.w,int64_t(o.y)+o.h}.clipped(g_deskWidth,g_deskHeight);
            }
            if(windowBuffer?w->vfbDirty:w->proc->fbDirty)cpuDamage.include(layers[i]);
        }
        for(uint32_t i=0;i<sceneDamage.count;++i){const auto& r=sceneDamage.rects[i];
            cpuDamage.include(SceneRect{r.x0,r.y0,r.x1,r.y1}.clipped(g_deskWidth,g_deskHeight));}
        cpuDamage=SceneDamageClosureLayered(cpuDamage,layers,layerExpand,layerOverlay,wcount);
    }
    bool backdropPending=cpuPartial && !cpuDamage.empty();
    const auto restoreBackdrop=[&] {
        if (!backdropPending) return;
        BlitWallpaperRegion(cpuDamage);
        backdropPending=false;
    };

    // Demo: auto-open the launcher once (opt/gpulaunch) for headless capture.
    if (g_gpuLaunchDemo && !WmLauncherVisible())
    {
        WmLauncherToggle();
        g_gpuLaunchDemo = false;
        __atomic_store_n(&g_needsFullRepaint, true, __ATOMIC_RELEASE);
    }

    // Demo: warp the cursor once (opt/gpumouse) so hover states show in a capture.
    if (g_gpuMouseDemo)
    {
        // In headless boots the mouse bounds may be unset (no pointer device),
        // which would clamp the warp to (-1,-1); set them to the display size.
        CompositorSyncPointerOutputs();
        MouseSetPosition(g_gpuMouseDemoX, g_gpuMouseDemoY);
        g_gpuMouseDemo = false;
    }

    // Track whether any lower-z window was blitted. If so, higher-z windows
    // must also be re-blitted to maintain correct occlusion (prevents
    // background window content bleeding through foreground windows).
    bool anyBelowBlitted = false;

    for (uint32_t i = 0; i < wcount; ++i)
    {
        Window* w = WmGetWindow(sorted[i]);
        if (!w || !w->proc || !w->visible || w->minimized) continue;

        if(cpuPartial) {
            const SceneRect bounds{w->x,w->y,static_cast<int64_t>(w->x)+w->outerWidth(),
                                             static_cast<int64_t>(w->y)+w->outerHeight()};
            if(!cpuDamage.intersects(bounds))continue;
        }
        Process* p = w->proc;

        // Update process destX/destY to match window client area
        p->fbDestX = w->clientX();
        p->fbDestY = w->clientY();
        if (skipCpuScene) continue;

        // Blit content then chrome per-window so z-order is respected.
        // Snapshot VFB fields once to avoid TOCTOU: waylandd can destroy
        // the window (nullifying vfb/vfbStride/vfbBytes) concurrently.
        uint32_t* localVfb=nullptr;uint32_t localStride=0;uint64_t localBytes=0;
        WmSnapshotVfb(w,&localVfb,&localStride,&localBytes);
        // Zero-copy step 2: a window with an NVK layer shows the client's buffer, not its VFB.
        NvLayer layer{};
        const bool layered=localVfb && NvLayerGet(uint32_t(sorted[i]),w->creationIdentity,&layer,true);
        const bool directHole=layered && !w->glassBodyFlags && g_direct.on && g_direct.slot==uint32_t(sorted[i]) && g_direct.identity==w->creationIdentity;
        if (layered) {
            localVfb=reinterpret_cast<uint32_t*>(PhysToVirt(PhysicalAddress(layer.phys)).raw());
            localStride=layer.stride/4;localBytes=uint64_t(layer.stride)*layer.h;
        }

        if (localVfb && localStride)
        {
            // CPU damage closure redraws every included layer over its clean
            // backdrop. GPU upload retains the existing dirty/occlusion test.
            if (!fullRepaint && !cpuPartial && !w->vfbDirty && !anyBelowBlitted)
                continue;

            anyBelowBlitted = true;

            bool redrawTorn = false;
            // CPU path: blit window content into the backbuffer. GPU path skips
            // this — content is composited on the GPU from the window's texture
            // (vfbDirty is left set so the GPU present knows to upload it).
            if (!CompositorGpuActive())
            {
                // Clamp blit to the buffer that was actually allocated.
                uint32_t vfbW = layered ? layer.w : localStride;
                uint32_t vfbH = static_cast<uint32_t>(localBytes / (uint64_t)localStride / 4);
                uint32_t blitW = w->clientW < vfbW ? w->clientW : vfbW;
                uint32_t blitH = w->clientH < vfbH ? w->clientH : vfbH;
                const bool freshClient = w->vfbDirty && !p->isKernelThread && p->state != ProcessState::Terminated;
                if (directHole) {
                    // The presenter fills the client area from the layer; a new client frame
                    // only needs the damage that makes it flip.
                    restoreBackdrop();
                    if (w->vfbDirty || fullRepaint)
                        MarkDirtyRect(g_direct.hole.left,g_direct.hole.top,g_direct.hole.right,g_direct.hole.bottom);
                    clientFrame |= freshClient;
                } else if (blitW && blitH) {
                    if (w->glassBodyFlags) {
                        restoreBackdrop();
                        uint32_t* base = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
                        const uint32_t stride = g_backBuffer ? g_backBufStride : g_physFbStride;
                        auto r = SceneRect{w->clientX(),w->clientY(),int64_t(w->clientX())+w->clientW,
                                           int64_t(w->clientY())+w->clientH}.clipped(g_deskWidth,g_deskHeight);
                        if (cpuPartial) {
                            if (r.left < cpuDamage.left) r.left=cpuDamage.left;
                            if (r.top < cpuDamage.top) r.top=cpuDamage.top;
                            if (r.right > cpuDamage.right) r.right=cpuDamage.right;
                            if (r.bottom > cpuDamage.bottom) r.bottom=cpuDamage.bottom;
                        }
                        const uint32_t tint = WmCurrentPalette().launcher | 0xff000000u;
                        if (!r.empty()) {
                            for (int64_t y=r.top; y<r.bottom; ++y)
                                for (int64_t x=r.left; x<r.right; ++x) base[y*stride+x]=tint;
                            MarkDirtyRect(r.left,r.top,r.right,r.bottom);
                        }
                    }
                    // The window's owner rewrites its VFB in place. Read it as the renderer's
                    // capture does: wait briefly for a rewrite under way, then hold the owner
                    // off while the rows are copied, so the frame on screen is never the top
                    // of one client frame over the bottom of another.
                    uint64_t gateSeen = 0;
                    bool reading = false;
                    if (!layered)
                        for (unsigned wait = 0; !(reading = WmSourceReadEnter(w, &gateSeen)) && wait < 8; ++wait)
                            SchedulerSleepMs(1);
                    const bool copied = BlitWindowVfb(localVfb, blitW, blitH, localStride,
                                                      w->clientX(), w->clientY(), cpuPartial ? &cpuDamage : nullptr,
                                                      backdropPending, layered);
                    backdropPending=false;
                    clientFrame |= freshClient && copied;
                    // Copied across a rewrite (the owner forced its way in, or never finished):
                    // draw this window again next frame.
                    redrawTorn = !layered && (!reading || !WmSourceReadLeave(w, gateSeen));
                }
                w->vfbDirty = redrawTorn ? 1 : 0;  // single-writer (compositor thread), no race
                if (redrawTorn) CompositorWake();
            }
        }
        if (layered) NvLayerPut(layer);
        else if (p->state != ProcessState::Terminated && p->fbVfbWidth > 0)
        {
            if (!fullRepaint && !cpuPartial && !p->fbDirty && !anyBelowBlitted)
                continue;
            anyBelowBlitted = true;
            if (!CompositorGpuActive()) {
                restoreBackdrop();
                clientFrame |= BlitProcessAt(p, w->clientX(), w->clientY(), true, w->clientW, w->clientH, w->upscale);
            }
        }

        restoreBackdrop(); // No usable VFB covered the damage before chrome.
        // Draw text cursor for terminal windows
        if (g_backBuffer)
        {
            Terminal* term = TerminalFindByProcess(p);
            // Only the terminal's OWN window draws the blinking caret. The
            // window backing a terminal is owned by the terminal's child (bash),
            // so require term->child == p. TerminalFindByProcess also matches
            // DESCENDANTS of that child (needed for input routing), so without
            // this check a GUI app launched from the shell (e.g. gltri) would
            // get a phantom caret drawn at the terminal's cell offset by the
            // app window's own position.
            if (term && term->active && term->child == p)
            {
                // Blink: visible for 500ms, hidden for 500ms
                bool cursorOn = ((now / 500) & 1) == 0;
                if (cursorOn)
                {
                    uint32_t lineH = static_cast<uint32_t>(g_fontAtlas.lineHeight);
                    uint32_t glyphW = g_fontAtlas.glyphCount > 0
                                      ? static_cast<uint32_t>(g_fontAtlas.glyphs[0].advance) : 8;
                    uint32_t cx = term->curX * glyphW;
                    uint32_t cy = term->curY * lineH;
                    uint8_t  sc = w->upscale;
                    int      ox = w->clientX();
                    int      oy = w->clientY();

                    for (uint32_t dy = 0; dy < lineH; dy++)
                    {
                        for (uint32_t dx = 0; dx < glyphW; dx++)
                        {
                            for (uint8_t sy = 0; sy < sc; sy++)
                            {
                                for (uint8_t sx = 0; sx < sc; sx++)
                                {
                                    int px = ox + static_cast<int>((cx + dx) * sc + sx);
                                    int py = oy + static_cast<int>((cy + dy) * sc + sy);
                                    if (px >= 0 && px < static_cast<int>(g_deskWidth) &&
                                        py >= 0 && py < static_cast<int>(g_deskHeight))
                                    {
                                        uint32_t& pixel = g_backBuffer[py * g_backBufStride + px];
                                        pixel ^= 0x00FFFFFF; // invert RGB
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Per-window chrome. In the GPU DRAW path it goes into the separate
        // alpha chrome layer (so the base desktop stays chrome-free and chrome
        // can be drawn at the window's opacity); otherwise into the backbuffer.
        if (drawChromeLayer)
        {
            // Client content damage never changes the cached chrome texture.
            if (!fullRepaint) continue;
            Window* cw = WmGetWindow(sorted[i]);
            if (cw && (!cw->noChrome || cw->captionOverlay))
            {
                WmRenderChromeForWindow(g_chromeBuffer, g_backBufStride,
                                         g_deskWidth, g_deskHeight, sorted[i],
                                         chromeMx, chromeMy);
                SetChromeDecorAlpha(*cw, CompositorGlassActive() && i+ChromeGlassWindowLimit>=wcount);
            }
        }
        else if (g_backBuffer)
        {
            // A clipped CSD layer: its caption overlay is redrawn only when the region took
            // it in whole (blending it again over unrepainted pixels would darken it).
            if (cpuPartial && !layerExpand[i] && !layerOverlay[i].intersects(cpuDamage)) continue;
            WmRenderChromeForWindow(g_backBuffer, g_backBufStride,
                                     g_deskWidth, g_deskHeight, sorted[i],
                                     chromeMx, chromeMy);
        }
    }

    restoreBackdrop(); // Empty scene or damage outside every window.

    // The local paths use the same keyed layer as overlay capture. On
    // software, copy the opaque rectangles over the completed scene.
    if (!rendererLeased) {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if (g_backBuffer && shell.width == g_deskWidth && shell.height == g_deskHeight) {
            const bool cacheLocalShell = EnsureOverlayBuffer();
            const bool drawOverlayLayer = CompositorGpuActive() && cacheLocalShell;
            const uint32_t count = shell.count;
            auto mark = [](const DesktopOverlayRect& r) {
                int x = r.x, y = r.y, w = r.width, h = r.height;
                if (ClampScreenRect(x, y, w, h)) MarkDirtyRect(x, y, x + w, y + h);
            };
            DesktopOverlaySurfacePlan plan{};
            if (cacheLocalShell) {
                plan = RasterShellLayer(g_overlayBuffer, g_backBufStride, shell, g_localShellCache, true);
            }
            if (drawOverlayLayer) {
                for (unsigned i = 0; i < count; ++i) g_localShellRecords[i] = shell.records[i];
                if (plan.wipe) g_overlayTexNeedsFull = true;
                auto dirtyShell = [&](const DesktopOverlayRect& r) {
                    int x = r.x, y = r.y, w = r.width, h = r.height;
                    if (!ClampScreenRect(x, y, w, h)) return;
                    if (uint32_t(y) < g_shellUploadMinY) g_shellUploadMinY = y;
                    if (uint32_t(y + h) > g_shellUploadMaxY) g_shellUploadMaxY = y + h;
                    MarkDirtyRect(x, y, x + w, y + h);
                };
                for (unsigned i = 0; i < plan.clearCount; ++i) dirtyShell(plan.clears[i]);
                for (unsigned i = 0; i < count; ++i)
                    if (plan.draw >> i & 1u) dirtyShell(shell.slots[i].rect);
            } else {
                ++g_idleStats.cpuOverlayDraws;
                for (unsigned i = 0; i < count; ++i) {
                    if (cacheLocalShell) {
                        const auto& rect = shell.slots[i].rect;
                        int x = rect.x, y = rect.y, w = rect.width, h = rect.height;
                        if (!ClampScreenRect(x, y, w, h)) continue;
                        for (int row = y; row < y + h; ++row) {
                            const uint64_t offset = uint64_t(row) * g_backBufStride + x;
                            __builtin_memcpy(g_backBuffer + offset, g_overlayBuffer + offset, uint64_t(w) * 4);
                        }
                    } else {
                        DrawShellFrameSurface(shell, i, g_backBuffer, g_backBufStride);
                    }
                    mark(shell.slots[i].rect);
                }
            }
        }
    } else ++g_idleStats.cpuOverlaySkips;
    const bool overlayCursor=MouseIsAvailable() && !WmPointerCaptureActive() &&
        __atomic_load_n(&g_defaultCursorVisible,__ATOMIC_ACQUIRE)!=0 &&
        CursorPixelsHaveAlpha(g_cursorFrame.pixels,g_cursorFrame.width,g_cursorFrame.height,CURSOR_FRAME_MAX);
    // This is the visible cursor supplied to the active display path.
    // Capture its first eligibility transition, independently of first motion.
#ifndef BROOK_HOST_TEST
    static uint32_t cursorTrigger = 0;
    if (overlayCursor)
        BootTimingPointerMark(BootPointerEvent::Cursor, cursorTrigger | (rendererLeased ? 4u : 0u));
    else if (!MouseIsAvailable()) cursorTrigger = 1;
    else if (WmPointerCaptureActive() || !__atomic_load_n(&g_defaultCursorVisible, __ATOMIC_ACQUIRE)) cursorTrigger = 2;
    else cursorTrigger = 3;
#endif
    PublishOverlayCursor(now,overlayCursor);
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
    BdwCursorUpdate(cursorLeaseOwner,overlayCursor,chromeMx-g_cursorFrame.hotX,
        chromeMy-g_cursorFrame.hotY,g_cursorFrame.pixels,g_cursorFrame.width,g_cursorFrame.height,CURSOR_FRAME_MAX);
#endif
    CaptureDesktopOverlay(shell,now,chromeMx,chromeMy,overlayCursor);
    CheckDesktopOverlay(now,shell);
}

static DesktopPointerGate g_desktopPointerGate;
// Vertical scroll in 1/120 ticks, up positive (whole ticks when a source
// gives no finer motion).
static int LauncherScroll120(const InputEvent& ev)
{
    return ev.deltaY ? int(ev.deltaY) : int(static_cast<int8_t>(ev.scanCode)) * 120;
}
static GlobalShortcuts g_globalShortcuts;
static void CompositorReconcilePointerCapture();

// Desktop shortcuts run before the raw grabber, pointer-capture routing and
// focused delivery, so they work over any client, including a captured game.
static void CompositorRunShortcut(const GlobalShortcutResult& r, bool localSeat)
{
    if(r.releasePointer) {
        const bool released=WmPointerCaptureReleaseByUser();
        if(__atomic_load_n(&g_defaultCursorVisible,__ATOMIC_ACQUIRE)==0) {
            __atomic_store_n(&g_defaultCursorVisible,1u,__ATOMIC_RELEASE);
            CompositorSetCursorImage(nullptr,0,0,0,0);
        }
        if(released)SerialPuts(r.action==GlobalShortcutAction::OpenTaskManager
            ?"WM: shortcut Task Manager released pointer capture\n"
            :"WM: shortcut Super released pointer capture\n");
    }
    switch(r.action) {
    case GlobalShortcutAction::None:break;
    case GlobalShortcutAction::ToggleLauncher:
        WmLauncherToggle();
        SerialPrintf("WM: shortcut Super launcher %s\n",WmLauncherVisible()?"open":"closed");
        break;
    case GlobalShortcutAction::CloseLauncher:
        if(WmLauncherVisible())WmLauncherToggle();
        SerialPuts("WM: shortcut Escape launcher closed\n");
        break;
    case GlobalShortcutAction::CloseVolumePopup:WmTaskbarPopupDismiss();break;
    case GlobalShortcutAction::CyclePerformanceHud:WmCyclePerformanceHud();break;
    case GlobalShortcutAction::PromptShutdown:WmLauncherPromptShutdown();break;
    case GlobalShortcutAction::LauncherPromptKey:WmLauncherPowerKey(r.key, localSeat);break;
    case GlobalShortcutAction::LauncherKey:WmLauncherKey(r.key,r.ascii,r.modifiers);break;
    case GlobalShortcutAction::CloseFocusedWindow: {
        // The same advisory close as the title-bar button and semantic action:
        // xdg_toplevel.close, WM_DELETE_WINDOW via the XWM, or a native signal.
        const int cur=WmGetFocusedWindow();
        Window* w=cur>=0?WmGetWindow(cur):nullptr;
        if(w && w->proc) {
            SerialPrintf("WM: shortcut close window %d '%s'\n",cur,w->title);
            WmRequestCloseWindow(cur);
        }
        break;
    }
    case GlobalShortcutAction::CycleFocus: {
        // Send the frontmost desktop window back and focus the next one
        // (docked windows take no part).
        const int target=WmCycleFocus();
        // A deliberate switch: the target's pointer lock may take over.
        if(target>=0)WmPointerActivate(target);
        break;
    }
    case GlobalShortcutAction::ToggleAgentChat:
        AgentStatusToggleChat();
        break;
    case GlobalShortcutAction::AgentChatKey:
        AgentStatusChatKey(r.key, r.ascii, r.modifiers);
        break;
    case GlobalShortcutAction::ToggleDock:
        WmDockToggle();
        SerialPrintf("WM: shortcut Super+S dock %s\n",WmDockOpen()?"shown":"hidden");
        break;
    case GlobalShortcutAction::DockFocusedWindow:WmDockFocusedWindow();break;
    case GlobalShortcutAction::CloseDock:WmDockDismiss();break;
    case GlobalShortcutAction::CloseWindowMenu:WmWindowMenuClose();break;
    case GlobalShortcutAction::VolumeUp:WmVolumeKey(1);CompositorMarkDirty();break;
    case GlobalShortcutAction::VolumeDown:WmVolumeKey(-1);CompositorMarkDirty();break;
    case GlobalShortcutAction::VolumeMute:WmVolumeKey(0);CompositorMarkDirty();break;
    case GlobalShortcutAction::SpawnTerminal:WmSpawnTerminal();break;
    case GlobalShortcutAction::OpenFiles:WmOpenFiles();break;
    case GlobalShortcutAction::OpenTaskManager:WmOpenTaskManager();break;
    case GlobalShortcutAction::ToggleGlass:WmToggleFocusedWindowGlass();break;
    case GlobalShortcutAction::OpenSnip:SnipRequestOverlay();break;
    case GlobalShortcutAction::SaveScreenshot:SnipRequestFullScreen();break;
    }
    if(r.releasePointer || r.action!=GlobalShortcutAction::None) {
        CompositorMarkDirty();CompositorWake();
    }
}

static void CompositorInputWM()
{
    WmPollFeatureConfirmation();
    WmPointerCaptureRefresh();
    CompositorReconcilePointerCapture();
    // Route input events (keyboard + mouse buttons)
    // Must happen before mouse click handling so poll drains the virtqueue
    // and events are latched for CompositorHandleMouseWM.
    InputEvent ev{};
    bool localSeat = false;
    while (InputPollSeatEvent(&ev, &localSeat))
    {
        if (localSeat && ev.type==InputEventType::KeyPress && ev.scanCode==0x26 &&
            (ev.modifiers & INPUT_MOD_SUPER) && SessionLockBegin()) {
            (void)WmPointerCaptureReleaseByUser();
            CompositorReconcilePointerCapture();
            if (WmTaskbarGestureHeld()) {
                WmTaskbarResetGesture();
                g_wmBtnLatch = g_wmBtnReleaseLatch = g_wmPrimaryDown = g_wmLastBtnDown = false;
            }
            g_globalShortcuts = {};
            return;
        }
        if (ev.sequence && ev.sequence <= SessionLockInputCutoff()) continue;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
        if(PairingFixtureSeat(ev,localSeat))continue;
#else
        if(PairingRuntimeSeat(ev,localSeat))continue;
#endif
        if(g_rtxPairingDesktop && localSeat && ev.origin==InputOrigin::LocalDevice &&
           g_rtxPairingDesktop->SeatKey(ev,localSeat,ApicTickCount()))continue;
#endif
#if !defined(BROOK_RTX_PAIRING_RUNTIME)
        int32_t pairingX=0,pairingY=0;
        if (ev.type==InputEventType::MouseButtonDown && ev.scanCode==0)
            MouseGetPosition(&pairingX,&pairingY);
        if (DebugPairingHandleInput(ev,localSeat,pairingX,pairingY)) continue;
#endif
#ifndef BROOK_HOST_TEST
        if (ev.type >= InputEventType::MouseMove)
            BootTimingPointerMark(BootPointerEvent::Wm, static_cast<uint8_t>(ev.type));
#endif
        if (!localSeat && AgentStatusBlocksRemoteInput() &&
            ev.type != InputEventType::KeyRelease && ev.type != InputEventType::MouseButtonUp) continue;
        // Escape while a taskbar button is held cancels its drag.
        if (ev.type == InputEventType::KeyPress && ev.scanCode == 1 && WmTaskbarCancelGesture()) continue;
        // An admitted drag follows global hit testing, independent of the
        // ordinary per-window queues. Shell surfaces are never drop targets.
        const bool dragPrimary=ev.scanCode==0 &&
            (ev.type==InputEventType::MouseButtonDown || ev.type==InputEventType::MouseButtonUp);
        const bool snipConsumed=SnipConsumeEvent(ev);
        if(dragPrimary || WmPointerDragActive()) {
            int target=-1;int32_t mx=0,my=0;
            if(WmPointerDragActive() && !snipConsumed) {
                MouseGetPosition(&mx,&my);
                const ShellView sv=ShellPointerView(mx,my,false), dv=ShellPrimaryView();
                const int32_t sx=mx-sv.x,sy=my-sv.y,dx=mx-dv.x,dy=my-dv.y;
                if(!WmLauncherVisible() && !WmTaskbarPopupPointerOwned(sx,sy,sv.w,sv.h) &&
                   !ShellTaskbarBand(mx,my) && !WmDockPointerOwned(dx,dy,dv.w,dv.h) &&
                   !WmRestartPromptModal() &&
                   WmAgentStatusButton(g_agentStatusPainted,dv.w,dv.h,dx,dy)==AgentButton::None) {
                    const WmHitResult hit=WmHitTest(mx,my);
                    if(hit.zone==WmHitZone::ClientArea)target=hit.windowIndex;
                }
            }
            if(WmRoutePointerDrag(ev,target,mx,my)) {
                if(dragPrimary && ev.type==InputEventType::MouseButtonUp)g_wmBtnReleaseLatch=true;
                continue;
            }
        }
        if(snipConsumed)continue;
        const bool fineOnly = ev.type == InputEventType::MouseScroll && !InputHasScrollTicks(ev);
        const bool captured=WmRouteCapturedPointer(ev);
        CompositorReconcilePointerCapture();
        if(captured)continue;
        if(ev.type==InputEventType::KeyPress || ev.type==InputEventType::KeyRelease) {
            if(__atomic_load_n(&g_hardwareProbe,__ATOMIC_ACQUIRE))
                KPrintf("HWKEY: %s sc=0x%x mods=0x%x origin=%s\n",
                        ev.type==InputEventType::KeyPress?"down":"up",ev.scanCode,ev.modifiers,
                        ev.origin==InputOrigin::LocalDevice?"local":
                        ev.origin==InputOrigin::Synthetic?"synthetic":"unknown");
            if (WmRobotKey(ev, localSeat)) {
                if (localSeat) { CompositorMarkDirty(); CompositorWake(); }
                continue;
            }
            if (WmBuildFeatureKey(ev)) continue;
            // The modal restart countdown takes every key press.
            if (WmRestartPromptKey(ev)) continue;
            GlobalShortcutContext context{};
            context.launcherVisible=WmLauncherVisible();
            context.volumePopupVisible=WmTaskbarPopupDismissible();
            context.launcherPrompt=WmLauncherPowerPrompt();
            context.dockDismissible=WmDockDismissible();
            context.windowMenuOpen=WmWindowMenuOpen();
            context.agentChatAvailable = localSeat && ev.scanCode == GlobalShortcuts::ScA && AgentStatusAvailable();
            context.agentChatFocused = AgentStatusChatFocused();
            // Ctrl+Alt+Del checked shutdown: a runtime policy, on for the
            // Dell and off elsewhere (platform/quirks.h, Settings override).
            context.localDesktopShutdown = localSeat && WmIsActive() && !SessionLocked() &&
                platform::QuirkActive(platform::Quirk::CtrlAltDelShutdownPrompt);
            GlobalShortcutResult shortcut=g_globalShortcuts.Key(
                ev.type==InputEventType::KeyPress,ev.scanCode,ev.modifiers,context);
            shortcut.ascii=ev.ascii;shortcut.modifiers=ev.modifiers;
            if (localSeat || shortcut.action != GlobalShortcutAction::AgentChatKey)
                CompositorRunShortcut(shortcut, localSeat);
            if(shortcut.releasePointer)CompositorReconcilePointerCapture();
            if(!shortcut.deliver)continue;
            // Media keys go to an MPRIS player through the session services
            // when one exists, else to the focused client (XF86Audio* keysyms).
            // A routed press keeps its release away from clients too.
            if(IsMediaPlayerKey(ev.scanCode)) {
                static uint8_t routed=0;
                const uint8_t bit=uint8_t(1u<<(ev.scanCode-SC_NEXTSONG));
                if(ev.type==InputEventType::KeyPress) {
                    if((routed&bit) || ShellServiceQueueMediaKey(ev.scanCode)) {
                        if(!(routed&bit))KPrintf("WM: media key %u to MPRIS\n",ev.scanCode);
                        routed|=bit;continue;
                    }
                    KPrintf("WM: media key %u to window %d\n",ev.scanCode,WmGetFocusedWindow());
                } else if(routed&bit) { routed&=uint8_t(~bit);continue; }
            }
        } else if(ev.type==InputEventType::MouseButtonDown) {
            g_globalShortcuts.PointerButton();
        }
        const bool rawRelative=ev.type==InputEventType::MouseRelativeMove;
        const InputEvent raw=ev;
        if(rawRelative)ev.type=InputEventType::MouseMove;
        // Desktop overlays own pointer events before either raw grabber or
        // per-window delivery. Keep button ownership through release even if
        // launching/dismissing the menu closes it on the preceding press.
        const bool pointer=ev.type==InputEventType::MouseButtonDown ||
                           ev.type==InputEventType::MouseButtonUp ||
                           ev.type==InputEventType::MouseMove ||
                           ev.type==InputEventType::MouseScroll;
        bool overlay=false;
        if(pointer) {
            int32_t mx=0,my=0;MouseGetPosition(&mx,&my);
            const auto kind=ev.type==InputEventType::MouseButtonDown?DesktopPointerEvent::Down:
                            ev.type==InputEventType::MouseButtonUp?DesktopPointerEvent::Up:
                            ev.type==InputEventType::MouseScroll?DesktopPointerEvent::Scroll:DesktopPointerEvent::Move;
            // The shell is laid out per output: sx,sy are the pointer in the
            // shell view (the taskbar under it, else the shell output). A
            // press on another output's taskbar moves the shell there.
            const ShellView sv=ShellPointerView(mx,my,kind==DesktopPointerEvent::Down);
            const ShellView dv=ShellPrimaryView();
            const int32_t sx=int32_t(int64_t(mx)-sv.x),sy=int32_t(int64_t(my)-sv.y);
            const int32_t dx=int32_t(int64_t(mx)-dv.x),dy=int32_t(int64_t(my)-dv.y);
            if (ev.scanCode == 0 && (kind == DesktopPointerEvent::Down || kind == DesktopPointerEvent::Up)) {
                if (g_agentStatusButtonDown) {
                    if (kind == DesktopPointerEvent::Up) g_agentStatusButtonDown = false;
                    continue;
                }
                if (kind == DesktopPointerEvent::Down) {
                    const auto button = WmAgentStatusButton(g_agentStatusPainted, dv.w, dv.h, dx, dy);
                    if (button != AgentButton::None &&
                        (!localSeat || AgentStatusChoose(g_agentStatusPainted, button))) {
                        g_agentStatusButtonDown = true;
                        continue;
                    }
                }
            }
            if (SnipToastPointer(kind, ev.scanCode, dx, dy)) { WmPointerSetHover(-1); continue; }
            if (ev.scanCode == 0 && (kind == DesktopPointerEvent::Down || kind == DesktopPointerEvent::Up)) {
                static bool robotButtonDown = false;
                if (robotButtonDown) {
                    if (kind == DesktopPointerEvent::Up) robotButtonDown = false;
                    continue;
                }
                if (kind == DesktopPointerEvent::Down && WmRobotPointerPress(sx, sy, sv.w, sv.h, localSeat)) {
                    robotButtonDown = true;
                    if (localSeat) { CompositorMarkDirty(); CompositorWake(); }
                    continue;
                }
            }
            const bool launcher=WmLauncherVisible();
            const bool taskbarPanel = WmTaskbarPopupPointerOwned(sx, sy, sv.w, sv.h);
            const bool taskbarGesture = WmTaskbarGestureHeld();
            overlay=launcher || taskbarPanel || taskbarGesture || ShellTaskbarBand(mx,my) ||
                    WmDockPointerOwned(dx,dy,dv.w,dv.h) || WmRestartPromptModal();
            if (taskbarGesture && kind == DesktopPointerEvent::Move)
                WmTaskbarUpdateGesture(sx, sy, sv.w, sv.h, sv.output, false);
            // Shell surfaces own the pointer: no window may acquire a lock
            // while it is over the taskbar, launcher or volume popup.
            if(overlay)WmPointerSetHover(-1);
            const bool statsContext = taskbarPanel && kind == DesktopPointerEvent::Down && ev.scanCode == 1 &&
                    WmTaskbarStatsContains(sx, sy, sv.w, sv.h);
            int32_t restartX, restartY;
            uint32_t restartW, restartH;
            // Notifications are on the shell output (CaptureShellFrame).
            const bool notificationEvent = (SystemNotificationsEnabled() || SystemNoticeHasLive()) &&
                    !WmRestartPromptRect(sv.w,sv.h,&restartX,&restartY,&restartW,&restartH) &&
                    WmNotificationPointer(sx,sy,sv.w,sv.h,kind==DesktopPointerEvent::Down,ev.scanCode,
                                          kind==DesktopPointerEvent::Scroll ? LauncherScroll120(ev) : 0, localSeat);
            const bool trayEvent = notificationEvent || ((!taskbarPanel || statsContext) && WmShellTrayPointer(sv.w, sv.h, sx, sy,
                    kind == DesktopPointerEvent::Down, ev.scanCode,
                    kind == DesktopPointerEvent::Scroll ? LauncherScroll120(ev) : 0, sv.output));
            overlay |= trayEvent;
            if(g_desktopPointerGate.consume(kind,ev.scanCode,overlay)) {
                if (trayEvent) {
                    if (taskbarGesture && ev.scanCode == 0 && kind == DesktopPointerEvent::Up)
                        g_wmBtnReleaseLatch = true;
                    WmPointerSetHover(-1);
                    continue;
                }
                // Reserve a real taskbar item at the press event, before
                // a later queued motion can move the WM's press target.
                const bool taskbarStarted =
                    kind == DesktopPointerEvent::Down && ev.scanCode == 0 && !taskbarGesture &&
                    !g_wmPrimaryDown && !g_wmLastBtnDown && !g_wmBtnLatch && !launcher && !taskbarPanel &&
                    !WmDockPointerOwned(dx,dy,dv.w,dv.h) && ShellTaskbarBand(mx,my) &&
                    WmTaskbarStartGesture(sx, sy, sv.w, sv.h, sv.output);
                if (taskbarStarted) g_wmPrimaryDown = g_wmLastBtnDown = true;
                else if(ev.scanCode==0 && kind==DesktopPointerEvent::Down)g_wmBtnLatch=true;
                if(ev.scanCode==0 && kind==DesktopPointerEvent::Up)g_wmBtnReleaseLatch=true;
                if(kind==DesktopPointerEvent::Scroll && launcher)
                    WmLauncherScroll(LauncherScroll120(ev),sv.w,sv.h);
                else if(kind==DesktopPointerEvent::Scroll &&
                        !WmRobotScroll(sx,sy,LauncherScroll120(ev),sv.w,sv.h,localSeat) &&
                        !WmDiskFlyoutScroll(sx,sy,LauncherScroll120(ev),sv.w,sv.h) &&
                        !WmBuildFlyoutScroll(sx,sy,LauncherScroll120(ev),sv.w,sv.h) &&
                        !WmStatsFlyoutScroll(sx,sy,LauncherScroll120(ev),sv.w,sv.h) &&
                        (ev.scanCode || ev.ascii))
                    WmVolumeScroll(sx,sy,static_cast<int8_t>(ev.scanCode),sv.w,sv.h);
                if (kind == DesktopPointerEvent::Down && ev.scanCode == 2 &&
                    !launcher && !taskbarPanel && ShellTaskbarBand(mx,my) &&
                    !WmDockPointerOwned(dx,dy,dv.w,dv.h))
                    WmTaskbarLaunchAnother(sx,sy,sv.w,sv.h);
                // Right click on the volume icon (or its popup) toggles mute.
                if(kind==DesktopPointerEvent::Down && ev.scanCode==1 && !launcher)
                    WmVolumeToggleMuteAt(sx,sy,sv.w,sv.h);
                // Right click in the launcher: an app's Pin / Uninstall menu.
                if(kind==DesktopPointerEvent::Down && ev.scanCode==1 && launcher)
                    WmLauncherPress(sx,sy,sv.w,sv.h,true);
                if(__atomic_load_n(&g_defaultCursorVisible,__ATOMIC_ACQUIRE)==0) {
                    __atomic_store_n(&g_defaultCursorVisible,1u,__ATOMIC_RELEASE);
                    CompositorSetCursorImage(nullptr,0,0,0,0);
                }
                continue;
            }
        }
        // The raw grabber receives its existing whole-tick scroll stream.
        if (!fineOnly) RouteToGrabber(ev);
        if(pointer && !overlay) {
            // Publish the delivery target before the event reaches waylandd,
            // so a lock request made on its behalf sees the same hover.
            int32_t mx=0,my=0;MouseGetPosition(&mx,&my);
            const WmHitResult hover=WmHitTest(mx,my);
            WmPointerSetHover(hover.zone==WmHitZone::ClientArea?hover.windowIndex:-1);
        }

        if (ev.type == InputEventType::MouseButtonDown && ev.scanCode == 0)
        {
            g_wmBtnLatch = true;
            int32_t mx = 0, my = 0;
            MouseGetPosition(&mx, &my);
            WmHitResult hit = WmHitTest(mx, my);
            if (hit.windowIndex >= 0 && hit.zone == WmHitZone::ClientArea)
            {
                Window* target = WmGetWindow(hit.windowIndex);
                if (target && target->proc)
                {
                    // The explicit re-engage gesture after a revoked pointer
                    // lock; the press itself is still delivered (as in mutter
                    // and sway), before any lock it permits can activate.
                    const uint32_t dragPress=WmPointerEngage(hit.windowIndex,&ev);
                    ProcessInputPush(target->proc, ev);
                    WmInputPush(target, ev,
                                static_cast<int16_t>(mx - target->clientX()),
                                static_cast<int16_t>(my - target->clientY()),0,dragPress);
                }
            }
            continue;
        }
        if (ev.type == InputEventType::MouseButtonUp && ev.scanCode == 0)
        {
            g_wmBtnReleaseLatch = true;
            int32_t mx = 0, my = 0;
            MouseGetPosition(&mx, &my);
            WmHitResult hit = WmHitTest(mx, my);
            if (hit.windowIndex >= 0 && hit.zone == WmHitZone::ClientArea)
            {
                Window* target = WmGetWindow(hit.windowIndex);
                if (target && target->proc)
                {
                    ProcessInputPush(target->proc, ev);
                    WmInputPush(target, ev,
                                static_cast<int16_t>(mx - target->clientX()),
                                static_cast<int16_t>(my - target->clientY()));
                }
            }
            continue;
        }
        // Non-LMB mouse buttons (middle, right, side): route to window under cursor
        if (ev.type == InputEventType::MouseButtonDown ||
            ev.type == InputEventType::MouseButtonUp)
        {
            int32_t mx = 0, my = 0;
            MouseGetPosition(&mx, &my);
            WmHitResult hit = WmHitTest(mx, my);
            if (hit.windowIndex >= 0 && hit.zone == WmHitZone::ClientArea)
            {
                Window* target = WmGetWindow(hit.windowIndex);
                if (target && target->proc)
                {
                    ProcessInputPush(target->proc, ev);
                    WmInputPush(target, ev,
                                static_cast<int16_t>(mx - target->clientX()),
                                static_cast<int16_t>(my - target->clientY()));
                }
            }
            continue;
        }
        if (ev.type == InputEventType::MouseMove)
        {
            // Route motion to the window under the cursor (no latching needed
            // since the WM uses MouseGetPosition directly for drag/resize).
            int32_t mx = 0, my = 0;
            MouseGetPosition(&mx, &my);
            WmHitResult hit = WmHitTest(mx, my);
            if (hit.windowIndex >= 0 && hit.zone == WmHitZone::ClientArea)
            {
                Window* target = WmGetWindow(hit.windowIndex);
                if (target && target->proc)
                {
                    ProcessInputPush(target->proc, ev);
                    WmInputPush(target, ev,
                                static_cast<int16_t>(mx - target->clientX()),
                                static_cast<int16_t>(my - target->clientY()));
                    if(rawRelative)WmInputPushRelative(target,raw);
                }
            }
            else
            {
                // Mouse is over desktop/chrome/taskbar — not a Wayland client
                // area.  If a Wayland client previously hid the cursor via
                // wl_pointer.set_cursor(NULL), restore it now so the user
                // sees the built-in arrow on non-client areas.
                if (__atomic_load_n(&g_defaultCursorVisible, __ATOMIC_ACQUIRE) == 0)
                {
                    __atomic_store_n(&g_defaultCursorVisible, 1u, __ATOMIC_RELEASE);
                    // Also reset to built-in arrow in case a custom cursor
                    // was set by the previous Wayland client.
                    CompositorSetCursorImage(nullptr, 0, 0, 0, 0);
                }
            }
            continue;
        }

        // Scroll wheel: route to the window under the cursor (not the focused
        // one — standard UX is "scroll the thing you're pointing at").
        if (ev.type == InputEventType::MouseScroll)
        {
            int32_t mx = 0, my = 0;
            MouseGetPosition(&mx, &my);

            // If launcher is open, scroll it instead of windows
            if (WmLauncherVisible())
            {
                const ShellView owner = ShellOwnerView();
                WmLauncherScroll(LauncherScroll120(ev), owner.w, owner.h);
                continue;
            }

            WmHitResult hit = WmHitTest(mx, my);
            if (hit.windowIndex >= 0)
            {
                Window* target = WmGetWindow(hit.windowIndex);
                if (target && target->proc)
                {
                    int8_t dy = static_cast<int8_t>(ev.scanCode);
                    Terminal* term = TerminalFindByProcess(target->proc);
                    if (term)
                    {
                        if (dy) TerminalScroll(term, dy);
                    }
                    else if (target->fineScroll ? hit.zone == WmHitZone::ClientArea : !fineOnly)
                    {
                        WmInputPush(target, ev,
                                    static_cast<int16_t>(mx - target->clientX()),
                                    static_cast<int16_t>(my - target->clientY()));
                    }
                }
            }
            continue;
        }

        if (ev.type != InputEventType::KeyPress && ev.type != InputEventType::KeyRelease)
            continue;

        // Find the focused window (needed for both press and release)
        Window* focused = nullptr;
        for (uint32_t i = 0; i < WM_MAX_WINDOWS; i++)
        {
            Window* w = WmGetWindow(static_cast<int>(i));
            if (w && w->proc && w->focused && w->visible)
            {
                focused = w;
                break;
            }
        }
        if (!focused) continue;

        // Key release events skip hotkey/signal processing — just route to window
        if (ev.type == InputEventType::KeyRelease)
        {
            // Route release to terminal or per-process queue (same logic as press)
        }
        else
        {
        DbgPrintf("KEY: scan=0x%02x ascii=0x%02x\n", ev.scanCode, ev.ascii);

        // Check for terminal signal keys (Ctrl+C, Ctrl+Z, Ctrl+\)
        if (ev.modifiers & INPUT_MOD_CTRL)
        {
            int signum = 0;
            if (ev.scanCode == 0x2E) signum = 2;   // Ctrl+C → SIGINT
            else if (ev.scanCode == 0x2C) signum = 20; // Ctrl+Z → SIGTSTP
            else if (ev.scanCode == 0x2B) signum = 3;  // Ctrl+\ → SIGQUIT

            if (signum)
            {
                // Only terminal windows turn these chords into signals. Every
                // other client must receive Ctrl+C/Z/\ as ordinary key events
                // (copy, undo); swallowing them broke keyboard copy everywhere.
                bool signalled = false;
                // Find the terminal's child process and send signal to its group
                for (uint32_t ti = 0; ti < MAX_TERMINALS; ti++)
                {
                    Terminal* t = TerminalGet(static_cast<int>(ti));
                    if (t && t->child == focused->proc)
                    {
                        // Echo control character to terminal
                        if (signum == 2) // Ctrl+C → ^C
                        {
                            char ctrlc = 0x03;
                            TerminalWriteInput(static_cast<int>(ti), &ctrlc, 1);
                        }
                        else if (signum == 20) // Ctrl+Z → ^Z
                        {
                            char ctrlz = 0x1A;
                            TerminalWriteInput(static_cast<int>(ti), &ctrlz, 1);
                        }
                        // Send signal to foreground process group
                        ProcessSendSignalToGroup(t->foregroundPgid, signum);
                        signalled = true;
                        break;
                    }
                }
                if (signalled) continue;
            }
        }
        } // end KeyPress-only block

        // Route to terminal if this window's process has one
        bool routed = false;
        for (uint32_t ti = 0; ti < MAX_TERMINALS; ti++)
        {
            Terminal* t = TerminalGet(static_cast<int>(ti));
            if (!t) continue;
            if (t->child == focused->proc)
            {
                // Character input comes only from presses, even if a driver
                // happens to include translated ASCII on a release event.
                if (ev.type == InputEventType::KeyPress && (ev.ascii || ev.textCodepoint))
                {
                    char bytes[3];
                    const unsigned n = KeyboardUtf8(ev.ascii ? uint8_t(ev.ascii) : ev.textCodepoint, bytes);
                    TerminalWriteInput(static_cast<int>(ti), bytes, n);
                }
                else if (ev.type == InputEventType::KeyPress)
                {
                    // Convert extended scancodes to ANSI escape sequences
                    const char* seq = nullptr;
                    switch (ev.scanCode)
                    {
                    case SC_EXT_UP:     seq = "\x1b[A"; break;
                    case SC_EXT_DOWN:   seq = "\x1b[B"; break;
                    case SC_EXT_RIGHT:  seq = "\x1b[C"; break;
                    case SC_EXT_LEFT:   seq = "\x1b[D"; break;
                    case SC_EXT_HOME:   seq = "\x1b[H"; break;
                    case SC_EXT_END:    seq = "\x1b[F"; break;
                    case SC_EXT_INSERT: seq = "\x1b[2~"; break;
                    case SC_EXT_DELETE: seq = "\x1b[3~"; break;
                    case SC_EXT_PGUP:   seq = "\x1b[5~"; break;
                    case SC_EXT_PGDN:   seq = "\x1b[6~"; break;
                    }
                    if (seq)
                    {
                        uint32_t slen = 0;
                        while (seq[slen]) slen++;
                        TerminalWriteInput(static_cast<int>(ti), seq, slen);
                    }
                }
                routed = true;
                break;
            }
        }

        // Kernel terminals consume keyboard input through their stdin pipe.
        // They never drain the userspace window-event queue; duplicating keys
        // there eventually fills it and logs spurious dropped-event warnings.
        // Wayland and other userspace windows still receive both raw queues.
        if (!routed)
        {
            ProcessInputPush(focused->proc, ev);
            WmInputPush(focused, ev, 0, 0);
        }
    }

    // 5. Handle mouse interaction (position + latched clicks)
    // Must run AFTER event poll so latch flags are populated.
    CompositorHandleMouseWM();
}

// Mouse state for WM interaction
static bool    g_wmDragging      = false;
static int     g_wmDragWindow    = -1;
static int16_t g_wmDragOffsetX   = 0;
static int16_t g_wmDragStartX = 0, g_wmDragStartY = 0; // window origin when the move began (drag to dock)
static int16_t g_wmDragOffsetY   = 0;
static bool    g_wmResizing      = false;
static int     g_wmResizeWindow  = -1;
static int16_t g_wmResizeStartMX = 0;
static int16_t g_wmResizeStartMY = 0;
static int16_t g_wmResizeStartX  = 0;
static int16_t g_wmResizeStartY  = 0;
static uint16_t g_wmResizeStartW = 0;
static uint16_t g_wmResizeStartH = 0;
static bool CompositorWmGestureActive() {return g_wmDragging || g_wmResizing;}
static bool    g_wmResizeLeft    = false;
static bool    g_wmResizeRight   = false;
static bool    g_wmResizeTop     = false;
static bool    g_wmResizeBottom  = false;
static DesktopTitleClicks g_titleClicks;

static void CompositorReconcilePointerCapture() {
    static uint64_t revision=0;
    const uint64_t current=WmPointerCaptureRevision();
    if(current==revision)return;
    revision=current;
    g_wmDragging=g_wmResizing=g_wmPrimaryDown=g_wmBtnLatch=g_wmBtnReleaseLatch=false;
    g_titleClicks.Reset();
    g_desktopPointerGate.ownedButtons=0;
    g_wmLastBtnDown=(MouseGetButtons()&~WmPointerSuppressedButtons()&MOUSE_BTN_LEFT)!=0;
}

// The built-in cursor's shape: what a press here would do (or the drag in
// progress). Shell surfaces, popups and client areas keep the arrow; a
// client sets its own cursor over its client area anyway.
static CursorShape CompositorCursorShape()
{
    if (SnipOwnsScreen()) return SnipCursorShape();
    if (WmPointerDragActive()) return CursorShapeForDrag(WmPointerDragCursor());
    if (WmDockDragActive()) return CursorShape::DockGrip;
    if (g_wmResizing)
        return CursorShapeForEdges(uint8_t((g_wmResizeLeft ? 1 : 0) | (g_wmResizeTop ? 2 : 0) |
                                           (g_wmResizeRight ? 4 : 0) | (g_wmResizeBottom ? 8 : 0)));
    if (g_wmDragging || !MouseIsAvailable()) return CursorShape::Arrow;
    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    const ShellView sv = ShellPointerView(mx, my, false), dv = ShellPrimaryView();
    const int32_t sx = int32_t(int64_t(mx) - sv.x), sy = int32_t(int64_t(my) - sv.y);
    const int32_t dockX = int32_t(int64_t(mx) - dv.x), dockY = int32_t(int64_t(my) - dv.y);
    if (WmDockGripAt(dockX, dockY, dv.w, dv.h)) return CursorShape::DockGrip;
    if (WmLauncherVisible() || WmTaskbarPopupPointerOwned(sx, sy, sv.w, sv.h) || WmWindowMenuOpen() ||
        ShellTaskbarBand(mx, my) ||
        WmDockPointerOwned(dockX, dockY, dv.w, dv.h))
        return CursorShape::Arrow;
    return CursorShapeForEdges(WmHitZoneResizeEdges(WmHitTest(mx, my).zone));
}

bool CompositorBeginWindowMove(int windowIdx)
{
    if (!MouseIsAvailable()) return false;
    Window* w = WmGetWindow(windowIdx);
    if (!w || !w->proc || w->state == WindowState::Maximized) return false;

    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    g_wmDragging = true;
    g_wmDragWindow = windowIdx;
    g_wmDragOffsetX = static_cast<int16_t>(mx - w->x);
    g_wmDragOffsetY = static_cast<int16_t>(my - w->y);
    g_wmDragStartX = w->x;
    g_wmDragStartY = w->y;
    g_wmLastBtnDown = true;
    WmSetFocus(windowIdx);
    return true;
}

bool CompositorBeginWindowResize(int windowIdx, bool left, bool right,
                                 bool top, bool bottom)
{
    if (!MouseIsAvailable()) return false;
    if (!left && !right && !top && !bottom) return false;
    Window* w = WmGetWindow(windowIdx);
    if (!w || !w->proc || w->state == WindowState::Maximized) return false;

    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    // The press's latest request wins: a move started for the same gesture
    // would otherwise be applied first and the window would move, not resize.
    if (g_wmDragging) {
        g_wmDragging = false;
        g_wmDragWindow = -1;
        WmDockWindowDragCancel();
    }
    g_wmResizing = true;
    g_wmResizeWindow = windowIdx;
    g_wmResizeStartMX = static_cast<int16_t>(mx);
    g_wmResizeStartMY = static_cast<int16_t>(my);
    g_wmResizeStartX = w->x;
    g_wmResizeStartY = w->y;
    g_wmResizeStartW = w->clientW;
    g_wmResizeStartH = w->clientH;
    g_wmResizeLeft = left;
    g_wmResizeRight = right;
    g_wmResizeTop = top;
    g_wmResizeBottom = bottom;
    g_wmLastBtnDown = true;
    WmSetFocus(windowIdx);
    return true;
}

static void CompositorHandleMouseWM()
{
    if (!MouseIsAvailable()) {
        if (WmTaskbarGestureHeld()) {
            WmTaskbarResetGesture();
            g_wmBtnLatch = g_wmBtnReleaseLatch = g_wmPrimaryDown = g_wmLastBtnDown = false;
        }
        return;
    }
    CompositorReconcilePointerCapture();
    if(WmPointerCaptureActive()) {
        WmTaskbarResetGesture();
        g_wmBtnLatch=g_wmBtnReleaseLatch=g_wmPrimaryDown=false;
        g_wmLastBtnDown=(MouseGetButtons()&MOUSE_BTN_LEFT)!=0;
        g_wmDragging=g_wmResizing=false;
        return;
    }

    int32_t mx, my;
    MouseGetPosition(&mx, &my);

    // Determine button state. Use latched press/release from input queue
    // to survive fast press+release cycles between compositor frames.
    // Also check polled state for held buttons (drag operations).  Some
    // pointer backends report transitions without a reliable polled hold
    // state, so keep an internal primary-button state from the latches.
    uint8_t polledButtons = MouseGetButtons()&~WmPointerSuppressedButtons();
    bool polledDown = !g_agentStatusButtonDown && (polledButtons & 0x01) != 0;
    bool releaseLatched = g_wmBtnReleaseLatch;
    bool btnDown = g_wmPrimaryDown || polledDown;

    // If a press was latched, treat as button down regardless of current state
    if (g_wmBtnLatch)
    {
        g_wmPrimaryDown = true;
        btnDown = true;
        g_wmBtnLatch = false;
    }
    if (releaseLatched)
    {
        g_wmBtnReleaseLatch = false;
    }

    // Shell calls use the shell view (shell_output_layout.h): the launcher
    // and popups are on the shell output, and a press on another output's
    // taskbar moves the shell there first. The dock is on the primary.
    const bool shellPress = btnDown && !g_wmLastBtnDown;
    const ShellView sv = ShellPointerView(mx, my, shellPress), dv = ShellPrimaryView();
    const int32_t sx = int32_t(int64_t(mx) - sv.x), sy = int32_t(int64_t(my) - sv.y);
    const int32_t dockX = int32_t(int64_t(mx) - dv.x), dockY = int32_t(int64_t(my) - dv.y);
    const bool gestureReleased = releaseLatched || !btnDown;
    if (WmTaskbarUpdateGesture(sx, sy, sv.w, sv.h, sv.output, gestureReleased)) {
        if (gestureReleased) g_wmPrimaryDown = g_wmLastBtnDown = false;
        return;
    }
    if (WmLauncherGesture(sx, sy, sv.w, sv.h, releaseLatched || !btnDown)) {
        if (releaseLatched || !btnDown) g_wmPrimaryDown = g_wmLastBtnDown = false;
        return;
    }
    if (btnDown && !g_wmLastBtnDown)
    {
        const auto captionHit=WmHitTest(mx,my);
        if(WmLauncherVisible()||ShellTaskbarBand(mx,my)||
           captionHit.zone!=WmHitZone::TitleBar)g_titleClicks.Reset();
        DbgPrintf("WM: click at (%d,%d)\n", mx, my);
        // Transient flyouts consume their dismissing clicks. Pinned panels
        // handle only their own controls and let desktop clicks through.
        // The countdown's press is in the modal view under the pointer; the
        // pending-restart menu is on the shell output.
        const ShellView rv = WmRestartPromptModal() ? RestartModalPointerView(mx, my) : sv;
        if (WmRestartPendingPress(sx, sy, sv.w, sv.h) ||
            WmRestartPromptPress(int32_t(int64_t(mx) - rv.x), int32_t(int64_t(my) - rv.y), rv.w, rv.h) ||
            WmVolumeLeftPress(sx, sy, sv.w, sv.h) ||
            WmTrayFlyoutPress(sx, sy, sv.w, sv.h) ||
            WmPerformanceHudPress(sx, sy, sv.w, sv.h))
        {
            if (releaseLatched && !polledDown) {
                g_wmPrimaryDown = false;
                g_wmLastBtnDown = false;
                WmVolumeDrag(sx, false, sv.w, sv.h);
            } else g_wmLastBtnDown = btnDown;
            return;
        }
        // The dock's strip and edge tab. A press outside an open, unpinned
        // sidebar hides the dock and carries on to what lies beneath.
        if (WmDockPress(dockX, dockY, dv.w, dv.h))
        {
            if (WmLauncherVisible()) WmLauncherClose();
            if (releaseLatched && !polledDown) {
                g_wmPrimaryDown = false; g_wmLastBtnDown = false;
                if (WmDockDragActive()) WmDockDrag(dockX, false);
            }
            else g_wmLastBtnDown = btnDown;
            return;
        }
        // If launcher is open, check launcher panel first
        if (WmLauncherVisible())
        {
            // Launcher presses act on the press. A tap's release can arrive in
            // the same pass; consume it here too, or the next tap (such as
            // Cancel on the power prompt) reads as a held button and is lost.
            const auto launcherPressDone=[&] {
                if(releaseLatched&&!polledDown){
                    WmLauncherGesture(sx,sy,sv.w,sv.h,true);
                    g_wmPrimaryDown=false;g_wmLastBtnDown=false;
                }
                else g_wmLastBtnDown=btnDown;
            };
            if (WmLauncherPress(sx, sy, sv.w, sv.h, false))
            {
                launcherPressDone();
                return;
            }
            // Check if clicking the Apps button again (toggle off)
            int tbIdx = WmTaskbarHitTest(sx, sy, sv.w, sv.h);
            if (tbIdx == -3)
            {
                WmLauncherToggle();
                launcherPressDone();
                return;
            }
            // Clicked elsewhere — close launcher
            WmLauncherToggle();
            launcherPressDone();
            return;
        }

        if (WmTaskbarStartGesture(sx, sy, sv.w, sv.h, sv.output)) {
            if (releaseLatched && !polledDown) {
                WmTaskbarUpdateGesture(sx, sy, sv.w, sv.h, sv.output, true);
                g_wmPrimaryDown = g_wmLastBtnDown = false;
            } else g_wmLastBtnDown = btnDown;
            return;
        }

        // Check taskbar first
        int tbIdx = WmTaskbarHitTest(sx, sy, sv.w, sv.h);
        if (tbIdx == -3)
        {
            // "Apps" button — toggle launcher
            WmLauncherToggle();
        }
        else if (tbIdx <= -10)
        {
            WmTaskbarPendingClick(tbIdx);
        }
        else if (tbIdx >= 0)
        {
            Window* tw = WmGetWindow(tbIdx);
            if (tw && tw->proc)
            {
                // Restoring/focusing via the taskbar is a deliberate
                // activation (as on Windows). The kernel withholds the lock
                // until this press is released, so it never reaches the game.
                if (tw->minimized)
                {
                    WmRestoreWindow(tbIdx);
                    WmPointerActivate(tbIdx);
                }
                else if (tw->focused)
                {
                    WmMinimizeWindow(tbIdx);
                }
                else
                {
                    WmSetFocus(tbIdx);
                    WmPointerActivate(tbIdx);
                }
            }
        }
        else if (ShellTaskbarBand(mx, my))
        {
            // Clicked taskbar background — do nothing
        }
        else
        {
        // Button just pressed — do hit test
        WmHitResult hit = WmHitTest(mx, my);

        if (hit.windowIndex >= 0)
        {
            WmSetFocus(hit.windowIndex);
            // Client-decorated windows (GTK CSD, Chromium's tab strip, X11
            // client chrome, popups) are all hosted by waylandd, whose
            // clients move and resize themselves through xdg_toplevel.move /
            // resize or _NET_WM_MOVERESIZE. The kernel used to start a move
            // for any press in a CSD window's top 36 px; that stole GTK's top
            // resize edge (it sits in the shadow margin there) and the first
            // rows of popup menus. Their presses now always reach the client.
            switch (hit.zone)
            {
            case WmHitZone::CloseButton:
            {
                Window* w = WmGetWindow(hit.windowIndex);
                if (w && w->proc)
                {
                    SerialPrintf("WM: close window %d '%s'\n", hit.windowIndex, w->title);
                    // Advisory close follows one path for chrome, keyboard
                    // and the semantic bridge. A save dialog may cancel it.
                    WmRequestCloseWindow(hit.windowIndex);
                }
                break;
            }
            case WmHitZone::MaximizeButton:
                WmToggleMaximize(hit.windowIndex);
                break;
            case WmHitZone::MinimizeButton:
                WmMinimizeWindow(hit.windowIndex);
                break;
            case WmHitZone::DockButton:
                WmDockWindow(hit.windowIndex);
                break;
            case WmHitZone::TitleBar:
            {
                Window* w=WmGetWindow(hit.windowIndex);
                if(w&&g_titleClicks.Press(w->creationIdentity,mx,my,ApicTickCount(),WmMetric(6))){
                    g_wmDragging=false;g_wmDragWindow=-1;
                    WmToggleMaximize(hit.windowIndex);
                }else CompositorBeginWindowMove(hit.windowIndex);
                break;
            }
            default:
                if (const uint8_t edges = WmHitZoneResizeEdges(hit.zone))
                {
                    // Start resize drag from the part's edges.
                    Window* w = WmGetWindow(hit.windowIndex);
                    if (w && w->state != WindowState::Maximized)
                        CompositorBeginWindowResize(hit.windowIndex, edges & 1, edges & 4, edges & 2, edges & 8);
                }
                break;
            }
        }
        } // end else (desktop hit test)
    }
    else if (WmVolumeDragActive())
    {
        // The volume popup is on the shell output.
        const ShellView owner = ShellOwnerView();
        WmVolumeDrag(int32_t(int64_t(mx) - owner.x), btnDown, owner.w, owner.h);
    }
    else if (WmDockDragActive())
    {
        // A latched release ends the drag in this pass (the bottom of the
        // function clears the held state the same way).
        WmDockDrag(dockX, btnDown && !(releaseLatched && !polledDown));
    }
    else if (btnDown && g_wmDragging)
    {
        g_titleClicks.Motion(mx,my);
        const Window* dragged=WmGetWindow(g_wmDragWindow);
        if(!dragged||dragged->state==WindowState::Maximized){
            g_wmDragging=false;g_wmDragWindow=-1;WmDockWindowDragCancel();
        } else {
            WmMoveWindow(g_wmDragWindow,
                         static_cast<int16_t>(mx - g_wmDragOffsetX),
                         static_cast<int16_t>(my - g_wmDragOffsetY));
            WmDockWindowDrag(g_wmDragWindow, mx, my);
        }
    }
    else if (btnDown && g_wmResizing)
    {
        // During resize drag, only update window dimensions (no VFB realloc).
        // The actual VFB reallocation happens on release.
        int16_t dx = static_cast<int16_t>(mx) - g_wmResizeStartMX;
        int16_t dy = static_cast<int16_t>(my) - g_wmResizeStartMY;
        int32_t newX = g_wmResizeStartX;
        int32_t newY = g_wmResizeStartY;
        int32_t newW = g_wmResizeStartW;
        int32_t newH = g_wmResizeStartH;

        if (g_wmResizeRight)
            newW = static_cast<int32_t>(g_wmResizeStartW) + dx;
        if (g_wmResizeBottom)
            newH = static_cast<int32_t>(g_wmResizeStartH) + dy;
        if (g_wmResizeLeft)
        {
            newW = static_cast<int32_t>(g_wmResizeStartW) - dx;
            newX = static_cast<int32_t>(g_wmResizeStartX) + dx;
        }
        if (g_wmResizeTop)
        {
            newH = static_cast<int32_t>(g_wmResizeStartH) - dy;
            newY = static_cast<int32_t>(g_wmResizeStartY) + dy;
        }
        if (newW < static_cast<int32_t>(WM_MIN_WIDTH))
        {
            if (g_wmResizeLeft)
                newX = static_cast<int32_t>(g_wmResizeStartX) +
                       static_cast<int32_t>(g_wmResizeStartW) -
                       static_cast<int32_t>(WM_MIN_WIDTH);
            newW = WM_MIN_WIDTH;
        }
        if (newH < static_cast<int32_t>(WM_MIN_HEIGHT))
        {
            if (g_wmResizeTop)
                newY = static_cast<int32_t>(g_wmResizeStartY) +
                       static_cast<int32_t>(g_wmResizeStartH) -
                       static_cast<int32_t>(WM_MIN_HEIGHT);
            newH = WM_MIN_HEIGHT;
        }

        // Update outer dimensions only — compositor will clip blit to VFB size
        Window* w = WmGetWindow(g_wmResizeWindow);
        if (w)
        {
            w->x = static_cast<int16_t>(newX);
            w->y = static_cast<int16_t>(newY);
            w->clientW = static_cast<uint16_t>(newW);
            w->clientH = static_cast<uint16_t>(newH);
        }
    }
    else if (!btnDown && !releaseLatched)
    {
        // A window move released over the dock's drop target docks it.
        if (g_wmDragging && g_wmDragWindow >= 0)
            WmDockWindowDrop(g_wmDragWindow, mx, my, g_wmDragStartX, g_wmDragStartY);
        // On release, do the actual VFB resize if we were resizing
        if (g_wmResizing && g_wmResizeWindow >= 0)
        {
            Window* w = WmGetWindow(g_wmResizeWindow);
            if (w && w->proc)
            {
                WmResizeWindow(g_wmResizeWindow, w->clientW, w->clientH);
            }
        }
        g_wmDragging = false;
        g_wmDragWindow = -1;
        g_wmResizing = false;
        g_wmResizeWindow = -1;
        g_wmResizeLeft = false;
        g_wmResizeRight = false;
        g_wmResizeTop = false;
        g_wmResizeBottom = false;
    }

    if (releaseLatched && !polledDown)
    {
        if (g_wmDragging && g_wmDragWindow >= 0)
            WmDockWindowDrop(g_wmDragWindow, mx, my, g_wmDragStartX, g_wmDragStartY);
        if (g_wmResizing && g_wmResizeWindow >= 0)
        {
            Window* w = WmGetWindow(g_wmResizeWindow);
            if (w && w->proc)
            {
                WmResizeWindow(g_wmResizeWindow, w->clientW, w->clientH);
            }
        }
        g_wmPrimaryDown = false;
        g_wmDragging = false;
        g_wmDragWindow = -1;
        g_wmResizing = false;
        g_wmResizeWindow = -1;
        g_wmResizeLeft = false;
        g_wmResizeRight = false;
        g_wmResizeTop = false;
        g_wmResizeBottom = false;
        btnDown = false;
    }

    g_wmLastBtnDown = btnDown;
}

// ---------------------------------------------------------------------------
// Clock overlay — rendered directly by the compositor each frame
// ---------------------------------------------------------------------------

static char* FormatUptime(char* buf, uint64_t totalSec)
{
    uint32_t h = static_cast<uint32_t>(totalSec / 3600);
    uint32_t m = static_cast<uint32_t>((totalSec % 3600) / 60);
    uint32_t s = static_cast<uint32_t>(totalSec % 60);

    buf[0] = static_cast<char>('0' + (h / 10) % 10);
    buf[1] = static_cast<char>('0' + h % 10);
    buf[2] = ':';
    buf[3] = static_cast<char>('0' + m / 10);
    buf[4] = static_cast<char>('0' + m % 10);
    buf[5] = ':';
    buf[6] = static_cast<char>('0' + s / 10);
    buf[7] = static_cast<char>('0' + s % 10);
    buf[8] = '\0';
    return buf;
}

static uint32_t MeasureConsoleText(const char* text, const FontAtlas& fa)
{
    uint32_t w = 0;
    while (*text)
    {
        int code = static_cast<int>(static_cast<uint8_t>(*text));
        if (code >= static_cast<int>(fa.firstChar) &&
            code < static_cast<int>(fa.firstChar + fa.glyphCount))
            w += static_cast<uint32_t>(fa.glyphs[code - static_cast<int>(fa.firstChar)].advance);
        ++text;
    }
    return w;
}

static void DrawConsoleText(uint32_t* fb, uint32_t fbStride, uint32_t fbW, uint32_t fbH,
                            const char* text, uint32_t px, uint32_t py,
                            uint32_t colour, const FontAtlas& fa)
{
    while (*text)
    {
        int code = static_cast<int>(static_cast<uint8_t>(*text));
        if (code >= static_cast<int>(fa.firstChar) &&
            code < static_cast<int>(fa.firstChar + fa.glyphCount))
        {
            const GlyphInfo& gi = fa.glyphs[code - static_cast<int>(fa.firstChar)];
            int gw = gi.atlasX1 - gi.atlasX0;
            int gh = gi.atlasY1 - gi.atlasY0;
            int drawX = static_cast<int>(px) + gi.bearingX;
            int drawY = static_cast<int>(py) + fa.ascent - gi.bearingY;

            for (int row = 0; row < gh; ++row)
            {
                int absY = drawY + row;
                if (absY < 0 || static_cast<uint32_t>(absY) >= fbH) continue;
                for (int col = 0; col < gw; ++col)
                {
                    int absX = drawX + col;
                    if (absX < 0 || static_cast<uint32_t>(absX) >= fbW) continue;
                    uint8_t cov = fa.pixels[(gi.atlasY0 + row) *
                        static_cast<int>(fa.atlasWidth) + (gi.atlasX0 + col)];
                    if (cov > 0)
                    {
                        uint32_t r = ((colour >> 16) & 0xFF) * cov / 255;
                        uint32_t g = ((colour >> 8) & 0xFF) * cov / 255;
                        uint32_t b = (colour & 0xFF) * cov / 255;
                        fb[absY * fbStride + absX] = (r << 16) | (g << 8) | b;
                    }
                }
            }
            px += static_cast<uint32_t>(gi.advance);
        }
        ++text;
    }
}

// Draw the uptime clock in the top-right corner of the backbuffer.
static void CompositorDrawClock()
{
    uint32_t* dst = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
    uint32_t stride = g_backBuffer ? g_backBufStride : g_physFbStride;
    if (!dst) return;

    uint64_t uptimeSec = ApicTickCount() / 1000;
    char buf[16];
    FormatUptime(buf, uptimeSec);

    constexpr uint32_t padding = 4;
    constexpr uint32_t colour = 0x00FF00; // green
    uint32_t lineH = static_cast<uint32_t>(g_fontAtlas.lineHeight);
    uint32_t textW = MeasureConsoleText(buf, g_fontAtlas);
    uint32_t x = g_deskWidth - textW - padding;
    uint32_t y = padding;

    // Clear background rect
    for (uint32_t row = y; row < y + lineH + 2 && row < g_deskHeight; ++row)
        for (uint32_t col = x > 2 ? x - 2 : 0; col < g_deskWidth; ++col)
            dst[row * stride + col] = 0x000000;

    DrawConsoleText(dst, stride, g_deskWidth, g_deskHeight, buf, x, y, colour, g_fontAtlas);
    MarkDirtyRows(y, y + lineH + 2);
}

// The boot splash in legacy mode, on every output of the back buffer
// (19 Dec RTX photo: during the 5-minute BROOK_SYSTEM check head 1 showed the
// union buffer's never-painted pixels as noise, and head 0 a stale uptime
// clock over the splash). Repaints in full when the buffer or the outputs
// change, else only the bar and text rows when the splash text changes.
// Returns false when there is no splash to draw (the clock is drawn then).
static bool CompositorDrawBootSplash()
{
    if (!BootLogoActive() || !g_backBuffer || !g_deskWidth || !g_deskHeight) return false;
    struct Shown {
        uint32_t* buffer; uint32_t width, height, stride, outputs;
        OutputRect rects[OutputMax];
        bool operator==(const Shown& o) const {
            if (buffer != o.buffer || width != o.width || height != o.height || stride != o.stride ||
                outputs != o.outputs) return false;
            for (uint32_t i = 0; i < outputs; ++i) if (!(rects[i] == o.rects[i])) return false;
            return true;
        }
    };
    static Shown shown{};
    static uint64_t shownKey = 0;
    Shown now{g_backBuffer, g_deskWidth, g_deskHeight, g_backBufStride, g_deskOutputCount, {}};
    for (uint32_t i = 0; i < g_deskOutputCount; ++i) now.rects[i] = g_deskOutputs[i];
    const uint64_t tick = ApicTickCount();
    const uint64_t key = BootLogoDisplayKey(tick);
    const bool full = !(now == shown);
    if (!full && key == shownKey) return true;
    if (full) {
        // Pixels outside every output (and the whole buffer before the
        // first paint) are black, not whatever the allocation held.
        for (uint32_t y = 0; y < g_deskHeight; ++y)
            memset(g_backBuffer + uint64_t(y) * g_backBufStride, 0, uint64_t(g_deskWidth) * 4);
    }
    const OutputRect whole{0, 0, g_deskWidth, g_deskHeight};
    const uint32_t n = g_deskOutputCount ? g_deskOutputCount : 1;
    for (uint32_t i = 0; i < n; ++i) {
        const OutputRect& o = g_deskOutputCount ? g_deskOutputs[i] : whole;
        if (!o.w || !o.h || o.x < 0 || o.y < 0 || o.right() > g_deskWidth || o.bottom() > g_deskHeight) continue;
        const auto rows = BootLogoRender(g_backBuffer + uint64_t(o.y) * g_backBufStride + uint32_t(o.x),
                                         o.w, o.h, g_backBufStride, full, tick);
        if (rows.end > rows.first) MarkDirtyRect(o.x, o.y + int64_t(rows.first), o.right(), o.y + int64_t(rows.end));
    }
    if (full) MarkAllDirty();
    shown = now;
    shownKey = key;
    return true;
}

// Base64-encode an RGB frame (from a BGRA/XRGB pixel buffer with `stride`
// pixels per row) over serial, delimited by `TAG BEGIN w h` / `TAG END` so the
// host can extract + decode it to a PNG. Gives in-guest visual verification
// without a host display.
static void DumpFrameBase64(const uint32_t* px, uint32_t w, uint32_t h,
                            uint32_t stride, const char* tag)
{
    if (!px || w == 0 || h == 0) return;
    SerialPrintf("%s BEGIN %u %u\n", tag, w, h);

    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[97];
    uint32_t li = 0;
    uint8_t grp[3]; uint32_t gi = 0;
    auto flushGroup = [&](uint32_t valid) {
        uint32_t v = (grp[0] << 16) | (grp[1] << 8) | grp[2];
        line[li++] = b64[(v >> 18) & 0x3F];
        line[li++] = b64[(v >> 12) & 0x3F];
        line[li++] = (valid > 1) ? b64[(v >> 6) & 0x3F] : '=';
        line[li++] = (valid > 2) ? b64[v & 0x3F] : '=';
        if (li >= 72) { line[li] = '\0'; SerialPuts(line); SerialPuts("\n"); li = 0; }
    };

    for (uint32_t y = 0; y < h; ++y)
    {
        const uint32_t* row = px + static_cast<uint64_t>(y) * stride;
        for (uint32_t x = 0; x < w; ++x)
        {
            uint32_t p = row[x];
            grp[gi++] = (p >> 16) & 0xFF;  // R
            if (gi == 3) { flushGroup(3); gi = 0; }
            grp[gi++] = (p >> 8) & 0xFF;   // G
            if (gi == 3) { flushGroup(3); gi = 0; }
            grp[gi++] = p & 0xFF;          // B
            if (gi == 3) { flushGroup(3); gi = 0; }
        }
    }
    if (gi > 0) { for (uint32_t k = gi; k < 3; ++k) grp[k] = 0; flushGroup(gi); }
    if (li > 0) { line[li] = '\0'; SerialPuts(line); SerialPuts("\n"); }
    SerialPrintf("%s END\n", tag);
}

// Periodic low-res thumbnail of the GPU-composited scanout.
static void DumpGpuThumbnail()
{
    uint64_t pairingEpoch=0;
    if (WmCaptureProtectionEpoch() || !RtxPairingCaptureTryStamp(pairingEpoch)) return;
    const GpuCompositorOps* gpu = GpuCompositorGet();
    if (!gpu || !gpu->CaptureThumb) return;
    static uint32_t thumb[256 * 144];
    uint32_t tw = 0, th = 0;
    uint32_t count = gpu->CaptureThumb(thumb, 256 * 144, &tw, &th);
    if (count == 0 || tw == 0 || th == 0 || !RtxPairingCaptureCanExport(pairingEpoch)) return;
    DumpFrameBase64(thumb, tw, th, tw, "GPUTHUMB");
}

// One-shot full-resolution frame dump for GPU-vs-CPU text-fidelity parity.
// GPU mode: read back the full scanout at 1:1 (GPUFULL). CPU mode: dump
// g_backBuffer directly (CPUFULL). Same encoder → directly diffable.
static void DumpFullFrameOnce()
{
    uint64_t pairingEpoch=0;
    if (WmCaptureProtectionEpoch() || !RtxPairingCaptureTryStamp(pairingEpoch)) return;
    if (CompositorGpuActive())
    {
        const GpuCompositorOps* gpu = GpuCompositorGet();
        if (!gpu || !gpu->CaptureFull) return;
        uint32_t fw = 0, fh = 0;
        const uint32_t* full = gpu->CaptureFull(&fw, &fh);
        if (full && fw && fh && RtxPairingCaptureCanExport(pairingEpoch))
            DumpFrameBase64(full, fw, fh, fw, "GPUFULL");
    }
    else if (g_backBuffer && RtxPairingCaptureCanExport(pairingEpoch))
    {
        DumpFrameBase64(g_backBuffer, g_deskWidth, g_deskHeight,
                        g_backBufStride, "CPUFULL");
    }
}

// ---------------------------------------------------------------------------
// GPU composition present path. Composes the frame on the GPU via textured-quad
// draws into the scanout render-target and presents it. The CPU has rendered the
// wallpaper into g_backBuffer (and, in WM mode, chrome into the chrome layer and
// taskbar/launcher into the overlay layer); window content is composited here
// from per-window GPU textures (no CPU memcpy of window pixels into the
// framebuffer). See gpu_compositor.h.
// ---------------------------------------------------------------------------

// Compose one textured layer into the scanout via the GL DRAW pipeline. Single
// dispatch point. opacity is 255 (opaque) for most layers; window content and
// chrome pass the window's opacity so translucent windows composite correctly.
static inline void GpuComposeLayer(const GpuCompositorOps* gpu, GpuTexId src,
                                   uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                                   int32_t dx, int32_t dy, uint32_t dw, uint32_t dh,
                                   bool alphaBlend, uint32_t opacity = 255)
{
    gpu->DrawQuad(src, sx, sy, sw, sh, dx, dy, dw, dh, opacity, alphaBlend);
}

// Compose a screen-space rectangle of a full-screen source texture 1:1 into the
// scanout, clamped to the screen. opacity/alphaBlend let the same helper compose
// the translucent per-window chrome layer or the taskbar/launcher overlay.
static void GpuComposeSrcRect(const GpuCompositorOps* gpu, GpuTexId tex,
                              int x, int y, int w, int h,
                              uint32_t opacity, bool alphaBlend)
{
    if (w <= 0 || h <= 0 || !tex) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x >= (int)g_deskWidth || y >= (int)g_deskHeight) return;
    if (x + w > (int)g_deskWidth)  w = (int)g_deskWidth  - x;
    if (y + h > (int)g_deskHeight) h = (int)g_deskHeight - y;
    if (w <= 0 || h <= 0) return;
    GpuComposeLayer(gpu, tex, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h,
                    (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, alphaBlend, opacity);
}

// Small cached nine-slice patches: no per-frame allocation, upload or blur.
static void EnsureShadowTexture(const GpuCompositorOps* gpu) {
    if(!g_shadowTex){
        constexpr unsigned size=BROOK_CHROME_SHADOW_SIZE, height=BROOK_CHROME_SHADOW_ATLAS_HEIGHT;
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<size;++x)
            g_shadowPixels[y*size+x]=brook_chrome_shadow_atlas_pixel(x,y);
        g_shadowTex=gpu->CreateTexture(size,height,reinterpret_cast<uint64_t>(g_shadowPixels),true);
        if(g_shadowTex)gpu->UpdateTexture(g_shadowTex,0,0,size,height);
    }
}
// A window's surface record (stage 1.3): virgl takes the shadow class and
// glass radii from it rather than deriving its own geometry.
static BrookDesktopSurface GpuWindowSurface(const Window* w,const ChromeSurfaceEffects& effects) {
    ChromeFrameSurfaceModel m{};
    m.clientDecorated=w->noChrome;m.maximised=w->state==WindowState::Maximized;m.focused=w->focused;
    m.outer={w->x,w->y,int(w->outerWidth()),int(w->outerHeight())};
    m.client={w->clientX(),w->clientY(),int(w->clientW),int(w->clientH)};
    m.opacity=w->opacity;m.fullWindowBlur=w->blurRadius!=0;
    return ChromeFrameSurface(m,effects);
}
static void GpuComposeShadow(const GpuCompositorOps* gpu,const BrookDesktopSurface& surface) {
    if(!g_shadowTex || !surface.shadow || !surface.shadowAlpha)return;
    for(unsigned piece=0;piece<8;++piece){
        BrookChromeShadowPiece p{};
        if(!brook_chrome_shadow_variant_piece(surface.x,surface.y,surface.width,surface.height,surface.shadowSpread,
                                              surface.shadowCorner,piece,surface.shadow,surface.flags,&p))continue;
        GpuComposeLayer(gpu,g_shadowTex,p.sx,p.sy,p.sw,p.sh,p.dx,p.dy,p.dw,p.dh,true,surface.shadowAlpha);
    }
}

// Compose the chrome layer's decoration rects for one window at its opacity.
// The chrome texture holds only the titlebar + 4 borders (transparent elsewhere),
// so a translucent window's frame blends over whatever is behind it.
static void GpuComposeChrome(const GpuCompositorOps* gpu, const Window* w, uint32_t opacity)
{
    if (!g_chromeTex) return;
    if (w->noChrome)
    {
        const WmRect block = WmCaptionOverlayRect(*w);
        if (block.w > 0 && block.h > 0)
            GpuComposeSrcRect(gpu, g_chromeTex, block.x, block.y, block.w, block.h, opacity, true);
        return;
    }
    int ox = w->x, oy = w->y;
    int ow = (int)w->outerWidth(), oh = (int)w->outerHeight();
    int cx = w->clientX(), cy = w->clientY();
    int cw = (int)w->clientW, ch = (int)w->clientH;
    GpuComposeSrcRect(gpu, g_chromeTex, ox, oy, ow, cy - oy, opacity, true);                 // titlebar + top border
    GpuComposeSrcRect(gpu, g_chromeTex, ox, cy + ch, ow, (oy + oh) - (cy + ch), opacity, true); // bottom border
    GpuComposeSrcRect(gpu, g_chromeTex, ox, cy, cx - ox, ch, opacity, true);                 // left border
    GpuComposeSrcRect(gpu, g_chromeTex, cx + cw, cy, (ox + ow) - (cx + cw), ch, opacity, true); // right border
}

// Compose the frosted-glass backdrop under a screen rect: a quad sampling the
// blurred backdrop (the scene up to the BlurBarrier) at the rect's screen
// position, drawn opaque just before translucent content/glass blends on top.
static void GpuComposeRectBlur(const GpuCompositorOps* gpu, int x, int y, int wd, int hd)
{
    if (!gpu->BlurBarrier) return;
    if (x < 0) { wd += x; x = 0; }
    if (y < 0) { hd += y; y = 0; }
    if (x >= (int)g_deskWidth || y >= (int)g_deskHeight) return;
    if (x + wd > (int)g_deskWidth)  wd = (int)g_deskWidth  - x;
    if (y + hd > (int)g_deskHeight) hd = (int)g_deskHeight - y;
    if (wd <= 0 || hd <= 0) return;
    gpu->DrawQuad(GPU_TEX_BLUR_BACKDROP, 0, 0, 0, 0,
                  (uint32_t)x, (uint32_t)y, (uint32_t)wd, (uint32_t)hd, 255, false);
}

static void GpuComposeTitleBlur(const GpuCompositorOps* gpu,const Window* w,const BrookDesktopSurface& surface) {
    const int height=w->clientY()-w->y,width=w->outerWidth();
    const auto& mask=WmChromeMaterial().top;
    // The record's top radius is the material mask's (0 when maximised).
    const unsigned radius=width<int(surface.radii[0]*2)?0:surface.radii[0];
    if(!radius){GpuComposeRectBlur(gpu,w->x,w->y,width,height);return;}
    // At most five corner bands plus the body: retain the existing GPU quad
    // budget. Conservative insets leave a sharp rim, never an opaque halo
    // outside the antialiased material. Masks/tints are cached, scene blur is live.
    const unsigned step=(radius+4)/5;
    unsigned row=0;
    while(row<radius && row<unsigned(height)){
        const unsigned inset=mask.inset[row];unsigned next=row+step;
        if(next>radius)next=radius;
        if(next>unsigned(height))next=height;
        GpuComposeRectBlur(gpu,w->x+inset,w->y+row,width-2*inset,next-row);row=next;
    }
    if(row<unsigned(height))GpuComposeRectBlur(gpu,w->x,w->y+row,width,height-row);
}

// Frosted backdrop under a window's whole outer rect (full-window glass): the
// blurred scene shows through the translucent client area and the titlebar glass.
static void GpuComposeWindowBlur(const GpuCompositorOps* gpu, const Window* w)
{
    GpuComposeRectBlur(gpu, w->x, w->y, (int)w->outerWidth(), (int)w->outerHeight());
}

// Draw the original client quad. GPU viewport clipping preserves the texture
// mapping on every edge, including intentionally scaled client buffers.
static void GpuDrawWindowContent(const GpuCompositorOps* gpu, const Window* w,
                                 const WinTexEntry& e, uint32_t scrW, uint32_t scrH,
                                 uint32_t opacity)
{
    const auto content=WmSnapshotContent(w->wmId? w->wmId-1:WM_MAX_WINDOWS);
    if (!e.tex || !content.live || e.incarnation!=content.incarnation ||
        (content.externalCaptured ? (!e.owned || e.generation!=content.generation) : e.owned)) return;
    int dx = w->clientX(), dy = w->clientY();
    int dw = w->clientW,  dh = w->clientH;
    GpuQuadBounds bounds{};
    if(dw<=0 || dh<=0 || !GpuWindowQuad(dx,dy,uint32_t(dw),uint32_t(dh),scrW,scrH,bounds))return;
    if (e.premultiplied)
        gpu->DrawPremultipliedQuad(e.tex,0,0,e.w,e.h,dx,dy,uint32_t(dw),uint32_t(dh),opacity);
    else GpuComposeLayer(gpu,e.tex,0,0,e.w,e.h,dx,dy,uint32_t(dw),uint32_t(dh),e.alpha,opacity);
}

static void EnsureDesktopTex(const GpuCompositorOps* gpu)
{
    if (g_desktopTex && g_desktopTexPtr == g_backBuffer) return;
    if (g_desktopTex) { gpu->DestroyTexture(g_desktopTex); g_desktopTex = 0; }
    if (!g_backBuffer || g_managedBackBufferPages) return;
    g_desktopTex = gpu->CreateTexture(g_backBufStride, g_deskHeight,
                                      reinterpret_cast<uint64_t>(g_backBuffer), false);
    g_desktopTexPtr = g_backBuffer;
    g_desktopTexNeedsFull = true;   // upload the whole desktop on first use
}

static void EnsureChromeTex(const GpuCompositorOps* gpu)
{
    if (g_chromeTex || !g_chromeBuffer) return;
    g_chromeTex = gpu->CreateTexture(g_backBufStride, g_deskHeight,
                                     reinterpret_cast<uint64_t>(g_chromeBuffer), true);
    g_chromeTexNeedsFull = true;
}

static void EnsureOverlayTex(const GpuCompositorOps* gpu)
{
    if (g_overlayTex || !g_overlayBuffer) return;
    g_overlayTex = gpu->CreateTexture(g_backBufStride, g_deskHeight,
                                      reinterpret_cast<uint64_t>(g_overlayBuffer), true);
    g_overlayTexNeedsFull = true;
}

// Resolve a window's content source buffer. Wayland windows expose w->vfb;
// legacy framebuffer processes expose p->fbVirtual. Returns false if neither.
static bool WindowContentSource(Window* w, uint64_t* vaddr,
                                uint32_t* srcW, uint32_t* srcH)
{
    uint32_t* vfb=nullptr;uint32_t stride=0;uint64_t bytes=0;
    WmSnapshotVfb(w,&vfb,&stride,&bytes);
    if (vfb && stride && bytes)
    {
        *vaddr = reinterpret_cast<uint64_t>(vfb);
        *srcW  = stride;
        *srcH  = static_cast<uint32_t>(bytes / stride / 4);
        return (*srcW && *srcH);
    }
    Process* p = w->proc;
    if (p) {
        CompositorMutexGuard snapshot(&p->framebufferLock);
        if (p->fbVirtual && p->fbVfbWidth && p->fbVfbHeight) {
            *vaddr=reinterpret_cast<uint64_t>(p->fbVirtual);
            *srcW=p->fbVfbWidth;*srcH=p->fbVfbHeight;return true;
        }
    }
    return false;
}

static void CompositorPresentGPU(uint32_t dirtyMinY, uint32_t dirtyMaxY)
{
    FrameTimingScope framePhase(FramePhase::TextureUpload);
    const GpuCompositorOps* gpu = GpuCompositorGet();
    if (!gpu) return;
    uint32_t scrW = 0, scrH = 0;
    gpu->GetSize(&scrW, &scrH);
    if (scrW == 0 || scrH == 0) return;

    // 1. Desktop layer: WALLPAPER ONLY (per-window chrome and the taskbar/launcher
    //    live in separate alpha layers, below). Upload only the changed rows: the
    //    wallpaper is invalidated by its repaint, independently of overlay damage.
    //    A full 1920x1080 re-upload every
    //    frame would waste ~8MB of DMA. The window content layer is a separate
    //    texture, so window animation does NOT dirty this.
    EnsureDesktopTex(gpu);
    if (!g_desktopTex) return;
    if (CompositorKernelScreen()) {
        UploadLayerTexture(gpu,g_desktopTex,0,0,g_deskWidth,g_deskHeight,0);
        gpu->BeginFrame(0);
        GpuComposeLayer(gpu,g_desktopTex,0,0,g_deskWidth,g_deskHeight,
                        0,0,g_deskWidth,g_deskHeight,false);
        gpu->EndFrame();
        return;
    }
    if (g_desktopTexNeedsFull)
    {
        UploadLayerTexture(gpu,g_desktopTex,0,0,g_deskWidth,g_deskHeight,0);
        g_desktopTexNeedsFull = false;
    }
    else if (!WmIsActive() && dirtyMinY < dirtyMaxY)
    {
        uint32_t maxY = dirtyMaxY > g_deskHeight ? g_deskHeight : dirtyMaxY;
        if (maxY > dirtyMinY)
            UploadLayerTexture(gpu,g_desktopTex,0,dirtyMinY,g_deskWidth,maxY-dirtyMinY,0);
    }

    // 1b. Chrome layer: the per-window decorations as an alpha texture, uploaded
    //     only on decoration/geometry changes. (WM mode populates it; in
    //     legacy mode g_chromeBuffer is null and this is skipped.)
    bool useChromeLayer = g_chromeBuffer != nullptr;
    if (useChromeLayer)
    {
        EnsureChromeTex(gpu);
        if (g_chromeTex)
        {
            if (g_chromeTexNeedsFull)
            {
                UploadLayerTexture(gpu,g_chromeTex,0,0,g_deskWidth,g_deskHeight,1);
                g_chromeTexNeedsFull = false;
            }

        }
        else useChromeLayer = false;
    }

    // 1c. Overlay layer (taskbar + launcher) as an alpha texture. (WM mode
    //     populates it; in legacy mode g_overlayBuffer is null and this is skipped.)
    bool useOverlayLayer = WmIsActive() && g_overlayBuffer &&
                           g_localShellCache.valid && EnsureOverlayBuffer();
    if (useOverlayLayer)
    {
        EnsureOverlayTex(gpu);
        if (g_overlayTex)
        {
            if (g_overlayTexNeedsFull)
            {
                UploadLayerTexture(gpu,g_overlayTex,0,0,g_deskWidth,g_deskHeight,2);
                g_overlayTexNeedsFull = false;
            }
            else if (g_shellUploadMinY < g_shellUploadMaxY)
                UploadLayerTexture(gpu, g_overlayTex, 0, g_shellUploadMinY, g_deskWidth,
                                   g_shellUploadMaxY - g_shellUploadMinY, 2);
            g_shellUploadMinY = ~uint32_t(0);
            g_shellUploadMaxY = 0;
        }
        else useOverlayLayer = false;
    }

    // 2. Cursor sprite: upload the same composed frame used by CPU drawing.
    if (!g_cursorTex)
    {
        g_cursorTex = gpu->CreateTexture(CURSOR_FRAME_MAX, CURSOR_FRAME_MAX,
                                         reinterpret_cast<uint64_t>(g_cursorFrame.pixels), true);
    }
    if (g_cursorTex && (!g_cursorUploadValid || !CursorFramesEqual(g_cursorUploaded,g_cursorFrame))){
        UploadLayerTexture(gpu,g_cursorTex,0,0,g_cursorFrame.width,g_cursorFrame.height,3);
        g_cursorUploaded=g_cursorFrame;g_cursorUploadValid=true;
    }

    int sorted[WM_MAX_WINDOWS];
    uint32_t wcount = WmGetZOrder(sorted, WM_MAX_WINDOWS);

    // 3. Ensure + upload per-window content textures.
    for (uint32_t i = 0; i < wcount; ++i)
    {
        int idx = sorted[i];
        Window* w = WmGetWindow(idx);
        if (!w || !w->visible || w->minimized) continue;
        const auto publication=WmSnapshotContent(idx);
        if (!publication.live || publication.externalCaptured) continue;
        uint64_t vaddr; uint32_t sw, sh;
        if (!WindowContentSource(w, &vaddr, &sw, &sh)) continue;

        // Pick the content-dirty signal matching the source buffer that
        // WindowContentSource resolved. Wayland windows expose w->vfb and
        // signal new content via w->vfbDirty; legacy framebuffer processes
        // (terminals, the kernel console, DOOM) expose p->fbVirtual and signal
        // via p->fbDirty. The GPU path used to only honour w->vfbDirty, so
        // legacy-fb windows were uploaded once (while still empty) and never
        // refreshed — leaving their client areas black. Honour both.
        Process* p = w->proc;
        bool isWayland = (w->vfb && w->vfbStride && w->vfbBytes);
        bool contentDirty = isWayland ? (w->vfbDirty != 0)
                                      : (p && p->fbDirty != 0);

        // SHM Wayland buffers carry meaningful alpha (including GTK CSD
        // shadows). waylandd forces XRGB buffers opaque before publishing.
        // Legacy framebuffers and external GL targets retain XRGB behavior.
        bool contentAlpha = isWayland;

        WinTexEntry& e = g_winTex[idx];
        if (e.tex && (e.incarnation!=publication.incarnation || e.owned || e.vfb != reinterpret_cast<uint32_t*>(vaddr) || e.w != sw || e.h != sh || e.alpha != contentAlpha))
        {
            DestroyWindowTexture(gpu,e);
        }
        if (!e.tex)
        {
            e.tex = gpu->CreateTexture(sw, sh, vaddr, contentAlpha);
            e.vfb = reinterpret_cast<uint32_t*>(vaddr);
            e.w = sw; e.h = sh;
            e.alpha = contentAlpha;e.incarnation=publication.incarnation;
            e.generation=publication.generation;
            contentDirty = true;   // force first upload
        }
        if (e.tex && contentDirty)
        {
            gpu->UpdateTexture(e.tex, 0, 0, sw, sh);
            if (isWayland) WmAcknowledgeContent(idx,publication);
            else if (p)    p->fbDirty = 0;
        }
    }

    // 4. Compose into the scanout RT.
    framePhase.Change(FramePhase::QuadRecord);
    if (CompositorGlassActive() || WmLauncherVisible()) EnsureShadowTexture(gpu);
    gpu->BeginFrame(0);

    // Base: desktop = wallpaper (chrome and taskbar/launcher are separate alpha
    // layers composited below). Client areas show wallpaper. In legacy (non-WM)
    // mode the backbuffer carries the full legacy scene, so this one quad presents
    // it and the chrome/overlay layers are absent.
    GpuComposeLayer(gpu, g_desktopTex, 0, 0, g_deskWidth, g_deskHeight,
                    0, 0, g_deskWidth, g_deskHeight, false);

    // Windows back-to-front. Each window composites as a UNIT — content then its
    // chrome — at the window's opacity, so a higher window's translucent frame
    // blends over a lower window's content correctly.
    //
    // Glass (blur) windows additionally emit a per-window BlurBarrier just before
    // their backdrop: the driver snapshots + blurs everything drawn so far (the
    // scene strictly below this window) and the window's backdrop quad samples it,
    // so the frosted scene shows through the entire window (e.g. a translucent
    // terminal), not just the titlebar. The barrier is per-window and in z-order,
    // and the driver supports multiple barriers per frame, so each glass window
    // frosts exactly what is beneath it — including lower glass windows — giving
    // correct occlusion/blend order for 3+ interleaved or stacked glass windows.
    auto effBlur    = [&](const Window* w) -> uint32_t {
        uint32_t b = w->blurRadius; if (g_gpuTestBlur) b = g_gpuTestBlur; return b;
    };
    auto effOpacity = [&](const Window* w) -> uint32_t {
        if(__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE)&BROOK_APPEARANCE_PERFORMANCE)return 255;
        uint32_t o = w->opacity; if (g_gpuTestOpacity) o = g_gpuTestOpacity; return o;
    };
    auto isGlass    = [&](const Window* w) -> bool {
        return CompositorGlassActive() && CompositorMaterialBlur()>0 && useChromeLayer && gpu->BlurBarrier && !w->noChrome && effBlur(w) > 0;
    };

    // Single strict back-to-front pass. Each window composites as a unit
    // (content then chrome) at its opacity, so a higher window's translucent
    // frame/content blends over lower windows correctly. A glass window first
    // emits a BlurBarrier — the driver snapshots + blurs everything drawn so far
    // (i.e. everything strictly below this window) — then draws that frosted
    // backdrop over its whole outer rect, then its translucent content, then
    // chrome. Because the barrier is per-window and in z-order, each glass window
    // frosts exactly what is beneath it, including lower glass windows. The driver
    // supports multiple barriers per frame; correct for 3+ interleaved/stacked
    // glass windows (BRO-185).
    // Bound rounded backdrops and cached shadow patches within the quad budget;
    // lower windows use opaque title bars rather than sampling a stale backdrop.
    const ChromeSurfaceEffects effects=WmChromeSurfaceEffects();
    for (uint32_t i = 0; i < wcount; ++i)
    {
        int idx = sorted[i];
        Window* w = WmGetWindow(idx);
        if (!w || !w->visible || w->minimized) continue;
        uint32_t op = effOpacity(w);
        const BrookDesktopSurface surface=GpuWindowSurface(w,effects);
        // Shadows on the top ChromeShadowWindowLimit windows (quad budget).
        if(i+ChromeShadowWindowLimit>=wcount)GpuComposeShadow(gpu,surface);
        if(surface.material==BROOK_DESKTOP_MATERIAL_GLASS && surface.kind==BROOK_DESKTOP_SURFACE_FRAME &&
           CompositorMaterialBlur()>0 && i+ChromeGlassWindowLimit>=wcount && !isGlass(w)) {
            gpu->BlurBarrier(CompositorMaterialBlur());
            GpuComposeTitleBlur(gpu,w,surface);
        }
        if (isGlass(w) && i+ChromeGlassWindowLimit>=wcount)
        {
            gpu->BlurBarrier(effBlur(w));                               // blur everything below this window
            GpuComposeWindowBlur(gpu, w);                              // frosted backdrop over the whole window
        }
        if (w->glassBodyFlags) {
            const uint32_t tint = WmCurrentPalette().launcher | 0xff000000u;
            if (!g_bodyFallbackTex)
                g_bodyFallbackTex = gpu->CreateTexture(1,1,reinterpret_cast<uint64_t>(&g_bodyFallbackPixel),false);
            if (g_bodyFallbackTex) {
                if (g_bodyFallbackPixel != tint) {
                    g_bodyFallbackPixel = tint;
                    gpu->UpdateTexture(g_bodyFallbackTex,0,0,1,1);
                }
                GpuComposeLayer(gpu,g_bodyFallbackTex,0,0,1,1,w->clientX(),w->clientY(),w->clientW,w->clientH,false,255);
            }
        }
        GpuDrawWindowContent(gpu, w, g_winTex[idx], scrW, scrH, op);   // content (translucent for glass)
        if (useChromeLayer)
            GpuComposeChrome(gpu, w, op);
    }

    if (useOverlayLayer) {
        const auto& cache = g_localShellCache;
        BrookDesktopSurface records[WM_SHELL_SURFACE_LIMIT]{};
        unsigned shadows = 0;
        for (unsigned i = cache.count; i > 0; --i) {
            records[i - 1] = g_localShellRecords[i - 1];
            if (records[i - 1].shadow == BROOK_DESKTOP_SHADOW_PANEL && ++shadows > ChromeShadowShellLimit)
                records[i - 1].shadow = BROOK_DESKTOP_SHADOW_NONE;
        }
        if (CompositorGlassActive() && CompositorMaterialBlur() && gpu->BlurBarrier && cache.count) {
            gpu->BlurBarrier(CompositorMaterialBlur());
            for (unsigned i = 0; i < cache.count; ++i) {
                const auto& r = records[i];
                if (r.material != BROOK_DESKTOP_MATERIAL_GLASS) continue;
                // Leave only the curved corners sharp. The centre of the
                // top and bottom edges shares the same blurred backdrop.
                const int radius = r.radii[0];
                const int width = r.width, height = r.height;
                GpuComposeRectBlur(gpu, r.x, r.y + radius, width, height - 2 * radius);
                if (radius) {
                    const int inner = width - 2 * radius;
                    GpuComposeRectBlur(gpu, r.x + radius, r.y, inner, radius);
                    GpuComposeRectBlur(gpu, r.x + radius, r.y + height - radius, inner, radius);
                }
            }
        }
        for (unsigned i = 0; i < cache.count; ++i) {
            const auto& r = records[i];
            GpuComposeShadow(gpu, r);
            GpuComposeSrcRect(gpu, g_overlayTex, r.x, r.y, r.width, r.height, r.opacity, true);
        }
    }
    // Cursor (alpha) on top of everything.
    if (!WmPointerCaptureActive() && __atomic_load_n(&g_defaultCursorVisible, __ATOMIC_ACQUIRE) && g_cursorTex &&
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
        !brook::BdwCursorBlocksSoftware() &&
#endif
        MouseIsAvailable())
    {
        int32_t mx = 0, my = 0;
        MouseGetPosition(&mx, &my);
        int cx = mx - g_cursorFrame.hotX, cy = my - g_cursorFrame.hotY;
        // Crop the SOURCE rect (cursor-texture space) when the sprite straddles a
        // screen edge. Clamping only the destination (as before) left the source
        // at (0,0,W,H), so at the left/top edges the pointer was squashed/shifted
        // instead of cleanly clipped.
        int sx = 0, sy = 0;
        int sw = (int)g_cursorFrame.width, sh = (int)g_cursorFrame.height;
        int dx = cx, dy = cy;
        if (dx < 0) { sx = -dx; sw += dx; dx = 0; }
        if (dy < 0) { sy = -dy; sh += dy; dy = 0; }
        if (dx + sw > (int)scrW) sw = (int)scrW - dx;
        if (dy + sh > (int)scrH) sh = (int)scrH - dy;
        if (sw > 0 && sh > 0)
            GpuComposeLayer(gpu, g_cursorTex, (uint32_t)sx, (uint32_t)sy,
                            (uint32_t)sw, (uint32_t)sh,
                            (uint32_t)dx, (uint32_t)dy,
                            (uint32_t)sw, (uint32_t)sh, true);
    }

    gpu->EndFrame();
}

static void CompositorExpirePresentLease()
{
    bool expired;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        const uint64_t now=ApicTickCount();
        expired=g_presentLease.Expire(now);
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if(g_nvGlassLeases.Expire(now)) {
            if(DesktopNvRendererOwnedBy(g_presentLease.owner))g_presentLease.Clear();
            g_scanoutNeedsRepair=true;
            expired=true;
        }
#endif
    }
    if(expired)CompositorMarkDirty();
}
static bool GopShadowEnsure()
{
    const uint64_t pages=(uint64_t(g_physFbWidth)*g_physFbHeight*4+4095)/4096;
    if(g_gopShadow && g_gopShadowWidth==g_physFbWidth && g_gopShadowHeight==g_physFbHeight)return true;
    g_gopShadowValid=false;
    if(pages>g_gopShadowPages){
        auto buffer=VmmAllocPages(pages,VMM_WRITABLE,MemTag::Device,0);
        if(!buffer)return false;
        if(g_gopShadowPages)VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(g_gopShadow)),g_gopShadowPages);
        g_gopShadow=reinterpret_cast<uint32_t*>(buffer.raw());g_gopShadowPages=pages;
    }
    g_gopShadowWidth=g_physFbWidth;g_gopShadowHeight=g_physFbHeight;
    return true;
}
// ---------------------------------------------------------------------------
// GOP / DisplayOps output adapter (display_output.h). The active DisplayOps
// (GOP, bochs, vmware, virtio, or a managed linear driver) is one output at
// the desktop origin with the compositor's framebuffer geometry. It has no
// back buffers: AcquireBack hands out the live framebuffer and Present is
// the front-buffer row copy the software flip always did.
// ---------------------------------------------------------------------------
// Set by CompositorFlipSoftware before Present: whether the row shadow is
// allocated (GopShadowEnsure) for this frame.
static bool g_gopPresentShadow=false;
static uint32_t GopOutputCount() { return g_physFbWidth && g_physFbHeight ? 1u : 0u; }
// dst is zeroed by the caller; the last byte stays NUL. Kept a plain loop:
// unrolled copies cost more than a 16-byte name is worth.
static void CopyOutputName(char (&dst)[16], const char* src)
{
#pragma clang loop unroll(disable) vectorize(disable)
    for(uint32_t i=0;src[i] && i+1<sizeof(dst);++i)dst[i]=src[i];
}
static bool GopOutputInfo(uint32_t id, OutputInfo* out)
{
    const uint64_t packed=__atomic_load_n(&g_publishedGopDims,__ATOMIC_ACQUIRE);
    const uint32_t w=static_cast<uint32_t>(packed),h=static_cast<uint32_t>(packed>>32);
    if(id || !out || !w || !h)return false;
    *out=OutputInfo{};
    out->id=0;out->connected=true;out->enabled=true;
    out->x=0;out->y=0;out->w=w;out->h=h;
    out->stride=g_physFbStride*4;out->format=OutputFormatXrgb8888;
    out->refreshMhz=OutputNominalRefreshMhz;
    out->scalePercent=WmGetAppliedScale();
    CopyOutputName(out->name,"BROOK-1");
    const DisplayOps* display=DisplayGetActive();
    CopyOutputName(out->make,display && display->name ? display->name : "display");
    return true;
}
static int GopOutputEnable(uint32_t id) { return id ? -1 : 0; }
static int GopOutputDisable(uint32_t) { return -1; }
static bool GopOutputAcquire(uint32_t id, OutputBuffer* out)
{
    if(id || !out || !g_physFb)return false;
    *out={reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(g_physFb)),0,g_physFbStride*4,0};
    return true;
}
// Called with g_scanoutMappingLock held, from CompositorFlipSoftware. The
// output is at 0,0, so its local damage rows are back-buffer rows.
static int GopOutputPresent(uint32_t id, const OutputBuffer& buffer, const DamageRects& damage)
{
    DamageRect bounds{};
    if(id || !buffer.cpu || !g_backBuffer)return -1;
    if(!damage.Bounds(&bounds))return 0;
    if(const auto* presenter=g_primaryPresenter){
        const int r=presenter->present(g_backBuffer,g_backBufStride,g_physFbWidth,g_physFbHeight,damage);
        if(r==kPresenterBusy){g_scanoutNeedsRepair=true;return 0;}
        if(r>=0)return r;
        // The flip backend failed and put the GOP surface back: copy a full frame there.
        g_primaryPresenter=nullptr;
        if(g_gopShadowValid)GopShadowInvalidate();
        return GopOutputPresent(id,buffer,DamageRects::Full(g_physFbWidth,g_physFbHeight));
    }
    const bool full=damage.full,shadow=g_gopPresentShadow;
    const uint32_t minY=static_cast<uint32_t>(bounds.y0),maxY=static_cast<uint32_t>(bounds.y1);
    auto* framebuffer=reinterpret_cast<uint32_t*>(buffer.cpu);
    const uint32_t framebufferStride=buffer.stride/4;
    const uint64_t rowBytes=uint64_t(g_physFbWidth)*4;
    auto copyRow=[&](uint32_t y){
        __builtin_memcpy(framebuffer+y*framebufferStride,g_backBuffer+y*g_backBufStride,rowBytes);
    };
    uint32_t flushMin=minY,flushMax=maxY;
    if(shadow){
        const auto r=GopRowFilterCopy(g_backBuffer,g_backBufStride,g_gopShadow,g_physFbWidth,g_physFbWidth,
                                      minY,maxY,!full,copyRow);
        g_idleStats.rowsCopied+=r.copied;g_idleStats.rowsSkipped+=r.skipped;g_idleStats.bytesCopied+=r.copied*rowBytes;
        flushMin=r.minY;flushMax=r.maxY;
        if(full && minY==0 && maxY==g_deskHeight)g_gopShadowValid=true;
    }else{
        for(uint32_t y=minY;y<maxY;++y)copyRow(y);
        g_idleStats.rowsCopied+=maxY-minY;g_idleStats.bytesCopied+=(maxY-minY)*rowBytes;
    }
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
    // The GOP now holds the complete software frame; arm it (latched at vblank).
    if(full && minY==0 && maxY==g_deskHeight)brook::BdwScanoutFlipReturnToGop();
#endif
    if(flushMin>=flushMax)return 0;
    brook::DisplayFlush(flushMin,flushMax);
    return 1;
}
static uint32_t GopOutputPoll(uint32_t) { return uint32_t(OutputFlipState::Idle); }
static void GopOutputPanicPresent(uint32_t id, const uint8_t*, uint32_t) { if(!id)DisplayPanicPresent(); }
static const OutputBackendOps g_gopOutputOps={
    "display",GopOutputCount,GopOutputInfo,GopOutputEnable,GopOutputDisable,GopOutputAcquire,
    GopOutputPresent,GopOutputPoll,nullptr,nullptr,nullptr,GopOutputPanicPresent,
};

__attribute__((noinline)) void CompositorGetOutputs(OutputLayout& out)
{
    OutputEnumerate(out);
    bool any=false;
    for(uint32_t i=0;i<out.count;++i)any|=out.enabled(i);
    if(any)return;
    // Before the adapter is registered: the framebuffer is the one output.
    uint32_t w=0,h=0;
    CompositorSnapshotPhysDims(&w,&h);
    const uint64_t generation=out.generation;
    out=OutputLayout{};
    out.generation=generation;
    if(!w || !h)return;
    out.count=1;
    out.outputs[0].connected=out.outputs[0].enabled=true;
    out.outputs[0].w=w;out.outputs[0].h=h;
    out.outputs[0].refreshMhz=OutputNominalRefreshMhz;out.outputs[0].scalePercent=100;
    CopyOutputName(out.outputs[0].name,"BROOK-1");
}

static void CompositorRegisterOutputs() { (void)OutputRegisterBackend(&g_gopOutputOps); }

#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static uint32_t NvGlassOutputHead(const OutputBackendOps* backend) {
    if(!backend || backend==&g_gopOutputOps)return 0;
    return NvGlassIsSecondary(backend)?1u:NvGlassHeads;
}
#endif

void CompositorSetPrimaryPresenter(const CompositorPrimaryPresenter* presenter)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    g_primaryPresenter=presenter;
    // Whichever side takes over gets one complete frame.
    g_scanoutNeedsRepair=true;
    if(g_gopShadowValid)GopShadowInvalidate();
    CompositorWake();
}

// Pacing probe (bridge `nv-disp driver desktop anim on|off`): a 32-row strip above the
// taskbar of every output with a white square that moves 16 px per compositor frame, drawn over
// the composed frame. It damages every frame on every output (a 60 fps animation for the
// vblank pacing measurement) and shows dropped or doubled frames as visible judder.
static bool g_pacingProbe=false;
static uint32_t g_pacingProbeFrame=0;
void CompositorSetPacingProbe(bool on)
{
    __atomic_store_n(&g_pacingProbe,on,__ATOMIC_RELEASE);
    if(!on)g_needsFullRepaint=true;   // repaint what the strip covered
    CompositorMarkDirty();CompositorWake();
}
bool CompositorPacingProbe(){return __atomic_load_n(&g_pacingProbe,__ATOMIC_ACQUIRE);}
static void DrawPacingProbe()
{
    if(!__atomic_load_n(&g_pacingProbe,__ATOMIC_ACQUIRE) || !g_backBuffer || !g_deskWidth)return;
    constexpr uint32_t rows=32,step=16;
    const uint32_t frame=g_pacingProbeFrame++;
    const OutputRect whole{0,0,g_deskWidth,g_deskHeight};
    const uint32_t n=g_deskOutputCount?g_deskOutputCount:1;
    for(uint32_t i=0;i<n;++i){
        const OutputRect& o=g_deskOutputCount?g_deskOutputs[i]:whole;
        if(o.w<=rows || o.h<rows || o.x<0 || o.y<0 || o.right()>g_deskWidth || o.bottom()>g_deskHeight)continue;
        // Just above the taskbar: damage is one row span, and the taskbar rows already
        // change every frame, so the probe adds 32 rows rather than spanning the screen.
        const uint32_t top=WmDesktopHeight(o.h);
        const uint32_t y0=uint32_t(o.y)+(top>=rows && top<=o.h ? top-rows : 0);
        const uint32_t sq=(frame*step)%(o.w-rows);
        for(uint32_t y=0;y<rows;++y){
            uint32_t* row=g_backBuffer+uint64_t(y0+y)*g_backBufStride+o.x;
            for(uint32_t x=0;x<o.w;++x)row[x]=x>=sq && x<sq+rows ? 0xffffffffu : 0xff202020u;
        }
        MarkDirtyRect(o.x,y0,o.right(),y0+rows);
    }
}

const uint32_t* CompositorPresentSource(uint32_t* stridePixels)
{
    if(stridePixels)*stridePixels=g_backBufStride;
    return g_backBuffer;
}

// D3: the desktop follows the union of the enabled outputs. When an output joins or
// leaves (registry generation), the back buffer becomes union-sized (a separate buffer;
// the framebuffer-sized one stays the TTY's) or returns to the framebuffer-sized one,
// then the pointer bounds, the WM layout and a full repaint follow. Compositor thread,
// between frames. The desktop never shrinks below the firmware framebuffer.
[[maybe_unused]] static void CompositorApplyOutputExtent()
{
    static uint64_t seen=0;
    const uint64_t generation=OutputGeneration();
    if(generation==seen || !g_baseBackBuffer || g_managedBackBufferPages)return;
    seen=generation;
    OutputLayout layout;
    CompositorGetOutputs(layout);
    uint32_t w=0,h=0;
    OutputDesktopExtent(layout,&w,&h);
    if(w<g_physFbWidth)w=g_physFbWidth;
    if(h<g_physFbHeight)h=g_physFbHeight;
    if(w>8192 || h>4320)return;                       // 66 MB at 7680x2160; refuse anything larger
    const bool spans=w!=g_physFbWidth || h!=g_physFbHeight;
    OutputRect rects[OutputMax]{};uint32_t count=0;
    if(spans)for(uint32_t i=0;i<layout.count;++i)if(layout.enabled(i))rects[count++]=layout.rect(i);
    if(w==g_deskWidth && h==g_deskHeight && count==g_deskOutputCount){
        bool same=true;for(uint32_t i=0;i<count;++i)same&=rects[i]==g_deskOutputs[i];
        if(same)return;
    }
    uint32_t* buffer=g_baseBackBuffer;uint32_t stride=g_physFbStride;
    if(spans){
        stride=(w+63)&~63u;
        const uint64_t pages=(uint64_t(stride)*h*4+4095)/4096;
        if(pages>g_unionBackBufferPages){
            // The old union buffer is kept rather than freed: readers outside this thread
            // (debug captures) may still hold it until the next frame.
            const VirtualAddress va=VmmAllocPages(pages,VMM_WRITABLE,MemTag::Device,0);
            if(!va){SerialPrintf("COMPOSITOR: %ux%u desktop buffer allocation failed; staying %ux%u\n",w,h,g_deskWidth,g_deskHeight);return;}
            g_unionBackBuffer=reinterpret_cast<uint32_t*>(va.raw());g_unionBackBufferPages=pages;
        }
        buffer=g_unionBackBuffer;
    }
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        // Keep what the primary already shows; the rest is repainted below.
        // Start from black: a legacy-mode frame (boot splash, disk check)
        // may present before anything paints the new outputs' area.
        if(buffer!=g_backBuffer && spans)
            for(uint32_t y=0;y<h;++y)memset(buffer+uint64_t(y)*stride,0,uint64_t(w)*4);
        if(buffer!=g_backBuffer && g_backBuffer){
            const uint32_t copyW=g_deskWidth<w?g_deskWidth:w,copyH=g_deskHeight<h?g_deskHeight:h;
            for(uint32_t y=0;y<copyH;++y)
                memcpy(buffer+uint64_t(y)*stride,g_backBuffer+uint64_t(y)*g_backBufStride,uint64_t(copyW)*4);
        }
        g_backBuffer=buffer;g_backBufStride=stride;g_deskWidth=w;g_deskHeight=h;
        for(uint32_t i=0;i<count;++i)g_deskOutputs[i]=rects[i];
        g_deskOutputCount=count;
        g_scanoutNeedsRepair=true;
        if(g_gopShadowValid)GopShadowInvalidate();
        if(g_displayGeneration)++g_displayGeneration;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if(g_nvGlassLeases.Reset(g_displayGeneration) &&
           DesktopNvRendererOwnedBy(g_presentLease.owner))g_presentLease.Clear();
#endif
        PublishPhysDims(w,h);
    }
    g_needsFullRepaint=true;
    CompositorSyncPointerOutputs();
    MarkAllDirty();
    if(WmIsActive())WmApplyDisplaySize(w,h);
    CompositorMarkDirty();
    SerialPrintf("COMPOSITOR: desktop %ux%u over %u output(s), stride=%u\n",w,h,count?count:1u,stride);
}

// The pointer moves over the union of the enabled outputs.
static void CompositorSyncPointerOutputs()
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    OutputRect rects[OutputMax];
    uint32_t n=0;
    for(uint32_t i=0;i<layout.count;++i)if(layout.enabled(i))rects[n++]=layout.rect(i);
    MouseSetOutputBounds(rects,n);
}

__attribute__((noinline)) bool CompositorGetOutputRect(uint32_t index, OutputRect* rect)
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    if(!layout.enabled(index))return false;
    if(rect)*rect=layout.rect(index);
    return true;
}

OutputRect CompositorPrimaryOutputRect()
{
    OutputRect rect{};
    (void)CompositorGetOutputRect(0,&rect);
    return rect;
}

#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
// One compositor path when a GPU is present (glass_cpu_policy.h). Under g_scanoutMappingLock.
static CpuScanoutStats g_cpuScanout{};
static_assert(sizeof(CompositorCpuScanoutReport::frames)/sizeof(uint64_t)==uint32_t(CpuScanoutVerdict::Count),"verdicts");
static CpuScanoutVerdict CompositorCpuScanoutVerdictLocked(uint64_t tick)
{
    const auto renderer=DesktopNvRendererState();
    CpuScanoutState s{};
    s.attached=renderer.attached;s.everAttached=renderer.everAttached;
    s.attachedTick=renderer.attachedTick;s.detachedTick=renderer.detachedTick;
    s.gpu=s.attached || s.everAttached || NvGlassAvailable();
    for(uint32_t i=0;i<NvGlassHeads;++i)
        if(g_nvGlassLeases.presentedAt[i]>s.lastGlassTick)s.lastGlassTick=g_nvGlassLeases.presentedAt[i];
    // Kernel-owned screens Glass refuses to present over (CompositorPresentNvGlass -11):
    // the lock screen, the kernel console, the boot logo, the manual power-off screen.
    s.locked=CompositorKernelScreen() || !WmIsActive() || !TtyDisplaySuppressed() || BootLogoActive() ||
             ShutdownReadyForManualPowerOff();
    s.shutdown=!ShutdownLaunchAllowed();
    const auto verdict=CpuScanoutPolicy(s,tick);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    // G15: after renderer loss the protected pairing slots stay pinned. The
    // CPU recovery presenter must not flip over them or reuse them; only the
    // successor's neutral frame and clean retirement release them.
    if(__atomic_load_n(&g_rtxPairingScanoutHold,__ATOMIC_ACQUIRE) &&
       (verdict==CpuScanoutVerdict::Recovery || verdict==CpuScanoutVerdict::Degraded))
        return CpuScanoutVerdict::Refuse;
#endif
    return verdict;
}
#endif
CompositorCpuScanoutReport CompositorReadCpuScanout()
{
    CompositorCpuScanoutReport r{};
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    for(uint32_t i=0;i<uint32_t(CpuScanoutVerdict::Count);++i)r.frames[i]=g_cpuScanout.frames[i];
    r.violations=g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Degraded)];
    r.refused=g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Refuse)];
    r.presenterRefused=NvDispCpuScanoutRefused();
    r.verdict=uint32_t(CompositorCpuScanoutVerdictLocked(ApicTickCount()));
#endif
    return r;
}

static bool CompositorFlipSoftware(bool clientFrame = false, bool hardwareCursor = false,
                                   bool* allOutputs = nullptr)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
    // A kernel flip buffer may be on screen: the GOP must receive a complete
    // frame before it is re-armed (no GPU present is in flight here).
    const bool flipAway=!g_gopWriter && !g_presentLease.Active(ApicTickCount()) && brook::BdwScanoutFlipAwayFromGop();
    bool full=g_scanoutContainsLeasedFrame || g_scanoutNeedsRepair || flipAway;
#else
    bool full=g_scanoutContainsLeasedFrame || g_scanoutNeedsRepair;
#endif
    const uint64_t tick=ApicTickCount();
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    const uint32_t glassHeads=g_nvGlassLeases.ActiveMask(g_displayGeneration,tick);
    // Published before the lease check, so the NV presenter's poll hook cannot flush
    // deferred software damage between Glass frames either.
    const auto cpuVerdict=CompositorCpuScanoutVerdictLocked(tick);
    NvDispSetCpuScanoutBlocked(!CpuScanoutAllowed(cpuVerdict));
#endif
    // Another writer owns the framebuffer: what it holds is no longer ours.
    if(g_gopWriter || g_presentLease.Active(tick)){
        if (hardwareCursor) DisplayPrepareCursor(nullptr, 0, 0);
        if(g_gopShadowValid)GopShadowInvalidate();
        return false;
    }
    if(!g_physFb || !g_backBuffer)return false;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    // Glass attached and alive: the CPU path never writes scanout, even between Glass
    // frames (lease lapse, EAGAIN backoff, a present failure). The last Glass frame stays
    // on screen and Glass retries/redraws; a later CPU takeover repaints in full.
    if(!CpuScanoutAllowed(cpuVerdict)){
        if(!full && g_dirtyMinY>=g_dirtyMaxY)return true;
        const bool first=!g_cpuScanout.lastRefusedTick;
        ++g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Refuse)];
        if(first || tick-g_cpuScanout.lastRefusedTick>=10000)
            KPrintf("compositor: CPU frame withheld, Glass owns the display (lease lapsed or retrying) count=%lu\n",
                    (unsigned long)g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Refuse)]);
        g_cpuScanout.lastRefusedTick=tick;
        if (hardwareCursor) DisplayPrepareCursor(nullptr, 0, 0);
        if(g_gopShadowValid)GopShadowInvalidate();
        // The scanout still holds Glass's frame (g_scanoutContainsLeasedFrame), so a
        // later CPU takeover repaints in full; Glass itself redraws on its next present.
        ClearDirty();
        return false;
    }
#endif
    if (!full && g_dirtyMinY >= g_dirtyMaxY) {
        if (hardwareCursor) DisplayCommitCursor();
        return true;
    }
    // The lease ended during this frame: its back buffer lacks the taskbar.
    // Keep the dirty span; the next frame repaints fully before scanout.
    if(g_backBufferOverlayOmitted)return false;
    const bool shadow=GopShadowEnsure();
    if(!shadow)++g_idleStats.shadowUnavailable;
    // An untrusted shadow is refreshed by one complete frame, after which only
    // rows whose pixels changed reach the framebuffer.
    // A flip presenter never reads or refreshes the GOP shadow (it repairs its own
    // buffers by age), so an invalid shadow must not force every frame full there:
    // that pushed a full 4K frame on each 16 ms fallback tick (23 ms cadence).
    if(shadow && !g_gopShadowValid && !g_primaryPresenter)full=true;
    // The scanout still contains the renderer's frame if its lease expired
    // during this loop. Replace the whole frame on software takeover.
    uint32_t minY=full?0:g_dirtyMinY;
    uint32_t maxY=full?g_deskHeight:g_dirtyMaxY;
    if(maxY>g_deskHeight)maxY=g_deskHeight;
    const DamageRects rects=g_dirtyRects;const bool all=g_dirtyAll;
    ClearDirty();
    if(minY>=maxY)return false;
    ++g_idleStats.softwareFlips;g_idleStats.rowsDirty+=maxY-minY;
    if(g_rendererCapsOwner)++g_cpuFramesOverRenderer; // a CPU frame while a renderer is registered
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    ++g_cpuScanout.frames[uint32_t(cpuVerdict)];
    if(cpuVerdict==CpuScanoutVerdict::Degraded){
        // A CPU frame reaches scanout although a GPU compositor is present and none of
        // boot / lock / shutdown / the recovery window applies. Must stay 0.
        if(!g_cpuScanout.lastViolationTick || tick-g_cpuScanout.lastViolationTick>=10000)
            KLog("compositor: CPU scanout while a GPU compositor is present (Glass %s) count=%lu",
                 DesktopNvRendererState().attached?"attached but silent":"gone past the recovery window",
                 (unsigned long)g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Degraded)]);
        g_cpuScanout.lastViolationTick=tick;
    }
#endif
    if(full)++g_idleStats.fullFlips;
    // Present the damage to every output, clipped to its rectangle. The row
    // span is the damage: full-width rows of the desktop.
    g_gopPresentShadow=shadow;
    // Rect damage (D3); a whole-desktop mark or an empty list (a writer that set only the
    // row span) falls back to full-width rows.
    const DamageRects damage=full ? DamageRects::Full(g_deskWidth,g_deskHeight) :
        (all || rects.empty()) ? DamageRects::Rows(minY,maxY,g_deskWidth) : rects;
    NoteFrameDamage(damage,full,all);
    bool flushed=false;
    OutputLayout outputs;
    CompositorGetOutputs(outputs);
    bool presentedAny=false, everyOutput=true;
    for(uint32_t i=0;i<outputs.count;++i){
        const auto* backend=outputs.backends[i];
        if(!outputs.enabled(i) || !backend || !backend->Present)continue;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if(glassHeads&(1u<<NvGlassOutputHead(backend)))continue;
#endif
        const DamageRects local=DamageClipToOutput(damage,outputs.rect(i));
        if(local.empty())continue;
        OutputBuffer buffer{};
        const uint32_t id=outputs.backendIds[i];
        if(backend->AcquireBack && !backend->AcquireBack(id,&buffer)){everyOutput=false;continue;}
        presentedAny=true;
        const bool sent=backend->Present(id,buffer,local)>0;
        everyOutput &= sent;
        flushed |= sent;
    }
    // No registered output (the layout fell back to the framebuffer size):
    // the framebuffer itself is the one output.
    if(!presentedAny && !outputs.backends[0]
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
       && !(glassHeads&1u)
#endif
       ){
        OutputBuffer buffer{};
        if(GopOutputAcquire(0,&buffer))flushed=GopOutputPresent(0,buffer,damage)>0;
    }
    if(allOutputs)*allOutputs=flushed && everyOutput;
    // Cursor, chrome and kernel-console redraws cannot establish app health.
    if (flushed && clientFrame) CompositorRecordDesktopPresent();
    if(g_scanoutContainsLeasedFrame){
        ++g_softwareTakeover.count;
        g_softwareTakeover.lastAgeMs=tick-g_leasedFrameTick;
    }
    if (hardwareCursor) DisplayCommitCursor();
    g_scanoutContainsLeasedFrame=false;
    if(minY==0 && maxY==g_deskHeight)g_scanoutNeedsRepair=false;
    return true;
}

// Called under the frame lock. Push a complete kernel-owned frame after any
// renderer writer or lease has drained. The compositor no longer draws the desktop.
static bool CompositorDrawManualPowerOff()
{
    static constexpr char message[] = "It's now safe to turn off this computer";
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if (!g_physFb || !g_deskWidth || !g_deskHeight ||
            g_gopWriter || g_presentLease.Active(ApicTickCount())) return false;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        if(g_nvGlassLeases.ActiveMask(g_displayGeneration,ApicTickCount()))return false;
#endif
        TtySuppressDisplay(true);
        DisplayPowerSetIdle(0);
        DisplayPrepareCursor(nullptr, 0, 0);
        DisplayCommitCursor();
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
        BdwCursorUpdate(0, false, 0, 0, nullptr, 0, 0, 0);
#endif
        g_cursorVisible = false;
        auto* pixels = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
        const uint32_t stride = g_backBuffer ? g_backBufStride : g_physFbStride;
        for (uint32_t y = 0; y < g_deskHeight; ++y)
            memset(pixels + y * stride, 0, g_deskWidth * sizeof(*pixels));
        const auto& largeFont = DesktopFontForScale(200);
        const auto& font = MeasureConsoleText(message, largeFont) <= g_deskWidth &&
                           uint32_t(largeFont.lineHeight) <= g_deskHeight ? largeFont : g_fontAtlas;
        const uint32_t width = MeasureConsoleText(message, font);
        const uint32_t height = uint32_t(font.lineHeight);
        // Centred on the primary output (the framebuffer), not across a multi-output desktop.
        const uint32_t x = g_physFbWidth > width ? (g_physFbWidth - width) / 2 : 0;
        const uint32_t y = g_physFbHeight > height ? (g_physFbHeight - height) / 2 : 0;
        DrawConsoleText(pixels, stride, g_deskWidth, g_deskHeight, message, x, y, 0xffffff, font);
        if (!g_backBuffer) {
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
            BdwScanoutFlipReturnToGop();
#endif
            DisplayFlush(0, g_deskHeight);
            GopShadowInvalidate();
            g_scanoutContainsLeasedFrame = false;
            g_scanoutNeedsRepair = false;
            return true;
        }
        g_backBufferOverlayOmitted = false;
        MarkDirtyRows(0, g_deskHeight);
    }
    return CompositorFlipSoftware();
}

CompositorIdleStats CompositorReadIdleStats(bool reset)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const auto s=g_idleStats;if(reset)g_idleStats={};return s;
}
// Only the compositor writes this image. Operator captures copy the same
// private backbuffer, without reading a potentially stale hardware front.
static void CaptureLockedFrame(uint64_t epoch)
{
    CompositorMutexGuard guard(&g_debugFrameLock);
    ExpireDebugFrameLocked();
    if (g_debugFrame.state!=DebugFrameState::Pending ||
        g_debugFrameSessionEpoch!=SessionLockCaptureEpoch()) return;
    if (g_debugFramePairingCapture.exact || g_debugFrameOverlay || g_debugFrameWindowId || g_debugFrameWindowFill) {
        g_debugFrame.state=DebugFrameState::Failed;
        return;
    }
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if (!g_backBuffer || g_physFbWidth>g_deskWidth || g_physFbHeight>g_deskHeight) return;
    if (!EnsureDebugFrameBufferLocked(uint64_t(g_physFbWidth)*g_physFbHeight*4)) return;
    auto* dst=reinterpret_cast<uint32_t*>(g_debugFrameBuffer.raw());
    for (uint32_t y=0;y<g_physFbHeight;++y)
        memcpy(dst+uint64_t(y)*g_physFbWidth,g_backBuffer+uint64_t(y)*g_backBufStride,g_physFbWidth*4);
    g_debugFrameCleanAddress=0;
    g_debugFrame.width=g_debugFrame.stride=g_physFbWidth;
    g_debugFrame.height=g_physFbHeight;
    g_debugFrame.address=g_debugFrameBuffer.raw();
    g_debugFrame.source=BROOK_DEBUG_FRAME_SOURCE_FRONT;
    g_debugFrame.epoch=epoch;
    g_debugFrame.tick=ApicTickCount();
    g_debugFrameDeadline=g_debugFrame.tick+DEBUG_FRAME_LEASE_MS;
    g_debugFrameProtectionEpoch=WmCaptureProtectionEpoch();
    g_debugFrame.state=DebugFrameState::Ready;
}

static void DrawLockScreen(const SessionLockView& view)
{
    BlitWallpaper();
    for (uint32_t y=0;y<g_deskHeight;++y) {
        auto* row=g_backBuffer+uint64_t(y)*g_backBufStride;
        for (uint32_t x=0;x<g_deskWidth;++x) row[x]=((row[x]&0xfcfcfcu)>>2)|0xff000000u;
    }
    char clock[24]{}, masked[LockPasswordMax+1]{};
    RtcFormatTaskbar(clock,RtcNowLocal(),false);
    OutputLayout layout;
    CompositorGetOutputs(layout);
    for (uint32_t i=0;i<layout.count;++i) {
        if (!layout.enabled(i)) continue;
        const auto rect=layout.rect(i);
        if(rect.x<0 || rect.y<0)continue;
        auto text=[&](const char* line,int y,const FontAtlas& font,uint32_t colour){
            const auto width=MeasureConsoleText(line,font);
            if (width<=rect.w && y>=0 && y+font.lineHeight<=int(rect.h))
                DrawConsoleText(g_backBuffer,g_backBufStride,g_deskWidth,g_deskHeight,line,
                                rect.x+(rect.w-width)/2,rect.y+y,colour,font);
        };
        const int middle=int(rect.h/2);
        const auto& title=DesktopFontForScale(200);
        text(clock,middle-105,title,0xffffff);
        text("Session locked",middle-49,title,0xffffff);
        if (view.credential==LockCredential::Absent) {
            text("Press Enter or click to unlock",middle+14,g_fontAtlas,0xdce9fa);
        } else if (view.credential==LockCredential::Invalid) {
            text("Local password unavailable",middle+14,g_fontAtlas,0xf1b7ae);
        } else {
            const uint32_t fieldWidth=rect.w>420?400:rect.w;
            const int left=rect.x+int(rect.w-fieldWidth)/2;
            if (middle+12+34<=int(rect.h) && rect.x+int(rect.w)<=int(g_deskWidth) &&
                rect.y+int(rect.h)<=int(g_deskHeight)) {
                for (int y=middle+12;y<middle+46;++y) {
                    auto* row=g_backBuffer+uint64_t(rect.y+y)*g_backBufStride+left;
                    for (uint32_t x=0;x<fieldWidth;++x)
                        row[x]=(x<2 || x+2>=fieldWidth || y<middle+14 || y>=middle+44)
                            ? 0xff526b89 : 0xff161f2b;
                }
            }
            const uint32_t glyph=MeasureConsoleText("*",g_fontAtlas);
            const uint32_t capacity=glyph && fieldWidth>20 ? (fieldWidth-20)/glyph : 0;
            const uint32_t shown=view.entered<capacity?view.entered:capacity;
            for (uint32_t j=0;j<shown;++j) masked[j]='*';
            masked[shown]=0;
            text(shown?masked:"Password",middle+18,g_fontAtlas,0xffffff);
            const char* status="Type your password, then press Enter";
            if (view.result==LockResult::Checking) status="Checking password";
            if (view.result==LockResult::Incorrect) status="Incorrect password. Try again shortly.";
            if (view.result==LockResult::Unavailable) status="Password check unavailable. Try again shortly.";
            text(status,middle+60,g_fontAtlas,0xdce9fa);
        }
        if (AgentStatusAvailable()) text("Agent active",middle+93,g_fontAtlas,0xdce9fa);
    }
}

static void CompositorLockedFrame()
{
    const uint64_t epoch=__atomic_add_fetch(&g_compositorEpoch,1,__ATOMIC_ACQ_REL);
    DrainDeferredPageFrees(epoch);
    ShellServiceBeginFrame(ApicTickCount());
    static uint64_t paintedEpoch, paintedRevision, paintedDisplay, paintedMinute;
    const auto lockEpoch=SessionLockCaptureEpoch();
    const bool newLock=paintedEpoch!=lockEpoch;
    if (newLock) {
        WmDiscardLockedInput();
        TtySuppressDisplay(true);
        g_cursorVisible=false;
        g_direct={};
        if (g_primaryPresenter && g_primaryPresenter->setHole) g_primaryPresenter->setHole(nullptr);
    }
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        g_presentLease.Clear();
        if (g_gopWriter) {
            g_gopWriterRevoked=true;
            return;
        }
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        g_nvGlassLeases={};
        g_nvGlassPrimaryPresented=false;
#endif
    }
    if (!g_backBuffer) return;
    SessionLockTick();
    if (!SessionLocked()) {
        WmDiscardLockedInput();
        CompositorMarkDirty();
        return;
    }
    if (!newLock) {
        InputEvent event{};
        bool local=false;
        while (InputPollSeatEvent(&event,&local)) SessionLockSeatEvent(event,local);
    }
    const auto view=SessionLockRead();
    const auto minute=RtcNow()/60;
    if (newLock || paintedRevision!=view.revision || paintedDisplay!=g_displayGeneration || paintedMinute!=minute) {
        DisplayPrepareCursor(nullptr,0,0);
        DisplayCommitCursor();
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
        BdwCursorUpdate(0,false,0,0,nullptr,0,0,0);
#endif
        {
            CompositorMutexGuard geometry(&g_scanoutMappingLock);
            if (!g_backBuffer) return;
            DrawLockScreen(view);
            g_backBufferOverlayOmitted=false;
        }
        bool all=false;
        if (CompositorGpuActive()) {
            CompositorPresentGPU(0,g_deskHeight);
            all=true;
        } else {
            CompositorFlipSoftware(false,false,&all);
        }
        if (all) {
            paintedEpoch=lockEpoch;
            paintedRevision=view.revision;
            paintedDisplay=g_displayGeneration;
            paintedMinute=minute;
        }
    }
    CaptureLockedFrame(epoch);
}

#include "compositor_snip.inc"

static void CompositorLoop()
{
    CompositorMutexGuard displayFrame(&g_linearDisplayFrameLock);
    FrameTimingScope framePhase(FramePhase::Preparation);
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    {
        CompositorMutexGuard capture(&g_debugFrameLock);
        ExpireDebugFrameLocked();
        if (g_debugFrame.state==DebugFrameState::Pending && !g_debugFrameOverlay &&
            !g_debugFrameWindowFill && !g_debugFrameWindowId && !CompositorKernelScreen() &&
            !ShutdownReadyForManualPowerOff() && !WmCaptureProtectionEpoch())
            TryCaptureNvFrameLocked(false,!g_physFb);
    }
#endif
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    bool pairingObstructed=CompositorKernelScreen() || !g_physFb || ShutdownReadyForManualPowerOff();
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    pairingObstructed=PairingFixtureService() || pairingObstructed;
#else
    pairingObstructed=PairingRuntimeService() || pairingObstructed;
#endif
    if(g_rtxPairingDesktop) {
        g_rtxPairingDesktop->Service(ApicTickCount(),pairingObstructed);
        if(g_rtxPairingDesktop->Cleaning())CompositorServicePairingCleanupLocked();
    }
    CompositorServicePairingRendererLossLocked();
#endif
    if (!g_physFb) return;
    const uint64_t frameStartNs=FrameNowNs();
    CompositorExpirePresentLease();
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if (SessionLocked()) { CompositorLockedFrame(); return; }
#else
    if (SessionLocked()) { DebugPairingDesktopLocked(); CompositorLockedFrame(); return; }
#endif
    if (SnipOwnsScreen()) { CompositorSnipFrame(); return; }
    if (ShutdownReadyForManualPowerOff()) {
        static uint64_t presentedDisplay;
        const uint64_t epoch = __atomic_add_fetch(&g_compositorEpoch, 1, __ATOMIC_ACQ_REL);
        DrainDeferredPageFrees(epoch);
        if (presentedDisplay != g_displayGeneration && CompositorDrawManualPowerOff())
            presentedDisplay = g_displayGeneration;
        if (presentedDisplay == g_displayGeneration)
            CaptureCompletedDebugFrame(epoch, {g_physFb, g_physFbWidth, g_physFbHeight, g_physFbStride}, true);
        return;
    }
    ++g_idleStats.loops;
    g_backBufferOverlayOmitted=false;
    // Apply material changes at a frame boundary so chrome and GPU backdrops
    // agree. The theme is re-resolved first if the backend's backdrop-blur
    // capability changed (renderer start or exit, lease loss, GPU fault).
    {
        const uint64_t tick=ApicTickCount();CompositorBlurReason why{};
        const bool blur=CompositorBackendBlur(tick,&why);
        if(blur!=__atomic_load_n(&g_backendBlurLatched,__ATOMIC_ACQUIRE))CompositorNoteBlurChange(blur,why,tick);
        __atomic_store_n(&g_backendBlurLatched,blur,__ATOMIC_RELEASE);
        WmSetBackendBlur(blur);
        CompositorLogGlassPath(blur,why);
    }
    const auto material=WmResolvedAppearance();
    const auto previousMaterial=__atomic_load_n(&g_materialFrame,__ATOMIC_ACQUIRE);
    if(material!=previousMaterial){
        if((material^previousMaterial)&BROOK_APPEARANCE_PERFORMANCE){
            CompositorMutexGuard geometry(&g_scanoutMappingLock);
            g_materialFlipRate.Note(ApicTickCount());
        }
        __atomic_store_n(&g_materialFrame,material,__ATOMIC_RELEASE);CompositorMarkDirty();
    }
    // Keep the same splash through display takeover and asynchronous asset loading.
    if(BootLogoActive() && WmIsActive()) {
        const bool pending=__atomic_load_n(&g_bootAssetsPending,__ATOMIC_ACQUIRE);
        static unsigned previous=0;
        const unsigned stage=pending?96:100;
        if(previous!=stage) {
            previous=stage;BootLogoProgress(stage,pending?"Desktop assets":"Ready");
            if(g_backBuffer)for(uint32_t y=0;y<g_physFbHeight;++y)
                memcpy(const_cast<uint32_t*>(g_physFb)+y*g_physFbStride,g_backBuffer+y*g_backBufStride,g_physFbWidth*4);
            {CompositorMutexGuard geometry(&g_scanoutMappingLock);GopShadowInvalidate();}
            DisplayFlush(0,g_deskHeight);
            if(!pending) SchedulerSleepMs(50);
        }
        if(pending)return;
    }
    DebugFrameGeometry presented;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        presented={g_physFb,g_physFbWidth,g_physFbHeight,g_physFbStride};
    }
    const bool cursorVisibleThisFrame =
        !WmPointerCaptureActive() && __atomic_load_n(&g_defaultCursorVisible, __ATOMIC_ACQUIRE) != 0;

    // Present-timing: sample period (wakeup-to-wakeup) and mark loop start.
    uint64_t loopStartTick = ApicTickCount();
    uint64_t periodMs = g_presentLastLoopTick
        ? (loopStartTick - g_presentLastLoopTick) : 0;
    g_presentLastLoopTick = loopStartTick;

    // Bump frame epoch so ProcessDestroy/deferred frees can wait for
    // in-progress blits.
    uint64_t epoch = __atomic_add_fetch(&g_compositorEpoch, 1, __ATOMIC_ACQ_REL);
    DrainDeferredPageFrees(epoch);

    // Test builds can stop epoch advancement before acquiring any scene/source
    // snapshot. Exit/wait/file-pin cleanup must not depend on renderer progress.
    (void)MappingRendererTestBarrier();

    // Restore pixels under the old cursor position before blitting. Skipped in
    // GPU mode — the cursor is composited as a separate GPU sprite, never drawn
    // into g_backBuffer.
    if (g_cursorVisible && !CompositorGpuActive()) {
        const int64_t oldX = g_cursorSaveX, oldY = g_cursorSaveY;
        const int64_t oldW = g_cursorSaveW, oldH = g_cursorSaveH;
        CursorRestore();
        MarkDirtyRect(oldX, oldY, oldX + oldW, oldY + oldH);
    }

    // Restore used the old frame's saved bounds. Publish the complete next
    // cursor frame before either CPU drawing or GPU upload begins.
    if (WmIsActive()) WmLaunchFeedbackPoll();
    {
        static CursorLocator locator;
        int32_t locatorX=0,locatorY=0;
        MouseGetPosition(&locatorX,&locatorY);
        const bool cursorShown=WmIsActive() && MouseIsAvailable() && !WmPointerCaptureActive() &&
            __atomic_load_n(&g_defaultCursorVisible,__ATOMIC_ACQUIRE)!=0;
        CursorPrepareFrame(WmIsActive() && WmLaunchBusy(), loopStartTick,
            locator.Phase(cursorShown && WmCursorLocator(),locatorX,locatorY,loopStartTick));
    }

    bool clientFrame = false;
    uint64_t captureScene = 0;
    // Branch: WM mode vs legacy mode
    if (WmIsActive())
    {
        CompositorLoopWM(clientFrame, captureScene);
        if (SessionLocked()) { DebugPairingDesktopLocked(); CompositorLockedFrame(); return; }
    }
    else
    {
    // --- Legacy compositor path (non-WM) ---
    uint32_t compCount = __atomic_load_n(&g_compositedCount, __ATOMIC_ACQUIRE);
    if (compCount > 0)
    {
    uint64_t now = ApicTickCount();
    bool forceAll = (now - g_lastForceBlitTick >= FORCE_BLIT_INTERVAL_MS);
    if (forceAll) g_lastForceBlitTick = now;

    for (uint32_t i = 0; i < compCount; ++i)
    {
        Process* p = __atomic_load_n(&g_compositedProcs[i], __ATOMIC_ACQUIRE);
        if (!p) continue;

        if (p->state == ProcessState::Terminated)
        {
            uint32_t exitColor = __atomic_load_n(&p->fbExitColor, __ATOMIC_ACQUIRE);
            if (exitColor)
            {
                uint32_t* dstBase = g_backBuffer ? g_backBuffer : const_cast<uint32_t*>(g_physFb);
                uint32_t  dstStride = g_backBuffer ? g_backBufStride : g_physFbStride;
                uint32_t scale = p->fbScale ? p->fbScale : 1;
                uint32_t dstW = p->fbVfbWidth / scale;
                uint32_t dstH = p->fbVfbHeight / scale;
                int dstX0 = p->fbDestX;
                int dstY0 = p->fbDestY;

                for (uint32_t dy = 0; dy < dstH; ++dy)
                {
                    int y = dstY0 + static_cast<int>(dy);
                    if (y < 0 || static_cast<uint32_t>(y) >= g_deskHeight) continue;
                    uint32_t* row = dstBase + y * dstStride;
                    for (uint32_t dx = 0; dx < dstW; ++dx)
                    {
                        int x = dstX0 + static_cast<int>(dx);
                        if (x < 0 || static_cast<uint32_t>(x) >= g_deskWidth) continue;
                        row[x] = exitColor;
                    }
                }
                __atomic_store_n(&p->fbExitColor, 0u, __ATOMIC_RELEASE);
                uint32_t minY = (dstY0 >= 0) ? static_cast<uint32_t>(dstY0) : 0;
                uint32_t maxY = static_cast<uint32_t>(dstY0) + dstH;
                if (maxY > g_deskHeight) maxY = g_deskHeight;
                MarkDirtyRows(minY, maxY);
            }
            __atomic_store_n(&g_compositedProcs[i], static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
            // BRO-173/175: drop the compositor's liveness reference exactly once
            // (CAS true→false).  After this the reaper may free the proc once
            // its refCount reaches 0 and it is Terminated/off-CPU/reapable.
            {
                bool wasReg = true;
                if (__atomic_compare_exchange_n(&p->compositorRegistered, &wasReg,
                        false, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    ProcessUnref(p);
            }
            if (p->state == ProcessState::Terminated)
                __atomic_store_n(&p->reapable, true, __ATOMIC_RELEASE);
            continue;
        }
        if (!p->fbVirtual || p->fbVfbWidth == 0)
            continue;

        clientFrame |= BlitProcess(p, forceAll);
    }
    } // end if (g_compositedCount > 0)
    // Even with no composited windows, drain input events so the grabber
    // (waylandd) can still see them. In WM mode this drain happens inside
    // CompositorLoopWM; in legacy mode we need our own.
    {
        WmPointerCaptureRefresh();
        InputEvent ev{};
        while (InputPollEvent(&ev)) {
            // WM disable revokes capture synchronously, but its queued input
            // and held-button ownership must also be respected in legacy mode.
            if(WmRouteCapturedPointer(ev))continue;
            if(ev.type==InputEventType::MouseRelativeMove)ev.type=InputEventType::MouseMove;
            RouteToGrabber(ev);
        }
    }
    } // end legacy mode

    // Stage a display cursor while the old software cursor is restored. A
    // newly visible plane is committed after those restored rows reach scanout.
    bool hardwareCursor = false;
    if (MouseIsAvailable() && cursorVisibleThisFrame && !CompositorGpuActive()
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP)
        && !brook::BdwCursorBlocksSoftware()
#endif
        )
    {
        int32_t mx, my;
        MouseGetPosition(&mx, &my);
        const bool displayOwned = !g_gopWriter && !g_presentLease.Active(ApicTickCount());
        hardwareCursor = DisplayPrepareCursor(displayOwned ? &g_cursorFrame : nullptr, mx, my);
        // The frame the screenshot overlay freezes carries no software pointer.
        if (!hardwareCursor && !SnipFreezing()) {
            const int64_t drawX = int64_t(mx) - g_cursorFrame.hotX, drawY = int64_t(my) - g_cursorFrame.hotY;
            // Zero-copy step 2: the pointer moved onto the direct window since the choice. Put
            // the layer into the back buffer first (it is topmost there), then draw over it.
            if (g_direct.on && g_direct.hole.intersects(SceneRect{drawX,drawY,drawX+g_cursorFrame.width,drawY+g_cursorFrame.height})) {
                NvLayer layer{};
                if (NvLayerGet(g_direct.slot,g_direct.identity,&layer,true)) {
                    (void)BlitWindowVfb(reinterpret_cast<const uint32_t*>(PhysToVirt(PhysicalAddress(layer.phys)).raw()),
                                        layer.w,layer.h,layer.stride/4,int(g_direct.hole.left),int(g_direct.hole.top),nullptr,false,true);
                    NvLayerPut(layer);
                }
                MarkDirtyRect(g_direct.hole.left,g_direct.hole.top,g_direct.hole.right,g_direct.hole.bottom);
                g_direct=CompositorDirect{};++g_directCursorExits;
            }
            MarkDirtyRect(drawX, drawY, drawX + g_cursorFrame.width, drawY + g_cursorFrame.height);
            CursorDraw(mx, my);
        }
    } else {
        DisplayPrepareCursor(nullptr, 0, 0);
    }

    // Legacy/non-WM mode: the boot splash on every output while it is up (a
    // long boot-time disk check runs here), otherwise the uptime clock (the WM
    // uses the taskbar clock).
    if (!WmIsActive() && !CompositorDrawBootSplash())
        CompositorDrawClock();

    // Present. GPU mode composites window content on the GPU and presents the
    // scanout RT; the CPU dirty-row copy to MMIO is bypassed entirely (no CPU
    // memcpy of window pixels into the framebuffer). The desktop layer
    // (wallpaper + chrome + taskbar) was rendered into g_backBuffer above and is
    // uploaded as a texture inside CompositorPresentGPU.
    const uint64_t probePresentStart=ApicTickCount();
    if (CompositorGpuActive())
    {
        // Capture the desktop dirty span (decoration changes — wallpaper, chrome,
        // taskbar, clock) for the GPU desktop-texture upload, then reset it. The
        // window content layer is composited from separate textures, so window
        // animation does not appear here.
        uint32_t dMinY = g_dirtyMinY;
        uint32_t dMaxY = g_dirtyMaxY;
        ClearDirty();
        CompositorPresentGPU(dMinY, dMaxY);

        // Periodic thumbnail dump for in-guest visual verification.
        if (g_gpuThumbDump)
        {
            uint64_t now = ApicTickCount();
            if (now - g_lastThumbTick >= 5000)
            {
                g_lastThumbTick = now;
                DumpGpuThumbnail();
            }
        }
    }
    // Flip: copy only dirty scanlines from backbuffer → MMIO framebuffer.
    else
    {
        DrawPacingProbe();
        if (const auto* presenter=g_primaryPresenter; presenter && presenter->setHole) {
            if (g_direct.on) {
                const CompositorDirectHole hole{g_direct.slot,g_direct.identity,int32_t(g_direct.hole.left),int32_t(g_direct.hole.top),
                                                int32_t(g_direct.hole.right),int32_t(g_direct.hole.bottom)};
                presenter->setHole(&hole);
            } else presenter->setHole(nullptr);
        }
        const uint64_t composedNs=FrameNowNs();
        CompositorFlipSoftware(clientFrame, hardwareCursor);
        const uint64_t endNs=FrameNowNs();
        auto& f=g_frameStats;
        const uint64_t compose=composedNs-frameStartNs,present=endNs-composedNs,loop=endNs-frameStartNs;
        ++f.loops;f.composeNs+=compose;f.presentNs+=present;
        if(compose/1000>f.composeMaxUs)f.composeMaxUs=uint32_t(compose/1000);
        if(present/1000>f.presentMaxUs)f.presentMaxUs=uint32_t(present/1000);
        if(loop/1000>f.loopMaxUs)f.loopMaxUs=uint32_t(loop/1000);
        FrameHist(f.composeHist,compose/1000);FrameHist(f.presentHist,present/1000);FrameHist(f.loopHist,loop/1000);
    }

    const uint64_t probePresentEnd=ApicTickCount();
    framePhase.Change(FramePhase::DebugCapture);
    CaptureCompletedDebugFrame(epoch,presented,false,captureScene);
    if (WmIsActive()) CompositorSnipTick(ApicTickCount());

    // One-shot full-resolution frame dump (parity check), once the desktop has
    // settled (~15s uptime). Works in both GPU mode (GPUFULL via scanout
    // readback) and CPU mode (CPUFULL from g_backBuffer) for a direct diff.
    if (g_fullDump && !g_fullDumpDone && ApicTickCount() >= 15000)
    {
        g_fullDumpDone = true;
        DumpFullFrameOnce();
    }

    // Present-timing: record this frame's period + loop time and
    // periodically emit a summary on serial.  Additive diagnostics.
    if(BootLogoActive() && WmIsActive()) {
        uint64_t ns=0;const uint64_t now=ApicTickCount();
        __atomic_store_n(&g_bootDurationMs,KvmClockReadStableNs(&ns)?ns/1000000:now,__ATOMIC_RELEASE);
        // Before publishing the ready tick, so the toast never sees it without timing.
        BootTimingDesktopReady(true,now);
        __atomic_store_n(&g_desktopReadyTick,now?now:1,__ATOMIC_RELEASE);
        BootLogoFinish();SerialPrintf("BOOT: desktop presented in %lu ms\n",CompositorBootDurationMs());
    }
#ifndef BROOK_HOST_TEST
    BootTimingPointerFlush();
#endif
    uint64_t loopEndTick = ApicTickCount();
    uint64_t loopMs = loopEndTick - loopStartTick;
    if(__atomic_load_n(&g_hardwareProbe,__ATOMIC_ACQUIRE)) {
        static uint64_t count=0,last=0;
        static uint32_t lastBytes=0;
        const auto keys=KbdProbeSnapshot();
        if(++count<=4 || loopEndTick-last>=2000 || keys.bytes!=lastBytes) {
            last=loopEndTick;lastBytes=keys.bytes;
            KPrintf("HWFRAME: %ux%u stride=%u frame=%lu\n",g_deskWidth,g_deskHeight,g_physFbStride,count);
            KPrintf("HWFB: cache=%s\n",VmmFramebufferWriteCombining()?"WC":"unchanged");
            KPrintf("HWMS: draw=%lu copy=%lu period=%lu (guest clock)\n",
                    probePresentStart-loopStartTick,probePresentEnd-probePresentStart,periodMs);
            KPrintf("HWKBD: irq=%u bytes=%u status=0x%x last=0x%x\n",keys.irqs,keys.bytes,keys.status,keys.lastByte);
        }
    }
    if (periodMs > 0)
    {
        SpinLockAcquire(&g_presentStatsLock);
        uint32_t idx = g_presentStatsIdx % PRESENT_STATS_WINDOW;
        g_presentPeriodMs[idx] = static_cast<uint32_t>(
            periodMs > 0xFFFFFFFFull ? 0xFFFFFFFFu : periodMs);
        g_presentLoopMs[idx]   = static_cast<uint32_t>(
            loopMs > 0xFFFFFFFFull ? 0xFFFFFFFFu : loopMs);
        ++g_presentStatsIdx;
        if (g_presentStatsFilled < PRESENT_STATS_WINDOW) ++g_presentStatsFilled;
        g_presentStatsTick = loopEndTick;
        SpinLockRelease(&g_presentStatsLock);
    }

    // Count every completed loop, including multiple loops in the same tick.
    // Include long gaps in the denominator rather than hiding slow frames.
    if (!g_fpsWindowStarted || loopEndTick < g_fpsWindowStartTick)
    {
        g_fpsWindowStarted = true;
        g_fpsWindowStartTick = loopEndTick;
        g_fpsWindowFrames = 0;
    }
    else
    {
        if (g_fpsWindowFrames != 0xFFFFFFFFu) ++g_fpsWindowFrames;
        const uint64_t elapsedMs = loopEndTick - g_fpsWindowStartTick;
        if (elapsedMs >= 1000)
        {
            const uint64_t fps = uint64_t(g_fpsWindowFrames) * 1000 / elapsedMs;
            __atomic_store_n(&g_compositorFps, static_cast<uint32_t>(fps),
                             __ATOMIC_RELAXED);
            g_fpsWindowStartTick = loopEndTick;
            g_fpsWindowFrames = 0;
        }
    }
    PresentStatsReport();
}

#include "compositor_frame_wait.inc"
// As CompositorWaitForWork with a shorter deadline (a flip presenter in flight).
static void CompositorWaitForWorkMs(uint64_t frameGeneration,uint32_t ms)
{
    Process* self=ProcessCurrent();
    self->wakeupTick=ApicTickCount()+ms;
    FrameTimingEnd(self->wakeupTick);
    if(!g_compositorWakeSequence.Changed(frameGeneration))SchedulerBlock(self);
    else self->wakeupTick=0;
}

static void CompositorThreadFn(void* /*arg*/)
{
    __atomic_store_n(&g_compositorProcess, ProcessCurrent(), __ATOMIC_RELEASE);
    SerialPrintf("COMPOSITOR: thread started (%ux%u, %u processes)\n",
                 g_deskWidth, g_deskHeight, g_compositedCount);
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE) && !defined(BROOK_HOST_TEST)
    CompositorInitRtxPairingRuntime();
#endif

    for (;;)
    {
        const uint64_t frameGeneration=g_compositorWakeSequence.Snapshot();
#if !defined(BROOK_HOST_TEST)
        ++desktopTraceCycle;
        TraceDesktopCycle(FrameDesktopBegin,ApicTickCount());
#endif
        FrameTimingBegin();
        if (!g_compositorHalted) {
            // A mode hint may lock the compositor frame and replace its
            // geometry. Poll only between completed frame transactions.
            DisplayPollModeHints();
            CompositorApplyOutputExtent();
            { FrameTimingScope phase(FramePhase::DeferredCaptures);DrainOwnedCaptures(); }
            { FrameTimingScope phase(FramePhase::SceneDrain);CompositorDrainScenes(); }
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE) && !defined(BROOK_HOST_TEST)
            RtxPairingRuntimeServiceMaintenance();
#endif
            CompositorLoop();
            // Light the desktop or lock screen after its normal seat handling.
            // The power path neither consumes nor replays the wake event;
            // only local input wakes it (display_idle.h).
            DisplayPowerTick(ApicTickCount(),InputLatestLocalSequence());
        }
        // Shutdown must also drain window state when there is no window
        // manager scene or rendering has been halted.
        ShutdownCompositorPoll();
        const auto now=ApicTickCount();
        SystemNoticeTick(now);
        if(SystemNotificationsEnabled() && WmIsActive())DesktopDiskPollSpace(now);
        {
            static uint64_t revision;
            static uint32_t elapsed;
            const auto agent = AgentStatusSnapshot();
            if (revision != agent.revision || elapsed != agent.elapsed) {
                revision = agent.revision;
                elapsed = agent.elapsed;
                CompositorMarkDirty();
            }
        }
        {
            static uint32_t restartSeconds;
            const auto seconds=ShutdownRestartPromptStatus().remainingSeconds;
            if (seconds!=restartSeconds) {restartSeconds=seconds;CompositorMarkDirty();}
        }
        {
            // A failed checked shutdown must not leave a silent desktop:
            // open the launcher, which shows the failure and its actions.
            static uint32_t seenShutdownFailure;
            const uint32_t failure = ShutdownFailureGeneration();
            if (failure != seenShutdownFailure) {
                seenShutdownFailure = failure;
                if (WmIsActive() && !WmLauncherVisible()) WmLauncherToggle();
                CompositorMarkDirty();
            }
        }

        // Poll debug channel for incoming commands
        { FrameTimingScope phase(FramePhase::DebugPoll);brook::DebugChannelPoll(); }

        // Block until either a process signals dirty (CompositorWake) or
        // the fallback interval elapses (ensures cursor updates even with
        // no dirty frames).
#if !defined(BROOK_HOST_TEST)
        TraceDesktopCycle(FrameDesktopEnd,ApicTickCount());
#endif
        // A flip presenter paces the loop to its vblanks (its hint replaces the free-running
        // 16 ms fallback, which beat against the 16.67 ms frame); a client commit still
        // wakes the loop at once.
        if(const auto* presenter=g_primaryPresenter; presenter && presenter->poll){
            uint32_t waitMs=presenter->poll();
            if(waitMs>2*COMPOSITE_INTERVAL)waitMs=2*COMPOSITE_INTERVAL;
            CompositorWaitForWorkMs(frameGeneration,waitMs?waitMs:1);
        }
        else CompositorWaitForWork(frameGeneration);
    }
}

void CompositorStartThread()
{
    Process* thread = KernelThreadCreate("compositor", CompositorThreadFn, nullptr);
    if (!thread)
    {
        SerialPuts("COMPOSITOR: failed to create thread\n");
        return;
    }
    SchedulerAddProcess(thread);
    SerialPrintf("COMPOSITOR: thread created pid=%u\n", thread->pid);
}

void CompositorHalt()
{
    g_compositorHalted = true;
}

void CompositorWake()
{
    g_compositorWakeSequence.Publish();
    Process* p = __atomic_load_n(&g_compositorProcess, __ATOMIC_ACQUIRE);
    // Forward Running/Ready wakes too: SchedulerUnblock records pendingWakeup
    // under the ready lock, covering work arriving before SchedulerBlock.
    // Testing state here loses that wake and delays queued work until the timer.
    if (p)
        SchedulerUnblock(p);
}

void CompositorMarkDirty()
{
    // In WM mode the full repaint marks everything dirty itself (BlitWallpaper), on the
    // compositor thread; legacy (console) mode relies on the rows.
    if (!WmIsActive()) MarkAllDirty();
    __atomic_store_n(&g_needsFullRepaint, true, __ATOMIC_RELEASE);
}

uint64_t CompositorPublishedDisplayGeneration()
{
    return __atomic_load_n(&g_publishedDisplayGeneration, __ATOMIC_ACQUIRE);
}

uint64_t CompositorDisplayGeneration()
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    return g_physFb ? g_displayGeneration : 0;
}

bool CompositorGetBackdropInfo(CompositorBackdropInfo* out)
{
    if(!out)return false;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if(!g_physFb || !g_displayGeneration || !RefreshBackdropStyle() || !g_backdropGeneration || !g_deskWidth || !g_deskHeight)return false;
    *out={g_displayGeneration,g_backdropGeneration,g_deskWidth,g_deskHeight};return true;
}

bool CompositorReadBackdropSpan(const CompositorBackdropInfo& expected,uint32_t y,uint32_t left,uint32_t count,uint32_t* out)
{
    if(!out || !count)return false;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if(!g_physFb || !RefreshBackdropStyle() || !expected.display || !expected.generation || expected.display!=g_displayGeneration ||
       expected.generation!=g_backdropGeneration || expected.width!=g_deskWidth || expected.height!=g_deskHeight ||
       y>=g_deskHeight || left>=g_deskWidth || count>g_deskWidth-left)return false;
    DeskBackdropSpan(out,left,left+count,y);
    if(WmBackdropStyleVersion()!=g_backdropStyleVersion)return false;
    for(uint32_t x=0;x<count;++x)out[x]|=0xff000000u;
    return true;
}

static bool CompositorCanBlitGopLocked(){
    return DisplayUsesFirmwareFramebuffer() && g_backBuffer && g_backBuffer!=g_physFb &&
        TtyDisplaySuppressed() && !BootLogoActive() &&
        g_deskWidth==3200 && g_deskHeight==1800 && g_physFbStride==3200 &&
        DisplayGetFramebufferPhys()==0xe0000000;
}

int CompositorReserveGopWrite(CompositorGopWrite& write,const CompositorPresentRegion* regions,
                              uint32_t count,uint64_t sourceBytes,uint64_t display,uint64_t backdrop,
                              uint64_t owner,bool partial)
{
    if(!regions || !count || count>COMPOSITOR_MAX_REGIONS || !display || !backdrop || !owner)return -22;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if(CompositorKernelScreen())return -11;
    if(g_gopWriter)return -16;
    if(!CompositorCanBlitGopLocked() || CompositorGpuActive())return -95;
    if(!RefreshBackdropStyle() || display!=g_displayGeneration || backdrop!=g_backdropGeneration)return -116;
    const uint64_t now=ApicTickCount();
    if(!g_presentLease.CanAcquire(owner,now))return -16;
    if(partial && (!g_scanoutContainsLeasedFrame || g_scanoutNeedsRepair ||
       !g_presentLease.Active(now) || g_presentLease.owner!=owner ||
       display!=g_leasedFrameDisplay || backdrop!=g_leasedFrameBackdrop))return -116;
    if(!partial && (count!=1 || regions[0].x || regions[0].y ||
       regions[0].width!=g_deskWidth || regions[0].height!=g_deskHeight))return -22;
    uint32_t minY=g_deskHeight,maxY=0;
    for(uint32_t i=0;i<count;++i){
        const auto& r=regions[i];
        if(!r.width || !r.height || r.stride<r.width || r.stride>16384 ||
           r.x>=g_deskWidth || r.y>=g_deskHeight ||
           r.width>g_deskWidth-r.x || r.height>g_deskHeight-r.y)return -22;
        const uint64_t bytes=(uint64_t(r.height-1)*r.stride+r.width)*4;
        if(r.offset>sourceBytes || bytes>sourceBytes-r.offset)return -22;
        if(r.y<minY)minY=r.y;
        if(r.y+r.height>maxY)maxY=r.y+r.height;
    }
    if(g_nextGopWriter==~uint64_t{0})return -75;
    g_gopWriter=++g_nextGopWriter;GopShadowInvalidate();
    g_gopWriterOwner=owner;
    g_gopWriterRevoked=false;
    write={g_gopWriter,display,backdrop,owner,minY,maxY,partial};
    return 0;
}

int CompositorCopyGopWrite(const CompositorGopWrite& write,const CompositorPresentRegion* regions,
                           uint32_t count,void* source,bool (*copy)(void*,uint64_t,void*,uint64_t))
{
    if(!write.token)return -22;
    // Admission validated the immutable regions. Remap and other writes
    // defer while this reservation owns the current framebuffer.
    for(uint32_t i=0;i<count;++i){
        const auto& r=regions[i];
        for(uint32_t row=0;row<r.height;++row){
            auto* dest=const_cast<uint32_t*>(g_physFb+uint64_t(r.y+row)*g_physFbStride+r.x);
            if(!copy(source,r.offset+uint64_t(row)*r.stride*4,dest,uint64_t(r.width)*4))return -5;
        }
    }
    __asm__ volatile("sfence" ::: "memory");
    return 0;
}

void CompositorSampleGopWrite(const CompositorGopWrite& write,uint32_t samples[4])
{
    if(!write.token || !samples)return;
    const uint64_t lastRow=uint64_t(g_physFbHeight-1)*g_physFbStride;
    for (uint32_t i = 0; i < 4; ++i) samples[i] = 0;
    uint64_t pairingEpoch=0;
    if (WmCaptureProtectionEpoch() || !RtxPairingCaptureTryStamp(pairingEpoch)) return;
    samples[0]=g_physFb[0];samples[1]=g_physFb[g_physFbWidth-1];
    samples[2]=g_physFb[lastRow];samples[3]=g_physFb[lastRow+g_physFbWidth-1];
    if (WmCaptureProtectionEpoch() || !RtxPairingCaptureCanExport(pairingEpoch))
        for (uint32_t i = 0; i < 4; ++i) samples[i] = 0;
}

int CompositorFinishGopWrite(const CompositorGopWrite& write,int result,bool touched,
                             const CapturePrivacy& privacy,bool wroteGop)
{
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if(!write.token || write.token!=g_gopWriter || write.owner!=g_gopWriterOwner)return -116;
        const uint64_t tick=ApicTickCount();
        if(!result){
            if(CompositorKernelScreen() || g_gopWriterRevoked || !RefreshBackdropStyle() || write.display!=g_displayGeneration ||
               write.backdrop!=g_backdropGeneration || (write.partial &&
               (!g_presentLease.Active(tick) || g_presentLease.owner!=write.owner ||
                (wroteGop && !g_leasedFramePrivacy.matches(privacy)))))result=-116;
            else if(!AcquireDesktopPresentLeaseLocked(write.owner,tick))result=-75;
            else {
                DisplayFlush(write.minY,write.maxY);
                CompositorRecordDesktopPresent();
                g_leasedFrameEpoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);
                g_leasedFrameTick=tick;
                g_leasedFrameDisplay=write.display;g_leasedFrameBackdrop=write.backdrop;
                g_leasedFrameMode=write.partial?BROOK_DEBUG_FRAME_PRESENT_PARTIAL:BROOK_DEBUG_FRAME_PRESENT_FULL;
                g_leasedFramePrivacy=wroteGop ? privacy : CapturePrivacy{};
                g_scanoutContainsLeasedFrame=true;g_scanoutNeedsRepair=false;
            }
        }
#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP) && defined(BROOK_BDW_ZERO_COPY_SCANOUT)
        // Only an admitted, completed renderer frame may renew on a clean
        // deferral. Do not resurrect an expired or revoked lease.
        if(result==-11 && !CompositorKernelScreen() && !touched && !g_gopWriterRevoked && !g_scanoutNeedsRepair &&
           g_scanoutContainsLeasedFrame && g_presentLease.Active(tick) && g_presentLease.owner==write.owner &&
           RefreshBackdropStyle() && write.display==g_displayGeneration && write.backdrop==g_backdropGeneration &&
           BdwZeroCopyCanHoldFront(write.owner))
            (void)g_presentLease.Renew(write.owner,ApicTickCount(),COMPOSITOR_PRESENT_LEASE_MS);
#endif
        if(result && touched){g_scanoutNeedsRepair=true;g_presentLease.Release(write.owner);}
        g_gopWriter=0;g_gopWriterOwner=0;
    }
    if(result && touched)CompositorMarkDirty();
    CompositorWake();
    return result;
}

int CompositorPresentProbe(uint32_t x,uint32_t y,uint32_t width,uint32_t height,uint32_t stride,
                           void* source,bool (*copy)(void*,uint64_t,void*,uint64_t),uint32_t samples[4],
                           uint64_t expectedDisplay,uint64_t expectedBackdrop,uint64_t leaseOwner,bool region,
                           const CapturePrivacy& privacy)
{
    if(!width || !height || width>16384 || height>16384 || stride<width || stride>16384 ||
       !source || !copy || (!samples && (!leaseOwner || region)) || (region && !leaseOwner))return -22;
    int result=0;bool touched=false;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if(CompositorKernelScreen())return -11;
        if(g_gopWriter)return -16;
        if(expectedDisplay && expectedDisplay!=g_displayGeneration)return -116;
        if(expectedBackdrop && (!RefreshBackdropStyle() || expectedBackdrop!=g_backdropGeneration))return -116;
        const uint64_t now=ApicTickCount();
        if(region && (!expectedDisplay || !expectedBackdrop || !g_scanoutContainsLeasedFrame || g_scanoutNeedsRepair ||
           !g_presentLease.Active(now) || g_presentLease.owner!=leaseOwner ||
           expectedDisplay!=g_leasedFrameDisplay || expectedBackdrop!=g_leasedFrameBackdrop ||
           !g_leasedFramePrivacy.matches(privacy)))return -116;
        if(leaseOwner && !region && (!expectedDisplay || !expectedBackdrop || x || y || width!=g_deskWidth ||
           height!=g_deskHeight || !g_presentLease.CanAcquire(leaseOwner,now)))return -16;
        if(!g_physFb || CompositorGpuActive() || x>=g_deskWidth || y>=g_deskHeight ||
           width>g_deskWidth-x || height>g_deskHeight-y)return -22;
        for(uint32_t row=0;row<height;++row){
            void* dest=const_cast<uint32_t*>(g_physFb+uint64_t(y+row)*g_physFbStride+x);
            touched=true;if(g_gopShadowValid)GopShadowInvalidate();
            if(!copy(source,uint64_t(row)*stride*4,dest,uint64_t(width)*4)){result=-5;break;}
        }
        if(!result){
            if(samples){
                // Drain WC writes before reading diagnostic pixels.
                __asm__ volatile("sfence" ::: "memory");
                uint64_t pairingEpoch=0;
                if (RtxPairingCaptureTryStamp(pairingEpoch)) {
                    samples[0]=g_physFb[uint64_t(y)*g_physFbStride+x];
                    samples[1]=g_physFb[uint64_t(y)*g_physFbStride+x+width-1];
                    samples[2]=g_physFb[uint64_t(y+height-1)*g_physFbStride+x];
                    samples[3]=g_physFb[uint64_t(y+height-1)*g_physFbStride+x+width-1];
                }
                if (WmCaptureProtectionEpoch() || !RtxPairingCaptureCanExport(pairingEpoch))
                    for (uint32_t i = 0; i < 4; ++i) samples[i] = 0;
            }
            DisplayFlush(y,y+height);
            if(leaseOwner) {
                const uint64_t tick=ApicTickCount();
                if(region && (!g_presentLease.Active(tick) || g_presentLease.owner!=leaseOwner))result=-116;
                else if(!AcquireDesktopPresentLeaseLocked(leaseOwner,tick))result=-75;
                else {g_leasedFrameEpoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);g_leasedFrameTick=tick;
                    g_leasedFrameDisplay=expectedDisplay;g_leasedFrameBackdrop=expectedBackdrop;
                    g_leasedFrameMode=region?BROOK_DEBUG_FRAME_PRESENT_PARTIAL:BROOK_DEBUG_FRAME_PRESENT_FULL;
                    g_leasedFramePrivacy=privacy;
                    g_scanoutContainsLeasedFrame=true;g_scanoutNeedsRepair=false;
                    CompositorRecordDesktopPresent();}
            }
        }
        if(touched && (result || !leaseOwner))g_scanoutNeedsRepair=true;
        if(result && leaseOwner)g_presentLease.Release(leaseOwner);
    }
    if(touched){
        // The leased frame is already visible. Only a failed or unleased
        // write requires the software compositor to rebuild its whole frame.
        if(result || !leaseOwner)CompositorMarkDirty();
        CompositorWake();
    }
    return result;
}

int CompositorPresentRegions(const CompositorPresentRegion* regions,uint32_t count,uint64_t sourceBytes,
                             void* source,bool (*copy)(void*,uint64_t,void*,uint64_t),
                             uint64_t display,uint64_t backdrop,uint64_t owner,const CapturePrivacy& privacy)
{
    if(!regions || !count || count>COMPOSITOR_MAX_REGIONS || !source || !copy || !display || !backdrop || !owner)return -22;
    int result=0;bool touched=false;uint32_t minY=~uint32_t{0},maxY=0;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if(CompositorKernelScreen())return -11;
        if(g_gopWriter)return -16;
        const uint64_t now=ApicTickCount();
        if(!RefreshBackdropStyle() || display!=g_displayGeneration || backdrop!=g_backdropGeneration ||
           display!=g_leasedFrameDisplay || backdrop!=g_leasedFrameBackdrop || !g_scanoutContainsLeasedFrame ||
           g_scanoutNeedsRepair || !g_presentLease.Active(now) || g_presentLease.owner!=owner ||
           !g_leasedFramePrivacy.matches(privacy))return -116;
        if(!g_physFb || CompositorGpuActive())return -22;
        // Validate the whole list before the first write. The caller supplies
        // kernel-owned immutable metadata and pins the completed source.
        for(uint32_t i=0;i<count;++i){
            const auto& r=regions[i];
            if(!r.width || !r.height || r.stride<r.width || r.stride>16384 ||
               r.x>=g_deskWidth || r.y>=g_deskHeight || r.width>g_deskWidth-r.x || r.height>g_deskHeight-r.y)return -22;
            const uint64_t bytes=(uint64_t(r.height-1)*r.stride+r.width)*4;
            if(r.offset>sourceBytes || bytes>sourceBytes-r.offset)return -22;
            if(r.y<minY)minY=r.y;
            if(r.y+r.height>maxY)maxY=r.y+r.height;
        }
        for(uint32_t i=0;!result && i<count;++i){
            const auto& r=regions[i];
            for(uint32_t row=0;row<r.height;++row){
                void* dest=const_cast<uint32_t*>(g_physFb+uint64_t(r.y+row)*g_physFbStride+r.x);
                touched=true;if(g_gopShadowValid)GopShadowInvalidate();
                if(!copy(source,r.offset+uint64_t(row)*r.stride*4,dest,uint64_t(r.width)*4)){result=-5;break;}
            }
        }
        if(touched)__asm__ volatile("sfence" ::: "memory");
        if(!result){
            const uint64_t tick=ApicTickCount();
            if(!g_presentLease.Active(tick) || g_presentLease.owner!=owner)result=-116;
            else if(!AcquireDesktopPresentLeaseLocked(owner,tick))result=-75;
            else {DisplayFlush(minY,maxY);g_leasedFrameEpoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);g_leasedFrameTick=tick;
                g_leasedFrameMode=BROOK_DEBUG_FRAME_PRESENT_PARTIAL;
                CompositorRecordDesktopPresent();}
        }
        if(result && touched){g_scanoutNeedsRepair=true;g_presentLease.Release(owner);}
    }
    if(touched){
        if(result)CompositorMarkDirty();
        CompositorWake();
    }
    return result;
}

#if defined(BROOK_SSD_AUTO_RECOVERY) && defined(BROOK_BDW_SCANOUT_FLIP) && defined(BROOK_BDW_ZERO_COPY_SCANOUT)
bool CompositorRefreshClientScanoutLease(uint64_t owner)
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const uint64_t tick=ApicTickCount();
    if(g_gopWriter || g_scanoutNeedsRepair || !g_presentLease.Active(tick) || g_presentLease.owner!=owner)
        return false;
    SpinLockAcquire(&g_overlayCursorLock);
    const bool softwareCursor=g_overlayCursorVisible && g_overlayCursorImage.width && g_overlayCursorImage.height;
    SpinLockRelease(&g_overlayCursorLock);
    if(softwareCursor && !BdwCursorReadStatus().active)return false;
    return AcquireDesktopPresentLeaseLocked(owner,tick);
}
#endif

#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static nvdisp::GlassPolicyTransaction g_glassPolicyTransaction;

static uint64_t GlassPolicyMaterial()
{
    const uint64_t route=DpIdleGlassRouteGeneration();
    if(g_glassLegacyRoute!=route){
        g_glassLegacyRoute=route;
        ++g_glassFrontMaterial;
    }
    return g_glassFrontMaterial;
}

static uint32_t GlassPolicyHeads(const OutputLayout& layout,uint32_t blanked)
{
    uint32_t heads=0;
    for(uint32_t i=0;i<layout.count;++i)if(layout.enabled(i)){
        const uint32_t head=NvGlassOutputHead(layout.backends[i]);
        if(head==NvGlassHeads)return 0;
        if(!(blanked&(1u<<head)))heads|=1u<<head;
    }
    return heads;
}

static uint32_t GlassPolicyHeads()
{
    OutputLayout layout;
    CompositorGetOutputs(layout);
    return GlassPolicyHeads(layout,NvGlassUnavailableHeadMask());
}

int CompositorNvGlassPolicy(NvGlassPolicyAction action,uint64_t owner,uint32_t bit,bool value,
                            ::BrookGpuGlassPolicy& policy)
{
    if(!KMutexTryLock(&g_scanoutMappingLock))return -11;
    const int result=[&] {
        auto& state=g_glassPolicyTransaction;
        static_assert(unsigned(nvdisp::GlassPolicyPhase::Failed)==BROOK_GPU_GLASS_POLICY_FAILED);
        uint64_t dpSequence=0;
        if(!DpIdleGlassPublisherSnapshot(dpSequence))return -11;
        const uint32_t heads=GlassPolicyHeads();
        uint32_t loadv=0;
        const uint64_t material=GlassPolicyMaterial();
        const int status=heads?NvGlassPolicyLoadv(state.revision,heads,loadv,material):-95;
        if(status==-11)return status;
        uint64_t currentDpSequence=0;
        if(!DpIdleGlassPublisherSnapshot(currentDpSequence) || currentDpSequence!=dpSequence)
            return -11;
        const nvdisp::GlassPolicyEpoch epoch{DesktopNvRendererCurrentOwner(),g_physFb?g_displayGeneration:0};
        if(owner && owner!=epoch.owner)return -116;
        const auto tick=ApicTickCount();
        const bool leased=!g_scanoutNeedsRepair && g_presentLease.Active(tick) && g_presentLease.owner==epoch.owner &&
            (g_nvGlassLeases.ActiveMask(epoch.display,tick,epoch.owner)&heads)==heads;
        state.Refresh(epoch,status?0:heads,leased?loadv:0,tick,material);
        int error=0;
        switch(action){
        case NvGlassPolicyAction::Read: break;
        case NvGlassPolicyAction::Negotiate:state.Register(epoch,policy.configured);break;
        case NvGlassPolicyAction::Set:
        case NvGlassPolicyAction::Reserve:
            if(!state.Start(epoch,bit,value,status?0:heads,tick))error=-16;
            else if(action==NvGlassPolicyAction::Reserve && !state.Reserve())error=-16;
            break;
        case NvGlassPolicyAction::Restore:
            if(state.reserved || !state.BeginRestore(tick))error=-16;
            break;
        }
        policy={epoch.display,state.revision,BROOK_GPU_GLASS_POLICY_VERSION,state.registered,
                unsigned(state.phase),state.overrides,state.values,state.active,state.heads,leased?loadv:0};
        if(state.registered)policy.configured|=
            BROOK_GPU_GLASS_POLICY_FULL_CONTINUATION|BROOK_GPU_GLASS_POLICY_PARTIAL_CONTINUATION;
        if(leased && state.phase==nvdisp::GlassPolicyPhase::Observed &&
           state.FullFrame(epoch,state.revision,heads,material,bool(state.values&nvdisp::GlassPolicyBlur)))
            policy.configured|=BROOK_GPU_GLASS_POLICY_CONTINUING;
        return error;
    }();
    KMutexUnlock(&g_scanoutMappingLock);
    if(!result && (action==NvGlassPolicyAction::Set || action==NvGlassPolicyAction::Reserve ||
                  action==NvGlassPolicyAction::Restore))
        CompositorWake();
    return result;
}

static int VerifyGlassKeep(uint64_t token,bool requireReservation)
{
    if(!KMutexTryLock(&g_scanoutMappingLock))return -11;
    const int result=[&] {
        uint64_t dpSequence=0;
        if(!DpIdleGlassPublisherSnapshot(dpSequence))return -11;
        const uint32_t heads=GlassPolicyHeads();
        if(!g_physFb || !heads || CompositorKernelScreen())return -116;
        const uint64_t material=GlassPolicyMaterial();
        struct Verify {
            uint64_t token,dpSequence,material;
            uint32_t heads;
            bool requireReservation;
        } verify{token,dpSequence,material,heads,requireReservation};
        uint32_t confirmed=0;
        return NvGlassPolicyLoadv(token,heads,confirmed,material,[](void* opaque,uint32_t latched) {
            const auto& check=*static_cast<Verify*>(opaque);
            auto& state=g_glassPolicyTransaction;
            // The owner read is the intent cutoff. AUX/geometry remain held;
            // a blanking edge across that read invalidates the snapshot.
            const nvdisp::GlassPolicyEpoch epoch{DesktopNvRendererCurrentOwner(),g_displayGeneration};
            uint64_t current=0;
            const auto tick=ApicTickCount();
            if(!DpIdleGlassPublisherSnapshot(current) || current!=check.dpSequence ||
               g_gopWriter || g_scanoutNeedsRepair || g_presentLease.owner!=epoch.owner ||
               !g_presentLease.Active(tick) ||
               (g_nvGlassLeases.ActiveMask(epoch.display,tick,epoch.owner)&check.heads)!=check.heads)
                return false;
            if(state.active==nvdisp::GlassPolicyBlur){
                const bool hasBlur=g_rendererCapsOwner==epoch.owner &&
                    (g_rendererCaps&BROOK_DESKTOP_CAP_BACKDROP_BLUR);
                if(hasBlur!=bool(state.values&nvdisp::GlassPolicyBlur) ||
                   check.material!=state.observedMaterial)return false;
            }
            if(check.requireReservation)return state.Seal(check.token,epoch,check.heads,latched,check.material);
            return check.token==state.revision && state.phase==nvdisp::GlassPolicyPhase::Observed &&
                state.epoch==epoch && state.heads==check.heads &&
                (state.active!=nvdisp::GlassPolicyBlur || latched==check.heads);
        },&verify);
    }();
    KMutexUnlock(&g_scanoutMappingLock);
    return result;
}

int CompositorSealGlassKeep(uint64_t token){return VerifyGlassKeep(token,true);}
bool CompositorGlassKeepApplied(uint64_t token){return VerifyGlassKeep(token,false)==0;}

bool CompositorFinishGlassKeep(uint64_t token,bool kept)
{
    bool result;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        result=g_glassPolicyTransaction.Finish(token,kept,ApicTickCount());
    }
    CompositorWake();
    return result;
}

int CompositorNvGlassLatchAck(uint64_t owner,const ::BrookGpuGlassLatchAck& ack)
{
    if(!KMutexTryLock(&g_scanoutMappingLock))return -11;
    const nvdisp::GlassPolicyEpoch epoch{DesktopNvRendererCurrentOwner(),g_physFb?g_displayGeneration:0};
    auto& state=g_glassPolicyTransaction;
    const uint32_t heads=GlassPolicyHeads();
    uint32_t unused=0;
    const int ready=heads?NvGlassPolicyLoadv(0,heads,unused,GlassPolicyMaterial()):-95;
    if(ready==-11){KMutexUnlock(&g_scanoutMappingLock);return -11;}
    state.Refresh(epoch,ready?0:heads,0,ApicTickCount());
    const bool ok=!ready && owner==epoch.owner && ack.display==epoch.display &&
        state.ReportLatch(epoch,ack.revision,ack.enabled);
    KMutexUnlock(&g_scanoutMappingLock);
    return ok?0:-116;
}

bool CompositorNvGlassAttachReady()
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    OutputLayout layout;
    CompositorGetOutputs(layout);
    uint32_t enabled=0;
    for(uint32_t i=0;i<layout.count;++i)if(layout.enabled(i)){
        const uint32_t head=NvGlassOutputHead(layout.backends[i]);
        if(head==NvGlassHeads){
            NvGlassLogRefusal(NvGlassRefusal::OutputUnrouted,NvGlassStage::Attach,-11,NvGlassHeads,i);
            return false;
        }
        enabled|=1u<<head;
    }
    const uint32_t required=NvGlassRequiredHeads(enabled,NvGlassUnavailableHeadMask());
    if(!required){
        NvGlassLogRefusal(NvGlassRefusal::NoOutput,NvGlassStage::Attach,-11,NvGlassHeads);
        return false;
    }
    return NvGlassAllHeadsReady(required);
}

int64_t CompositorNvDirectPolicy(int mode,uint64_t observer, ::BrookGpuNvDirectPolicy& status)
{
    if(!KMutexTryLock(&g_scanoutMappingLock))return -11;
    const int64_t result=NvGlassDirectPolicy(mode,observer,g_physFb?g_displayGeneration:0,status);
    KMutexUnlock(&g_scanoutMappingLock);
    if(mode>=0 && !result)CompositorWake();
    return result;
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
static RtxNeutralRefresh g_rtxNeutral;

static bool NeutralAvailable()
{
    uint64_t captureEpoch=0;
    return !CompositorKernelScreen() && !g_gopWriter &&
        (!g_rtxPairingDesktop || !g_rtxPairingDesktop->Protected()) &&
        g_rtxPairingCaptureFence.TryStamp(captureEpoch);
}

static bool NeutralAuthority(uint64_t owner,uint64_t display,uint32_t heads,RtxNeutralAuthority& authority,
                             RtxPairingCleanup& cleanup)
{
    if(!g_rtxPairingDesktop || g_rtxPairingDesktop->Orphaned() || !DesktopNvRendererOwnedBy(owner) ||
       display!=g_displayGeneration || CompositorKernelScreen() || g_gopWriter || !heads)return false;
    if(g_rtxPairingDesktop->CleanupScope(cleanup)) {
        if(cleanup.owner!=owner || cleanup.display!=display || cleanup.routes.heads!=heads ||
           !g_rtxPairingCaptureFence.Holds(cleanup.authority.captureEpoch,false))return false;
        authority=cleanup.authority;
        return true;
    }
    uint64_t epoch=0;
    if(!NeutralAvailable() || !g_rtxPairingCaptureFence.TryStamp(epoch))return false;
    const auto proof=g_rtxPairingDesktop->PreAttachProof();
    if(proof.displayGeneration!=display || proof.heads!=heads || !proof.serviceGeneration)return false;
    authority={proof.serviceGeneration,epoch,false};
    return true;
}

template<class Commit>
static bool WithNeutralFronts(const RtxNeutralFrame (&marks)[2],uint32_t heads,Commit& commit,
                              RtxPairingNvLease* const* cleanup=nullptr)
{
    return NvGlassWithNeutralFronts(marks,heads,[](void* context) {
        return (*static_cast<Commit*>(context))();
    },&commit,cleanup);
}

static void CompositorServicePairingCleanupLocked()
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    RtxPairingCleanup cleanup{};
    if(g_rtxPairingDesktop->Orphaned() || !g_rtxPairingDesktop->CleanupScope(cleanup) ||
       CompositorKernelScreen() || g_gopWriter || !g_physFb || ShutdownReadyForManualPowerOff() ||
       !DesktopNvRendererOwnedBy(cleanup.owner) || g_displayGeneration!=cleanup.display ||
       !g_rtxPairingCaptureFence.Holds(cleanup.authority.captureEpoch,false))return;
    RtxNeutralRoutes routes{};
    if(!NvGlassNeutralRoutes(GlassPolicyHeads(),routes) || !(routes==cleanup.routes))return;

    const uint64_t now=ApicTickCount();
    const auto ticket=g_rtxNeutral.Ticket(cleanup.owner,cleanup.display,cleanup.authority,now);
    if(!ticket) {
        (void)g_rtxNeutral.Begin(cleanup.owner,cleanup.display,routes,cleanup.authority,now);
        return;
    }
    const bool retired=g_rtxNeutral.Consume(ticket,cleanup.owner,cleanup.display,routes,
        cleanup.authority,ApicTickCount,
        [&](const RtxNeutralFrame (&marks)[2],uint32_t heads,auto& commit) {
            return WithNeutralFronts(marks,heads,commit,cleanup.leases);
        },
        [&](uint64_t,uint64_t) {
            return DesktopNvRendererOwnedBy(cleanup.owner) &&
                g_rtxPairingCaptureFence.Holds(cleanup.authority.captureEpoch,false);
        });
    if(retired) {
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
        KLog("RTX_INERT_FIXTURE clean_loadv_retired ticket=%lu heads=%u",ticket,routes.heads);
#endif
        CompositorWake();
    }
}

// ---- Renderer-loss recovery (WP2) ----
// The renderer that owns a protected panel can die while the panel is up.
// The kernel then fails closed (code fenced, capture closed, private slots
// pinned). A successor renderer may adopt the cleanup only; otherwise the
// state persists until reboot. No pairing data is logged or shown.
namespace {
constexpr uint32_t RtxPairingLossNoticeKey=0x52504c53u; // 'RPLS'
bool rtxPairingLossNoticed=false;
uint8_t rtxPairingAdoptLogged=0xff;
}

bool CompositorRtxPairingRendererRevoked(uint64_t departed)
{
    // No frame lock here (process teardown or NV detach). The next compositor
    // pass orphans the panel; until then nothing can present or approve for it.
    const bool hold=__atomic_load_n(&g_rtxPairingScanoutHold,__ATOMIC_ACQUIRE);
    if(hold)KLog("RTX_PAIRING renderer_revoked owner=%lu cpu_scanout=held",departed);
    CompositorWake();
    return hold;
}

// Frame lock held (compositor loop).
static void CompositorServicePairingRendererLossLocked()
{
    auto* desktop=g_rtxPairingDesktop;
    if(desktop && desktop->OverlayAttached() && !desktop->Orphaned() &&
       !DesktopNvRendererOwnedBy(desktop->Owner())) {
        const uint64_t departed=desktop->Owner();
        if(desktop->MarkOrphaned(departed)) {
            KLog("RTX_PAIRING renderer_lost owner=%lu capture=closed worker=fenced",departed);
            rtxPairingAdoptLogged=0xff;
            if(!rtxPairingLossNoticed) {
                const SystemNotice notice{RtxPairingLossNoticeKey,SystemNoticeSeverity::Warning,
                    {0,0,"Brook","Screen capture is paused",
                     "Screen capture is paused until the display recovers.",{}},nullptr};
                (void)SystemNoticePublish(notice);
                rtxPairingLossNoticed=true;
            }
        }
    }
    const bool held=desktop && desktop->OverlayAttached();
    if(rtxPairingLossNoticed && !(desktop && desktop->Protected())) {
        KLog("RTX_PAIRING renderer_loss_recovered capture=reopened");
        (void)SystemNoticeResolve(RtxPairingLossNoticeKey);
        rtxPairingLossNoticed=false;
    }
    __atomic_store_n(&g_rtxPairingScanoutHold,held,__ATOMIC_RELEASE);
}

bool CompositorAdoptNvPairingCleanup(uint64_t owner,bool bootRenderer)
{
    if(!KMutexTryLock(&g_linearDisplayFrameLock))return false;
    bool adopted=false;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        auto* desktop=g_rtxPairingDesktop;
        if(desktop && desktop->Orphaned() && !CompositorKernelScreen() && !g_gopWriter && g_physFb) {
            RtxPairingDesktop::SuccessorProof proof{DesktopNvRendererCurrentOwner(),g_displayGeneration,
                                                    bootRenderer,{}};
            // A busy AUX lock is not a route change: leave routes empty and retry.
            const bool sampled=NvGlassNeutralRoutes(GlassPolicyHeads(),proof.routes);
            const uint64_t departed=desktop->Owner();
            const auto result=sampled
                ? desktop->AdoptCleanupOwner(departed,owner,proof)
                : RtxPairingDesktop::AdoptResult::RoutesChanged;
            adopted=result==RtxPairingDesktop::AdoptResult::Adopted;
            if(adopted)
                KLog("RTX_PAIRING cleanup_adopted owner=%lu departed=%lu",owner,departed);
            else if(sampled && uint8_t(result)!=rtxPairingAdoptLogged)
                KLog("RTX_PAIRING cleanup_adopt_refused owner=%lu reason=%u fail_closed=1",owner,unsigned(result));
            if(sampled)rtxPairingAdoptLogged=adopted?0xff:uint8_t(result);
        }
    }
    KMutexUnlock(&g_linearDisplayFrameLock);
    if(adopted)CompositorWake();
    return adopted;
}

uint64_t CompositorRequestNvNeutral(uint64_t owner,uint64_t display)
{
    CompositorMutexGuard frame(&g_linearDisplayFrameLock);
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    RtxNeutralRoutes routes{};
    uint64_t captureEpoch=0;
    if(!g_rtxPairingDesktop || !NeutralAvailable() || !DesktopNvRendererOwnedBy(owner) ||
       display!=g_displayGeneration || !g_rtxPairingCaptureFence.TryStamp(captureEpoch) ||
       !NvGlassNeutralRoutes(GlassPolicyHeads(),routes))return 0;
    const auto proof=g_rtxPairingDesktop->PreAttachProof();
    if(proof.displayGeneration!=display || proof.heads!=routes.heads)return 0;
    return g_rtxNeutral.Begin(owner,display,routes,{proof.serviceGeneration,captureEpoch},ApicTickCount());
}

int CompositorReadNvNeutral(uint64_t owner,uint64_t& display,uint64_t& ticket)
{
    display=ticket=0;
    // Without a requested ticket the renderer has nothing to miss: keep its
    // frame start non-blocking. With one, wait for the frame lock as the
    // present path does; a try-lock lost nearly every race against a busy
    // compositor pass and the ticket expired unanswered (9 Dec RTX: 0-2
    // submissions per 1.5 s ticket, consent cleanup taking 44 s).
    if(!KMutexTryLock(&g_linearDisplayFrameLock)) {
        if(!g_rtxNeutral.MaybeRequested(ApicTickCount()))return -11;
        KMutexLock(&g_linearDisplayFrameLock);
    }
    int result=0;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        RtxPairingCleanup cleanup{};
        RtxNeutralAuthority authority{};
        if(NeutralAuthority(owner,g_displayGeneration,GlassPolicyHeads(),authority,cleanup)) {
            ticket=g_rtxNeutral.Request(owner,g_displayGeneration,authority,ApicTickCount());
            if(ticket)display=g_displayGeneration;
        }
        if(!ticket && g_rtxPairingDesktop && g_rtxPairingDesktop->CountdownPresentPending() &&
           g_rtxPairingDesktop->MatchesDisplay(owner,g_displayGeneration,GlassPolicyHeads())) {
            display=g_displayGeneration;
            result=BROOK_GPU_NV_PRESENT_PROTECTED_REFRESH;
        }
    }
    KMutexUnlock(&g_linearDisplayFrameLock);
    return result;
}

bool CompositorAttachNvPairingInertLocked(uint64_t display,uint64_t ticket,const RtxPairingDesktopLayout& layout)
{
    auto* desktop=g_rtxPairingDesktop;
    RtxNeutralRoutes routes{};
    uint64_t captureEpoch=0;
    if(!desktop || !NeutralAvailable() || !DesktopNvRendererOwnedBy(layout.owner) ||
       display!=g_displayGeneration || !g_rtxPairingCaptureFence.TryStamp(captureEpoch) ||
       !NvGlassNeutralRoutes(GlassPolicyHeads(),routes) ||
       !(routes==RtxNeutralRoutes{layout.heads,{layout.route[0],layout.route[1]}}))return false;
    const auto proof=desktop->PreAttachProof();
    const RtxNeutralAuthority authority{proof.serviceGeneration,captureEpoch};
    if(proof.displayGeneration!=display ||
       !g_rtxNeutral.Ready(ticket,layout.owner,display,routes,authority,ApicTickCount()) ||
       !desktop->PrepareInert(layout,proof))return false;

    const bool attached=g_rtxNeutral.Consume(ticket,layout.owner,display,routes,authority,ApicTickCount,
        [](const RtxNeutralFrame (&marks)[2],uint32_t heads,auto& commit) {
            return WithNeutralFronts(marks,heads,commit);
        },
        [&](uint64_t now,uint64_t expiry) {
            if(!g_rtxPairingCaptureFence.CanExport(captureEpoch))return false;
            struct Check {
                uint64_t owner, display, earliest, expiry;
            } check{layout.owner,display,now,expiry};
            return desktop->CommitInert(proof,captureEpoch,now,[](void* context) {
                const auto& expected=*static_cast<const Check*>(context);
                const uint64_t current=ApicTickCount();
                return current>=expected.earliest && current<expected.expiry &&
                    DesktopNvRendererOwnedBy(expected.owner) && expected.display==g_displayGeneration;
            },&check);
        });
    if(!attached)desktop->AbortPrepared();
    return attached;
}

bool CompositorAttachNvPairingInert(uint64_t display,uint64_t ticket,const RtxPairingDesktopLayout& layout)
{
    CompositorMutexGuard frame(&g_linearDisplayFrameLock);
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    return CompositorAttachNvPairingInertLocked(display,ticket,layout);
}

#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
namespace {
constexpr uint64_t FixtureRequestMs=3000;
constexpr uint32_t FixtureHeads=3;
struct InertFixtureRequest {
    uint64_t generation=0, owner=0, display=0, ticket=0, until=0, captureEpoch=0;
    RtxNeutralRoutes routes{};
    uint32_t visible=0;
    bool enabled=false, attached=false;
    RtxPairingFixtureInput input{};

    void Clear() {
        owner=display=ticket=until=captureEpoch=0;
        routes={};
        visible=0;
        attached=false;
    }

    RtxPairingStartupProof Proof() const {
        if(!enabled || !owner || !DesktopNvRendererOwnedBy(owner) ||
           !display || display!=g_displayGeneration || CompositorKernelScreen() || g_gopWriter)
            return {};
        return {display,g_rtxPairingCaptureFence.Epoch(),generation,routes.heads};
    }
};
InertFixtureRequest pairingFixture{};

RtxPairingDesktop& FixtureDesktop() {
    // The frame lock serializes construction. Kernel code has no hosted
    // static-initialization guard or automatic protected-raster destructor.
    alignas(RtxPairingDesktop) static unsigned char storage[sizeof(RtxPairingDesktop)];
    static RtxPairingDesktop* desktop=nullptr;
    if(!desktop)desktop=new (storage) RtxPairingDesktop(g_rtxPairingCaptureFence,{
        {nullptr,[](void*) { return pairingFixture.Proof(); },
         nullptr,
         [](void*,const RtxPairingStartupProof&,uint64_t,bool) {
             KLog("RTX_INERT_FIXTURE worker_refused");
             return false;
         },
         [](void*,RtxPairingCandidateToken,uint64_t) { return false; },
         [](void*,uint64_t) {},
         nullptr,
         [](void*,uint64_t) { return true; },
         nullptr,
         [](void*,uint64_t) { return true; }},
        nullptr,
        [](void*,const RtxPairingNvLease& lease) {
            return pairingFixture.visible==pairingFixture.routes.heads
                ? NvGlassReadPairingPrompt(lease) : RtxPairingVisiblePrompt{};
        }},true);
    return *desktop;
}
} // namespace

void CompositorInitRtxPairingFixture()
{
    char contents[3]{};
    Vnode* marker=VfsOpen("/etc/rtx-inert-fixture",VFS_O_STREAM);
    uint64_t offset=0;
    const auto count=marker?VfsRead(marker,contents,sizeof(contents),&offset):0;
    if(marker)VfsRelease(marker);
    pairingFixture.enabled=!BootFeaturesStatus().safe && RtxPairingFixtureOptIn(contents,count);
    pairingFixture.input.Initialize(InputLatestSequence());
    SerialPrintf("RTX_INERT_FIXTURE opt_in=%u worker=refused listener=refused paired_command=refused com2=off\n",
                 unsigned(pairingFixture.enabled));
}

static bool PairingFixtureSeat(const InputEvent& event,bool localSeat)
{
    auto& fixture=pairingFixture;
    if(!RtxPairingFixtureSeatAction(fixture.enabled,fixture.input,event,localSeat))return false;
    if(fixture.owner || CompositorKernelScreen() || !WmIsActive() || g_gopWriter ||
       ShutdownReadyForManualPowerOff())return true;

    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const auto owner=DesktopNvRendererCurrentOwner();
    RtxNeutralRoutes routes{};
    uint64_t epoch=0;
    const auto now=ApicTickCount();
    if(!owner || !g_physFb || !NeutralAvailable() || GlassPolicyHeads()!=FixtureHeads ||
       !NvGlassNeutralRoutes(FixtureHeads,routes) ||
       !g_rtxPairingCaptureFence.TryStamp(epoch) || fixture.generation==~uint64_t{0} ||
       now>~uint64_t{0}-FixtureRequestMs) {
        KLog("RTX_INERT_FIXTURE refused unsupported_output");
        return true;
    }
    auto& desktop=FixtureDesktop();
    if((g_rtxPairingDesktop && g_rtxPairingDesktop!=&desktop) || !desktop.Drained())return true;
    ++fixture.generation;
    fixture.owner=owner;
    fixture.display=g_displayGeneration;
    fixture.captureEpoch=epoch;
    fixture.routes=routes;
    fixture.until=now+FixtureRequestMs;
    fixture.ticket=g_rtxNeutral.Begin(owner,fixture.display,routes,{fixture.generation,epoch},now);
    if(!fixture.ticket) {
        fixture.Clear();
        KLog("RTX_INERT_FIXTURE refused neutral_busy");
        return true;
    }
    g_rtxPairingDesktop=&desktop;
    KLog("RTX_INERT_FIXTURE request ticket=%lu heads=%u display=%lu",fixture.ticket,routes.heads,fixture.display);
    CompositorMarkDirty();
    CompositorWake();
    return true;
}

static bool PairingFixtureService()
{
    auto& fixture=pairingFixture;
    if(!fixture.enabled || !fixture.owner)return false;
    auto& desktop=*g_rtxPairingDesktop;
    if(fixture.attached && !desktop.Protected()) {
        KLog("RTX_INERT_FIXTURE capture_reopened ticket=%lu",fixture.ticket);
        fixture.Clear();
        return false;
    }

    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    RtxNeutralRoutes routes{};
    const auto now=ApicTickCount();
    const bool obstructed=!fixture.Proof().serviceGeneration || GlassPolicyHeads()!=fixture.routes.heads ||
        ShutdownReadyForManualPowerOff();
    // A busy AUX lock does not prove removal. Wait for the checked route or
    // the request deadline, while keeping any existing capture fence held.
    const bool checked=!obstructed && NvGlassNeutralRoutes(fixture.routes.heads,routes);
    const bool moved=checked && !(routes==fixture.routes);
    if(fixture.attached) {
        if(obstructed || moved)return true;
        if(!checked)return false;
        for(unsigned head=0;head<NvGlassHeads;++head) {
            auto* lease=desktop.Present(head);
            if(!lease || (fixture.visible&(1u<<head)) ||
               !NvGlassReadPairingPrompt(*lease).Frame().generation)continue;
            fixture.visible|=1u<<head;
            KLog("RTX_INERT_FIXTURE opaque_loadv ticket=%lu head=%u",fixture.ticket,head);
        }
        return false;
    }

    if(obstructed || moved || now>=fixture.until || !g_rtxPairingCaptureFence.CanExport(fixture.captureEpoch)) {
        KLog("RTX_INERT_FIXTURE refused stale_or_unready ticket=%lu",fixture.ticket);
        fixture.Clear();
        return false;
    }
    if(!checked)return false;
    const RtxNeutralAuthority authority{fixture.generation,fixture.captureEpoch};
    if(!g_rtxNeutral.Ready(fixture.ticket,fixture.owner,fixture.display,routes,authority,now))return false;

    OutputLayout outputs;
    CompositorGetOutputs(outputs);
    RtxPairingDesktopLayout layout{};
    layout.owner=fixture.owner;
    layout.scene=fixture.ticket;
    layout.heads=routes.heads;
    for(uint32_t i=0;i<outputs.count;++i) {
        if(!outputs.enabled(i))continue;
        const auto head=NvGlassOutputHead(outputs.backends[i]);
        if(head>=NvGlassHeads || layout.route[head] || !routes.route[head] ||
           !RtxPairingFixtureLayer(outputs.outputs[i].w,outputs.outputs[i].h,layout.layers[head])) {
            KLog("RTX_INERT_FIXTURE refused geometry ticket=%lu",fixture.ticket);
            fixture.Clear();
            return false;
        }
        layout.route[head]=routes.route[head];
        if(i==0)layout.primary=head;
    }
    const auto panel=layout.layers[layout.primary];
    layout.confirm={panel.x0+32,panel.y1-64,panel.x0+176,panel.y1-24};
    layout.decline={panel.x1-176,panel.y1-64,panel.x1-32,panel.y1-24};
    if(CompositorAttachNvPairingInertLocked(fixture.display,fixture.ticket,layout)) {
        fixture.attached=true;
        KLog("RTX_INERT_FIXTURE protected ticket=%lu heads=%u capture=closed",fixture.ticket,routes.heads);
        CompositorMarkDirty();
        CompositorWake();
    } else if(desktop.Protected()) {
        fixture.attached=true;
        KLog("RTX_INERT_FIXTURE held uncertain_attach ticket=%lu",fixture.ticket);
    }
    return false;
}
#endif

#if !defined(BROOK_RTX_PAIRING_INERT_FIXTURE) && !defined(BROOK_HOST_TEST)
// The runtime pairing seat (WP1): the physical Ctrl+Alt+F9 chord or a
// Settings request opens a two-stage protected panel. Everything here runs
// under the frame lock; current() is lock-free for worker syscalls.
namespace {
RtxPairingRuntime* pairingRuntime=nullptr;

bool PairingRuntimeCurrent(void*,uint64_t owner,uint64_t display)
{
    return owner && DesktopNvRendererOwnedBy(owner) && display && display==g_displayGeneration &&
        !CompositorKernelScreen() && !g_gopWriter;
}

bool PairingRuntimeSample(void*,RtxPairingRuntimeOutputs& out)
{
    const auto owner=DesktopNvRendererCurrentOwner();
    if(!owner || !g_physFb || CompositorKernelScreen() || g_gopWriter ||
       ShutdownReadyForManualPowerOff() || SessionLocked())return false;
    out.owner=owner;
    out.display=g_displayGeneration;
    out.heads=GlassPolicyHeads();
    out.scale=WmDesktopMetrics().percent;
    RtxNeutralRoutes routes{};
    // A busy AUX lock does not prove removal: report unchecked routes.
    out.checked=NvGlassNeutralRoutes(out.heads,routes);
    if(out.checked)out.routes=routes;
    OutputLayout outputs;
    CompositorGetOutputs(outputs);
    bool primary=false;
    for(uint32_t i=0;i<outputs.count;++i) {
        if(!outputs.enabled(i))continue;
        const auto head=NvGlassOutputHead(outputs.backends[i]);
        if(head>=NvGlassHeads)continue;
        out.width[head]=outputs.outputs[i].w;
        out.height[head]=outputs.outputs[i].h;
        if(!primary)out.primary=head;
        primary=true;
    }
    return primary;
}
} // namespace

static void CompositorInitRtxPairingRuntime()
{
    if(BootFeaturesStatus().safe) {
        SerialPrintf("RTX_PAIRING runtime=off reason=safe_mode\n");
        return;
    }
    RtxPairingRuntimePort port{};
    port.sample=PairingRuntimeSample;
    port.current=PairingRuntimeCurrent;
    port.fronts=[](void*,const RtxNeutralFrame (&marks)[2],uint32_t heads,bool (*commit)(void*),void* context) {
        return NvGlassWithNeutralFronts(marks,heads,commit,context);
    };
    port.visible=[](void*,const RtxPairingNvLease& lease) { return NvGlassReadPairingPrompt(lease); };
    port.consent=[](void*,RtxPairingRaster& raster) { return RtxPairingRuntimePaintConsent(raster); };
    port.frontState=[](void*,const RtxNeutralFrame (&marks)[2],uint32_t heads) {
        return NvGlassNeutralFrontState(marks,heads);
    };
    port.clock=ApicTickCount;
    port.note=[](void*,const char* event,uint64_t a,uint64_t b) {
        KLog("RTX_PAIRING %s a=%lu b=%lu",event,a,b);
    };
    auto* runtime=RtxPairingRuntimeCreate(g_rtxPairingCaptureFence,g_rtxNeutral,port);
    runtime->Initialize(InputLatestSequence());
    if(!CompositorBindRtxPairingDesktop(&runtime->Desktop())) {
        SerialPrintf("RTX_PAIRING runtime=off reason=seat_bound\n");
        return;
    }
    pairingRuntime=runtime;
    SerialPrintf("RTX_PAIRING runtime=ready chord=ctrl+alt+f9 heads=%u settings=b43\n",
                 RtxPairingRuntime::RequiredHeads);
}

static bool PairingRuntimeSeat(const InputEvent& event,bool localSeat)
{
    if(!pairingRuntime)return false;
    const bool available=WmIsActive() && !SessionLocked() && !CompositorKernelScreen() &&
        !ShutdownReadyForManualPowerOff();
    if(!pairingRuntime->Seat(event,localSeat,available,ApicTickCount()))return false;
    CompositorMarkDirty();
    CompositorWake();
    return true;
}

static bool PairingRuntimeService()
{
    if(!pairingRuntime)return false;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    RtxPairingRuntimeAbortIfDisabling(*pairingRuntime);
    const bool obstructed=pairingRuntime->Service(ApicTickCount());
    if(!pairingRuntime->Busy())return obstructed;
    // Deadlines and the neutral cleanup need frames while a session runs.
    // The loop's own pacing gives them (vblank hint or the 16 ms fallback,
    // at most 32 ms). Never self-wake here: a wake from inside the pass
    // made the loop run back to back holding the frame lock, starving the
    // renderer's presents and neutral queries (frozen screens, Enter acted
    // on ~20 s late, 141654 withheld CPU frames on 9 Dec).
    // A session lock ends it: the lock screen never shares the seat.
    return obstructed || SessionLocked();
}
#endif

struct NeutralSubmission {
    bool bound=false;
    uint32_t accepted=0;
    ~NeutralSubmission() {
        if(bound)g_rtxNeutral.Complete(accepted,ApicTickCount());
    }
};
#endif

// Heads showing a light-present fullscreen copy (nv_glass_light.h), under
// g_scanoutMappingLock.
NvGlassLightHeads g_nvGlassLight;

int64_t CompositorPresentNvGlass(uint64_t owner, uint64_t display, void* prime,
                                 uint32_t width, uint32_t height, uint32_t stride,
                                 uint32_t fullscreenWindow, uint64_t incarnation,
                                 const NvGlassDamageUpdate* damage, uint32_t fullscreenOutput, uint64_t fullscreenBaseline,
                                 uint64_t fullscreenModifier,uint64_t policyMarker,bool drewBlur,uint64_t policySerial,
                                 const NvGlassClientUpdate* client,uint32_t skipOutput,uint64_t replacementGeneration
#if defined(BROOK_RTX_PAIRING_RUNTIME)
                                 ,uint64_t neutralTicket
#endif
                                 )
{
    CompositorMutexGuard frame(&g_linearDisplayFrameLock);
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    const uint64_t now=ApicTickCount();
    const auto decline=[](NvGlassRefusal reason,int64_t error,uint32_t detail=0){
        NvGlassLogRefusal(reason,NvGlassStage::Scene,error,NvGlassHeads,detail);
        return error;
    };
    if (CompositorKernelScreen())return -11;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    const bool pairing=g_rtxPairingDesktop && g_rtxPairingDesktop->OverlayAttached();
    if(pairing)__atomic_store_n(&g_rtxPairingScanoutHold,true,__ATOMIC_RELEASE);
    // The protected path requires a full ordinary desktop source. A fullscreen
    // or policy/partial frame cannot replace an opaque or clean pending flip.
    // An orphaned panel accepts nothing until a successor adopts its cleanup.
    if(pairing && (g_rtxPairingDesktop->Orphaned() || client || fullscreenWindow || damage || fullscreenModifier ||
                   policyMarker || replacementGeneration ||
                   (g_rtxPairingDesktop->Cleaning() && !neutralTicket)))return -11;
#endif
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    // An accepted neutral frame waits for LOADV on both heads before the
    // protected attach (or cleanup) consumes it. An ordinary frame queued
    // behind it would supersede it on the front; under constant redraw the
    // attach then never sees it latched. Back off (EAGAIN) until the ticket
    // is consumed, abandoned or ages out (RtxNeutralRefresh lifetime).
    if(!neutralTicket && g_rtxNeutral.HoldsOrdinary(now))return -11;
#endif
    if (client && now<__atomic_load_n(&g_nvCaptureNeedsCompositeUntil,__ATOMIC_ACQUIRE))return -95;
    const bool sibling=skipOutput!=NvGlassAnyOutput;
    if (!owner || !display || display!=g_displayGeneration)
        return decline(NvGlassRefusal::Generation,-116);
    if ((!fullscreenWindow || sibling || fullscreenOutput==NvGlassAnyOutput) &&
        (width!=g_deskWidth || height!=g_deskHeight))return decline(NvGlassRefusal::Geometry,-116);
    if (!DesktopNvRendererOwnedBy(owner) || g_gopWriter || !g_presentLease.CanAcquire(owner,now))
        return decline(NvGlassRefusal::Owner,-16);
    if (!WmIsActive() || !TtyDisplaySuppressed() || BootLogoActive() ||
        ShutdownReadyForManualPowerOff()) return -11;

    OutputLayout layout;
    CompositorGetOutputs(layout);
    const uint32_t unavailable=NvGlassUnavailableHeadMask();
    const uint32_t policyHeads=GlassPolicyHeads(layout,unavailable);
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(pairing && !g_rtxPairingDesktop->MatchesDisplay(owner,display,policyHeads))return -11;
#endif
    const bool hadGlobalLease=g_presentLease.Active(now) && g_presentLease.owner==owner;
    const bool hadHeadLeases=(g_nvGlassLeases.ActiveMask(display,now,owner)&policyHeads)==policyHeads;
    if(hadGlobalLease && !hadHeadLeases)++g_glassFrontMaterial;
    const uint64_t material=GlassPolicyMaterial();
    uint64_t proofMaterial=0;
    NvGlassDamageUpdate fullPolicyFrame{};
    if(policyMarker){
        const auto& state=g_glassPolicyTransaction;
        const bool cap=g_rendererCapsOwner==owner && (g_rendererCaps&BROOK_DESKTOP_CAP_BACKDROP_BLUR);
        const nvdisp::GlassPolicyEpoch epoch{owner,display};
        const bool matches=damage
            ? damage->base && state.PartialFrame(epoch,policyMarker,policyHeads,material,drewBlur)
            : state.FullFrame(epoch,policyMarker,policyHeads,material,drewBlur);
        if(fullscreenWindow || cap!=drewBlur || !matches)return -116;
        // An ordinary full frame can start a lease, but cannot prove that
        // pixels from an earlier presentation incarnation are still current.
        if(hadGlobalLease && hadHeadLeases)proofMaterial=material;
        if(policySerial){
            fullPolicyFrame={owner,display,policySerial,0,{0,0,int32_t(width),int32_t(height)}};
            damage=&fullPolicyFrame;
        }
    }
    const auto lit=[&](uint32_t i){
        return layout.enabled(i) && !(unavailable&(1u<<NvGlassOutputHead(layout.backends[i])));
    };
    uint32_t retained=0;
    g_nvGlassLeases.Reset(display);
    if (fullscreenWindow) {
        if(!sibling && fullscreenOutput==NvGlassAnyOutput){
            for(uint32_t i=0;i<layout.count;++i)if(lit(i)){
                if(fullscreenOutput!=NvGlassAnyOutput)return decline(NvGlassRefusal::FullscreenMultiple,-95);
                fullscreenOutput=i;
            }
        }
        const uint32_t targetOutput=sibling?skipOutput:fullscreenOutput;
        if(targetOutput>=layout.count || !lit(targetOutput))
            return decline(NvGlassRefusal::FullscreenHead,-95,targetOutput);
        const OutputRect target=layout.rect(targetOutput);
        CapturePrivacy privacy{};
        if(!sibling && (width!=target.w || height!=target.h))
            return decline(NvGlassRefusal::FullscreenDimensions,-95,targetOutput);
        if(!WmTaskbarHiddenOn(targetOutput) ||
           !WmClientScanoutWindowMatches(fullscreenWindow,incarnation,target.w,target.h,privacy,true,target.x,target.y))
            return decline(NvGlassRefusal::FullscreenWindow,-95,targetOutput);
        if(privacy.count)return decline(NvGlassRefusal::FullscreenPrivacy,-95,targetOutput);
        const uint32_t active=g_nvGlassLeases.ActiveMask(display,now,owner);
        for(uint32_t i=0;i<layout.count;++i)if(i!=targetOutput && lit(i)){
            const auto other=layout.rect(i);
            if(other.x<target.right() && other.right()>target.x &&
               other.y<target.bottom() && other.bottom()>target.y)
                return decline(NvGlassRefusal::FullscreenOverlap,-95,i);
            if(sibling)continue;
            const uint32_t head=NvGlassOutputHead(layout.backends[i]);
            const bool routed=head!=NvGlassHeads, leaseActive=routed && (active&(1u<<head));
            const NvGlassSiblingCheck check=ClassifySibling(routed,leaseActive,g_scanoutContainsLeasedFrame,
                g_scanoutNeedsRepair,leaseActive && g_scanoutContainsLeasedFrame && !g_scanoutNeedsRepair
                    ? NvGlassRetainedCurrent(head,owner,display,fullscreenBaseline) : NvGlassRetained::Stale);
            if(check!=NvGlassSiblingCheck::Current){
                DesktopLightNoteSiblingCheck(false,uint32_t(check));
                const int64_t error=NvGlassSiblingErrno(check);
                return error==-11 ? error : decline(NvGlassRefusal::FullscreenSibling,error,i);
            }
            retained|=1u<<head;
        }
        if (sibling) {
            const uint32_t head=NvGlassOutputHead(layout.backends[targetOutput]);
            // A light sibling skips a head that must still show this window's
            // copy; a direct sibling one that still scans the client buffer.
            if (!client || head==NvGlassHeads) return -95;
            if (client->fullscreenCopy) {
                // Same classification as the copy's own sibling check; the
                // "retained" frame here is this window's copy on the head.
                const bool leaseActive=(active&(1u<<head))!=0;
                const NvGlassRetained shows=!g_nvGlassLight.Shows(head,owner,display,fullscreenWindow,incarnation)
                    ? NvGlassRetained::Stale : NvGlassHeadPresentable(head);
                const NvGlassSiblingCheck check=ClassifySibling(true,leaseActive,g_scanoutContainsLeasedFrame,
                    g_scanoutNeedsRepair,shows);
                if (check!=NvGlassSiblingCheck::Current) {
                    DesktopLightNoteSiblingCheck(true,uint32_t(check));
                    return NvGlassSiblingErrno(check);
                }
            } else {
                // A busy display lock says nothing about the head, so it is a
                // retry here too. As a refusal it threw away a finished frame
                // and redrew both screens (RTX, 23 Dec 2026: 7 times a second).
                const bool leaseActive=(active&(1u<<head))!=0;
                const NvGlassSiblingCheck check=NvGlassDirectSiblingCheck(leaseActive,
                    leaseActive ? NvGlassDirectRetained(head,*client) : NvGlassRetained::Stale);
                if (check!=NvGlassSiblingCheck::Current) {
                    DesktopLightNoteSiblingCheck(true,uint32_t(check));
                    return NvGlassSiblingErrno(check);
                }
            }
            retained|=1u<<head;
        }
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    NeutralSubmission neutral{};
    if(neutralTicket) {
        RtxNeutralRoutes routes{};
        RtxNeutralAuthority authority{};
        RtxPairingCleanup cleanup{};
        const bool full=!sibling && !client && !fullscreenWindow && !fullscreenModifier &&
            !damage && !policyMarker && !policySerial && !replacementGeneration;
        if(!full || !NeutralAuthority(owner,display,policyHeads,authority,cleanup) ||
           !NvGlassNeutralRoutes(policyHeads,routes) || (authority.cleanup && !(routes==cleanup.routes)) ||
           !g_rtxNeutral.Submit(owner,display,neutralTicket,NvPrimeIdentity(prime),
                               routes,authority,true,now))return -116;
        neutral.bound=true;
    }
#endif
    uint32_t expected=0, presented=0;
    int64_t failure=-95;
    bool repair=false, unsupportedOutput=false, refusedHead=false, keptOnRetry=false;
    const uint64_t epoch=__atomic_load_n(&g_compositorEpoch,__ATOMIC_ACQUIRE);
    for(uint32_t i=0;i<layout.count;++i) {
        if(!lit(i) || (sibling ? i==skipOutput : (fullscreenWindow && i!=fullscreenOutput)))continue;
        const uint32_t head=NvGlassOutputHead(layout.backends[i]);
        if(head==NvGlassHeads) {
            NvGlassLogRefusal(NvGlassRefusal::OutputUnrouted,NvGlassStage::Scene,-95,head,i);
            unsupportedOutput=true;
            continue;
        }
        expected|=1u<<head;
        auto& lease=g_nvGlassLeases.heads[head];
        if(!lease.CanAcquire(owner,now)) {
            NvGlassLogRefusal(NvGlassRefusal::Owner,NvGlassStage::Scene,-16,head);
            failure=-16;
            continue;
        }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        const auto neutralMark=neutral.bound?g_rtxNeutral.Frame(head):RtxNeutralFrame{};
#endif
        const int64_t result=client && !sibling ? NvGlassDirectPresent(head,prime,stride,layout.rect(i),*client,epoch) :
            NvGlassPresent(head,prime,width,height,stride,layout.rect(i),epoch,fullscreenWindow && !sibling,
                           damage,fullscreenModifier,proofMaterial?policyMarker:0,proofMaterial,
                           owner,display,replacementGeneration
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
                           , pairing?g_rtxPairingDesktop->Present(head):nullptr, neutral.bound?&neutralMark:nullptr
#endif
                           );
        // A BO that cannot be copied by the fullscreen path can still be composited.
        if((fullscreenModifier || client) && result==-22)return result;
        if(!result) {
            const uint64_t tick=ApicTickCount();
            if(hadHeadLeases && !lease.Active(tick))++g_glassFrontMaterial;
            if(!g_nvGlassLeases.Presented(head,owner,tick))return -75;
            presented|=1u<<head;
            if(head==0)g_nvGlassPrimaryPresented=true;
        } else if(result==-5) {
            // The copy engine is shared; immediately allow both software
            // presenters to take over after an uncertain submission.
            failure=result;
            repair|=g_nvGlassLeases.Release(owner);
            presented=0;
            break;
        } else if(result==-11 || result==-116) {
            failure=result;
            if(result==-11 && !g_scanoutNeedsRepair)
                keptOnRetry|=g_nvGlassLeases.KeepOnRetry(head,owner,ApicTickCount());
        } else {
            if (client && !sibling) return result; // a failed trial must preserve the composed desktop's lease
            refusedHead|=result==-95;
            repair|=lease.Release(owner);
            if(failure==-95)failure=result;
        }
    }
    const uint64_t tick=ApicTickCount();
    g_nvGlassLight.NotePresented(presented,fullscreenWindow && !sibling && !client,owner,display,
                                 fullscreenWindow,incarnation);
    expected|=retained;
    if(presented)
        for(uint32_t head=0;head<NvGlassHeads;++head)
            if((retained&(1u<<head)) && !g_nvGlassLeases.Presented(head,owner,tick))return -75;
    const uint32_t active=g_nvGlassLeases.ActiveMask(display,tick,owner);
    // A head can accept a regional update before another finds its ring
    // busy. Leave that serial in the first head's history for an idempotent
    // retry, but don't publish a desktop-wide epoch or let Glass advance
    // the baseline prematurely.
    const bool regionalComplete=(!damage && !policyMarker && !replacementGeneration) ||
        NvGlassRegionalFrameComplete(expected,presented|retained,active);
    if(presented && expected && !unsupportedOutput && (active&expected)==expected && regionalComplete) {
        if(!AcquireDesktopPresentLeaseLocked(owner,tick))return -75;
        g_scanoutContainsLeasedFrame=true;
        g_scanoutNeedsRepair=false;
        g_leasedFrameTick=tick;
        g_nvGlassMaterial.Presented(owner,display,tick);
        // A live renderer lease alone does not prove complete scanout.
        static bool glassAdmitted = false;
        if (!glassAdmitted) {
            BootFeatureApplied("nv-glass");
            glassAdmitted = true;
        }
        g_leasedFrameEpoch=epoch;
        g_leasedFrameDisplay=display;
        g_leasedFrameMode=BROOK_DEBUG_FRAME_PRESENT_NONE;
        g_leasedFramePrivacy={};
    } else if(!expected || unsupportedOutput || (active&expected)!=expected) {
        repair|=g_presentLease.Release(owner);
    } else if(keptOnRetry && g_scanoutContainsLeasedFrame && g_leasedFrameDisplay==display) {
        // Extend the existing frame's hold only as far as every head's lease.
        // Keep its original epoch, time and capture privacy metadata.
        uint64_t holdUntil=~uint64_t{0};
        for(uint32_t head=0;head<NvGlassHeads;++head)
            if((expected&(1u<<head)) && g_nvGlassLeases.heads[head].deadline<holdUntil)
                holdUntil=g_nvGlassLeases.heads[head].deadline;
        if(holdUntil>tick && holdUntil>g_presentLease.deadline)
            (void)g_presentLease.Renew(owner,tick,holdUntil-tick);
    }
    if(repair) {
        g_scanoutNeedsRepair=true;
        g_nvGlassLight.ForgetAll();
        CompositorMarkDirty();
        CompositorWake();
    }
    if(failure==-5)return failure;
    if(refusedHead || unsupportedOutput)return -95; // the specific cause was logged above
    if(!expected)return -11; // all outputs are asleep or absent
    if(!presented)return failure;
    if(!regionalComplete)return presented==expected ? -11 : failure;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(neutral.bound) {
        if(presented!=policyHeads || (active&policyHeads)!=policyHeads)return -116;
        neutral.accepted=presented;
    }
#endif
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(pairing && !neutral.bound)g_rtxPairingDesktop->CountdownPresented(presented);
#endif
    CompositorRecordDesktopPresent();
    return 0;
}
#endif

void CompositorReleasePresentLease(uint64_t owner)
{
    bool released;
    {CompositorMutexGuard geometry(&g_scanoutMappingLock);
     if(owner && g_gopWriterOwner==owner)g_gopWriterRevoked=true;
     released=g_presentLease.Release(owner);
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
     if(g_nvGlassLeases.Release(owner)){released=true;g_scanoutNeedsRepair=true;g_nvGlassLight.ForgetAll();}
     if(released)++g_glassFrontMaterial;
     released|=g_nvGlassMaterial.Release(owner);
#endif
     if(owner && g_rendererCapsOwner==owner){g_rendererCapsOwner=0;g_rendererCaps=0;released=true;}}
    if(released){CompositorMarkDirty();CompositorWake();}
}

CompositorSoftwareTakeoverStats CompositorReadSoftwareTakeoverStats()
{
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    return g_softwareTakeover;
}

void CompositorUnregisterProcess(Process* proc)
{
    if (!proc) return;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (!proc->isThread) {
        DesktopVblankRevokeBootConsumer(proc->incarnation);
        DesktopNvRendererRevoke(proc->incarnation);
    }
#endif
    // If this process was the global input grabber, drop the reference so
    // we don't post-mortem push events into freed memory.
    CompositorClearInputGrabberIfMatches(proc);
    uint32_t count = __atomic_load_n(&g_compositedCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (__atomic_load_n(&g_compositedProcs[i], __ATOMIC_ACQUIRE) == proc)
        {
            __atomic_store_n(&g_compositedProcs[i], static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
            break;
        }
    }
    // BRO-173/175: drop the compositor's liveness reference exactly once
    // (CAS true→false).  The reaper may free the proc once its refCount reaches
    // 0; until then its VFB pages are safe from PmmKillPid.
    {
        bool wasReg = true;
        if (__atomic_compare_exchange_n(&proc->compositorRegistered, &wasReg,
                false, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            ProcessUnref(proc);
    }
    if (proc->state == ProcessState::Terminated)
        __atomic_store_n(&proc->reapable, true, __ATOMIC_RELEASE);
}

void CompositorWaitFrame()
{
    // Wait for the compositor to complete its current frame so VFB pages
    // are safe to free. We need the compositor to start a NEW frame
    // (meaning any in-progress blit from before our call has finished).
    uint64_t epoch = __atomic_load_n(&g_compositorEpoch, __ATOMIC_ACQUIRE);

    // Wake the compositor in case it's sleeping between frames
    CompositorWake();

    // Yield the CPU repeatedly to let the compositor thread run.
    // Check epoch between yields. Worst case: compositor frame is ~16ms.
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        if (__atomic_load_n(&g_compositorEpoch, __ATOMIC_ACQUIRE) != epoch)
            return;
        // Yield: block ourselves for 1ms so the compositor can run
        Process* self = ProcessCurrent();
        if (self)
        {
            self->wakeupTick = ApicTickCount() + 1;
            SchedulerBlock(self);
        }
    }
    // Timeout (~50ms) — compositor may be halted, proceed anyway
}

static bool ReplaceCompositorFramebuffer(uint64_t fbPhys, uint32_t w, uint32_t h,
                                         uint32_t stridePixels, bool replaceTty,
                                         volatile uint32_t* residentAlias = nullptr)
{
    if (!w || !h || stridePixels<w) return false;
    uint64_t bytes=static_cast<uint64_t>(stridePixels)*h*4;
    const uint64_t mapping = VmmFramebufferMapping(fbPhys, bytes);
    if (replaceTty && !mapping && !residentAlias) return false;
    uint64_t pages=(bytes+4095)/4096;
    VirtualAddress replacement=VmmAllocPages(pages,VMM_WRITABLE,MemTag::Device,0);
    if (!replacement) {
        SerialPuts("COMPOSITOR: remap backbuffer allocation failed; retaining previous geometry\n");
        return false;
    }
    auto* physical=residentAlias ? residentAlias : reinterpret_cast<volatile uint32_t*>(
        mapping ? mapping : PhysToVirt(PhysicalAddress(fbPhys)).raw());
    auto* buffer=reinterpret_cast<uint32_t*>(replacement.raw());
    CompositorLockScanoutForDisplayChange();
    if (replaceTty && !DisplayPublishManagedFramebuffer(fbPhys, physical, buffer, w, h, stridePixels)) {
        CompositorUnlockScanoutForDisplayChange();
        VmmFreePages(replacement, pages);
        return false;
    }
    for(uint32_t y=0;y<h;++y)
        memcpy(buffer+static_cast<uint64_t>(y)*stridePixels,
               const_cast<uint32_t*>(physical+static_cast<uint64_t>(y)*stridePixels),w*4);
    const bool cancelled=g_presentLease.Clear();
    g_scanoutContainsLeasedFrame=false;g_scanoutNeedsRepair=false;
    const VirtualAddress retired(reinterpret_cast<uint64_t>(g_baseBackBuffer ? g_baseBackBuffer : g_backBuffer));
    const uint64_t retiredPages = replaceTty ? g_managedBackBufferPages : 0;
    // Keep legacy buffers: the old GPU API may hold unpinned device aliases.
    // Managed buffers have only guarded kernel readers; their former owner
    // mapping can be removed as soon as the new framebuffer is published.
    g_physFb=physical;g_physFbWidth=g_deskWidth=w;g_physFbHeight=g_deskHeight=h;g_physFbStride=stridePixels;
    GopShadowInvalidate();
    g_backBuffer=buffer;g_backBufStride=stridePixels;
    if (replaceTty) {
        // A resident primary becomes the desktop's new base, with
        // normal multi-output expansion and a boot-lifetime TTY buffer.
        g_managedBackBufferPages = residentAlias ? 0 : pages;
        g_cursorVisible = false;
    } else {
        TtyRedirectToBackbuffer(buffer);
    }
    if(g_displayGeneration)++g_displayGeneration;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    g_nvGlassLeases.Reset(g_displayGeneration);
#endif
    g_baseBackBuffer=buffer;
    PublishFramebufferDims(w, h);
    OutputNotifyChanged();
    CompositorUnlockScanoutForDisplayChange();
    if (retiredPages) VmmFreePages(retired, retiredPages);
    CompositorSyncPointerOutputs();MarkAllDirty();
    if (replaceTty && WmIsActive()) WmApplyDisplaySize(w,h);
    if (replaceTty || cancelled) { CompositorMarkDirty(); CompositorWake(); }
    SerialPrintf("COMPOSITOR: remapped to %ux%u stride=%u\n",w,h,stridePixels);
    return true;
}

void CompositorRemap(uint64_t fbPhys, uint32_t w, uint32_t h, uint32_t stridePixels)
{
    (void)ReplaceCompositorFramebuffer(fbPhys, w, h, stridePixels, false);
}

void CompositorLockLinearDisplayFrame() { KMutexLock(&g_linearDisplayFrameLock); }
void CompositorUnlockLinearDisplayFrame() { KMutexUnlock(&g_linearDisplayFrameLock); }

bool CompositorRemapLinearDisplay(uint64_t fbPhys, uint32_t w, uint32_t h, uint32_t stridePixels)
{
    return ReplaceCompositorFramebuffer(fbPhys, w, h, stridePixels, true);
}

bool CompositorInstallResidentPrimary(uint64_t physical, volatile uint32_t* pixels,
                                      uint32_t width, uint32_t height, uint32_t stridePixels)
{
    if (!pixels || g_managedBackBufferPages || g_deskOutputCount) return false;
    return ReplaceCompositorFramebuffer(physical, width, height, stridePixels, true, pixels);
}

void CompositorLockScanoutForDisplayChange()
{
    for(;;){
        KMutexLock(&g_scanoutMappingLock);
        if(!g_gopWriter)return;
        KMutexUnlock(&g_scanoutMappingLock);
        SchedulerSleepMs(1);
    }
}

void CompositorUnlockScanoutForDisplayChange()
{
    KMutexUnlock(&g_scanoutMappingLock);
}

void CompositorSetWallpaper(uint32_t* pixels, uint32_t w, uint32_t h)
{
    { CompositorMutexGuard geometry(&g_scanoutMappingLock);
      g_wallpaper = pixels;g_wallpaperWidth = w;g_wallpaperHeight = h;
      if(g_backdropGeneration)++g_backdropGeneration;
    }
    CompositorMarkDirty();CompositorWake();
    SerialPrintf("COMPOSITOR: wallpaper set %ux%u\n", w, h);
}

// ---------------------------------------------------------------------------
// Scanout interface — Phase 1 of usermode compositor migration.
// Maps the kernel backbuffer into a privileged process's address space so
// it can composite frames directly, then call ScanoutFlip to push to MMIO.
// ---------------------------------------------------------------------------

uint64_t CompositorScanoutMap(Process* proc,ScanoutMapResult* out)
{
    CompositorMutexGuard snapshot(&g_scanoutMappingLock);
    if (SessionLockEnabled() || !proc || !out || !g_backBuffer || g_managedBackBufferPages) return 0;
    uint64_t bytes=static_cast<uint64_t>(g_backBufStride)*g_deskHeight*4;
    auto* backing=UserMappingBufferSnapshot(reinterpret_cast<uint64_t>(g_backBuffer),(bytes+4095)&~uint64_t{4095});
    if (!backing) return 0;
    int64_t mapped=UserMappingBufferAlias(ProcessCurrent(),proc->addressSpace,backing,3);
    MappingBackingUnref(backing);
    if (mapped<0) return 0;
    out->userAddr=static_cast<uint64_t>(mapped);out->width=g_deskWidth;out->height=g_deskHeight;
    out->stride=g_backBufStride;out->bufferBytes=static_cast<uint32_t>(bytes);
    return out->userAddr;
}

int CompositorScanoutFlip(uint32_t minY, uint32_t maxY)
{
    if (SessionLockEnabled()) return -95;
    CompositorMutexGuard geometry(&g_scanoutMappingLock);
    if(g_gopWriter)return -16;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    // The legacy direct copy into the GOP surface is a CPU scanout write too.
    if(!CpuScanoutAllowed(CompositorCpuScanoutVerdictLocked(ApicTickCount()))){
        ++g_cpuScanout.frames[uint32_t(CpuScanoutVerdict::Refuse)];return -16;}
#endif
    if (g_managedBackBufferPages) return -95;
    if (!g_physFb || !g_backBuffer) return -1;
    if (minY >= g_deskHeight) return -1;
    if (maxY > g_deskHeight) maxY = g_deskHeight;
    if (minY >= maxY) return 0; // nothing to do

    GopShadowInvalidate();
    // Copy dirty rows from cached backbuffer to MMIO framebuffer.
    // This is the expensive part — MMIO writes are uncacheable.
    uint32_t rowBytes = g_deskWidth * 4;
    for (uint32_t y = minY; y < maxY; y++) {
        __builtin_memcpy(
            const_cast<uint32_t*>(g_physFb + y * g_physFbStride),
            g_backBuffer + y * g_backBufStride,
            rowBytes);
    }
    if(g_presentLease.Clear() || g_scanoutContainsLeasedFrame){
        g_scanoutNeedsRepair=true;
        CompositorMarkDirty();
        CompositorWake();
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Phase 2: Window state query for usermode compositor
// ---------------------------------------------------------------------------

uint32_t CompositorGetWindows(Process* caller, WmWindowDesc* out, uint32_t maxCount)
{
    if (!caller || !out || maxCount == 0) return 0;

    const auto* view = ProcessPidView(caller);
    uint32_t written = 0;
    for (uint32_t i = 0; i < WM_MAX_WINDOWS && written < maxCount; ++i)
    {
        const Window* w = WmGetWindow(static_cast<int>(i));
        if (!w || !w->proc) continue;

        WmWindowDesc& d = out[written];
        d.wmId    = w->wmId;
        d.x       = w->x;
        d.y       = w->y;
        d.clientW = w->clientW;
        d.clientH = w->clientH;
        d.zOrder  = w->zOrder;
        d.flags   = 0;
        if (w->focused)   d.flags |= WM_DESC_FOCUSED;
        if (w->visible)   d.flags |= WM_DESC_VISIBLE;
        if (w->minimized) d.flags |= WM_DESC_MINIMIZED;
        if (w->noChrome)  d.flags |= WM_DESC_NO_CHROME;
        if (w->focusable) d.flags |= WM_DESC_FOCUSABLE;
        d.vfbStride = w->vfbStride;
        d.vfbBytes  = static_cast<uint32_t>(w->vfbBytes);
        const uint32_t tid = ProcessVisibleTid(w->proc, view);
        d.pid = tid <= 0xffffu ? static_cast<uint16_t>(tid) : 0;

        // Copy title
        for (uint32_t t = 0; t < 63 && w->title[t]; t++)
            d.title[t] = w->title[t];
        d.title[63] = '\0';

        // Map the window's VFB into the compositor process (if not already)
        if (w->vfb && w->vfbBytes > 0)
            d.vfbUserAddr = CompositorMapWindowVfb(caller, w->wmId);
        else
            d.vfbUserAddr = 0;

        written++;
    }
    return written;
}

uint64_t CompositorMapWindowVfb(Process* caller,uint32_t wmId)
{
    return WmMapWindowVfb(caller,wmId);
}

} // namespace brook
