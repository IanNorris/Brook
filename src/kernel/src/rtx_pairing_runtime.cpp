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
    ops.worker.start = [](void* self, const RtxPairingStartupProof& proof, uint64_t guard, bool persistent) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        if (!guard || guard != r.session_.privacy || !(proof == r.Proof())) return false;
        r.confirmedAt_ = r.port_.clock();
        r.Note("worker_start", r.session_.service, guard);
        const bool started = r.worker_.start(r.worker_.context, proof, guard, r.session_.request, persistent);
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
    ops.refresh = [](void* self, RtxPairingRaster& raster, uint64_t guard) {
        auto& r = *static_cast<RtxPairingRuntime*>(self);
        return guard && guard == r.session_.privacy && r.capture_.Holds(guard, true) && r.worker_.refresh &&
               r.worker_.refresh(r.worker_.context, guard, raster);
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
    if (closingStaleCode_ || CodeListenerClosed()) {
        if (!retry_ && now != ~uint64_t{0}) retry_ = now + 1;
        return true;
    }
    const int queued = Queue(RtxPairingRequest::Pair, now);
    if (queued) Refuse("refused_busy", uint64_t(-queued));
    return true;
}

int RtxPairingRuntime::Queue(RtxPairingRequest request, uint64_t now)
{
    if (request == RtxPairingRequest::None || uint8_t(request) > uint8_t(RtxPairingRequest::Disable)) return -22;
    // Only Pair owns a protected display prompt.
    if (request != RtxPairingRequest::Pair) return -95;
    if (now == ~uint64_t{0}) return -22;
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&pending_, &expected, now + 1, false,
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

bool RtxPairingRuntime::RequestTicket(uint64_t now, bool keepDeadline)
{
    uint64_t epoch = 0;
    if (desktop_.Protected() || !capture_.TryStamp(epoch) || now > ~uint64_t{0} - TicketLimitMs) return false;
    authority_ = {session_.service, epoch, false};
    ticket_ = neutral_.Begin(session_.owner, session_.display, session_.routes, authority_, now);
    if (!keepDeadline) {
        until_ = now + TicketLimitMs;
        retickets_ = frontWaits_ = 0;
        lastFronts_ = 0;
    }
    return ticket_ != 0;
}

void RtxPairingRuntime::DropTicket()
{
    // An unconsumed ticket would hold ordinary presents and refuse the next
    // request (refused_neutral_busy) until its lifetime ran out.
    if (ticket_) (void)neutral_.Abandon(ticket_, authority_);
}

RtxPairingRuntime::AttachFailure RtxPairingRuntime::NoteAttach(AttachFailure failure, const char* what,
                                                               uint64_t a, uint64_t b)
{
    lastAttach_ = failure;
    if (what) Note(what, a, b);
    return failure;
}

uint32_t RtxPairingRuntime::FrontState() const
{
    if (!port_.frontState) return 0xffffffffu;
    const RtxNeutralFrame marks[2]{neutral_.Frame(0), neutral_.Frame(1)};
    return port_.frontState(port_.context, marks, session_.routes.heads);
}

void RtxPairingRuntime::NoteWait(bool sampled, const RtxPairingRuntimeOutputs& outputs, uint64_t now) const
{
    // Self-explaining neutral wait: which Ready() sub-condition failed, what
    // the renderer submitted and which heads accepted or latched it.
    const auto why = neutral_.Why(ticket_, session_.owner, session_.display, session_.routes, authority_, now);
    Note("wait_neutral_why_phase", uint64_t(why), neutral_.PhaseCode());
    Note("wait_neutral_submits_rejected", neutral_.Submits(), neutral_.Rejected());
    Note("wait_neutral_accepted_heads", neutral_.LastAccepted(), session_.routes.heads);
    Note("wait_neutral_age_retickets", now - neutral_.Start(), retickets_);
    Note("wait_sampled_checked", sampled, sampled && outputs.checked);
    // Front codes only mean something once a frame was accepted (Copying or
    // later); 0xfff = no neutral frame submitted for this ticket.
    const uint32_t fronts = lastFronts_ ? lastFronts_ : neutral_.PhaseCode() >= 2 ? FrontState() : 0xfffu;
    Note("wait_fronts_waits", fronts, frontWaits_);
    uint64_t stamp = 0;
    const bool open = capture_.TryStamp(stamp);
    Note("wait_capture_open_epoch", open, open ? stamp : capture_.Epoch());
    Note("wait_capture_authority", authority_.captureEpoch, authority_.service);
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
        Note("neutral_busy_phase_age", neutral_.PhaseCode(), now - neutral_.Start());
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

RtxPairingRuntime::AttachFailure RtxPairingRuntime::Attach(const RtxPairingRuntimeOutputs& outputs, uint64_t now)
{
    using F = AttachFailure;
    RtxPairingDesktopLayout layout{};
    uint64_t epoch = 0;
    const auto failure = Layout(outputs, layout);
    if (failure != LayoutFailure::None) {
        NoteGeometry(outputs, failure);
        return NoteAttach(F::Geometry, nullptr);
    }
    // Every refusal below names the failed check and its values.
    if (desktop_.Protected()) return NoteAttach(F::Protected, "attach_protected", ticket_);
    if (!capture_.TryStamp(epoch))
        return NoteAttach(F::CaptureBusy, "attach_capture_busy", capture_.Epoch(), authority_.captureEpoch);
    if (epoch != authority_.captureEpoch)
        return NoteAttach(F::CaptureEpoch, "attach_capture_epoch", epoch, authority_.captureEpoch);
    if (!port_.current(port_.context, session_.owner, session_.display))
        return NoteAttach(F::NotCurrent, "attach_not_current", session_.owner, session_.display);
    const auto proof = desktop_.PreAttachProof();
    const auto mine = Proof();
    if (!(proof == mine)) {
        Note("attach_proof_service", proof.serviceGeneration, mine.serviceGeneration);
        Note("attach_proof_display", proof.displayGeneration, mine.displayGeneration);
        Note("attach_proof_privacy", proof.privacyGeneration, mine.privacyGeneration);
        Note("attach_proof_heads", proof.heads, mine.heads);
        return NoteAttach(F::ProofMismatch, "attach_proof_epoch", capture_.Epoch(), session_.privacy);
    }
    if (proof.serviceGeneration != authority_.service)
        return NoteAttach(F::ServiceMismatch, "attach_service", proof.serviceGeneration, authority_.service);
    const auto routes = session_.routes;
    const uint64_t readyAt = port_.clock();
    if (!neutral_.Ready(ticket_, session_.owner, session_.display, routes, authority_, readyAt)) {
        const auto why = neutral_.Why(ticket_, session_.owner, session_.display, routes, authority_, readyAt);
        return NoteAttach(F::NeutralNotReady, "attach_neutral_why", uint64_t(why), neutral_.PhaseCode());
    }
    // Ready means both heads accepted the neutral frame; LOADV may not have
    // latched it yet on real vblank. Probe the exact fronts with a commit
    // that never fires the attachment, so waiting stages nothing and leaves
    // the ticket unspent (the inert fixture retried the same way).
    {
        const RtxNeutralFrame marks[2]{neutral_.Frame(0), neutral_.Frame(1)};
        bool latched = false;
        auto probe = [&latched] {
            latched = true;
            return false;
        };
        (void)Fronts(marks, routes.heads, probe);
        if (!latched) {
            lastFronts_ = FrontState();
            ++frontWaits_;
            return NoteAttach(F::FrontsNotLatched, nullptr);
        }
    }
    if (!desktop_.PrepareInert(layout, proof))
        return NoteAttach(F::Prepare, "attach_prepare", uint64_t(layout.stage), proof.heads);
    const bool code = layout.stage == RtxPairingStage::Code;
    // The code generation opens and is painted outside the presentation
    // lock. Until a head is sealed, any refusal below unwinds it.
    if (code && !desktop_.OpenCode(epoch)) {
        desktop_.AbortPrepared();
        return NoteAttach(F::OpenCode, "attach_open_code", epoch, session_.privacy);
    }
    struct Check {
        const RtxPairingRuntime* self;
        uint64_t earliest, expiry;
    } check{this, 0, 0};
    bool reached = false, captureMoved = false;
    const bool attached = neutral_.Consume(ticket_, session_.owner, session_.display, routes, authority_, port_.clock,
        [this](const RtxNeutralFrame (&marks)[2], uint32_t heads, auto& commit) {
            return Fronts(marks, heads, commit);
        },
        [&](uint64_t at, uint64_t expiry) {
            reached = true;
            if (code ? !capture_.Holds(session_.privacy, true) : !capture_.CanExport(epoch)) {
                captureMoved = true;
                return false;
            }
            check.earliest = at;
            check.expiry = expiry;
            return desktop_.CommitInert(proof, epoch, at, [](void* context) {
                const auto& c = *static_cast<const Check*>(context);
                const uint64_t current = c.self->port_.clock();
                return current >= c.earliest && current < c.expiry &&
                       c.self->port_.current(c.self->port_.context, c.self->session_.owner, c.self->session_.display);
            }, &check);
        });
    (void)now;
    if (attached) return NoteAttach(F::None, nullptr);
    desktop_.AbortPrepared();
    if (captureMoved) return NoteAttach(F::CaptureMoved, "attach_capture_moved", capture_.Epoch(), epoch);
    if (reached) return NoteAttach(F::CommitRefused, "attach_commit_refused", uint64_t(layout.stage), epoch);
    // The fronts changed between the probe and Consume (AUX busy, a flip),
    // or the ticket aged out in between. An unspent ticket on the consent
    // stage staged nothing that survives AbortPrepared.
    const uint64_t at = port_.clock();
    if (neutral_.Ready(ticket_, session_.owner, session_.display, routes, authority_, at)) {
        lastFronts_ = FrontState();
        return NoteAttach(F::FrontsRefused, "attach_fronts_refused", lastFronts_, uint64_t(layout.stage));
    }
    const auto why = neutral_.Why(ticket_, session_.owner, session_.display, routes, authority_, at);
    return NoteAttach(F::TicketSpent, "attach_ticket_spent", uint64_t(why), at - readyAt);
}

bool RtxPairingRuntime::CodeListenerClosed() const
{
    return (step_ == Step::CodeRequested || step_ == Step::Code) && worker_.listenerClosed &&
           worker_.listenerClosed(worker_.context, session_.privacy);
}

bool RtxPairingRuntime::Service(uint64_t now)
{
    RtxPairingRuntimeOutputs outputs{};
    const bool sampled = port_.sample && port_.sample(port_.context, outputs);
    if (step_ == Step::Idle) {
        const auto pending = __atomic_exchange_n(&pending_, uint64_t{0}, __ATOMIC_ACQ_REL);
        const auto retry = retry_;
        retry_ = 0;
        const auto request = retry && now >= retry - 1 && now - (retry - 1) <= RequestLimitMs ? retry : pending;
        if (!request) return false;
        const uint64_t at = request - 1;
        if (now < at || now - at > RequestLimitMs) Refuse("refused_stale_request");
        else if (!desktop_.Drained() || desktop_.Protected()) Refuse("refused_busy");
        else if (!sampled) Refuse("refused_unsupported_output");
        else (void)Begin(outputs, now);
        return false;
    }
    if (__atomic_exchange_n(&pending_, uint64_t{0}, __ATOMIC_ACQ_REL)) Refuse("refused_busy");
    {
        // Diagnostics: when the panel was proven visible, and keys it ignored.
        const bool shown = desktop_.Shown() && desktop_.Protected();
        if (shown && !shownSeen_) Note("panel_shown", uint64_t(desktop_.Stage()), ticket_);
        shownSeen_ = shown;
        const uint32_t unshown = desktop_.KeysUnshown(), off = desktop_.KeysOffPrompt();
        if (unshown != keysUnshownSeen_ || off != keysOffSeen_)
            Note("seat_key_ignored_unshown_offprompt", unshown, off);
        keysUnshownSeen_ = unshown;
        keysOffSeen_ = off;
    }

    const bool current = port_.current(port_.context, session_.owner, session_.display);
    const bool moved = sampled && (outputs.heads != session_.routes.heads ||
                                   (outputs.checked && !(outputs.routes == session_.routes)));
    const bool obstructed = !current || moved;
    if (obstructed) retry_ = 0;
    if (!closingStaleCode_ && CodeListenerClosed()) {
        closingStaleCode_ = true;
        DropTicket();
        desktop_.AbortSession();
        step_ = Step::Code;
        Note("code_listener_closed", session_.service);
    }
    const auto end = [&](const char* what) {
        Note(what, session_.service, ticket_);
        DropTicket();
        Unpublish();
        session_ = {};
        step_ = Step::Idle;
        closingStaleCode_ = false;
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
            if (!obstructed) NoteWait(sampled, outputs, now);
            Refuse(obstructed ? "refused_display_changed" : "refused_stale_or_unready", ticket_);
            DropTicket();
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
        if (!sampled || !outputs.checked) return false;
        if (!neutral_.Ready(ticket_, session_.owner, session_.display, session_.routes, authority_, now)) {
            // A ticket that aged out (its lifetime is shorter than this
            // wait) or was abandoned gets a fresh one under the same deadline.
            if (!neutral_.Ticket(session_.owner, session_.display, authority_, now) && !desktop_.Protected()) {
                if (RequestTicket(now, true)) {
                    ++retickets_;
                    Note("neutral_reticket", ticket_, retickets_);
                }
            }
            return false;
        }
        const auto failure = Attach(outputs, now);
        const bool retry = failure == AttachFailure::FrontsNotLatched ||
                           (!code && failure == AttachFailure::FrontsRefused);
        if (failure == AttachFailure::None) {
            step_ = code ? Step::Code : Step::Consent;
            Note(code ? "code_protected" : "consent_protected", ticket_, session_.routes.heads);
        } else if (retry && !desktop_.Protected()) {
            // Accepted but not latched on both heads yet: wait for LOADV
            // until the deadline. Logged once per ticket wait.
            if (frontWaits_ == 1) Note("attach_wait_fronts", lastFronts_, ticket_);
        } else if (desktop_.Protected()) {
            // Fail closed: capture stays denied until clean retirement.
            Note("held_uncertain_attach", ticket_);
            if (code) desktop_.AbortSession();
            step_ = Step::Code;
        } else {
            Refuse(code ? "refused_code_attach" : "refused_attach", ticket_);
            DropTicket();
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
            } else if (worker_.dormant && worker_.dormant(worker_.context, session_.privacy)) {
                Refuse("refused_existing_pairing", session_.service);
                desktop_.AbortSession();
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
