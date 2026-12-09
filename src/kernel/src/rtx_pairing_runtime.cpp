#include "rtx_pairing_runtime.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
namespace {
using Phase = RtxPairingController::Phase;

template<class T> T Load(const T& value) { return __atomic_load_n(&value, __ATOMIC_ACQUIRE); }
template<class T> void Store(T& value, T next) { __atomic_store_n(&value, next, __ATOMIC_RELEASE); }

NvCeRect Offset(DesktopRect rect, NvCeRect origin)
{
    return {origin.x0 + rect.x, origin.y0 + rect.y, origin.x0 + rect.x + rect.w, origin.y0 + rect.y + rect.h};
}
} // namespace

RtxPairingRuntime::RtxPairingRuntime(RtxPairingCaptureFence& capture, RtxNeutralRefresh& neutral,
                                     RtxPairingRuntimePort port, RtxPairingRuntimeWorker worker)
    : capture_(capture), neutral_(neutral), port_(port), worker_(worker), desktop_(capture, DesktopOps(), true)
{
}

RtxPairingDesktopOps RtxPairingRuntime::DesktopOps()
{
    RtxPairingDesktopOps ops{};
    ops.worker.context = this;
    ops.worker.read = [](void* self) { return static_cast<const RtxPairingRuntime*>(self)->Proof(); };
    ops.worker.start = [](void* self, const RtxPairingStartupProof& proof, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        if (!guard || guard != r.session_.privacy || !(proof == r.Proof())) return false;
        r.confirmedAt_ = r.port_.clock();
        r.Note("worker_start", r.session_.service, guard);
        const bool started = r.worker_.start(r.worker_.context, proof, guard, r.session_.request);
        if (!started) r.Refuse("worker_refused", guard);
        return started;
    };
    ops.worker.open = [](void* self, RtxPairingCandidateToken token, uint64_t deadline) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        return token.lease == r.session_.privacy && r.worker_.open(r.worker_.context, token, deadline);
    };
    ops.worker.fence = [](void* self, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        r.worker_.fence(r.worker_.context, guard);
    };
    ops.worker.withdraw = [](void* self, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        return r.worker_.withdraw(r.worker_.context, guard);
    };
    ops.worker.stop = [](void* self, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        return r.worker_.stop(r.worker_.context, guard);
    };
    ops.video = this;
    ops.visible = [](void* self, const RtxPairingNvLease& lease) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        return r.port_.visible(r.port_.context, lease);
    };
    ops.paint = [](void* self, RtxPairingStage stage, RtxPairingRaster& raster, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        if (stage == RtxPairingStage::Consent) return !guard && r.port_.consent(r.port_.context, raster);
        // The code view is read only under the open capture generation that
        // the worker proof names, before this raster is sealed.
        return stage == RtxPairingStage::Code && guard && guard == r.session_.privacy &&
               r.capture_.Holds(guard, true) && r.worker_.paint(r.worker_.context, guard, raster);
    };
    return ops;
}

void RtxPairingRuntime::Note(const char* event, uint64_t a, uint64_t b) const
{
    if (port_.note) port_.note(port_.context, event, a, b);
}

void RtxPairingRuntime::Refuse(const char* reason, uint64_t value)
{
    refusal_ = reason;
    Note(reason, value, session_.service);
}

bool RtxPairingRuntime::Seat(const InputEvent& event, bool localSeat, bool available, uint64_t now)
{
    if (!chord_.Receipt(event, localSeat)) return false;
    if (!available) {
        Refuse("refused_unavailable");
        return true;
    }
    const int queued = Queue(RtxPairingRequest::Pair, now);
    if (queued) Refuse("refused_busy", uint64_t(-queued));
    return true;
}

