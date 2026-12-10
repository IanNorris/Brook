// Host test for the RTX pairing runtime: the whole two-stage protected panel
// flow on a fake dual-head NV driver (neutral frames, CE copies, LOADV
// latches and slot retirement), plus the refusal cases.
#include "rtx_pairing_runtime.h"
#include "update/debug_pairing_lifecycle.h"
#include "rtx_pairing_painter.h"
#include "chrome_style.h"
#include "brook_desktop_scale.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

namespace {
constexpr uint64_t PageBytes = 4096;
constexpr unsigned PoolPages = 8192; // 32 MiB of fake low memory
alignas(4096) uint8_t pool[PoolPages * PageBytes];
bool used[PoolPages];
unsigned allocated = 0, freed = 0;
} // namespace

namespace brook {
PhysicalAddress PmmAllocPagesBelow(uint64_t pages, uint64_t limit, MemTag tag, uint16_t pid, PmmOwner)
{
    assert(pages && limit == (64ull << 30) && tag == MemTag::Device && pid == KernelPid);
    for (unsigned start = 0; start + pages <= PoolPages; ++start) {
        unsigned run = 0;
        while (run < pages && !used[start + run]) ++run;
        if (run < pages) {
            start += run;
            continue;
        }
        for (unsigned i = 0; i < pages; ++i) used[start + i] = true;
        allocated += unsigned(pages);
        return PhysicalAddress(reinterpret_cast<uint64_t>(pool) + start * PageBytes - DIRECT_MAP_BASE);
    }
    return {};
}
void PmmFreePage(PhysicalAddress frame)
{
    const uint64_t offset = frame.raw() + DIRECT_MAP_BASE - reinterpret_cast<uint64_t>(pool);
    assert(offset % PageBytes == 0 && offset / PageBytes < PoolPages && used[offset / PageBytes]);
    // Every private page is wiped before it goes back.
    for (uint64_t i = 0; i < PageBytes; ++i) assert(!pool[offset + i]);
    used[offset / PageBytes] = false;
    ++freed;
}
} // namespace brook

extern "C" void crypto_wipe(void* memory, size_t bytes) { std::memset(memory, 0, bytes); }

namespace {
using namespace brook;

constexpr uint64_t Owner = 11;
constexpr uint32_t Width = 1920, Height = 1080;

// One NV head as the presentation path sees it.
struct Flip {
    uint32_t head = 0;
    uint64_t policyRoute = 7;
    bool latched = false, connected = true, oldSlotRetired = true;
    RtxNeutralFrame neutral{};
    nvdisp::PairingCleanRaster clean{}, opaqueFrame{};
    int PresentPairingRaster(int8_t, const nvdisp::PairingCleanRaster& marker, uint64_t owner, bool opaque)
    {
        assert(opaque && owner == marker.owner);
        opaqueFrame = marker;
        return 0;
    }
    int PresentPairingClean(int8_t, const nvdisp::PairingCleanRaster& marker, uint64_t owner,
                            const RtxNeutralFrame* mark = nullptr)
    {
        assert(marker.owner == owner);
        clean = marker;
        neutral = mark ? *mark : RtxNeutralFrame{};
        return 0;
    }
    bool NeutralOnFront(const RtxNeutralFrame& mark, uint64_t owner, bool hasLink) const
    {
        return latched && hasLink && owner == mark.owner && neutral == mark;
    }
    bool PairingOnFront(const nvdisp::PairingCleanRaster& frame, uint64_t owner, bool hasLink, bool opaque) const
    {
        return latched && opaque && hasLink && owner == frame.owner && opaqueFrame == frame;
    }
    bool PairingRetired(const nvdisp::PairingCleanRaster& marker, uint64_t owner, bool connected)
    {
        return connected && latched && oldSlotRetired && marker.owner == owner && marker == clean;
    }
};

struct WorkerFake {
    bool bootMatches = true, draining = false, dormant = false;
    bool persistent = false, listenerClosed = false;
    unsigned readyAfter = 2, readyCalls = 0;
    unsigned starts = 0, opens = 0, fences = 0, paints = 0, stops = 0, withdrawals = 0, refreshes = 0;
    uint64_t guard = 0;
    RtxPairingCandidateToken token{};
    unsigned white = 0, black = 0;
};

struct Env {
    RtxPairingCaptureFence capture{};
    RtxNeutralRefresh neutral{};
    Flip flip[2]{};
    WorkerFake worker{};
    uint64_t now = 1000, display = 4, owner = Owner, sequence = 100, source = 50;
    uint32_t heads = 3, scale = 100, width[2]{Width, 3840}, height[2]{Height, 2160};
    bool auxBusy = false, available = true;
    uint32_t tick = 1;
    uint64_t presented[2]{};
    char lastNote[48]{};
    std::string notes;            // every note, "event a b;"
    // Hardware-like renderer behaviour (all off by default):
    unsigned latchDelay = 0;      // frames until LOADV latches a queued neutral frame
    unsigned latchIn[2]{};
    unsigned busySubmits = 0;     // neutral submissions refused on head 1 (slot busy)
    bool renderNeutral = true;    // the renderer answers neutral requests
    bool ordinary = false;        // constant redraw: an ordinary frame every pass
    bool respectHold = true;      // the compositor's ordinary-present hold
    unsigned ordinaryHeld = 0;
    FontAtlas font{};
    ChromeFontSet fonts{{&font, &font, &font, &font, &font, &font, &font, &font}};
    RtxPairingRuntime runtime;

    static Env& Get(void* self) { return *static_cast<Env*>(self); }

    Env() : runtime(capture, neutral, Port(), Worker())
    {
        flip[0].head = 0;
        flip[0].policyRoute = 7;
        flip[1].head = 1;
        flip[1].policyRoute = 8;
        runtime.Initialize(sequence);
    }

