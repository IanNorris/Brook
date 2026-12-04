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

The only package changed in this precursor is `brook-vulkan-compositor`.
There is no shell wire or kernel ABI change. The renderer host/model proofs
do not measure hardware scanout.
