// Screenshot overlay ("snip"), included by compositor.cpp. Compositor thread
// only, except the debug command queue (g_snipDebugLock).
//
// Invoke: the next presented frame is frozen through the debug frame capture
// (so every compositor path, protected-window masks included, is handled
// once). The overlay then owns the screen like the lock screen: renderers'
// presents are refused (CompositorKernelScreen) and the compositor draws the
// overlay over the frozen frame on the CPU, redrawing only what changes.
// A capture flashes, the overlay fades, and the crop goes to the snip worker
// (snip.cpp) for PNG encoding; its result shows the toast.

ChromeStyle WmChromeStyle();
const ChromeFontSet& WmChromeFonts();

static bool SnipToastActivate(SnipToastPart part, uint64_t now); // the toast section, below
namespace {
enum class SnipPhase : uint8_t { Off, Freezing, Open, Outro };
enum class SnipKind : uint8_t { Overlay, SaveFull, SaveRect, SaveWindow };
constexpr uint64_t SnipOwner = 0x534e4950ull << 32 | 1; // "SNIP": the debug frame lease owner
constexpr uint64_t SnipFreezeTimeoutMs = 1500;
constexpr uint32_t SnipScratchPixels = 512 * 1024;
constexpr uint32_t SnipThumbCapacity = 2 * ChromeSnipMetrics::ThumbW * 2 * ChromeSnipMetrics::ThumbH;

struct SnipPrevious {
    bool valid = false;
    DesktopRect clear{}, label{}, cursor{};
    bool outline = false, labelOn = false;
    char labelText[32]{};
    SnipMode mode = SnipMode::Region;
    SnipButton hover = SnipButton::None;
    uint32_t overlayAlpha = 0, flashAlpha = 0;
    uint64_t display = 0;
};

struct SnipRuntime {
    SnipPhase phase = SnipPhase::Off;
    SnipKind kind = SnipKind::Overlay;
    DesktopRect requestRect{};
    uint32_t requestWindow = 0;
    uint64_t freezeStart = 0;
    RtxPairingSceneCapture pairingCapture;
    uint64_t pairingOwner=0, pairingDisplay=0, pairingSession=0, pairingLayout=0;
    uint32_t freezeToken = 0;
    uint32_t* frozen = nullptr;
    uint64_t frozenPages = 0;
    uint32_t frozenW = 0, frozenH = 0;
    uint32_t headsPending = 0; // Glass heads still to read into the frozen desktop (bit = NV head)
    uint64_t headsStart = 0;
    SnipSession session;
    SnipOutro outro;
    DesktopRect captured{};
    bool capture = false;      // the outro ends in a save (not a cancel)
    ChromeSnipToolbarLayout toolbar{};
    SnipPrevious previous;
    uint32_t pressedKeys[8]{}; // keys pressed while open: their releases are the overlay's too
    uint32_t slow = 1;         // debug: stretch the motion for frame captures
    // Scratch for the frosted elements.
    uint32_t* scratch = nullptr;
    // The pending save and its toast.
    uint64_t sequence = 0, savingSequence = 0;
    uint32_t thumb[SnipThumbCapacity];
    uint32_t thumbW = 0, thumbH = 0;
    uint32_t pendingThumb[SnipThumbCapacity];
    uint32_t pendingThumbW = 0, pendingThumbH = 0;
    SnipToastTimer toast;
    uint64_t toastRevision = 1, toastHideStart = 0;
    bool toastHiding = false, toastOk = false, toastPhotos = false, toastFiles = false, toastHover = false, toastButton = false;
    SnipToastPart toastPart = SnipToastPart::None; // under the pointer
    char toastTitle[40]{}, toastDetail[64]{}, toastPath[192]{};
    DesktopRect toastPanel{};  // in primary-view coordinates, as last placed
    ChromeSnipToastLayout toastLayout{};
};
BROOK_CONSTINIT SnipRuntime g_snip{};
bool g_snipQuiet = false; // requests from the test file get no channel reply
bool g_snipScreen = false; // Open or Outro, read by renderer present paths on other threads

void SnipSetPhase(SnipPhase phase) {
    g_snip.phase = phase;
    __atomic_store_n(&g_snipScreen, phase == SnipPhase::Open || phase == SnipPhase::Outro, __ATOMIC_RELEASE);
}

// Debug requests, queued by the debug channel and run on the compositor thread.
enum class SnipDebugOp : uint8_t { None, Open, Full, Region, Window, Drag, Hover, Capture, Cancel, Slow, Toast };
struct SnipDebugRequest { SnipDebugOp op; int32_t a, b, c, d; };
SpinLock g_snipDebugLock;
SnipDebugRequest g_snipDebugQueue[8];
uint32_t g_snipDebugCount = 0;
// Published for status queries from any thread.
struct SnipStatus { uint8_t phase, mode; bool toast; uint32_t frozenW, frozenH; uint64_t sequence; };
SnipStatus g_snipStatus{};

uint64_t SnipTime(uint64_t start, uint64_t now) {
    // Motion time under the debug slow-down.
    return start + (now - start) / (g_snip.slow ? g_snip.slow : 1);
}

void SnipPublishStatus() {
    SpinLockAcquire(&g_snipDebugLock);
    g_snipStatus = {uint8_t(g_snip.phase), uint8_t(g_snip.session.Mode()), g_snip.toast.visible,
                    g_snip.frozenW, g_snip.frozenH, g_snip.sequence};
    SpinLockRelease(&g_snipDebugLock);
}

void SnipFreeFrozen() {
    if (g_snip.frozen && g_snip.frozenPages)
        VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(g_snip.frozen)), g_snip.frozenPages);
    g_snip.frozen = nullptr;
    g_snip.frozenPages = 0;
    g_snip.headsPending = 0;
}

void SnipToastShow(bool ok, const char* title, const char* detail, const char* path) {
    g_snip.toastOk = ok;
    strncpy(g_snip.toastTitle, title, sizeof(g_snip.toastTitle) - 1);
    strncpy(g_snip.toastDetail, detail, sizeof(g_snip.toastDetail) - 1);
    g_snip.toastPath[0] = 0;
    if (path) strncpy(g_snip.toastPath, path, sizeof(g_snip.toastPath) - 1);
    // Edit and Open: the file in Photos, else its folder in Files, else no action.
    g_snip.toastPhotos = ok && path && WmProgramAvailable(WmPhotosProgram);
    g_snip.toastFiles = ok && path && !g_snip.toastPhotos && WmProgramAvailable(WmFilesProgram);
    g_snip.toast.Show(ApicTickCount());
    g_snip.toastHiding = false;
    KPrintf("snip: toast shown (%s), %u ms\n", title, unsigned(SnipMotion::ToastMs));
    ++g_snip.toastRevision;
    CompositorMarkDirty();
}