    ChromeStyle Style() const { return {{}, DesktopMetricsFor(scale), &fonts, false, 255, nullptr}; }

    RtxNeutralRoutes Routes() const
    {
        RtxNeutralRoutes routes{heads, {}};
        for (unsigned head = 0; head < 2; ++head)
            if ((heads & (1u << head)) && flip[head].connected) routes.route[head] = flip[head].policyRoute;
        return routes;
    }

    RtxPairingRuntimePort Port()
    {
        RtxPairingRuntimePort port{};
        port.context = this;
        port.sample = [](void* self, RtxPairingRuntimeOutputs& out) {
            auto& e = Get(self);
            if (!e.owner) return false;
            out.owner = e.owner;
            out.display = e.display;
            out.heads = e.heads;
            out.scale = e.scale;
            out.primary = 0;
            for (unsigned head = 0; head < 2; ++head) {
                out.width[head] = e.width[head];
                out.height[head] = e.height[head];
            }
            const auto routes = e.Routes();
            out.checked = !e.auxBusy && routes.Valid();
            if (out.checked) out.routes = routes;
            return true;
        };
        port.current = [](void* self, uint64_t owner, uint64_t display) {
            auto& e = Get(self);
            return owner && owner == e.owner && display == e.display;
        };
        port.fronts = [](void* self, const RtxNeutralFrame (&marks)[2], uint32_t heads, bool (*commit)(void*),
                         void* context) {
            auto& e = Get(self);
            if (e.auxBusy) return false;
            for (unsigned head = 0; head < 2; ++head) {
                if (!(heads & (1u << head))) continue;
                if (marks[head].cleanupEpoch || !e.flip[head].NeutralOnFront(marks[head], e.owner, e.flip[head].connected))
                    return false;
            }
            return commit(context);
        };
        port.visible = [](void* self, const RtxPairingNvLease& lease) {
            auto& e = Get(self);
            const auto& frame = lease.Frame();
            if (frame.head >= 2 || !e.capture.Holds(frame.generation, true)) return RtxPairingVisiblePrompt{};
            const auto& f = e.flip[frame.head];
            return lease.VisiblePrompt(f, e.owner, f.connected, [&] { return e.sequence; });
        };
        port.consent = [](void* self, RtxPairingRaster& raster) {
            return RtxPairingPaintConsent(raster, Get(self).Style());
        };
        port.frontState = [](void* self, const RtxNeutralFrame (&marks)[2], uint32_t heads) {
            auto& e = Get(self);
            if (e.auxBusy) return 0x1ffu;
            uint32_t state = 0;
            for (unsigned head = 0; head < 2; ++head) {
                const auto& f = e.flip[head];
                uint32_t code = 0xf;
                if (heads & (1u << head))
                    code = f.NeutralOnFront(marks[head], e.owner, f.connected) ? 0 : !(f.neutral == marks[head]) ? 7 : 6;
                state |= code << (4 * head);
            }
            return state;
        };
        port.clock = [] { return clock; };
        port.note = [](void* self, const char* event, uint64_t a, uint64_t b) {
            auto& e = Get(self);
            std::snprintf(e.lastNote, sizeof(e.lastNote), "%s", event);
            char line[96];
            std::snprintf(line, sizeof(line), "%s %llu %llu;", event, (unsigned long long)a, (unsigned long long)b);
            e.notes += line;
        };
        return port;
    }

    RtxPairingRuntimeWorker Worker()
    {
        RtxPairingRuntimeWorker ops{};
        ops.context = this;
        ops.start = [](void* self, const RtxPairingStartupProof& proof, uint64_t guard, RtxPairingRequest request, bool persistent) {
            Get(self).worker.persistent = persistent;
            auto& e = Get(self);
            // The consent panel is still protected while the worker starts.
            uint64_t epoch = 0;
            assert(proof.Valid() && guard == proof.privacyGeneration && request == RtxPairingRequest::Pair);
            assert(!e.capture.TryStamp(epoch) && e.capture.Epoch() + 1 == guard);
            ++e.worker.starts;
            e.worker.guard = guard;
            return e.worker.bootMatches;
        };
        ops.open = [](void* self, RtxPairingCandidateToken token, uint64_t deadline) {
            auto& e = Get(self);
            assert(e.worker.starts && token.prompt && token.lease == e.worker.guard && deadline > clock);
            e.worker.token = token;
            ++e.worker.opens;
            return true;
        };
        ops.fence = [](void* self, uint64_t guard) {
            auto& e = Get(self);
            assert(guard == e.worker.guard);
            ++e.worker.fences;
        };
        ops.ready = [](void* self, uint64_t guard, uint64_t) {
            auto& e = Get(self);
            assert(guard == e.worker.guard);
            return ++e.worker.readyCalls >= e.worker.readyAfter;
        };
        ops.listenerClosed = [](void* self, uint64_t guard) {
            const auto& worker = Get(self).worker;
            return guard == worker.guard && worker.listenerClosed && !worker.draining;
        };
        ops.paint = [](void* self, uint64_t guard, RtxPairingRaster& raster) {
            auto& e = Get(self);
            uint64_t epoch = 0;
            // The code generation is open and nothing else may capture.
            assert(guard == e.worker.guard && e.capture.Holds(guard, true) && !e.capture.TryStamp(epoch));
            debug_pairing::LocalView view{};
            view.stateGeneration = 5;
            view.codeGeneration = 9;
            view.expiryMs = clock + 600000;
            std::snprintf(view.words, sizeof(view.words), "%s", "amber delta harbor quiet maple orbit");
            std::snprintf(view.qr, sizeof(view.qr), "%s",
                          "brook-pair:v1:6f2b1c0e9a7d4c3b2a1908f7e6d5c4b3a29180f7e6d5c4b3a2918:10.0.2.15:1238");
            std::snprintf(view.address, sizeof(view.address), "%s", "10.0.2.15:1238");
            for (unsigned i = 0; i < 64; ++i) view.fingerprint[i] = "0123456789abcdef"[i % 16];
            const auto style = e.Style();
            if (!RtxPairingPaintCheckedView(raster, e.capture, {guard, 5, 9}, view, style, clock)) return false;
            ++e.worker.paints;
            const auto* pixels = raster.PaintBuffer();
            for (uint32_t i = 0; i < raster.Width() * raster.Height(); ++i) {
                e.worker.white += pixels[i] == 0xffffffffu;
                e.worker.black += pixels[i] == 0xff000000u;
            }
            return true;
        };
        ops.refresh = [](void* self, uint64_t guard, RtxPairingRaster& raster) {
            auto& e = Get(self);
            uint64_t epoch = 0;
            // Only on the sealed, presenting code raster, with capture closed.
            assert(guard == e.worker.guard && e.capture.Holds(guard, true) && !e.capture.TryStamp(epoch));
            assert(raster.Lease().IsOpaque() && !raster.PaintBuffer() && raster.PresentingBuffer());
            debug_pairing::LocalView view{};
            view.stateGeneration = 5;
            view.codeGeneration = 9;
            view.expiryMs = clock + 600000;
            std::snprintf(view.qr, sizeof(view.qr), "%s",
                          "brook-pair:v1:6f2b1c0e9a7d4c3b2a1908f7e6d5c4b3a29180f7e6d5c4b3a2918:10.0.2.15:1238");
            const auto style = e.Style();
            if (!RtxPairingPaintCountdown(raster, e.capture, {guard, 5, 9}, view, style, clock)) return false;
            ++e.worker.refreshes;
            return true;
        };
        ops.withdraw = [](void* self, uint64_t) {
            auto& e = Get(self);
            ++e.worker.withdrawals;
            return !e.worker.draining;
        };
        ops.dormant = [](void* self, uint64_t guard) {
            auto& e = Get(self);
            assert(guard == e.worker.guard);
            return e.worker.dormant;
        };
        ops.stop = [](void* self, uint64_t) {
            ++Get(self).worker.stops;
            return true;
        };
        return ops;
    }

