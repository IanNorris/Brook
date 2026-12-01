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

**Persistence and trust.** Keep the known-good and proposed signed
`FEATURES.CFG` generations on the ESP, with a separate two-copy lifecycle
journal. Each signed record binds the ESP GUID, generation, actor ID, request
time and typed values. Write through the existing boot-stick gate, flush and
read back before publishing the journal update. The kernel uses the public
key from the selected boot payload and verifies the exact record digest
named by the journal. Invalid, torn or conflicting metadata never admits a
proposal. Restoring an entire older ESP is outside the generation guarantee.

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
in Features in the Build popup. The operator's signing service authenticates
the request and signs the typed change without giving the shell a private
key or ESP write access. Bridge `features list|set|reset`, the popup and
Mission Control share generation receipts. Runtime changes apply live through
the subsystem hook and undo reapplies the prior value. The history shows who
changed each value, when, and whether it is pending, kept or reverted.
Record current and previous values along with admission refusals and pending
restart state. Keep and Revert lifecycle receipts are recorded by Brook,
while the signed request supplies the original actor and timestamp.

**Landing order.** Start from main with the shared registry and checked
decoder. Then add boot handoff, signed storage and safe boot, and migrate the
boot consumers before adding runtime setters. Finish with the authenticated
write flow, local Build popup and Mission Control views. Integrate ready
branches periodically and test exact i29pb16 defaults, a changed flag across
reboot, live apply and rollback, wrong token/ESP, invalid and torn records,
safe mode and trial fallback in QEMU before physical acceptance.