// Ends the overlay and gives the screen back to the normal frame.
void SnipClose() {
    SnipSetPhase(SnipPhase::Off);
    g_snip.session.End();
    g_snip.previous = {};
    g_snip.capture = false;
    SnipFreeFrozen();
    g_cursorVisible = false;  // the back buffer is repainted in full
    CompositorMarkDirty();
    SnipPublishStatus();
}

bool SnipPairingCaptureCurrent()
{
    if(!RtxPairingCaptureSceneCurrent(g_snip.pairingCapture))return false;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(g_snip.pairingCapture.exact)
        return g_snip.pairingOwner && g_snip.pairingDisplay &&
               DesktopNvRendererOwnedBy(g_snip.pairingOwner) && !SessionLocked() &&
               !WmCaptureProtectionEpoch() && g_snip.pairingSession==SessionLockCaptureEpoch() &&
               g_snip.pairingDisplay==__atomic_load_n(&g_publishedDisplayGeneration,__ATOMIC_ACQUIRE);
#endif
    return !g_snip.pairingCapture.exact;
}

// Hands the frozen frame and the crop to the worker; the frame then belongs to it.
void SnipSubmitCapture(const DesktopRect& requested) {
    const DesktopRect rect = SnipIntersect(requested, {0, 0, int(g_snip.frozenW), int(g_snip.frozenH)});
    if (!SnipPairingCaptureCurrent()) {
        SnipToastShow(false, "Screenshot not saved", "Capture unavailable", nullptr);
        SnipFreeFrozen();
        return;
    }
    if (!g_snip.frozen || SnipRectEmpty(rect)) {
        SnipToastShow(false, "Screenshot not saved", "Nothing to capture", nullptr);
        SnipFreeFrozen();
        return;
    }
    const ChromeStyle style = WmChromeStyle();
    uint32_t tw = 0, th = 0;
    ChromeSnipThumbSize(style, uint32_t(rect.w), uint32_t(rect.h), &tw, &th);
    if (uint64_t(tw) * th > SnipThumbCapacity) tw = th = 1;
    const SnipImage frame{g_snip.frozen, g_snip.frozenW, g_snip.frozenW, g_snip.frozenH};
    SnipDownscale(frame, rect, g_snip.pendingThumb, tw, th);
    g_snip.pendingThumbW = tw; g_snip.pendingThumbH = th;
    SnipSaveJob job{};
    job.pixels = g_snip.frozen;
    job.pages = g_snip.frozenPages;
    job.stride = g_snip.frozenW;
    job.rect = rect;
    job.sequence = ++g_snip.sequence;
    job.localTime = RtcNowLocal();
    g_snip.frozen = nullptr;
    g_snip.frozenPages = 0;
    g_snip.savingSequence = job.sequence;
    if (!SnipSubmit(job)) SnipToastShow(false, "Screenshot not saved", "Busy saving earlier screenshots", nullptr);
    KPrintf("snip: capture %dx%d at %d,%d queued (#%lu)\n", rect.w, rect.h, rect.x, rect.y, (unsigned long)job.sequence);
}

// Targets for window mode and the double-click: shell surfaces (on top),
// then windows front to back.
DesktopRect g_snipShellRects[DESKTOP_OVERLAY_SURFACE_LIMIT];
uint32_t g_snipShellCount = 0;

// Test hook for agents without a debug channel (QEMU through the relay):
// when /tmp/brook-snip-test exists as a capture freezes, each of its lines
// ("slow N", "drag X0 Y0 X1 Y1", "hover X Y", ...) runs as "bridge snip <line>".
// /tmp is the session's tmpfs; nothing reads the file otherwise.
void SnipRunTestFile() {
    VfsPath root{};
    if (VfsPathRoot(&root)) return;
    char data[256];
    int bytes = -1;
    if (Vnode* file = VfsOpenAt(root, root, "/tmp/brook-snip-test", 0, 0, 0, nullptr, false)) {
        uint64_t offset = 0;
        bytes = VfsRead(file, data, sizeof(data) - 1, &offset);
        VfsClose(file);
    }
    VfsPathRelease(root);
    if (bytes <= 0) return;
    data[bytes] = 0;
    g_snipQuiet = true;
    for (char* line = data; *line;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool more = *end != 0;
        *end = 0;
        char command[64] = "bridge snip ";
        uint32_t n = uint32_t(strlen(command));
        for (const char* t = line; *t && n + 1 < sizeof(command); ++t) command[n++] = *t == '\r' ? ' ' : *t;
        command[n] = 0;
        if (*line) (void)CompositorSnipDebugCommand(command);
        line = more ? end + 1 : end;
    }
    g_snipQuiet = false;
    KPrintf("snip: ran /tmp/brook-snip-test\n");
}

void SnipOpenOverlay() {
    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    const DesktopRect screen{0, 0, int(g_snip.frozenW), int(g_snip.frozenH)};
    DesktopRect heads[SnipSession::MaxHeads];
    uint32_t headCount = 0;
    OutputLayout layout;
    CompositorGetOutputs(layout);
    for (uint32_t i = 0; i < layout.count && headCount < SnipSession::MaxHeads; ++i) {
        if (!layout.enabled(i)) continue;
        const OutputRect r = layout.rect(i);
        const DesktopRect h = SnipIntersect({r.x, r.y, int(r.w), int(r.h)}, screen);
        if (!SnipRectEmpty(h)) heads[headCount++] = h;
    }
    g_snip.session.Begin(screen, heads, headCount, mx, my);
    SnipTarget targets[SnipSession::MaxTargets];
    uint32_t n = 0;
    for (uint32_t i = g_snipShellCount; i-- > 0 && n < SnipSession::MaxTargets;)
        targets[n++] = {g_snipShellRects[i], uint64_t(i) + 1};
    n += WmSnipTargets(targets + n, SnipSession::MaxTargets - n);
    g_snip.session.SetTargets(targets, n);
    const ChromeStyle style = WmChromeStyle();
    g_snip.toolbar = ChromeSnipToolbarLayoutFor(style, g_snip.session.HeadRect(mx, my));
    g_snip.session.SetToolbar(g_snip.toolbar.hits);
    g_snip.previous = {};
    for (auto& word : g_snip.pressedKeys) word = 0;
    g_snip.capture = false;
    SnipSetPhase(SnipPhase::Open);
    WmPointerSetHover(-1);
    g_direct = {};
    if (g_primaryPresenter && g_primaryPresenter->setHole) g_primaryPresenter->setHole(nullptr);
    KPrintf("snip: overlay open %ux%u, %u heads, %u targets\n", g_snip.frozenW, g_snip.frozenH, headCount, n);
    SnipPublishStatus();
}