    RtxPairingDesktop& Desktop() { return runtime.Desktop(); }

    void PresentLease(unsigned head, bool opaque, const RtxNeutralFrame* mark)
    {
        auto* lease = Desktop().Present(head);
        assert(lease && lease->IsOpaque() == opaque);
        const uint32_t w = width[head], h = height[head];
        NvCeJob base{};
        base.video_src = 0x1200000;
        base.video_pitch = w * 4;
        base.dst_vram = 0x4400000;
        base.dst_pitch = w * 4;
        base.width = w;
        base.height = h;
        const RtxPairingCeTarget target{lease->Frame(), 1, base.dst_vram, 2, w * 4, w, h};
        const auto* job = lease->Reserve(base, target, flip[head].connected);
        assert(job && bool(job->layer_phys) == opaque);
        assert(lease->NoteKick(1, ++tick));
        assert(lease->CompleteAndQueue(target, tick, 1, flip[head].connected, owner, flip[head], mark));
    }

    // The renderer: it polls for a neutral request and submits one full
    // neutral frame. During cleanup the CE then copies the clean frame over
    // the protected layer on each head; LOADV latches it.
    void Render()
    {
        RtxPairingCleanup cleanup{};
        RtxNeutralAuthority authority{};
        const bool cleaning = Desktop().CleanupScope(cleanup);
        if (cleaning) {
            authority = cleanup.authority;
        } else {
            uint64_t epoch = 0;
            const auto proof = Desktop().PreAttachProof();
            if (Desktop().Protected() || !capture.TryStamp(epoch) || !proof.serviceGeneration) return;
            authority = {proof.serviceGeneration, epoch, false};
        }
        const uint64_t ticket = neutral.Request(owner, display, authority, clock);
        if (!ticket || (!cleaning && !renderNeutral)) return;
        const auto routes = Routes();
        // A changed route set is refused like the compositor refuses it.
        if (!neutral.Submit(owner, display, ticket, ++source, routes, authority, true, clock)) return;
        if (!cleaning && busySubmits) {
            // Slot busy on head 1: head 0 queued the frame, head 1 refused.
            --busySubmits;
            flip[0].neutral = neutral.Frame(0);
            flip[0].latched = false;
            latchIn[0] = latchDelay + 1;
            neutral.Complete(1, clock);
            return;
        }
        for (unsigned head = 0; head < 2; ++head) {
            if (!(routes.heads & (1u << head))) continue;
            const auto mark = neutral.Frame(head);
            flip[head].latched = false;
            if (cleaning) {
                PresentLease(head, false, &mark);
                flip[head].latched = true;
                continue;
            }
            flip[head].neutral = mark;
            // Real vblank: the flip is armed now and latches later.
            latchIn[head] = latchDelay;
            flip[head].latched = !latchDelay;
        }
        neutral.Complete(routes.heads, clock);
    }

    // The desktop under constant redraw: an ordinary frame replaces the
    // front of every head unless the compositor holds ordinary presents.
    void Ordinary()
    {
        if (!ordinary || Desktop().OverlayAttached()) return;
        if (respectHold && neutral.HoldsOrdinary(clock)) {
            ++ordinaryHeld;
            return;
        }
        for (auto& f : flip) {
            f.neutral = {};
            f.latched = true;
            latchIn[f.head] = 0;
        }
    }

    bool Noted(const char* event) const { return notes.find(event) != std::string::npos; }

