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
settings. Keep Dell defaults
and storage barriers as shipped. Treat key files, root-device selection and
other trust or recovery configuration as separate from experiments. Audit
the actual set manifests and marker values as each consumer migrates.

**Persistence and trust.** The ESP holds two bounded, versioned
`FEATURES.CFG` records with generation, target ESP GUID, typed overrides and
an Ed25519 signature in a separate domain. Update the older record through the
existing boot-stick gate and authenticated update flow, flush it and read it
back. Keep the previous valid record after an interrupted write. Reset
publishes an empty override record with a new generation. The loader reads
both records from its own ESP and passes bounded bytes with the boot handoff.
The kernel verifies with the boot payload's configured public key before any
consumer applies them. Unknown or malformed newest records fall back to the
last valid compatible record. Restoring a whole older ESP is outside the
generation guarantee.

**Control and recovery.** Bridge `features list` is an inspection verb.
Authenticated `features set|reset` submits a target-bound signed change,
using the existing operator signer on the host. The private key stays there.
Mission Control and the Build popup use the same change request and receipt.
The popup shows pending approval and changes that require a restart. The
popup may request a signature from the operator's signing service. It cannot
sign or write the ESP by itself. Safe mode is a one-boot loader choice that
uses the selected image defaults. Automatic trial fallback to PREV also
ignores saved overrides, so a bad flag follows neither Keep nor Revert into
automatic recovery. A rejected setting logs its key and reason, reports its
effective default, and leaves the on-disk request available for correction.

**Landing order.** Start from main with the shared registry and checked
decoder. Then add boot handoff, signed storage and safe boot, and migrate the
boot consumers before adding runtime setters. Finish with the authenticated
write flow, local Build popup and Mission Control views. Integrate ready
branches periodically and test exact i29pb16 defaults, a changed flag across
reboot, live apply and rollback, wrong token/ESP, invalid and torn records,
safe mode and trial fallback in QEMU before physical acceptance.