void SnipReadHeads(uint64_t now);
void SnipFrozenReady(uint64_t now);
constexpr uint64_t SnipHeadReadTimeoutMs = 250;

// The Glass heads whose front buffer must be read into the frozen desktop:
// every head but 0 (the debug frame has it). A head whose front is not a
// Glass frame keeps the CPU desktop's pixels, which are what it shows.
uint32_t SnipGlassHeads() {
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    // A protected scene: Glass has no capture provenance, so its other heads
    // keep the masked CPU desktop.
    if (WmCaptureProtectionEpoch()) return 0;
    uint32_t mask = 0;
    for (uint32_t head = 1; head < NvGlassHeads; ++head) mask |= 1u << head;
    return mask;
#else
    return 0;
#endif
}

// The head under the pointer, inside the frozen desktop (PrtScn saves it):
// else the first head, else the whole frame.
DesktopRect SnipPointerHead() {
    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    const DesktopRect screen{0, 0, int(g_snip.frozenW), int(g_snip.frozenH)};
    OutputLayout layout;
    CompositorGetOutputs(layout);
    DesktopRect first{};
    for (uint32_t i = 0; i < layout.count; ++i) {
        if (!layout.enabled(i)) continue;
        const OutputRect r = layout.rect(i);
        const DesktopRect h = SnipIntersect({r.x, r.y, int(r.w), int(r.h)}, screen);
        if (SnipRectEmpty(h)) continue;
        if (h.contains(mx, my)) return h;
        if (SnipRectEmpty(first)) first = h;
    }
    return SnipRectEmpty(first) ? screen : first;
}

void SnipFreezeFailed(const char* why) {
    KPrintf("snip: freeze failed (%s)\n", why);
    if (g_snip.freezeToken) CompositorReleaseDebugFrame(g_snip.freezeToken, SnipOwner);
    g_snip.freezeToken = 0;
    SnipSetPhase(SnipPhase::Off);
    SnipToastShow(false, "Screenshot not taken", why, nullptr);
    SnipPublishStatus();
}

// Freezing: request a capture of the next presented frame, then copy it.
void SnipPollFreeze(uint64_t now) {
    if (!SnipPairingCaptureCurrent()) {
        SnipFreezeFailed("Capture unavailable");
        return;
    }
    if (g_snip.frozen && g_snip.headsPending) {
        SnipReadHeads(now);
        return;
    }
    if (!g_snip.freezeToken) {
        const auto request = CompositorRequestDebugFrame(SnipOwner, false, false, 0, 0, 0);
        if (request.state == DebugFrameState::Pending) g_snip.freezeToken = request.token;
        else if (request.state != DebugFrameState::Busy) { SnipFreezeFailed("Capture unavailable"); return; }
    }
    if (now - g_snip.freezeStart > SnipFreezeTimeoutMs) { SnipFreezeFailed("The screen could not be read"); return; }
    if (!g_snip.freezeToken) return;
    const auto frame = CompositorDebugFrameStatus(g_snip.freezeToken, SnipOwner);
    if (frame.state == DebugFrameState::Pending) return;
    if (frame.state != DebugFrameState::Ready || !frame.address || !frame.width || !frame.height) {
        SnipFreezeFailed("The screen could not be read");
        return;
    }
    // The frozen image is the whole desktop, so every head shows its own
    // frozen frame. The debug frame is the primary framebuffer (head 0 at
    // 0,0); the CPU desktop beneath it holds every other head on the CPU
    // paths, and Glass heads are read from their front buffers below.
    uint32_t width = frame.width, height = frame.height;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if (g_backBuffer && g_deskWidth > width) width = g_deskWidth;
        if (g_backBuffer && g_deskHeight > height) height = g_deskHeight;
    }
    const uint64_t pages = (uint64_t(width) * height * 4 + 4095) / 4096;
    SnipFreeFrozen();
    auto memory = VmmAllocPages(pages);
    if (!memory) { SnipFreezeFailed("Not enough memory"); return; }
    g_snip.frozen = reinterpret_cast<uint32_t*>(memory.raw());
    g_snip.frozenPages = pages;
    g_snip.frozenW = width;
    g_snip.frozenH = height;
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        const bool software=!g_snip.pairingCapture.exact && g_backBuffer;
        const SnipPlacedImage sources[] = {
            {software ? g_backBuffer : nullptr, g_backBufStride, software ? g_deskWidth : 0, software ? g_deskHeight : 0, 0, 0},
            {reinterpret_cast<const uint32_t*>(frame.address), frame.stride, frame.width, frame.height, 0, 0},
        };
        // One head: the debug frame is the whole desktop.
        const bool spans = width != frame.width || height != frame.height;
        SnipComposeFrozen(g_snip.frozen, width, height, spans ? sources : sources + 1, spans ? 2 : 1);
    }
    CompositorReleaseDebugFrame(g_snip.freezeToken, SnipOwner);
    g_snip.freezeToken = 0;
    // The CPU desktop may hold protected windows: mask them as the capture does.
    if (WmCaptureProtectionEpoch()) {
        static CaptureMaskRect masks[CaptureMaskCapacity];
        const uint32_t n = WmGetCaptureMasks(masks);
        for (uint32_t i = 0; i < n && i < CaptureMaskCapacity; ++i)
            CaptureMaskPixels(g_snip.frozen, width, height, width, masks[i]);
    }
    g_snip.headsPending = SnipGlassHeads();
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(g_snip.pairingCapture.exact) {
        OutputLayout layout;
        CompositorGetOutputs(layout);
        g_snip.pairingLayout=layout.generation;
        uint32_t seen=0;
        for(uint32_t i=0;i<layout.count;++i) {
            if(!layout.enabled(i))continue;
            const auto head=NvGlassOutputHead(layout.backends[i]);
            const auto r=layout.rect(i);
            if(head>=NvGlassHeads || (seen&(1u<<head)) || r.x<0 || r.y<0 ||
               r.right()>width || r.bottom()>height ||
               (head && uint32_t(r.x)<frame.width && uint32_t(r.y)<frame.height) ||
               (!head && (r.x || r.y || r.w!=frame.width || r.h!=frame.height))) {
                SnipFreezeFailed("Display changed during capture");
                return;
            }
            seen|=1u<<head;
        }
        if(!(seen&1u)) {SnipFreezeFailed("Primary display unavailable");return;}
        g_snip.headsPending=seen&~1u;
    }
#endif
    g_snip.headsStart = now;
    SnipReadHeads(now);
}