    // The compositor's cleanup pass for a hidden protected panel (WP2 owns
    // the real one): exact neutral front on both heads plus retirement of
    // the protected slot, then one synchronous commit.
    void Cleanup()
    {
        RtxPairingCleanup cleanup{};
        if (!Desktop().CleanupScope(cleanup) || cleanup.display != display ||
            !capture.Holds(cleanup.authority.captureEpoch, false))
            return;
        const auto ticket = neutral.Ticket(cleanup.owner, cleanup.display, cleanup.authority, clock);
        if (!ticket) {
            (void)neutral.Begin(cleanup.owner, cleanup.display, cleanup.routes, cleanup.authority, clock);
            return;
        }
        (void)neutral.Consume(ticket, cleanup.owner, cleanup.display, cleanup.routes, cleanup.authority,
            [] { return clock; },
            [&](const RtxNeutralFrame (&marks)[2], uint32_t heads, auto& commit) {
                for (unsigned head = 0; head < 2; ++head)
                    if ((heads & (1u << head)) &&
                        !cleanup.leases[head]->CleanRetired(flip[head], owner, flip[head].connected, &marks[head]))
                        return false;
                if (!commit()) return false;
                for (unsigned head = 0; head < 2; ++head)
                    if (heads & (1u << head)) cleanup.leases[head]->FinishCleanRetirement();
                return true;
            },
            [&](uint64_t, uint64_t) { return capture.Holds(cleanup.authority.captureEpoch, false); });
    }

    // The ordinary presentation path while a protected panel is attached.
    void PresentOverlay()
    {
        auto& d = Desktop();
        if (!d.OverlayAttached() || d.Cleaning()) return;
        for (unsigned head = 0; head < 2; ++head) {
            auto* lease = d.Present(head);
            if (!lease || !lease->IsOpaque() || presented[head] == lease->Frame().generation) continue;
            flip[head].latched = false;
            PresentLease(head, true, nullptr);
            flip[head].latched = true;
            presented[head] = lease->Frame().generation;
        }
    }

    void Frame()
    {
        now += 16;
        clock = now;
        const bool obstructed = runtime.Service(now);
        Desktop().Service(now, obstructed);
        // LOADV: a queued neutral frame latches between compositor passes.
        for (unsigned head = 0; head < 2; ++head)
            if (latchIn[head] && !--latchIn[head]) flip[head].latched = true;
        if (Desktop().Cleaning()) Cleanup();
        Render();
        Ordinary();
        PresentOverlay();
    }

    template<class Done> bool Until(Done done, unsigned frames = 200)
    {
        for (unsigned i = 0; i < frames; ++i) {
            if (done()) return true;
            Frame();
        }
        return done();
    }

    // Input as the compositor routes it: the chord first, then the seat.
    bool Key(InputEventType type, uint8_t scan, uint8_t modifiers = 0,
             InputOrigin origin = InputOrigin::LocalDevice, bool local = true)
    {
        InputEvent event{};
        event.type = type;
        event.scanCode = scan;
        event.modifiers = modifiers;
        event.origin = origin;
        event.sequence = ++sequence;
        if (runtime.Seat(event, local, available, now)) return true;
        return local && origin == InputOrigin::LocalDevice && Desktop().SeatKey(event, local, now);
    }

    void Chord(InputOrigin origin = InputOrigin::LocalDevice, bool local = true)
    {
        constexpr uint8_t mods = INPUT_MOD_CTRL | INPUT_MOD_ALT;
        Key(InputEventType::KeyPress, RtxPairingChord::ScanCode, mods, origin, local);
        Key(InputEventType::KeyRelease, RtxPairingChord::ScanCode, mods, origin, local);
    }

    // A physical Enter: an initial release proves the key is up, then the
    // press arms and the release confirms.
    void Enter(InputOrigin origin = InputOrigin::LocalDevice, uint8_t modifiers = 0)
    {
        Key(InputEventType::KeyRelease, 0x1c, 0, origin);
        Key(InputEventType::KeyPress, 0x1c, modifiers, origin);
        Key(InputEventType::KeyRelease, 0x1c, 0, origin);
    }

    void Escape()
    {
        Key(InputEventType::KeyPress, 0x01);
        Key(InputEventType::KeyRelease, 0x01);
    }

    bool CaptureOpen()
    {
        uint64_t epoch = 0;
        return capture.TryStamp(epoch);
    }

    bool Shown(RtxPairingStage stage)
    {
        auto& d = Desktop();
        return d.OverlayAttached() && !d.Cleaning() && d.Stage() == stage && d.Shown();
    }