int RtxPairingRuntime::Queue(RtxPairingRequest request, uint64_t now)
{
    if (request == RtxPairingRequest::None || uint8_t(request) > uint8_t(RtxPairingRequest::Disable)) return -22;
    // Restore and Disable need worker actions that do not exist yet.
    if (request != RtxPairingRequest::Pair) return -95;
    uint8_t expected = 0;
    Store(pendingAt_, now);
    if (!__atomic_compare_exchange_n(&pending_, &expected, uint8_t(request), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return -16;
    return 0;
}

void RtxPairingRuntime::Publish(const Session& session)
{
    Store(pubDisplay_, session.display);
    Store(pubPrivacy_, session.privacy);
    Store(pubOwner_, session.owner);
    Store(pubHeads_, session.routes.heads);
    Store(pubService_, session.service);
}

void RtxPairingRuntime::Unpublish()
{
    Store(pubService_, uint64_t{0});
}

RtxPairingStartupProof RtxPairingRuntime::Proof() const
{
    const uint64_t service = Load(pubService_);
    if (!service) return {};
    const uint64_t display = Load(pubDisplay_), privacy = Load(pubPrivacy_), owner = Load(pubOwner_);
    const uint32_t heads = Load(pubHeads_);
    if (!port_.current || !port_.current(port_.context, owner, display)) return {};
    // The session owns exactly the next two capture generations: consent
    // (privacy-1) and code (privacy). Any other fence user voids the proof.
    const uint64_t epoch = capture_.Epoch();
    if (privacy < 2 || epoch > privacy || epoch + 2 < privacy) return {};
    if (Load(pubService_) != service) return {};
    return {display, privacy, service, heads};
}

bool RtxPairingRuntime::RequestTicket(uint64_t now)
{
    uint64_t epoch = 0;
    if (desktop_.Protected() || !capture_.TryStamp(epoch) || now > ~uint64_t{0} - TicketLimitMs) return false;
    authority_ = {session_.service, epoch, false};
    ticket_ = neutral_.Begin(session_.owner, session_.display, session_.routes, authority_, now);
    until_ = now + TicketLimitMs;
    return ticket_ != 0;
}

bool RtxPairingRuntime::Begin(const RtxPairingRuntimeOutputs& outputs, uint64_t now)
{
    uint64_t epoch = 0;
    if (outputs.heads != RequiredHeads || !outputs.checked || !(outputs.routes.heads == outputs.heads) ||
        !outputs.routes.Valid() || !outputs.owner || !outputs.display) {
        Refuse("refused_unsupported_output", outputs.heads);
        return false;
    }
    if (desktop_.Protected() || !capture_.TryStamp(epoch) || epoch >= (~uint64_t{0} >> 4) ||
        nextService_ == ~uint64_t{0}) {
        Refuse("refused_capture_busy", epoch);
        return false;
    }
    session_ = {outputs.owner, outputs.display, ++nextService_, epoch + 2, outputs.routes, RtxPairingRequest::Pair};
    step_ = Step::ConsentRequested;
    RtxPairingDesktopLayout probe{};
    const auto failure = Layout(outputs, probe);
    if (failure != LayoutFailure::None) {
        step_ = Step::Idle;
        session_ = {};
        NoteGeometry(outputs, failure);
        return false;
    }
    Publish(session_);
    confirmedAt_ = 0;
    attached_ = false;
    if (!RequestTicket(now)) {
        Unpublish();
        step_ = Step::Idle;
        session_ = {};
        Refuse("refused_neutral_busy");
        return false;
    }
    refusal_ = nullptr;
    Note("request", ticket_, session_.routes.heads);
    return true;
}

void RtxPairingRuntime::NoteGeometry(const RtxPairingRuntimeOutputs& outputs, LayoutFailure failure)
{
    // Self-explaining refusal: which check failed and every sampled value.
    lastLayoutFailure_ = uint8_t(failure);
    Note("geometry_primary_heads", outputs.primary, outputs.heads);
    Note("geometry_scale_codestage", outputs.scale, step_ == Step::CodeRequested ? 1u : 0u);
    Note("geometry_head0", outputs.width[0], outputs.height[0]);
    Note("geometry_head1", outputs.width[1], outputs.height[1]);
    Refuse("refused_geometry", uint64_t(failure));
}

RtxPairingRuntime::LayoutFailure RtxPairingRuntime::Layout(const RtxPairingRuntimeOutputs& outputs,
                                                           RtxPairingDesktopLayout& layout) const
{
    const bool code = step_ == Step::CodeRequested;
    const auto kind = code ? RtxPairingPanelKind::Code : RtxPairingPanelKind::Consent;
    const DesktopMetrics* metrics = DesktopMetricsFor(outputs.scale);
    if (!metrics) metrics = &DesktopMetric100;
    const uint32_t heads = session_.routes.heads;
    layout = {};
    layout.owner = session_.owner;
    layout.scene = ticket_ ? ticket_ : 1;
    layout.heads = heads;
    layout.primary = outputs.primary;
    layout.stage = code ? RtxPairingStage::Code : RtxPairingStage::Consent;
    layout.privacy = session_.privacy;
    if (outputs.primary >= 2 || !(heads & (1u << outputs.primary))) return LayoutFailure::Primary;
    for (unsigned head = 0; head < 2; ++head) {
        if (!(heads & (1u << head))) continue;
        uint32_t width = 0, height = 0;
        if (!RtxPairingPanelExtent(kind, outputs.width[head], outputs.height[head], *metrics, width, height))
            return head ? LayoutFailure::Head1 : LayoutFailure::Head0;
        const int32_t x = int32_t(outputs.width[head] - width) / 2, y = int32_t(outputs.height[head] - height) / 2;
        layout.layers[head] = {x, y, x + int32_t(width), y + int32_t(height)};
        layout.route[head] = session_.routes.route[head];
    }
    const auto origin = layout.layers[layout.primary];
    const auto panel = RtxPairingLayoutPanel(kind, uint32_t(origin.x1 - origin.x0), uint32_t(origin.y1 - origin.y0),
                                             *metrics, code ? 21u : 0u);
    if (!panel.width) return LayoutFailure::Panel;
    layout.decline = Offset(panel.secondary, origin);
    if (!code) layout.confirm = Offset(panel.primary, origin);
    return LayoutFailure::None;
}

template<class Commit>
bool RtxPairingRuntime::Fronts(const RtxNeutralFrame (&marks)[2], uint32_t heads, Commit& commit)
{
    return port_.fronts(port_.context, marks, heads, [](void* context) {
        return (*static_cast<Commit*>(context))();
    }, &commit);
}

bool RtxPairingRuntime::Attach(const RtxPairingRuntimeOutputs& outputs, uint64_t now)
{
    RtxPairingDesktopLayout layout{};
    uint64_t epoch = 0;
    const auto failure = Layout(outputs, layout);
    if (failure != LayoutFailure::None) {
        NoteGeometry(outputs, failure);
        return false;
    }
    if (desktop_.Protected() || !capture_.TryStamp(epoch) ||
        epoch != authority_.captureEpoch || !port_.current(port_.context, session_.owner, session_.display))
        return false;
    const auto proof = desktop_.PreAttachProof();
    const auto routes = session_.routes;
    if (!(proof == Proof()) || proof.serviceGeneration != authority_.service ||
        !neutral_.Ready(ticket_, session_.owner, session_.display, routes, authority_, port_.clock()) ||
        !desktop_.PrepareInert(layout, proof))
        return false;
    const bool code = layout.stage == RtxPairingStage::Code;
    // The code generation opens and is painted outside the presentation
    // lock. Until a head is sealed, any refusal below unwinds it.
    if (code && !desktop_.OpenCode(epoch)) {
        desktop_.AbortPrepared();
        return false;
    }
    struct Check {
        const RtxPairingRuntime* self;
        uint64_t earliest, expiry;
    } check{this, 0, 0};
    const bool attached = neutral_.Consume(ticket_, session_.owner, session_.display, routes, authority_, port_.clock,
        [this](const RtxNeutralFrame (&marks)[2], uint32_t heads, auto& commit) {
            return Fronts(marks, heads, commit);
        },
        [&](uint64_t at, uint64_t expiry) {
            if (code ? !capture_.Holds(session_.privacy, true) : !capture_.CanExport(epoch)) return false;
            check.earliest = at;
            check.expiry = expiry;
            return desktop_.CommitInert(proof, epoch, at, [](void* context) {
                const auto& c = *static_cast<const Check*>(context);
                const uint64_t current = c.self->port_.clock();
                return current >= c.earliest && current < c.expiry &&
                       c.self->port_.current(c.self->port_.context, c.self->session_.owner, c.self->session_.display);
            }, &check);
        });
    if (!attached) desktop_.AbortPrepared();
    (void)now;
    return attached;
}

bool RtxPairingRuntime::Service(uint64_t now)
{
    RtxPairingRuntimeOutputs outputs{};
    const bool sampled = port_.sample && port_.sample(port_.context, outputs);
    if (step_ == Step::Idle) {
        const uint8_t request = __atomic_exchange_n(&pending_, uint8_t{0}, __ATOMIC_ACQ_REL);
        if (!request) return false;
        const uint64_t at = Load(pendingAt_);
        if (now < at || now - at > RequestLimitMs) Refuse("refused_stale_request");
        else if (!desktop_.Drained() || desktop_.Protected()) Refuse("refused_busy");
        else if (!sampled) Refuse("refused_unsupported_output");
        else (void)Begin(outputs, now);
        return false;
    }
    if (__atomic_exchange_n(&pending_, uint8_t{0}, __ATOMIC_ACQ_REL)) Refuse("refused_busy");

    const bool current = port_.current(port_.context, session_.owner, session_.display);
    const bool moved = sampled && (outputs.heads != session_.routes.heads ||
                                   (outputs.checked && !(outputs.routes == session_.routes)));
    const bool obstructed = !current || moved;
    const auto end = [&](const char* what) {
        Note(what, session_.service, ticket_);
        Unpublish();
        session_ = {};
        step_ = Step::Idle;
        ticket_ = until_ = confirmedAt_ = 0;
        authority_ = {};
    };

    switch (step_) {
    case Step::ConsentRequested:
    case Step::CodeRequested: {
        const bool code = step_ == Step::CodeRequested;
        if (code && !desktop_.AwaitingCode()) {
            // The controller left Active (local abort) before the code stage.
            step_ = Step::Code;
            return obstructed;
        }
        if (obstructed || now >= until_) {
            Refuse(obstructed ? "refused_display_changed" : "refused_stale_or_unready", ticket_);
            if (code) {
                desktop_.AbortSession();
                step_ = Step::Code;
            } else {
                end("closed");
            }
            return obstructed;
        }
        // A busy AUX lock does not prove removal. Wait for the checked
        // routes or the ticket deadline.
        if (!sampled || !outputs.checked ||
            !neutral_.Ready(ticket_, session_.owner, session_.display, session_.routes, authority_, now))
            return false;
        if (Attach(outputs, now)) {
            step_ = code ? Step::Code : Step::Consent;
            Note(code ? "code_protected" : "consent_protected", ticket_, session_.routes.heads);
        } else if (desktop_.Protected()) {
            // Fail closed: capture stays denied until clean retirement.
            Note("held_uncertain_attach", ticket_);
            if (code) desktop_.AbortSession();
            step_ = Step::Code;
        } else {
            Refuse(code ? "refused_code_attach" : "refused_attach", ticket_);
            if (code) {
                desktop_.AbortSession();
                step_ = Step::Code;
            } else {
                end("closed");
            }
        }
        return false;
    }
    case Step::Consent:
        if (desktop_.Drained()) {
            end("consent_closed");
            return false;
        }
        if (desktop_.ControllerPhase() == Phase::Active && desktop_.Stage() == RtxPairingStage::Consent &&
            desktop_.Protected() && confirmedAt_) {
            if (worker_.ready(worker_.context, session_.privacy, now)) {
                if (desktop_.BeginSwap(now)) Note("consent_retiring", session_.service);
            } else if (now < confirmedAt_ || now - confirmedAt_ >= CodeReadyLimitMs) {
                Refuse("refused_code_not_ready", session_.service);
                desktop_.AbortSession();
            }
        }
        if (desktop_.AwaitingCode()) {
            if (RequestTicket(now)) {
                step_ = Step::CodeRequested;
                Note("code_request", ticket_, session_.routes.heads);
            } else {
                Refuse("refused_neutral_busy", session_.service);
                desktop_.AbortSession();
                step_ = Step::Code;
            }
        }
        return obstructed;
    case Step::Code:
        if (desktop_.Drained()) {
            end("capture_reopened");
            return false;
        }
        return obstructed;
    case Step::Idle:
        break;
    }
    return false;
}

#endif
} // namespace brook