// Every Glass head other than head 0 (the debug frame) is read from its front
// buffer into the frozen desktop. Busy heads are retried on later frames for a
// short while; a head that still cannot be read shows its wallpaper, never black.
void SnipReadHeads(uint64_t now) {
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    OutputLayout layout;
    CompositorGetOutputs(layout);
    const bool giveUp = now - g_snip.headsStart > SnipHeadReadTimeoutMs;
    if(g_snip.pairingCapture.exact && layout.generation!=g_snip.pairingLayout) {
        SnipFreezeFailed("Display changed during capture");
        return;
    }
    for (uint32_t i = 0; i < layout.count && g_snip.headsPending; ++i) {
        if (!layout.enabled(i)) continue;
        const uint32_t head = NvGlassOutputHead(layout.backends[i]);
        if (head >= NvGlassHeads || !(g_snip.headsPending & (1u << head))) continue;
        const OutputRect r = layout.rect(i);
        if (r.x < 0 || r.y < 0 || uint64_t(r.x) + r.w > g_snip.frozenW || uint64_t(r.y) + r.h > g_snip.frozenH) {
            if(g_snip.pairingCapture.exact) {SnipFreezeFailed("Display changed during capture");return;}
            g_snip.headsPending &= ~(1u << head);
            continue;
        }
        uint64_t glass = 0;
        uint32_t* at = g_snip.frozen + uint64_t(r.y) * g_snip.frozenW + uint32_t(r.x);
        bool copied;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(g_snip.pairingCapture.exact) {
            NvGlassCaptureView view{};
            copied=NvGlassReadPairingFront(head,g_snip.pairingCapture,view)==NvGlassCaptureResult::Ready &&
                   view.width==r.w && view.height==r.h &&
                   NvGlassReadPairingFront(head,g_snip.pairingCapture,view,at,g_snip.frozenW)==NvGlassCaptureResult::Ready;
        } else
#endif
        copied=NvGlassReadFrontHead(head,at,r.w,r.h,g_snip.frozenW,&glass);
        if (copied) {
            g_snip.headsPending &= ~(1u << head);
            continue;
        }
        if (!giveUp) continue;
        if(g_snip.pairingCapture.exact) {SnipFreezeFailed("Display could not be verified");return;}
        g_snip.headsPending &= ~(1u << head);
        for (uint32_t y = 0; y < r.h; ++y)
            DeskBackdropSpan(at + uint64_t(y) * g_snip.frozenW, uint32_t(r.x), uint32_t(r.x) + r.w, uint32_t(r.y) + y);
        KPrintf("snip: head %u front unreadable, frozen as its wallpaper\n", head);
    }
#else
    (void)now;
#endif
    if (g_snip.headsPending) {
        if(g_snip.pairingCapture.exact && now-g_snip.headsStart>SnipHeadReadTimeoutMs)
            SnipFreezeFailed("Display could not be verified");
        return; // the next frame retries
    }
    SnipFrozenReady(now);
}

// The frozen desktop is complete: open the overlay or save.
void SnipFrozenReady(uint64_t now) {
    if (!SnipPairingCaptureCurrent()) {
        SnipFreezeFailed("Capture unavailable");
        return;
    }
    SnipRunTestFile();
    switch (g_snip.kind) {
    case SnipKind::Overlay: SnipOpenOverlay(); return;
    case SnipKind::SaveFull:
        // PrtScn: a short, gentle flash over the frozen screen, then the save.
        g_snip.session.End();
        g_snip.previous = {};
        g_snip.captured = SnipPointerHead();
        g_snip.capture = true;
        g_snip.outro.Begin(now, true);
        g_direct = {};
        if (g_primaryPresenter && g_primaryPresenter->setHole) g_primaryPresenter->setHole(nullptr);
        SnipSetPhase(SnipPhase::Outro);
        break;
    case SnipKind::SaveRect: SnipSetPhase(SnipPhase::Off); SnipSubmitCapture(g_snip.requestRect); break;
    case SnipKind::SaveWindow: {
        SnipSetPhase(SnipPhase::Off);
        DesktopRect r{};
        if (WmSnipWindowRect(g_snip.requestWindow, &r)) SnipSubmitCapture(r);
        else { SnipFreeFrozen(); SnipToastShow(false, "Screenshot not saved", "No such window", nullptr); }
        break;
    }
    }
    SnipPublishStatus();
}

void SnipBegin(SnipKind kind, DesktopRect rect = {}, uint32_t window = 0) {
    if (g_snip.phase != SnipPhase::Off || !WmIsActive() || SessionLocked() || !g_backBuffer ||
        !RtxPairingCaptureTryScene(g_snip.pairingCapture,!WmCaptureProtectionEpoch())) return;
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_HOST_TEST)
    if(g_snip.pairingCapture.exact) {
        g_snip.pairingOwner=DesktopNvRendererCurrentOwner();
        g_snip.pairingDisplay=__atomic_load_n(&g_publishedDisplayGeneration,__ATOMIC_ACQUIRE);
        g_snip.pairingSession=SessionLockCaptureEpoch();
        if(!SnipPairingCaptureCurrent())return;
    }
#endif
    g_snip.kind = kind;
    g_snip.requestRect = rect;
    g_snip.requestWindow = window;
    g_snip.freezeStart = ApicTickCount();
    g_snip.freezeToken = 0;
    SnipSetPhase(SnipPhase::Freezing);
    if (kind == SnipKind::Overlay) (void)WmPointerCaptureReleaseByUser();
    SnipPublishStatus();
    CompositorWake();
}

void SnipFinishOutro() {
    const bool capture = g_snip.capture;
    const DesktopRect rect = g_snip.captured;
    SnipSetPhase(SnipPhase::Off);
    if (capture) SnipSubmitCapture(rect);
    SnipClose();
}

void SnipApply(const SnipResult& r, uint64_t now) {
    if (g_snip.phase != SnipPhase::Open) return;
    if (r.action == SnipAction::Capture) {
        g_snip.captured = r.rect;
        g_snip.capture = true;
        g_snip.outro.Begin(now);
        SnipSetPhase(SnipPhase::Outro);
    } else if (r.action == SnipAction::Cancel) {
        // No flash: start the outro at its fade.
        g_snip.capture = false;
        g_snip.captured = {};
        g_snip.outro.Begin(now - SnipMotion::FlashMs);
        SnipSetPhase(SnipPhase::Outro);
    }
    SnipPublishStatus();
}

bool SnipKeyPressed(uint8_t scan) { return (g_snip.pressedKeys[scan >> 5] >> (scan & 31)) & 1u; }
void SnipSetKey(uint8_t scan, bool on) {
    if (on) g_snip.pressedKeys[scan >> 5] |= 1u << (scan & 31);
    else g_snip.pressedKeys[scan >> 5] &= ~(1u << (scan & 31));
}