    static uint64_t clock;
};
uint64_t Env::clock = 0;

using Step = RtxPairingRuntime::Step;
using Phase = RtxPairingController::Phase;

void TestPanelLayout()
{
    for (uint32_t scale : {100u, 150u, 200u}) {
        const auto& metrics = *DesktopMetricsFor(scale);
        for (uint32_t w : {1280u, 1920u, 2560u, 3840u}) {
            const uint32_t h = w * 9 / 16;
            uint32_t pw = 0, ph = 0;
            assert(RtxPairingPanelExtent(RtxPairingPanelKind::Consent, w, h, metrics, pw, ph));
            assert(pw <= w && ph <= h && uint64_t(pw) * ph * 4 <= RtxPairingPanelStyle::MaxRasterBytes);
            const auto consent = RtxPairingLayoutPanel(RtxPairingPanelKind::Consent, pw, ph, metrics, 0);
            assert(consent.width && consent.primary.w && consent.secondary.x + consent.secondary.w <= consent.primary.x);
            if (scale == 200 && w < 2560) continue; // a 4K-scale panel needs a 4K output
            assert(RtxPairingPanelExtent(RtxPairingPanelKind::Code, w, h, metrics, pw, ph));
            assert(uint64_t(pw) * ph * 4 <= RtxPairingPanelStyle::MaxRasterBytes);
            // The largest QR this protocol produces still gets whole modules
            // and its quiet zone, centred above the words.
            for (unsigned modules : {21u, 41u, 57u}) {
                const auto code = RtxPairingLayoutPanel(RtxPairingPanelKind::Code, pw, ph, metrics, modules);
                assert(code.module >= int(RtxPairingPanelStyle::MinModulePixels));
                assert(code.qr.w == code.module * int(modules + 2 * PairingQrQuietModules));
                assert(code.qr.y + code.qr.h <= code.words.y && code.qr.x >= 0 && code.qr.x + code.qr.w <= code.width);
                assert(code.secondary.y + code.secondary.h <= code.height && !code.primary.w);
            }
        }
    }
    // 4K at 200%: the QR is large (at least 600 px) yet the layer stays in bounds.
    uint32_t pw = 0, ph = 0;
    assert(RtxPairingPanelExtent(RtxPairingPanelKind::Code, 3840, 2160, DesktopMetric200, pw, ph));
    const auto code = RtxPairingLayoutPanel(RtxPairingPanelKind::Code, pw, ph, DesktopMetric200, 41);
    assert(code.qr.w >= 600 && pw == 1120);
    // Too small to show a code legibly.
    assert(!RtxPairingPanelExtent(RtxPairingPanelKind::Code, 640, 360, DesktopMetric200, pw, ph));
}

// chord -> consent -> Enter -> worker -> code shown -> capture denied ->
// Esc -> hide -> neutral cleanup + both-head LOADV -> retire -> capture reopens.
void TestPairFlow(bool approve, uint32_t scale = 100, uint32_t width0 = Width, uint32_t height0 = Height)
{
    Env e;
    e.scale = scale;
    e.width[0] = width0;
    e.height[0] = height0;
    e.Frame();
    uint64_t before = 0;
    assert(e.capture.TryStamp(before));
    const unsigned pagesBefore = allocated - freed;

    e.Chord();
    assert(e.runtime.State() == Step::Idle);
    e.Frame();
    assert(e.runtime.State() == Step::ConsentRequested);
    const auto proof = e.runtime.Proof();
    assert(proof.Valid() && proof.privacyGeneration == before + 2 && proof.heads == 3);

    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    assert(e.runtime.State() == Step::Consent && !e.CaptureOpen() && !e.capture.CanExport(before));
    assert(e.capture.Epoch() == before + 1 && e.runtime.Proof() == proof);
    assert(!e.worker.starts);
    // The worker cannot approve anything on the consent stage.
    assert(!e.Desktop().ApproveFromFencedWorker({1, proof.privacyGeneration}, e.now));

    e.Enter();
    assert(e.worker.starts == 1 && e.worker.opens == 1 && e.worker.guard == proof.privacyGeneration);
    assert(e.Desktop().ControllerPhase() == Phase::Active);
    // Too early: the code panel is not shown yet.
    assert(!e.Desktop().ApproveFromFencedWorker(e.worker.token, e.now));

    // The worker reports a code; consent retires through the clean path.
    assert(e.Until([&] { return e.Desktop().AwaitingCode() || e.runtime.State() == Step::CodeRequested; }));
    assert(e.Desktop().ControllerPhase() == Phase::Active && e.runtime.Proof() == proof);
    assert(e.capture.Epoch() == before + 1);
    // Between the stages nothing protected is on screen and capture may run.
    assert(e.CaptureOpen());

    assert(e.Until([&] { return e.Shown(RtxPairingStage::Code); }));
    assert(e.runtime.State() == Step::Code && e.worker.paints == 2);
    assert(e.worker.white > 1000 && e.worker.black > 1000);
    // One countdown repaint per head requests an ordinary present even
    // with no scene damage. A partial success leaves the other head pending.
    {
        const unsigned refreshed = e.worker.refreshes;
        for (unsigned i = 0; i < 66; ++i) e.Frame(); // just over one second
        const unsigned heads = __builtin_popcount(e.runtime.Proof().heads);
        assert(e.worker.refreshes - refreshed == heads);
        assert(e.Desktop().CountdownPresentPending());
        e.Desktop().CountdownPresented(1);
        assert(e.Desktop().CountdownPresentPending());
        e.Desktop().CountdownPresented(2);
        assert(!e.Desktop().CountdownPresentPending());
        assert(e.worker.paints == 2 && !e.CaptureOpen());
    }
    assert(e.capture.Epoch() == proof.privacyGeneration && !e.CaptureOpen());
    assert(e.runtime.Proof() == proof);
    // Capture stamped before or during the panel is refused.
    assert(!e.capture.CanExport(before) && !e.capture.CanExport(before + 1));
    // The consent's Enter cannot re-confirm the code stage.
    e.Enter();
    assert(e.worker.starts == 1 && e.Desktop().ControllerPhase() == Phase::Active);
    assert(!e.Desktop().ApproveFromFencedWorker({e.worker.token.prompt, e.worker.token.lease + 1}, e.now));

    if (approve) {
        e.worker.draining = true;
        assert(e.Desktop().ApproveFromFencedWorker(e.worker.token, e.now));
        assert(!e.Desktop().ApproveFromFencedWorker(e.worker.token, e.now));
        e.Frame();
        e.Frame();
        assert(!e.CaptureOpen() && e.worker.withdrawals && !e.worker.stops);
        e.worker.draining = false;
    } else {
        e.Escape();
        assert(e.worker.fences == 1);
    }
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    assert(e.worker.stops == 1 && e.Desktop().Drained() && !e.runtime.Proof().serviceGeneration);
    uint64_t after = 0;
    assert(e.capture.TryStamp(after) && after == proof.privacyGeneration);
    assert(!e.capture.CanExport(before));
    assert(allocated - freed == pagesBefore);
    assert(!std::strcmp(e.lastNote, "capture_reopened"));

    // A second request after a clean retirement works again.
    e.worker = {};
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    assert(!e.worker.starts && e.CaptureOpen());
}

void TestClosedListenerAndChord()
{
    Env e;
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Code); }));
    const auto first = e.runtime.Proof();

    e.Chord(); // a healthy listener is not interrupted
    e.Frame();
    assert(e.runtime.Proof() == first && !e.worker.fences);
    e.worker.draining = true;
    e.worker.listenerClosed = true;
    e.Chord(); // report closed, but enrollment is still draining
    e.Frame();
    assert(e.runtime.Proof() == first && !e.worker.fences);

    e.worker.draining = false;
    e.flip[0].oldSlotRetired = false;
    assert(e.Until([&] { return e.Desktop().Cleaning(); }));
    assert(e.worker.fences == 1 && !e.CaptureOpen());
    e.Chord(InputOrigin::Synthetic);
    e.Chord(InputOrigin::LocalDevice, false);
    e.Chord();
    e.Chord();
    for (unsigned i = 0; i < 10; ++i) e.Frame();
    assert(e.runtime.Proof() == first && !e.worker.stops && !e.CaptureOpen());

    e.flip[0].oldSlotRetired = true;
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    const auto second = e.runtime.Proof();
    assert(second.Valid() && second.serviceGeneration > first.serviceGeneration);
    assert(e.worker.stops == 1 && e.worker.starts == 1);
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    e.Frame();
    assert(e.runtime.State() == Step::Idle && e.CaptureOpen());
}

