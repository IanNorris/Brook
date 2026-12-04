# NVIDIA Glass renderer policy readback

The renderer samples blur and latch-ready at its existing frame-loop reread
boundary. The signed boot selections, image defaults and existing transient
debug files keep their precedence. Settings and `bridge features list`
retain their reboot controls.

A change to requested blur invalidates the previous matching handoff.
The renderer owes a full normal composition and discards the regional
baseline for that frame. It defers fullscreen copy for that one replacement.
A failed submission, rejected handoff or successful partial frame cannot
clear the obligation. Effective backdrop capability changes also need a full
frame. Accepting an opaque frame during a requested On state clears the
repaint obligation without creating a matching receipt, so an unavailable
atlas does not keep forcing full idle draws.

The owning renderer publishes a local `glass_policy` diagnostic in
`/tmp/brook-desktop-stats.json`. A null
`blur_matching_full_handoff_ns` means there is no matching handoff on the
current blur revision. On needs acknowledged backdrop capability, an actual
blur shader draw and a completed full frame accepted by the kernel.
Off needs a successful zero-capability reply and a completed full frame
without blur. The diagnostic includes renderer PID and monotonic timestamp.
A saved file alone cannot establish that its publisher still owns the display.
`latch_selected` reports the branch the owning renderer selected on its next
poll, without inferring that a producer buffer was waiting.

## Remaining persistent Live contract

The existing runtime save transaction commits a kept journal generation before
synchronous kernel policy setters. A renderer can remain absent, reject the
atlas or fail scanout after that point. The current handoff can queue a frame
before an actual flip, and the nonregional path may return success after only
part of the expected desktop has presented. Treat local handoff evidence as
pending for any persistent Live change.

A later coordinated pair needs a typed request revision stored separately from
the last good setting, the authenticated renderer incarnation, the current
display generation and stronger proof for each affected head. Callers must see
Pending until the exact renderer confirms the requested generation and the
kernel observes the required flip(s). A replaced renderer or display generation
invalidates that confirmation. A failed journal write must retain the prior
saved setting and publish a rollback request with its own revision. A complete
rollback is reported only after the owning renderer acknowledges it. Preserve
an unrelated provisional boot and the diagnostic marker route throughout.

The initial renderer-only checkpoint changed `brook-vulkan-compositor`.
The owner-bound follow-up below adds kernel handoff operations and retains
the Clearwater shell wire. Host fixtures model hardware scanout.

## Owner-bound transient check

The paired kernel and VKRENDER negotiate through handoff operations 70–72.
An old renderer leaves the typed status unarmed. A renderer on an old kernel
keeps sampling the existing marker and boot inputs. Operations 70–72 leave
the supervisor readiness wire and the direct-scanout range available.

The authenticated `bridge hardware nv-aux glass-policy` commands accept
`status`, `blur on`, `blur off`, `latch on`, `latch off` and `restore`. One
request owns its owner incarnation, display generation, affected head mask and
monotonic revision until restore completes. `observed` means the requested
transient action was proven. It stays exclusive. Issue `restore` before
beginning another comparison. This restores the renderer selection captured
when the request began, with a separate revision and the same proof
requirements. The existing marker files remain available outside a typed
override. The selected knob uses the typed value until restore or owner/display
loss. A valid restore baseline stays selected for that owner and display.

Latch acknowledgment is sent only after the renderer evaluates its actual
latch branch for a retained offer. A quiet desktop may remain pending. Blur
requires a fresh full normal composition tagged with that revision. The
kernel checks owner, display, affected heads, requested capability and
shader result before letting the CE copy carry the tag. Each output counts
only when its tagged slot is the confirmed front after a real LOADV. A
partial repair, queue acceptance, stalled head or stale revision gives no
positive proof. Owner/display loss clears the override and leaves a failed
result. Timeout starts a checked restore. An unavailable original effect or
changed head set can leave that restore failed.

The typed comparison never opens the ESP, changes Settings badges, or
modifies an unrelated provisional boot. It requires matched sources and a
paired real NVIDIA fixture to validate the physical LOADV path.

## Durable publication requirement

Settings already confirms local edits before a worker runs, and remote edits
already enter through signature validation. Both can retain those authority
boundaries and stage an immutable RAM request with the expected journal
revision while the renderer runs. Distinguish renderer proof from durable
commit. Reserve the exact observed transaction until an authorized durable
commit or checked restore. Refuse if the journal revision or a provisional
boot changes.

Current `FeatureFatJournal::StageVerified` writes a kept journal before
reporting readback. A failed flush or verification can leave a decodable
newer kept record on disk. Revalidating the renderer before that write
does not exclude concurrent detach or geometry changes; revalidating after
would be too late for a record the loader can already select. A durable Live
badge needs a publication protocol that preserves the previous boot-selectable
record across write/flush/readback refusal, and explicitly orders journal
publication against owner/display revocation. Renderer observation and
rollback are implemented separately here so that storage fault tests can
exercise that boundary before persistent controls are exposed.