void SnipRunDebug(const SnipDebugRequest& q, uint64_t now) {
    auto& s = g_snip.session;
    const bool open = g_snip.phase == SnipPhase::Open;
    switch (q.op) {
    case SnipDebugOp::None: break;
    case SnipDebugOp::Open: SnipBegin(SnipKind::Overlay); if (q.a == 1) s.SetMode(SnipMode::Window); break;
    case SnipDebugOp::Full: SnipBegin(SnipKind::SaveFull); break;
    case SnipDebugOp::Region: SnipBegin(SnipKind::SaveRect, {q.a, q.b, q.c, q.d}); break;
    case SnipDebugOp::Window: SnipBegin(SnipKind::SaveWindow, {}, uint32_t(q.a)); break;
    case SnipDebugOp::Drag:
        if (open) { s.SetDrag(q.a, q.b, q.c, q.d); MouseSetPosition(q.c, q.d); }
        break;
    case SnipDebugOp::Hover:
        if (open) { s.SetMode(SnipMode::Window); MouseSetPosition(q.a, q.b); (void)s.PointerMove(q.a, q.b); }
        break;
    case SnipDebugOp::Capture:
        if (open) {
            SnipResult r{};
            if (s.Dragging()) { r.action = SnipAction::Capture; r.rect = s.Selection(); }
            else if (!SnipRectEmpty(s.Highlight())) { r.action = SnipAction::Capture; r.rect = s.Highlight(); }
            else r = s.Press(SnipButton::Full);
            SnipApply(r, now);
        }
        break;
    case SnipDebugOp::Cancel: if (open) SnipApply(SnipResult{SnipAction::Cancel, {}, true}, now); break;
    case SnipDebugOp::Slow: g_snip.slow = q.a >= 1 && q.a <= 100 ? uint32_t(q.a) : 1; break;
    case SnipDebugOp::Toast: (void)SnipToastActivate(SnipToastPart(q.a), now); break;
    }
}
} // namespace

static bool SnipOwnsScreen() { return __atomic_load_n(&g_snipScreen, __ATOMIC_ACQUIRE); }
static void SnipRequestOverlay() { SnipBegin(SnipKind::Overlay); }
static void SnipRequestFullScreen() { SnipBegin(SnipKind::SaveFull); }
static void SnipNoteShellRects(const DesktopOverlaySurfaceSlot* slots, uint32_t count) {
    g_snipShellCount = 0;
    for (uint32_t i = 0; i < count && g_snipShellCount < DESKTOP_OVERLAY_SURFACE_LIMIT; ++i) {
        if (slots[i].kind == uint32_t(WmShellSurfaceKind::SnipToast)) continue;
        const auto& r = slots[i].rect;
        g_snipShellRects[g_snipShellCount++] = {r.x, r.y, int(r.width), int(r.height)};
    }
}
static bool SnipFreezing() { return g_snip.phase == SnipPhase::Freezing; }

static CursorShape SnipCursorShape() {
    return g_snip.phase == SnipPhase::Open && g_snip.session.Crosshair() ? CursorShape::Crosshair : CursorShape::Arrow;
}

// Every input event while the overlay is open. False: let the event take its
// normal route (the release of a key pressed before the overlay opened, so a
// client that saw the press also sees the release).
static bool SnipConsumeEvent(const InputEvent& ev) {
    if (!SnipOwnsScreen()) return false;
    const uint64_t now = ApicTickCount();
    auto& s = g_snip.session;
    const bool open = g_snip.phase == SnipPhase::Open;
    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    switch (ev.type) {
    case InputEventType::KeyPress:
        SnipSetKey(ev.scanCode, true);
        if (open) SnipApply(s.Key(ev.scanCode), now);
        return true;
    case InputEventType::KeyRelease:
        if (!SnipKeyPressed(ev.scanCode)) return false;
        SnipSetKey(ev.scanCode, false);
        return true;
    case InputEventType::MouseButtonDown:
        if (open) SnipApply(s.PointerDown(ev.scanCode, mx, my, now), now);
        return true;
    case InputEventType::MouseButtonUp:
        if (open) SnipApply(s.PointerUp(ev.scanCode, mx, my, now), now);
        return true;
    default:
        if (open) (void)s.PointerMove(mx, my);
        return true;
    }
}

// ---- the toast ---------------------------------------------------------------
static bool SnipToastOpenable() { return g_snip.toastOk && g_snip.toastPath[0] && (g_snip.toastPhotos || g_snip.toastFiles); }
static int32_t SnipToastSlide(uint64_t now) {
    const ChromeStyle style = WmChromeStyle();
    const int distance = int(style.M(12));
    if (g_snip.toastHiding) {
        const uint64_t t = SnipTime(g_snip.toastHideStart, now) - g_snip.toastHideStart;
        return distance * int(SnipMotion::EaseOut256(t, SnipMotion::ToastFadeMs)) / 256;
    }
    const uint64_t t = SnipTime(g_snip.toast.shown, now) - g_snip.toast.shown;
    return distance * int(256 - SnipMotion::EaseOut256(t, SnipMotion::ToastFadeMs)) / 256;
}

// The toast's surface in the primary view (sw x sh) and its content key.
static bool SnipToastSurface(uint32_t sw, uint32_t sh, WmShellSurface& out, uint64_t* key) {
    if (!g_snip.toast.visible || !sw || !sh) return false;
    const ChromeStyle style = WmChromeStyle();
    const uint32_t bottom = WmTaskbarHidden() ? sh : WmDesktopHeight(sh);
    auto layout = ChromeSnipToastLayoutFor(style, sw, bottom, g_snip.thumbW, g_snip.thumbH);
    const int32_t slide = SnipToastSlide(ApicTickCount());
    layout.panel.y += slide; layout.thumb.y += slide; layout.open.y += slide; layout.edit.y += slide;
    if (layout.panel.x < 0 || layout.panel.y < 0) return false;
    g_snip.toastLayout = layout;
    g_snip.toastPanel = layout.panel;
    out = {WmShellSurfaceKind::SnipToast, layout.panel.x, layout.panel.y, uint32_t(layout.panel.w),
           uint32_t(layout.panel.h), true};
    constexpr uint64_t prime = 0x100000001b3ull;
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * prime; };
    mix(g_snip.toastRevision); mix(uint64_t(slide)); mix(uint64_t(g_snip.toastPart));
    mix(WmDesktopMetrics().percent); mix(WmBackdropStyleVersion()); mix(style.P().accent); mix(style.P().launcher);
    *key = h ? h : 1;
    return true;
}