void TestClosedListenerWithoutFreshChord(bool expireReplay)
{
    Env e;
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Code); }));
    e.flip[0].oldSlotRetired = false;
    if (expireReplay) e.now += debug_pairing::CodeLifetimeMs;
    e.worker.listenerClosed = true;
    if (expireReplay) e.Chord();
    else e.Chord(InputOrigin::Synthetic);
    assert(e.Until([&] { return e.Desktop().Cleaning(); }));
    if (expireReplay) e.now += RtxPairingRuntime::RequestLimitMs + 1;
    e.flip[0].oldSlotRetired = true;
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    e.Frame();
    assert(e.runtime.State() == Step::Idle && e.CaptureOpen() && e.worker.stops == 1);

    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

void TestRejectedRequestKeepsOriginalTimestamp()
{
    Env e;
    assert(e.runtime.Queue(RtxPairingRequest::Pair, e.now) == 0);
    assert(e.runtime.Queue(RtxPairingRequest::Pair, e.now + 1000) == -16);
    e.Frame();
    assert(e.runtime.State() == Step::ConsentRequested);
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

void TestSyntheticAndRemote()
{
    Env e;
    e.Frame();
    e.Chord(InputOrigin::Synthetic);
    e.Chord(InputOrigin::LocalDevice, false);
    e.Chord(InputOrigin::Unknown);
    for (unsigned i = 0; i < 5; ++i) e.Frame();
    assert(e.runtime.State() == Step::Idle && e.CaptureOpen());

    // Unavailable seat (session lock, inactive WM): consumed and refused.
    e.available = false;
    e.Chord();
    e.Frame();
    assert(e.runtime.State() == Step::Idle && !std::strcmp(e.runtime.LastRefusal(), "refused_unavailable"));
    e.available = true;

    // A physical chord shows consent, but synthetic or remote Enter cannot confirm.
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter(InputOrigin::Synthetic);
    InputEvent remote{};
    remote.type = InputEventType::KeyRelease;
    remote.scanCode = 0x1c;
    remote.origin = InputOrigin::LocalDevice;
    remote.sequence = ++e.sequence;
    assert(!e.Desktop().SeatKey(remote, false, e.now));
    e.Frame();
    assert(!e.worker.starts && e.Desktop().ControllerPhase() == Phase::Prompt);
    // A worker cannot short-circuit consent either.
    assert(!e.Desktop().ApproveFromFencedWorker({1, e.runtime.Proof().privacyGeneration}, e.now));
    // Unanswered consent expires and the panel retires cleanly.
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }, 4500)); // past the 60 s prompt
    assert(!e.worker.starts && e.CaptureOpen());
}

void TestSettingsQueueOnly()
{
    Env e;
    e.Frame();
    assert(e.runtime.Queue(RtxPairingRequest::Disable, e.now) == -95);
    assert(e.runtime.Queue(RtxPairingRequest::Restore, e.now) == -95);
    assert(e.runtime.Queue(RtxPairingRequest::None, e.now) == -22);
    assert(!e.runtime.Queue(RtxPairingRequest::Pair, e.now));
    assert(e.runtime.Queue(RtxPairingRequest::Pair, e.now) == -16);
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    // Nobody presses Enter: no worker ever starts.
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }, 4500)); // past the 60 s prompt
    assert(!e.worker.starts && e.CaptureOpen());

    // A stale queued request is dropped.
    assert(!e.runtime.Queue(RtxPairingRequest::Pair, e.now - 10000));
    e.Frame();
    assert(e.runtime.State() == Step::Idle && !std::strcmp(e.runtime.LastRefusal(), "refused_stale_request"));
}

void TestWrongBoot()
{
    // The worker start refuses (boot identity or backing changed). The
    // consent panel retires and nothing is opened for candidates.
    Env e;
    e.worker.bootMatches = false;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.worker.starts == 1 && !e.worker.opens);
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    assert(!e.worker.paints && !e.worker.stops && e.CaptureOpen());
    assert(e.capture.Epoch() == e.worker.guard - 1);
}

void TestSingleHead()
{
    Env e;
    e.heads = 1;
    e.Frame();
    e.Chord();
    e.Frame();
    assert(e.runtime.State() == Step::Idle && !std::strcmp(e.runtime.LastRefusal(), "refused_unsupported_output"));
    assert(e.CaptureOpen() && !e.capture.Epoch());
}

void TestCodeNeverReady()
{
    Env e;
    e.worker.readyAfter = ~0u;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.worker.opens == 1);
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }, 4500)); // past the 60 s prompt
    assert(e.worker.fences == 1 && e.worker.stops == 1 && !e.worker.paints && e.CaptureOpen());
}

