# Feature toggles for integrated Brook builds

Ship one kernel and initrd per distribution policy. A typed registry declares
the key, description, platform scope, default and apply phase for each
experiment. The registry is shared by boot code, the bridge and the Build
popup. Registry entries own validation and admission. Boot entries are
latched before their subsystem starts. Runtime entries require a live apply
hook with readback and a defined failure state. The UI reports the saved
value, the effective value and any rejection or restart requirement.

**Compatibility and defaults.** Map the current experiment markers to these
entries during integration. Keep marker-only images bootable, with markers
acting as image defaults during transition. BAR1 mode is one boot enum
(`legacy`, `strict`, `pool`, `aperture`) with a bounded pool program list
and max BO size. GPU page size is one enum. Group settings whose admission
must be atomic. The confirmed RTX baseline is i29pb16, including its 186 MiB
pool with `bg3` and a 16384 KiB cap, ordinary 4 KiB GPU mappings, completion
MSI and GART L2 off, 16 MiB ext2 write-behind and the existing Glass/perf
settings. Keep Dell defaults and storage barriers as shipped. Treat key files, root-device selection and
other trust or recovery configuration as separate from experiments. Audit
the actual set manifests and marker values as each consumer migrates.

**Persistence and trust.** Keep known-good and proposed values on the ESP,
with a separate two-copy lifecycle journal. The local desktop broker can
commit a typed request after a physical confirmation in the Build popup.
The broker supplies the local actor, timestamp and ESP identity. It needs
no host connection. Local and remote record formats and write lanes are
distinct. Remote bridge requests require an authenticated operator and an
ESP-bound Ed25519 signature. Match the exact selected record digest in the
lifecycle journal and verify remote signatures against the boot payload's
configured public key. Flush and read back before publishing a change.
The writer must enforce the local-only lane, including when another boot
update is armed. The existing generic RTX write window is device-scoped,
so it cannot provide this separation by itself. Image defaults and the
boot-set update and PREV trust chain keep their existing trust policy.
Safe mode bypasses the local and remote overrides.

**Provisional boots.** Before applying a proposed generation, durably record
its one attempt and boot identity. An unconsumed proposal may boot once.
A boot interrupted before the durable attempt may retry because it never
applied the proposal. Keep the generation only when that same boot reaches
120 seconds of monotonic uptime, the desktop has reported readiness and
all requested boot flags passed admission. Until then, crash, hang or restart
leaves the next normal boot on the prior known-good generation. Safe mode
and automatic PREV fallback use the image defaults. A recovered boot records
the abandoned proposal as reverted. Reset and undo create new generations
and use the same admission and trial rules for boot changes.

**Operator controls and history.** Ian can change values and undo a change
in Features in the Build popup. A kernel-mediated confirmation is tied to
the exact settings preview and accepts physical input. The broker writes
only feature records and the lifecycle journal. The bridge's input
injection and generic update paths cannot approve local changes.
Bridge `features list|set|reset`, the popup and Mission Control share
generation receipts. Runtime changes apply live through
the subsystem hook and undo reapplies the prior value. For a confirmed
local runtime edit, the driver checks the value shown in the preview and
prepares the policy change before the private writer commits the record.
The ESP writer preserves the prior journal copy and publishes the
runtime-only generation directly as kept. The driver applies the change
after readback. F2 recalls the previous live value during the session and
confirming it saves a new generation. After restart the latest kept value
is restored. The archive distinguishes a directly kept generation from a
healthy provisional boot. The signed bridge compares the complete request
with the current saved values. It applies a runtime-only delta in one
transaction. Resetting a runtime override restores the image policy, including
any corresponding built-in marker. If any boot value changes, the entire
request is staged for a provisional boot. The history shows who
changed each value, when, and whether it is pending, kept or reverted.
Record current and previous values along with admission refusals and pending
restart state. Brook records Keep and Revert, along with the original
request origin, actor, time, changed keys and before/after values.

The current trial remains in the two-copy boot journal. Before staging a new
proposal, the private writer archives the terminal Keep or Revert in
`FEATHIST.BIN`. Each entry holds the decision and the exact digest-bound
before and proposed records when available. The archive is outside boot
selection. A failed archive write leaves the current trial journal intact.
The next staging attempt can repair a torn final entry while preserving the
earlier entries. A revision already archived can be staged past without
duplicating its history.

Use `scripts/brook_features.py --session SESSION history --limit 20` to
read archived generations newest first. `--before` takes the previous
response's `next_before` cursor. The authenticated bridge reads one
complete entry per request. A corrupt entry is reported at its index so
the caller can continue to older entries. An unavailable before or
proposed record is distinct from an image-default value. Signed records
are revalidated before their actor, timestamp and changes are reported.
The current trial remains available through `features list`. In the Build
popup, Feature history opens the latest archived trial. Older and Newer
move through the archive, and reads run outside the compositor. Pair the
kernel with a Clearwater shell built for the same wire protocol.

**Landing order.** Start from main with the shared registry and checked
decoder. Then add boot handoff, signed storage and safe boot, and migrate the
boot consumers before adding runtime setters. Finish with the authenticated
write flow, local Build popup and Mission Control views. Integrate ready
branches periodically and test exact i29pb16 defaults, a changed flag across
reboot, live apply and rollback, wrong token/ESP, invalid and torn records,
safe mode and trial fallback in QEMU before physical acceptance.

## Operator commands

Use a connected, boot-pinned v3 bridge session. List reads the selected
boot values, admission and the latest proposal. A set signs a complete
settings snapshot, including existing overrides for keys it does not edit.
Reset without names stages image defaults. Reset with names removes only
those overrides. The host signs with the existing RTX update key. A
successful request reports the requested generation, the boot ESP identity,
the SHA-256 confirmed by the guest, and whether a reboot is required.

```sh
python3 scripts/brook_features.py --session "$SESSION" list
python3 scripts/brook_features.py --session "$SESSION" set ext2-writeback-mib=0 \
  --update-key "$UPDATE_KEY" --actor ian --output build/feature-stage-1
python3 scripts/brook_features.py --session "$SESSION" reset ext2-writeback-mib \
  --update-key "$UPDATE_KEY" --actor ian --output build/feature-stage-2
```

The receipt preserves the original guest job identity. If delivery is
uncertain, use that ID to inspect the job and read feature status before
submitting another change. A pending or running trial blocks another edit.

## Reusing settings on an older image

A journal-aware kernel with compatibility support applies the settings it
recognizes from an already-kept record. The entire record still has to match
the journal's digest and pass the same version, ESP identity, and integrity
checks. A malformed recognized value invalidates the record. A provisional
record containing unrecognized settings cannot be applied or kept. The
regular next-boot reversion restores the preceding kept record. Edits are
disabled while a kept record is only partially understood, so a routine
toggle or signed reset does not erase settings from a newer image.

Legacy readers reject a record that names an absent feature. Before
switching to such an image, use its feature registry to identify the absent
keys and out-of-range values. While still running the image that understands
the saved record, use the signed reset command above with those names
(for example, `reset nv-drm-sysmem-userd` before going from int30uus to
int30ufr), or replace incompatible values with ones both images accept.
Reboot that same image if the request is provisional. Verify the new generation is both the
known-good and selected record before switching. Keep a copy of the feature
status if you will want to restore the removed settings later. This works
when the older image is booted as the journal-bearing root or active catalog
entry. A PREV or inactive catalog boot uses its image defaults by design.