static void SnipDrawToast(uint32_t* base, uint32_t stride, uint32_t w, uint32_t h, int32_t, int32_t) {
    const ChromeStyle style = WmChromeStyle();
    const auto& l = g_snip.toastLayout;
    ChromeListStorage<96, 512> storage;
    auto list = ChromeListOn(storage);
    const ChromeSnipToastModel model{g_snip.toastTitle, g_snip.toastDetail, SnipToastOpenable()};
    ChromeBuildSnipToast(l, model, g_snip.toastPart, style, list);
    ChromeExecute(list, {base, stride, w, h}, WmChromeFonts());
    // The thumbnail, opaque (the material alpha is applied only to clear pixels).
    for (int y = 0; y < l.thumb.h && y < int(g_snip.thumbH); ++y) {
        const int dy = l.thumb.y + y;
        if (dy < 0 || uint32_t(dy) >= h) continue;
        for (int x = 0; x < l.thumb.w && x < int(g_snip.thumbW); ++x) {
            const int dx = l.thumb.x + x;
            if (dx < 0 || uint32_t(dx) >= w) continue;
            base[uint64_t(dy) * stride + uint32_t(dx)] = g_snip.thumb[y * g_snip.thumbW + x] | 0xff000000u;
        }
    }
}

// Launches a toast action on the snip worker (never on this thread): Edit and
// the thumbnail open Photos' markup mode, Open views the file; without Photos
// both open the folder in Files. True: launched, and the toast slides away.
static bool SnipToastActivate(SnipToastPart part, uint64_t now) {
    if (!g_snip.toast.visible || !SnipToastOpenable()) return false;
    bool launched = false;
    switch (SnipToastLaunchFor(part, g_snip.toastPhotos, g_snip.toastFiles)) {
    case SnipToastLaunch::None: return false;
    case SnipToastLaunch::ViewFile: launched = SnipOpenInPhotos(g_snip.toastPath); break;
    case SnipToastLaunch::EditFile: launched = SnipEditInPhotos(g_snip.toastPath); break;
    case SnipToastLaunch::OpenFolder: launched = SnipOpenInPhotos(SnipDirectory, true); break;
    }
    if (launched && !g_snip.toastHiding) {
        KPrintf("snip: toast closed by its action after %lu ms\n", (unsigned long)(now - g_snip.toast.shown));
        g_snip.toastHiding = true;
        g_snip.toastHideStart = now;
        CompositorMarkDirty();
    }
    return launched;
}

// Pointer events over the toast (primary-view coordinates). True: consumed.
static bool SnipToastPointer(DesktopPointerEvent kind, uint32_t button, int32_t x, int32_t y) {
    if (g_snip.toastButton && kind == DesktopPointerEvent::Up) { g_snip.toastButton = false; return true; }
    const bool over = g_snip.toast.visible && !g_snip.toastHiding && g_snip.toastPanel.contains(x, y);
    const uint64_t now = ApicTickCount();
    if (over != g_snip.toastHover) {
        g_snip.toastHover = over;
        g_snip.toast.Hover(over, now);
    }
    const SnipToastPart part = over ? SnipToastHit(g_snip.toastLayout, x, y, SnipToastOpenable()) : SnipToastPart::None;
    if (part != g_snip.toastPart) { g_snip.toastPart = part; ++g_snip.toastRevision; CompositorMarkDirty(); }
    if (!over) return false;
    if (kind == DesktopPointerEvent::Down) {
        g_snip.toastButton = true;
        if (button == 0) (void)SnipToastActivate(part, now);
    }
    return kind != DesktopPointerEvent::Move;
}

// ---- per frame ----------------------------------------------------------------
// Every compositor frame: debug requests, the freeze, saves and the toast.
static void CompositorSnipTick(uint64_t now) {
    SnipDebugRequest requests[8];
    uint32_t count = 0;
    SpinLockAcquire(&g_snipDebugLock);
    for (uint32_t i = 0; i < g_snipDebugCount; ++i) requests[count++] = g_snipDebugQueue[i];
    g_snipDebugCount = 0;
    SpinLockRelease(&g_snipDebugLock);
    for (uint32_t i = 0; i < count; ++i) SnipRunDebug(requests[i], now);
    if (g_snip.phase == SnipPhase::Freezing) SnipPollFreeze(now);
    SnipSaveResult result{};
    while (SnipTakeResult(&result)) {
        if (result.sequence == g_snip.savingSequence) {
            for (uint32_t i = 0; i < g_snip.pendingThumbW * g_snip.pendingThumbH; ++i) g_snip.thumb[i] = g_snip.pendingThumb[i];
            g_snip.thumbW = g_snip.pendingThumbW; g_snip.thumbH = g_snip.pendingThumbH;
        }
        if (result.error) SnipToastShow(false, "Screenshot not saved", result.error == -2 ? "No home folder" :
                                        result.error == -28 ? "The disk is full" : "The file could not be written", nullptr);
        else SnipToastShow(true, "Screenshot saved", result.name, result.path);
    }
    if (g_snip.toast.visible) {
        const uint64_t t = SnipTime(g_snip.toast.shown, now);
        if (!g_snip.toastHiding && g_snip.toast.Expired(t)) {
            g_snip.toastHiding = true;
            g_snip.toastHideStart = now;
            KPrintf("snip: toast expired after %lu ms shown, %lu counted\n", (unsigned long)(now - g_snip.toast.shown),
                    (unsigned long)g_snip.toast.Elapsed(t));
        }
        if (g_snip.toastHiding && SnipTime(g_snip.toastHideStart, now) - g_snip.toastHideStart >= SnipMotion::ToastFadeMs) {
            g_snip.toast.Hide();
            g_snip.toastHiding = false;
            g_snip.toastHover = false;
            g_snip.toastPart = SnipToastPart::None;
            g_snip.toastPanel = {};
            CompositorMarkDirty();
            SnipPublishStatus();
        } else if (g_snip.toastHiding || t - g_snip.toast.shown < SnipMotion::ToastFadeMs) {
            CompositorMarkDirty(); // the slide
        }
    }
}

static DesktopRect SnipBounds(DesktopRect a, DesktopRect b) {
    if (SnipRectEmpty(a)) return b;
    if (SnipRectEmpty(b)) return a;
    const int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    const int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return {x0, y0, x1 - x0, y1 - y0};
}
static bool SnipOverlaps(const DesktopRect& a, const DesktopRect& b) { return !SnipRectEmpty(SnipIntersect(a, b)); }