// A committed pair is not replaced by an unrelated consent prompt.
void TestDormantRecord()
{
    Env e;
    e.worker.dormant = true;
    e.worker.readyAfter = ~0u;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.worker.starts == 1 && e.worker.opens == 1 && !e.worker.persistent);
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }, 400));
    assert(e.worker.dormant && e.worker.stops == 1);
    assert(!std::strcmp(e.runtime.LastRefusal(), "refused_existing_pairing"));
    assert(!e.worker.paints && e.CaptureOpen());
}

void TestPersistentConsent()
{
    Env e;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter(InputOrigin::Synthetic, INPUT_MOD_SUPER);
    assert(!e.worker.starts);
    // A synthetic modifier cannot upgrade a press from the physical seat.
    e.Key(InputEventType::KeyRelease, 0x1c);
    e.Key(InputEventType::KeyPress, 0x1c);
    e.Key(InputEventType::KeyPress, 0x1c, INPUT_MOD_SUPER, InputOrigin::Synthetic);
    e.Key(InputEventType::KeyRelease, 0x1c);
    assert(e.worker.starts == 1 && !e.worker.persistent);
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Key(InputEventType::KeyPress, 0x1c, INPUT_MOD_SUPER);
    e.Key(InputEventType::KeyRelease, 0x1c);
    assert(e.worker.starts == 2 && e.worker.persistent);
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

void TestUnplugDuringGap()
{
    // A head disappears between the stages: the session aborts, the worker
    // is fenced and stopped, and the code stage never attaches.
    Env e;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Enter();
    assert(e.Until([&] { return e.Desktop().AwaitingCode() || e.runtime.State() == Step::CodeRequested; }));
    e.heads = 1;
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    assert(e.worker.fences == 1 && e.worker.stops == 1 && !e.worker.paints && e.CaptureOpen());
}

// Every valid desktop scale on the real RTX outputs (two 3840x2160 DP heads)
// and on smaller ones: extent and layout agree for both stages. The 9 Dec
// hardware run refused every chord at a scale where per-part rounding made
// the consent layout one pixel taller than its extent.
void TestAllScales()
{
    const uint32_t outputs[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080}, {1920, 1200}};
    for (uint32_t scale = BROOK_DESKTOP_SCALE_MIN; scale <= BROOK_DESKTOP_SCALE_MAX; scale += BROOK_DESKTOP_SCALE_STEP) {
        const auto& metrics = *DesktopMetricsFor(scale);
        for (const auto& out : outputs) {
            uint32_t w = 0, h = 0;
            assert(RtxPairingPanelExtent(RtxPairingPanelKind::Consent, out[0], out[1], metrics, w, h));
            assert(RtxPairingLayoutPanel(RtxPairingPanelKind::Consent, w, h, metrics, 0).width);
            if (!RtxPairingPanelExtent(RtxPairingPanelKind::Code, out[0], out[1], metrics, w, h)) {
                assert(out[1] < 1440); // only a high scale on a small output may refuse the code panel
                continue;
            }
            for (unsigned modules = 21; modules <= 77; modules += 4)
                assert(RtxPairingLayoutPanel(RtxPairingPanelKind::Code, w, h, metrics, modules).module);
        }
    }
}

// The refusal names the failed check and the sampled values.
void TestGeometryRefusal()
{
    Env e;
    e.width[1] = 0;
    e.Frame();
    e.Chord();
    e.Frame();
    assert(e.runtime.State() == Step::Idle && !std::strcmp(e.runtime.LastRefusal(), "refused_geometry"));
    assert(e.runtime.LastLayoutFailure() == 3 && e.CaptureOpen()); // Head1
}

// The full flow on hardware-like timing: LOADV latches a few vblanks after
// the neutral frame is accepted, the first submissions find a slot busy, and
// the desktop redraws constantly. The 9 Dec RTX run refused every chord:
// refused_attach (attach tried once, before LOADV) and
// refused_stale_or_unready (a slot-busy submission killed the ticket).
void TestHardwareTiming(unsigned latchDelay, unsigned busySubmits, bool ordinary)
{
    Env e;
    e.latchDelay = latchDelay;
    e.busySubmits = busySubmits;
    e.ordinary = ordinary;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    assert(!e.Noted("refused_") && e.runtime.LastAttachFailure() == RtxPairingRuntime::AttachFailure::None);
    // Slot-busy refusals return the same ticket to the renderer; no renewal.
    assert(e.neutral.Rejected() == busySubmits && e.runtime.Retickets() == 0);
    if (latchDelay) assert(e.Noted("attach_wait_fronts"));
    if (ordinary) assert(e.ordinaryHeld);
    // Capture closed while protected.
    assert(!e.CaptureOpen());
    e.Enter();
    e.busySubmits = busySubmits;
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Code); }));
    assert(!e.CaptureOpen() && e.worker.paints == 2);
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
    assert(e.CaptureOpen() && e.worker.stops == 1 && !e.Noted("refused_"));
}

// Without the ordinary-present hold, constant redraw supersedes the neutral
// frame before LOADV: the session times out naming the fronts, never
// attaches, and capture stays open. The next request is not neutral_busy.
void TestSupersededFronts()
{
    Env e;
    e.ordinary = true;
    e.respectHold = false;
    e.latchDelay = 1;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle && e.Noted("closed"); }, 400));
    assert(!std::strcmp(e.runtime.LastRefusal(), "refused_stale_or_unready"));
    assert(!e.Desktop().OverlayAttached() && e.CaptureOpen());
    assert(e.runtime.LastAttachFailure() == RtxPairingRuntime::AttachFailure::FrontsNotLatched);
    assert(e.Noted("attach_wait_fronts 119 ")); // 0x77: both heads show another frame
    assert(e.Noted("neutral_reticket") && e.runtime.Retickets() >= 1);
    assert(e.Noted("wait_neutral_why_phase") && e.Noted("wait_fronts_waits") && e.Noted("wait_capture_open_epoch 1 "));
    assert(!e.neutral.HoldsOrdinary(e.now));
    e.respectHold = true;
    e.notes.clear();
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    assert(!e.Noted("refused_neutral_busy"));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

