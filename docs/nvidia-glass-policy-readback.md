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

## Acknowledged keep backend

The separate keep operation accepts one explicit blur or latch bool on an
active boot with no provisional feature trial. Local desktop requests use
`BROOK_FEATURE_GLASS_KEEP_REQUEST` and the existing visible local-keyboard
confirmation. Poll `BROOK_FEATURE_GLASS_KEEP_RESULT` with that confirmation
token to receive the transaction ID after admission. Pending confirmation
and rejection return the ordinary result errors. The generic
`BROOK_FEATURE_RESULT` retains its original status behavior.

Remote callers supply a signed, ESP-bound record to
`HWRTXUP.ELF --glass-keep SIGNED_RECORD`. The kernel verifies the signature,
admits only the selected Glass change and returns the ID on the new ioctl.
The tool reports `HWRTXUP_GLASS_KEEP_QUEUED id=N` on admission. The legacy
ioctl's success value remains zero. Generic feature edits and ordinary remote
staging retain their existing reboot semantics.

IDs are allocated at successful admission, are scoped to one boot, and
differ even when an unpublished attempt is retried with the same selector
generation. A refused admission preserves the retained receipt. Use the
original guest boot identity when polling through the bridge.

Staging flushes and verifies the new record in the inactive lane. The old
selector and known-good record remain boot-selectable. The worker reserves
one renderer revision and lets the renderer acknowledge outside the storage
locks. Before publishing the selector it verifies the exact journal copies
and referenced record hashes. It then checks the registered owner, display
generation, active presentation lease and stable affected heads, including
current backdrop capability and tagged LOADV for blur. The owner read under
the stable display snapshot is the authorization point. Display locks are
released before the selector write.

Use `BROOK_FEATURE_GLASS_KEEP_LOOKUP` or the authenticated
`bridge hardware nv-aux glass-policy durable-status ID` to check a specific
transaction. A superseded ID returns ESTALE. The typed lookup with ID zero
and the bridge status without an ID show the latest transaction for
diagnostics. The old desktop status op remains a latest-only view.

`pending` covers staging through verified publication. `kept` confirms the
desired boot value was stored. The separate current application proof becomes
unavailable after owner loss, lease expiry, a new transaction, route reset or
an untagged frame replacing the proved front. A detach after authorization
leaves the authorized durable keep eligible to finish. A replacement renderer
does not inherit the saved override during the same boot.

A matched renderer can carry blur proof across an ordinary full frame
without forcing a redraw. The initial request and restore still require
actual matching LOADV on every affected head. Once observed, subsequent
full frames may carry the same proof if the request, owner, display,
head set and material and presentation incarnation still match. The
kernel stores the witness on each queued buffer. Two heads may show
different confirmed frames under the same policy. An armed replacement
without matching proof makes that head uncertain until the front can
be confirmed. A software write directly into the scanning slot also
clears its proof.

A full wrapper can carry the normal damage serial for the next frame's
repair. The negotiated versioned partial wrapper can continue that same
repair chain. For each touched head the kernel checks the exact previous
serial, originating renderer, display, PRIME object and stride, request
and material revision, and head route. It stamps the destination only
after a successful CE copy and selection for scanout. Accepted regional
serials describe repair ancestry. Only a tagged physical front establishes
current application.

A completed partial with On selected can carry proof when the atlas drew
every applicable tile without falling back. Damage outside those tiles
need not contain a blur draw. Off requires the actual completed draw to
omit backdrop blur. An unchanged head can carry its repair serial forward
while keeping its physically confirmed front. A mismatched predecessor,
an unproven copy or an ordinary untagged overwrite cannot carry proof.
A lost lineage can await a naturally complete replacement. The renderer
does not schedule an extra full frame to preserve the badge. Partial
continuation cannot establish initial or restore proof. Older renderer
and kernel pairs retain their existing full-frame handoff behavior.

A definite prepublication failure preserves the previous kept journal and
tries to restore the previous effective selection. `restored` requires
renderer proof for a fresh restore revision. `unpublished` confirms only
the storage outcome. `conflict` identifies a changed selector and does not
certify a renderer rollback.

A failed write acknowledgment, flush or readback can leave either selector
boot-selectable. `unknown` keeps the proposal identity and blocks another
feature publication. The unlocked local desktop can issue
`BROOK_FEATURE_GLASS_KEEP_RECONCILE` with the ID, or an authenticated bridge
can issue `glass-policy durable-reconcile ID`. Both require the exact
nonzero unknown ID while the boot-stick lock is held. The operation attempts
a fresh flush and readback of both selectors and their selected record.
An exact authenticated old or new result resolves the outcome. Other
evidence leaves it unknown. The boot loader uses its existing selector
format and recovery rules if a reboot happens first.

Settings retains the Reboot controls by default. For the guarded trial,
launch the matching Settings package with `BROOK_SETTINGS_GLASS_KEEP=1`.
It exposes **Apply live (trial)** only on rows that advertise the durable
Glass capability and when the typed lookup is available. **Apply after
reboot** and **Reset** remain available. Refusing or cancelling the trial
does not stage a reboot change.

After the local confirmation, Settings polls the exact transaction ID once
per second while the Features page is visible. It shows the saved boot
outcome separately from current proof. If a newer operation supersedes the
ID, Settings marks the old result as superseded. The **Check saved change**
action checks the exact visible Unknown ID on a worker thread. A new
Settings window can discover the retained Unknown result and then read it
by ID before offering the check.

Stable ongoing blur proof and enabling this control for ordinary launches
remain separate. Verify the paired renderer on NVIDIA with two lit heads,
normal full and regional frames after admission, a renderer or display
replacement, and a competing publication during confirmation.