// The overlay frame: input, then a redraw of what changed, then present.
static void CompositorSnipFrame() {
    const uint64_t epoch = __atomic_add_fetch(&g_compositorEpoch, 1, __ATOMIC_ACQ_REL);
    DrainDeferredPageFrees(epoch);
    const uint64_t now = ApicTickCount();
    ShellServiceBeginFrame(now);
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        g_presentLease.Clear();
        if (g_gopWriter) { g_gopWriterRevoked = true; return; }
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        g_nvGlassLeases = {};
        g_nvGlassPrimaryPresented = false;
#endif
    }
    if (!g_backBuffer) return;
    CompositorInputWM();
    if (SessionLocked()) { SnipClose(); return; }
    CompositorSnipTick(now);
    if (!SnipOwnsScreen()) return;
    auto& s = g_snip.session;
    // The motion.
    SnipView v{};
    const ChromeStyle style = WmChromeStyle();
    v.style = &style;
    v.fonts = &WmChromeFonts();
    v.toolbar = g_snip.toolbar;
    v.mode = s.Mode();
    v.hover = s.ToolbarHover();
    v.chrome = true;
    v.overlayAlpha = 255;
    if (g_snip.phase == SnipPhase::Outro) {
        const uint64_t t = SnipTime(g_snip.outro.start, now);
        if (g_snip.outro.Done(t)) { SnipFinishOutro(); return; }
        v.clear = g_snip.captured;
        v.flashAlpha = g_snip.outro.FlashAlpha(t);
        v.overlayAlpha = g_snip.outro.flashOnly ? 0 : g_snip.outro.OverlayAlpha(t);
        v.chrome = !g_snip.outro.flashOnly;
    } else if (s.Dragging()) {
        v.clear = s.Selection();
        v.outline = true;
        v.label = true;
        v.labelBox = ChromeSnipLabelFor(style, s.HeadRect(s.PointerX(), s.PointerY()), s.PointerX(), s.PointerY(),
                                        uint32_t(v.clear.w), uint32_t(v.clear.h));
    } else if (!SnipRectEmpty(s.Highlight())) {
        v.clear = s.Highlight();
        v.outline = true;
    }
    // The pointer.
    int32_t mx = 0, my = 0;
    MouseGetPosition(&mx, &my);
    CursorPrepareFrame(false, now);
    bool hardwareCursor = false;
    if (!CompositorGpuActive() && MouseIsAvailable()) hardwareCursor = DisplayPrepareCursor(&g_cursorFrame, mx, my);
    else DisplayPrepareCursor(nullptr, 0, 0);
    const DesktopRect cursor = hardwareCursor || !MouseIsAvailable() || g_snip.phase != SnipPhase::Open ? DesktopRect{} :
        DesktopRect{mx - int(g_cursorFrame.hotX), my - int(g_cursorFrame.hotY), int(g_cursorFrame.width), int(g_cursorFrame.height)};
    // What changed since the last frame.
    auto& p = g_snip.previous;
    const DesktopRect screen{0, 0, int(g_deskWidth), int(g_deskHeight)};
    const DesktopRect toolbarBounds = SnipElementBounds(style, g_snip.toolbar.hits.pill);
    DesktopRect dirty[8];
    uint32_t dirtyCount = 0;
    auto add = [&](const DesktopRect& r) { if (!SnipRectEmpty(r) && dirtyCount < 8) dirty[dirtyCount++] = r; };
    if (!p.valid || p.display != g_displayGeneration || p.overlayAlpha != v.overlayAlpha || p.flashAlpha != v.flashAlpha) {
        add(screen);
    } else {
        if (!SnipRectEqual(p.clear, v.clear) || p.outline != v.outline)
            add(SnipOutlineBounds(style, SnipBounds(p.clear, v.clear)));
        if (p.labelOn != v.label || !SnipRectEqual(p.label, v.labelBox.rect) || strcmp(p.labelText, v.labelBox.text)) {
            if (p.labelOn) add(SnipElementBounds(style, p.label));
            if (v.label) add(SnipElementBounds(style, v.labelBox.rect));
        }
        bool toolbar = p.mode != v.mode || p.hover != v.hover;
        for (uint32_t i = 0; i < dirtyCount && !toolbar; ++i) toolbar = SnipOverlaps(dirty[i], toolbarBounds);
        if (toolbar) add(toolbarBounds);
        if (v.label) {
            const DesktopRect labelBounds = SnipElementBounds(style, v.labelBox.rect);
            bool label = false;
            for (uint32_t i = 0; i < dirtyCount && !label; ++i) label = SnipOverlaps(dirty[i], labelBounds);
            if (label) add(labelBounds);
        }
        if (!SnipRectEqual(p.cursor, cursor)) { add(p.cursor); add(cursor); }
        else add(cursor); // redrawn over whatever changed beneath it
    }
    if (dirtyCount && !g_snip.scratch) {
        auto memory = VmmAllocPages(uint64_t(SnipScratchPixels) * 3 * 4 / 4096);
        g_snip.scratch = reinterpret_cast<uint32_t*>(memory.raw());
    }
    {
        CompositorMutexGuard geometry(&g_scanoutMappingLock);
        if (!g_backBuffer) return;
        const SnipImage frozen{g_snip.frozen, g_snip.frozenW, g_snip.frozenW, g_snip.frozenH};
        const SnipImage out{g_backBuffer, g_backBufStride, g_deskWidth, g_deskHeight};
        const SnipRenderScratch scratch{g_snip.scratch, g_snip.scratch ? g_snip.scratch + SnipScratchPixels : nullptr,
                                        g_snip.scratch ? g_snip.scratch + 2 * SnipScratchPixels : nullptr,
                                        g_snip.scratch ? SnipScratchPixels : 0};
        for (uint32_t i = 0; i < dirtyCount; ++i) {
            const DesktopRect r = SnipIntersect(dirty[i], screen);
            if (SnipRectEmpty(r)) continue;
            SnipRender(frozen, out, r, v, scratch);
            MarkDirtyRect(r.x, r.y, int64_t(r.x) + r.w, int64_t(r.y) + r.h);
        }
        if (!SnipRectEmpty(cursor)) CursorDraw(mx, my);
        g_backBufferOverlayOmitted = false;
    }
    p.valid = true;
    p.display = g_displayGeneration;
    p.clear = v.clear; p.outline = v.outline;
    p.labelOn = v.label; p.label = v.labelBox.rect;
    strncpy(p.labelText, v.labelBox.text, sizeof(p.labelText) - 1);
    p.mode = v.mode; p.hover = v.hover;
    p.overlayAlpha = v.overlayAlpha; p.flashAlpha = v.flashAlpha;
    p.cursor = cursor;
    if (dirtyCount) {
        if (CompositorGpuActive()) CompositorPresentGPU(0, g_deskHeight);
        else CompositorFlipSoftware(false, hardwareCursor);
    } else if (hardwareCursor) {
        DisplayCommitCursor();
    }
    // Operator captures of the overlay read the same back buffer.
    CaptureLockedFrame(epoch);
}