// The renderer never answers: the refusal says the ticket stayed Requested
// with no submissions, and the ticket was renewed under the same deadline.
void TestSilentRenderer()
{
    Env e;
    e.renderNeutral = false;
    e.Frame();
    e.Chord();
    const uint64_t start = e.now;
    assert(e.Until([&] { return e.runtime.State() == Step::Idle && e.Noted("closed"); }, 400));
    assert(!std::strcmp(e.runtime.LastRefusal(), "refused_stale_or_unready"));
    assert(e.now - start >= RtxPairingRuntime::TicketLimitMs && e.now - start < RtxPairingRuntime::TicketLimitMs + 64);
    assert(e.Noted("wait_neutral_submits_rejected 0 0;") && e.Noted("wait_sampled_checked 1 1;"));
    assert(e.Noted("neutral_reticket") && e.CaptureOpen());
    // No frame was submitted: the fronts are not sampled (0xfff), not an
    // identity mismatch against an empty mark.
    assert(e.Noted("wait_fronts_waits 4095 0;"));
}

// A capture fence user between the ticket and the attach: the attach is
// refused naming both epochs, nothing is shown, the ticket is released.
void TestCaptureEpochMoved()
{
    Env e;
    e.Frame();
    uint64_t before = 0;
    assert(e.capture.TryStamp(before));
    e.Chord();
    e.Frame(); // Begin; the renderer submits and latches
    assert(e.runtime.State() == Step::ConsentRequested && e.neutral.HoldsOrdinary(e.now));
    const uint64_t other = e.capture.Begin(3);
    assert(other && e.capture.Dismiss(other) && e.capture.RetireHead(other, 0) && e.capture.RetireHead(other, 1));
    e.Frame();
    assert(e.runtime.State() == Step::Idle && !std::strcmp(e.runtime.LastRefusal(), "refused_attach"));
    assert(e.runtime.LastAttachFailure() == RtxPairingRuntime::AttachFailure::CaptureEpoch);
    char expected[64];
    std::snprintf(expected, sizeof(expected), "attach_capture_epoch %llu %llu;", (unsigned long long)(before + 1),
                  (unsigned long long)before);
    assert(e.Noted(expected));
    assert(!e.Desktop().OverlayAttached() && e.CaptureOpen() && !e.neutral.HoldsOrdinary(e.now));
    e.Chord();
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    assert(!e.Noted("refused_neutral_busy"));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

// The AUX lock is busy for a while after the frame latched (routes
// unchecked, fronts unreadable): the session waits, stages nothing, and
// attaches once the lock is free.
void TestAuxBusyAtAttach()
{
    Env e;
    e.Frame();
    e.Chord();
    e.Frame();
    e.auxBusy = true; // routes unchecked, fronts unreadable
    for (unsigned i = 0; i < 5; ++i) e.Frame();
    assert(e.runtime.State() == Step::ConsentRequested && !e.Desktop().OverlayAttached());
    e.auxBusy = false;
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }));
}

// Keys on the protected panel that did nothing are counted and logged:
// before the prompt is proven shown, and while it is not readable on the
// front. Enter works once the prompt is visible again.
void TestKeyDiagnostics()
{
    Env e;
    e.Frame();
    e.Chord();
    assert(e.Until([&] { return e.runtime.State() == Step::Consent; }));
    assert(e.Desktop().Protected() && !e.Desktop().Shown());
    e.Enter();
    assert(e.Desktop().KeysUnshown() == 3 && !e.worker.starts);
    assert(e.Until([&] { return e.Shown(RtxPairingStage::Consent); }));
    e.Frame();
    assert(e.Noted("seat_key_ignored_unshown_offprompt 3 0;") && e.Noted("panel_shown 1 "));
    e.flip[0].latched = false; // the prompt is not provably on the front
    e.Enter();
    assert(e.Desktop().KeysOffPrompt() == 3 && !e.worker.starts);
    e.Frame();
    assert(e.Noted("seat_key_ignored_unshown_offprompt 3 3;"));
    e.flip[0].latched = true;
    e.Enter();
    assert(e.worker.starts == 1);
    e.Escape();
    assert(e.Until([&] { return e.runtime.State() == Step::Idle; }, 4500)); // past the 60 s prompt
    assert(e.CaptureOpen());
}
} // namespace

int main()
{
    TestPanelLayout();
    TestPairFlow(false);
    TestPairFlow(true);
    TestAllScales();
    TestGeometryRefusal();
    // The RTX desktop: both heads 3840x2160, at the scales that broke and at 200%.
    for (uint32_t scale : {165u, 115u, 190u, 200u}) TestPairFlow(false, scale, 3840, 2160);
    TestClosedListenerAndChord();
    TestClosedListenerWithoutFreshChord(false);
    TestClosedListenerWithoutFreshChord(true);
    TestRejectedRequestKeepsOriginalTimestamp();
    TestSyntheticAndRemote();
    TestSettingsQueueOnly();
    TestWrongBoot();
    TestSingleHead();
    TestCodeNeverReady();
    TestDormantRecord();
    TestPersistentConsent();
    TestUnplugDuringGap();
    TestHardwareTiming(3, 0, false);
    TestHardwareTiming(0, 3, false);
    TestHardwareTiming(4, 2, true);
    TestHardwareTiming(1, 0, true);
    TestSupersededFronts();
    TestSilentRenderer();
    TestCaptureEpochMoved();
    TestAuxBusyAtAttach();
    TestKeyDiagnostics();
    assert(allocated == freed);
    std::puts("test_rtx_pairing_runtime: ok");
}