// ---- debug channel ------------------------------------------------------------
namespace {
struct SnipJson {
    char text[640];
    uint32_t n = 0;
    void add(const char* t) { while (*t && n + 2 < sizeof(text)) text[n++] = *t++; text[n] = 0; }
    void num(uint64_t v) {
        char d[24]; uint32_t k = 0;
        do { d[k++] = char('0' + v % 10); v /= 10; } while (v);
        while (k && n + 2 < sizeof(text)) text[n++] = d[--k];
        text[n] = 0;
    }
    void snum(int64_t v) { if (v < 0) { add("-"); num(uint64_t(-v)); } else num(uint64_t(v)); }
    void str(const char* t) {
        add("\"");
        for (; *t && n + 4 < sizeof(text); ++t) {
            if (*t == '"' || *t == '\\') text[n++] = '\\';
            if (uint8_t(*t) >= 32) text[n++] = *t;
        }
        add("\"");
    }
};
} // namespace

// "bridge snip status | open [window] | full | region X Y W H | window ID |
//  drag X0 Y0 X1 Y1 | hover X Y | capture | cancel | slow N |
//  toast open|edit|thumb" (toast: click that part of the visible toast). Requests run on
// the next compositor frame; status answers at once.
static void SnipReply(const char* text) { if (!g_snipQuiet) DebugChannelSend(text); }

bool CompositorSnipDebugCommand(const char* cmd) {
    const char* prefix = "bridge snip";
    uint32_t p = 0;
    while (prefix[p] && cmd[p] == prefix[p]) ++p;
    if (prefix[p] || (cmd[p] && cmd[p] != ' ')) return false;
    char words[6][16]{};
    uint32_t count = 0;
    while (cmd[p]) {
        while (cmd[p] == ' ') ++p;
        if (!cmd[p]) break;
        if (count == 6) { SnipReply("{\"snip_error\":\"Too many arguments\"}\n"); return true; }
        uint32_t n = 0;
        while (cmd[p] && cmd[p] != ' ') {
            if (n + 1 >= sizeof(words[0])) { SnipReply("{\"snip_error\":\"Invalid arguments\"}\n"); return true; }
            words[count][n++] = cmd[p++];
        }
        ++count;
    }
    const char* verb = count ? words[0] : "status";
    if (!strcmp(verb, "status")) {
        SpinLockAcquire(&g_snipDebugLock);
        const SnipStatus st = g_snipStatus;
        SpinLockRelease(&g_snipDebugLock);
        const SnipSaveResult last = SnipLastResult();
        static const char* const phases[] = {"off", "freezing", "open", "outro"};
        SnipJson j;
        j.add("{\"snip\":{\"phase\":"); j.str(phases[st.phase < 4 ? st.phase : 0]);
        j.add(",\"mode\":"); j.str(st.mode == uint8_t(SnipMode::Window) ? "window" : "region");
        j.add(st.toast ? ",\"toast\":true" : ",\"toast\":false");
        j.add(",\"frozen\":["); j.num(st.frozenW); j.add(","); j.num(st.frozenH); j.add("]");
        j.add(",\"captures\":"); j.num(st.sequence);
        j.add(",\"pending_saves\":"); j.num(SnipPendingJobs());
        j.add(",\"last\":{\"sequence\":"); j.num(last.sequence);
        j.add(",\"error\":"); j.snum(last.error);
        j.add(",\"path\":"); j.str(last.path);
        j.add(",\"width\":"); j.num(last.width); j.add(",\"height\":"); j.num(last.height);
        j.add(",\"bytes\":"); j.num(last.bytes);
        j.add(",\"encode_ms\":"); j.num(last.encodeMs); j.add(",\"total_ms\":"); j.num(last.totalMs);
        j.add("}}}\n");
        SnipReply(j.text);
        return true;
    }
    struct Verb { const char* name; SnipDebugOp op; uint32_t args; };
    static const Verb verbs[] = {
        {"open", SnipDebugOp::Open, 0}, {"full", SnipDebugOp::Full, 0}, {"region", SnipDebugOp::Region, 4},
        {"window", SnipDebugOp::Window, 1}, {"drag", SnipDebugOp::Drag, 4}, {"hover", SnipDebugOp::Hover, 2},
        {"capture", SnipDebugOp::Capture, 0}, {"cancel", SnipDebugOp::Cancel, 0}, {"slow", SnipDebugOp::Slow, 1},
        {"toast", SnipDebugOp::Toast, 1},
    };
    SnipDebugRequest q{};
    for (const auto& v : verbs) {
        if (strcmp(verb, v.name)) continue;
        q.op = v.op;
        if (v.op == SnipDebugOp::Open) {
            // "open" or "open window".
            if (count > 2 || (count == 2 && strcmp(words[1], "window"))) break;
            q.a = count == 2 ? 1 : 0;
            break;
        }
        if (v.op == SnipDebugOp::Toast) {
            // "toast open|edit|thumb".
            const SnipToastPart part = count != 2 ? SnipToastPart::None : !strcmp(words[1], "open") ? SnipToastPart::Open
                                     : !strcmp(words[1], "edit") ? SnipToastPart::Edit
                                     : !strcmp(words[1], "thumb") ? SnipToastPart::Thumb : SnipToastPart::None;
            if (part == SnipToastPart::None) q.op = SnipDebugOp::None;
            q.a = int32_t(part);
            break;
        }
        if (count != v.args + 1) { q.op = SnipDebugOp::None; break; }
        int32_t values[4]{};
        for (uint32_t i = 0; i < v.args; ++i) {
            const char* t = words[i + 1];
            const bool negative = *t == '-';
            if (negative) ++t;
            if (!*t) { q.op = SnipDebugOp::None; break; }
            int64_t value = 0;
            for (; *t; ++t) {
                if (*t < '0' || *t > '9' || value > 100000000) { q.op = SnipDebugOp::None; break; }
                value = value * 10 + (*t - '0');
            }
            values[i] = int32_t(negative ? -value : value);
        }
        q.a = values[0]; q.b = values[1]; q.c = values[2]; q.d = values[3];
        break;
    }
    if (q.op == SnipDebugOp::None ||
        (q.op == SnipDebugOp::Region && (q.c <= 0 || q.d <= 0)) || (q.op == SnipDebugOp::Window && q.a <= 0)) {
        SnipReply("{\"snip_error\":\"Invalid snip command\"}\n");
        return true;
    }
    bool queued = false;
    SpinLockAcquire(&g_snipDebugLock);
    if (g_snipDebugCount < 8) { g_snipDebugQueue[g_snipDebugCount++] = q; queued = true; }
    SpinLockRelease(&g_snipDebugLock);
    CompositorWake();
    SnipReply(queued ? "{\"snip\":\"queued\"}\n" : "{\"snip_error\":\"Queue full\"}\n");
    return true;
}
