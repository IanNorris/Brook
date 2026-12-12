# Generic Dell boot formats

The generic Dell EFI target verifies signed pairs, with a checked read-only data mount in normal boot. This is a development path. The trial journal needs disposable boot acceptance, and writable operation is separate.

## Local configuration

The generic loader reads one `BROOK.CFG` in the root directory of its boot ESP. Use printable ASCII and LF or CRLF. The first non-comment line must be `version=1`. Space around keys and values is ignored. Blank lines and whole-line `#` comments are accepted. The file limit is 4,096 bytes, and each line is limited to 128 bytes. Errors report the filename with a one-based line for fixable syntax and value errors.

```ini
version=1

[volumes]
esp=partuuid:01234567-89ab-cdef-0123-456789abcdef
data=label:BRKDESKTOP

[slots]
confirmed=A

[boot]
scheduler=eevdf

[access]
none=partuuid=67b22f33-9b63-46f4-9b6c-8e2bdb19652f
removable=readonly
```

The `[volumes]` and `[slots]` sections are required exactly once. GUIDs are dashed and nonzero, with case-insensitive hex. The parser converts them to GPT on-disk byte order. `data` takes either a PARTUUID or a case-sensitive label up to 16 bytes. One partition cannot fill both roles. The later kernel resolver must check that the observed data selector identifies exactly one acceptable filesystem.

The slot file section maps fixed slots A and B. The inactive slot can appear as either `previous` or `trial`. A trial occupies the inactive slot, so staging it replaces any prior fallback in that slot. Trial eligibility is advisory. Absent or malformed configuration makes verified recovery the only candidate.

An optional `[operators]` section accepts up to two distinct nonzero Ed25519 public keys, each as `key=` followed by 64 hexadecimal digits. Zero explicitly configured keys means the generic bridge must stay off, without a listener or default-key fallback. The handoff preserves the exact explicit public keys for later kernel admission. These keys have no authority over release signatures.

Configure a matching kernel with `-DBROOK_GENERIC_INSTALL=ON` to exercise the generic bridge policy. This mode includes v3 without a compiled operator allowlist or outbound debug connection. A normal listener starts only with a validated boot policy, explicit operators and a nonzero strongly generated boot identity accepted by the epoch service. The enabled listener requires authenticated v3 for capabilities and commands and refuses local ingress. Use the relay with the host's v3 hardware transport and the enrolled operator credential. This tree's `Hardware.probe_v3` already uses authenticated `exchange_v3` with an unbound capability request and then pins the returned boot ID. The legacy `exchange` path, including `tools/vm_bridge/server.py`'s loopback VM guest commands, requires a v3-aware transport before it can exercise a generic image. No existing VM or physical profile is switched to this mode.

## Recovery diagnostics

Signed Recovery, including F5, can receive a separately tagged 72-byte operator-key record from a fully valid `BROOK.CFG` on the independently anchored boot ESP. It carries no scheduler, access or desktop-command policy. Missing, malformed or mismatched config and absent or unusable keys leave the bridge off. With keys and a usable early NIC, the kernel offers authenticated capabilities and boot-bound, cursor-based klog snapshots of up to 64 lines. It does not need a desktop, a mounted data volume, HWUPSYS or a completed checker. The normal command dispatcher is outside the recovery endpoint.

The kernel queues the listener and GOP log worker after scheduler and network setup and before dispatching a checker worker. The authenticated log endpoint becomes reachable once the signed boot profile has a working NIC and address. Images that omit early networking still show the local GOP log tail. The framebuffer and ring snapshots try admission and retry on a later tick when busy. A future generic repair bootstrap should dispatch its checker asynchronously after diagnostic setup and keep the GOP display owner in place until diagnostics are handed off.

The optional `[boot]` section accepts `scheduler=eevdf` or `scheduler=rr`. EEVDF is the default choice, subject to the later required-module admission path. An unknown key, duplicate section, malformed configuration or mismatched boot ESP selects signed recovery and produces no operator/scheduler-policy handoff.

The optional `[access]` section accepts `none`, `readonly` and `write` lists of space-separated `partuuid=<GUID>` entries. Each list can span multiple assignments within the section and holds up to eight distinct UUIDs. The strictest matching rule wins. An absent `write` list keeps unrestricted internal volumes writable. A present `write` list, including an empty `write=`, makes unlisted internal volumes read-only. The `removable` default and ceiling is `write`, `readonly` or `none`. Explicit `none` and `readonly` rules can further restrict individual removable volumes. The system ESP and data volumes remain writable on known transport, and listing either under `none` or `readonly` makes the config invalid. The parser checks known UUIDs, and the resolver must check a label-selected data partition after finding its UUID. Unknown transport grants no writes. Kernel admission must enforce the checked policy for mounts, raw devices and whole-disk aliases.

## Fixture EFI target

Configure the usual pinned UEFI toolchain with `-DBROOK_GENERIC_BOOT_PUBLIC_KEY=<64-digit-lowercase-hex-release-public-key>` and build `bootloader_generic_dell` to produce `BROOKGEN.efi`. The key is a generic build trust pin. Configure legacy compressed loaders separately. The generic target reads only the versioned section form of `BROOK.CFG` from its loaded ESP. The legacy loader retains its earlier flat configuration and boot policy. It reads each candidate's `PAIR.SIG`, `KERNEL.ELF` and `INITRD.IMG` from fixed directories `BROOK/SLOTS/A/`, `BROOK/SLOTS/B/` and `BROOK/RECOVERY/`.

The loader verifies confirmed, then previous when configured, followed by signed recovery. It may try the other slot after it has verified confirmed and durably reserved an explicit trial ID. F5 selects only the signed recovery directory. If all candidates fail, the loader halts with a signature failure message. Its binary excludes the legacy selectors, update catalog, raw kernel and optional unsigned initrd paths.

Before considering a normal slot, the loader resolves the actual Loaded Image handle's device path and partition Block I/O. This first Dell SATA profile requires a PCI root, a chain of one or more PCI nodes, directly attached SATA with LUN 0, and a single GPT partition node. The PCI I/O locator must consume exactly the controller path, and its reported device and function must match the final PCI node. The loader checks partition media bounds and matches the configured ESP PARTUUID to the loaded partition. Missing or malformed volumes and an unsupported or unanchored boot device select signed recovery. F5 selects signed recovery directly.

A successful normal boot advertises a 216-byte version-1 volume record at the end of the unchanged version-5 BootProtocol prefix. This record carries the loaded ESP identity and geometry and the normalized data selector. Its former write-list fields are reserved and must be zero. An 80-byte version-1 tail carries the scheduler choice and explicit operator public keys. A separate tag advertises the 400-byte version-1 access record, which carries the normalized lists, write-list presence and removable ceiling. The tag is required even when `[access]` is absent. Recovery carries none of these blocks. The kernel takes validated copies before reclaiming the handoff storage. The resolver must require the new access tag before authorizing generic writes and must confirm the real data partition, rejecting missing, duplicate or dirty candidates before mounting or authorizing writes. This intermediate build is for host fixtures only.

The independently tagged 56-byte version-1 storage record carries the PCI segment, bus, device and function, SATA physical port, and actual GPT ESP identity and geometry. A normal handoff also has to agree with the volume record. Verified recovery can receive this storage record when the loaded device is independently anchored, even when config is unusable. It receives no normal install policy. An unsupported transport or ambiguous path still permits verified recovery with no storage anchor. The record is descriptive. Kernel device matching and checked repair admission are separate steps.

The optional `BootTimingVerifiedKernel` tag adds a version-1, 40-byte trailing record to the version-5 handoff. It carries the SHA-256 from the accepted signed pair after checking the complete raw kernel ELF. Confirmed, trial, and Recovery boots carry the digest of the exact file selected. Refusing a trial before or during journal publication preserves the confirmed digest. Old loaders omit the tag. The kernel copies validated bytes during early boot and never substitutes a BootStick, catalog, manifest, or git digest.

Once v3 has a ready strong-random boot ID, a panic can append tag `0xA300000C` with a 52-byte value containing version 1, zero reserved bytes, the 16-byte boot ID and the 32-byte kernel digest. Panic reads the completed snapshot without waiting, allocates nothing, and skips the record if any input is missing or the packet has insufficient space. Earlier and keyless panics keep their existing format. The optical record only selects a candidate authenticated host receipt. Receipt ingestion and RTX raw digest attestation remain separate work.

## Signed pair manifest

`PAIR.SIG` is exactly 192 bytes. Its first 128 bytes are a fixed header and its final 64 bytes are an Ed25519 signature. Sign the ASCII domain `BROOK-SIGNED-BOOT-PAIR-V1` followed by one NUL and the exact header bytes. The verifier takes the release public key from its caller's trust pin. The complete verified manifest SHA-256 identifies the release pair.

| Offset | Type | Content |
| --- | --- | --- |
| 0 | 8 bytes | `BRKPAIR1` |
| 8 | Little-endian u32 | Role 1 for normal or 2 for recovery |
| 12 | Little-endian u32 | Flags, bit 0 for an LZ4 `BRKCMP01` initrd, all other bits zero |
| 16 | Little-endian u64 | Exact kernel bytes, 64 through 16 MiB |
| 24 | Little-endian u64 | Exact stored initrd bytes, 512 through 64 MiB raw or 129 bytes through 64 MiB compressed |
| 32 | 32 bytes | SHA-256 of the exact kernel file |
| 64 | 32 bytes | SHA-256 of the exact initrd file |
| 96 | 32 bytes | SHA-256 of canonical `INSTALL.INV` bytes for normal, zero for recovery |
| 128 | 64 bytes | Strict Ed25519 signature |

A normal manifest can move between slots A and B. Recovery has a separate signed role. The manifest carries no machine identity, writable partition, file path or key. The C++ verifier checks the signature before it exposes read lengths, then hashes the exact stored files. The fixed `INITRD.IMG` path can hold a raw image or a `BRKCMP01` initrd wrapper, as declared by the signed flag. The loader checks the kernel ELF with the existing validator. It verifies the compressed wrapper using the same generic release pin, then expands it with an allocation bound of 512 bytes through 64 MiB. It checks the raw or expanded initrd's minimal boot-sector marker before handoff. The legacy compressed-loader target uses its own configured pin.

The host library in `scripts/signed_boot_pair.py` verifies the signature, sets read bounds, checks exact payload hashes and compares the canonical inventory bytes. To prepare a compressed pair, produce the wrapper with `boot_compression.compress(..., high_compression=True)` (LZ4 HC level 12) and the release signer, then sign the exact stored files with `make_manifest(..., initrd_is_compressed=True)`. The installer checks the manifest signature and both stored payload hashes before expanding with that release pin. It must check the resulting FAT image without writes before disk selection or mutation. Canonical inventory construction and directory verification remain installer responsibilities. The inventory covers release-owned boot and data files, excluding the manifest/signature files and generated local config. The boot path does not rehash mutable user data.

The cross-language fixture uses the public deterministic seed with byte values 0 through 31. It is only for tests. Its signed vector was generated by the Python encoder and is checked by the C++ verifier using Monocypher. Neither library selects or stores a production signing key.

## Checked kernel volume snapshot

`src/shared/update/install_volume_resolver.h` maps a complete checked GPT
snapshot to the configured ESP, ext2 data role and effective volume modes.
Use the already-verified GPT usable bounds and one-based partition entries.
Inputs carry a boot-parent identity resolved independently from EFI
topology. The caller must match it to the pinned kernel parent. A copied
PARTUUID or matching extent is insufficient, even if the original disk
is absent. Trusted transport classification comes from the device/bus.
Unknown transport never makes a volume writable.

Data by PARTUUID still requires a verified ext2 probe. Data by label
compares filesystem labels case-sensitively across the snapshot, including
known labels from non-ext2 partitions. Any duplicate label or unprobed
candidate prevents a unique result. A known format with no selectable
label is represented with an empty label. Existing kernel mount admission
still validates the ext2 profile, not just the resolver's role classification.

Once resolved, a partition alias uses an offset relative to its validated
extent. A whole-disk alias uses an absolute disk offset. Both carry the
current generation and pinned parent, and every nonempty request must
fit in one known partition. GPT metadata and unallocated ranges are
outside the ordinary-volume API. Checked inventory reads happen before
resolution. The caller must serialize publication, topology changes and
submission, and discard old aliases when the generation changes. The
resolver computes eligibility. It does not install permissions, reserve
writes or submit I/O.

## Recovery storage admission model

`src/shared/update/install_recovery_storage.h` reuses the checked GPT
inventory, byte ranges and ESP parent anchor. Recovery can expose
eligible read-only spans when the data role is unresolved. A valid
config's deny rules and removable restrictions still apply to foreign
volumes. Raw whole-disk aliases never acquire write authority.

The model separates three write purposes. Config repair may use only
the independently anchored boot ESP. Checked data repair needs an
independent ext2 extent pin. If usable config uniquely selects data,
the repair pin must match it, even when the request was attended. With
missing or unusable config, a separate independently verified attended
selection can supply the data pin. Evidence export requires a pinned
removable partition that is outside either system role and allowed by
the applicable restrictions. Unknown transport never authorizes writes.

All three purposes also require an exact current partition alias, UUID
and byte interval from a trusted live lease, and a matching owner, lease
token and purpose. Loss of the lease or a change of topology invalidates
admission. No write purpose can override an unproved ESP anchor. The
caller must supply the current live lease and keep it, the pinned
device and topology generation stable through submission. The caller
must also enforce that the specific worker performs the intended
operation. The pure model neither installs a lease nor opens or
repairs a filesystem.

## Kernel storage gate integration

The generic block dispatcher is opt-in. Enable it before registering physical
block devices on a validated generic boot. If enablement fails, stop generic
storage setup. RAM-backed devices and legacy boots keep their existing dispatch.

The kernel inventory collector takes the registry epoch and uses
`DeviceGenericDiscoveryRead` to check the protective MBR, both GPT copies, and
the bounded filesystem role probes. Discovery accepts only a registered
physical descriptor and is available only while the policy is unresolved.
The collector obtains the independently matched EFI boot-parent descriptor
from the boot topology code and passes its `DeviceGenericParentIdentity` to
the resolver. It registers the exact checked partitions with
`GptRegisterCheckedPartition` before publishing the normal or Recovery
snapshot for that epoch. The checked GPT path currently supports 512-byte
logical sectors. Registration alone grants no partition access.

The dispatcher matches partition GUID, entry, byte extent, physical parent,
and generation. It normalizes each accepted operation once to the parent
driver. Mount creation uses the same snapshot and locks forced read-only
attributes. Recovery reads use ordinary block operations. Config repair,
checked data repair, and evidence export need the recovery-specific entry
point and a caller-owned purpose-tagged lease. The existing extent lease is
also required for data repair. The recovery worker must keep the lease live
through the driver call.

A physical topology change returns the dispatcher to unresolved. Before a
runtime republish or reuse of a drive slot, the boot/storage owner must drain
and retire affected mounted filesystems, cached pages, and mappings. Blocking
new raw I/O and mounts does not invalidate data already cached by VFS. Keep
live replacement disabled until that lifecycle is wired. The generic policy
also needs a matching hardware write-admission path where a driver starts
read-only. Legacy USB write windows and autonomous AHCI panic disk writes
remain unavailable in generic mode. The GOP and in-memory diagnostic paths
can operate independently.

### Initial SATA readiness

The generic kernel enables the dispatcher before block-device registration.
Only an unambiguous segment-0 AHCI controller and its single active ATA port
can match this boot path. Their PCI bus/device/function and port must equal
the EFI loaded-image SATA handoff. The fallback is an unresolved storage
policy, with RAM and Recovery diagnostics available. Legacy builds still
use their existing marker-driven AHCI initialization.

After early modules load, bootstrap checks the sole registered physical
disk, the protective MBR, both GPT headers and arrays, and filesystem role
signatures and extents. The initial normal path supports 512-byte logical
sectors, up to 16 KiB GPT entry arrays, and a data PARTUUID. It grants no access
if the registered physical inventory changes during discovery. Labels and
non-SATA disks need a complete multi-device inventory before publication.
Normal access honors the checked config and caps every admitted volume at
read-only. Recovery initially admits the exact read-only ESP. It must parse
its access config and verify repair ownership before admitting other
volumes or enabling any repair. Snapshot publication itself does not mount a filesystem.

The role probes identify the expected FAT and ext2 families. They do not
replace a filesystem consistency check. Driver write admission and safe
invalidation of cached mounts remain separate dependencies for a writable
installation.

### Checked normal /nix

Normal boot pins the selected read-only data alias and its SATA parent until
reboot. Other disks may register, but cannot get access through that frozen
snapshot or revoke the mounted store. The ext2 mount gate remains closed
until the tracked checker has finished. Recovery still only admits its
anchored read-only ESP at this stage.

The worker starts after network and authenticated bridge setup have been
queued. It checks the installer's classic ext2 format and runs the pinned
static `/boot/E2FSCK.ELF -f -n` through the private process-owned data view.
Only the registered child and its original thread group can read that view.
Its open, write, mapping and flush rules permit no disk mutations. The
checker can report a dirty volume, but only a reaped zero exit with all
descriptors closed and a clean matching superblock allows mounting. Timeout,
signal, I/O failure or a changed filesystem identity leaves the gate closed.
Output appears in the kernel log while the checker is running.

The worker creates the mount directory in the volatile capsule if needed,
then mounts the selected partition at `/nix` with fixed read-only, nosuid and
nodev restrictions. It validates the existing desktop profile layout and
retires a rejected mount. The pilot starts no desktop services from it and
does not bind the persistent home. The host fixtures verify admission and
refusal. A disposable generic boot still needs to verify the packaged checker,
normal mount and rejected-disk paths together.

### Checked writable data on normal boot

An admitted generic normal boot starts with the forced checker and a
checked read-only mount. The worker verifies the installed profile and
stages one fresh ext2 backing with its exact home object. It checks the
RAM home mountpoint, retires the temporary read-only attachment, then
writes, flushes and reads back the dirty marker before publishing both
`/nix` and `/data/home`. If setup is refused before retirement, the
desktop can continue from its checked read-only mount. Recovery keeps
its own protected storage path.

The runtime writer belongs to that ext2 instance and the pinned SATA
registration, alias and extent. Unrelated block devices can appear or
disappear without replacing this grant. Public raw operations keep the
read-only volume policy. Only the shutdown owner can seal the writer
after VFS drain. It writes, flushes and reads back the clean marker.
A failed or ambiguous clean attempt is not replayed. A failed setup
after retirement leaves the machine in boot diagnostics. The next boot
performs the forced check again.

### Clean-check fast path after writable storage

Keep the pinned `e2fsck -f -n` path until the generic normal writer can
produce durable clean-shutdown evidence. The existing clean superblock bit
and the generic EFI trial attempt journal cannot supply that evidence.
Sparsely seeded media can have a clean header and stale inode tables. A
fresh installation with no receipt takes the full check.

Use an installer-provisioned, fixed two-bank local record on the anchored
ESP. Reuse the guard journal's write, flush and readback ordering. Store the
ESP anchor, data PARTUUID, extent, ext2 UUID and geometry, the verified
selected pair digest and slot, the actual trial ID when present, and the
digest of the read-back clean primary superblock. The loader supplies the
identity of the pair it actually selected after any trial fallback. Blank
or invalid banks and pending or mismatched trials fall back to a full check.
The local record grants no write or signature authority. Existing editable
`BROOK.CFG` stays independent.

Invalidate the clean receipt durably before admitting the next writable
session or a checked repair. The normal final-sync owner publishes the
next clean receipt only after application drain, VFS sync, the ext2 clean
write, its device flush and a matching raw readback. A failed or torn
publication cannot establish a clean boot. Recovery, reinstall and any
supported maintenance writer invalidate the old receipt before changing
the data partition. The first receipt is produced by a successful full
check followed by an orderly writable shutdown.

Carry the last successful full-check wall time and the count of writable
sessions since it in that same receipt. A forced read-only check can
produce these values but cannot persist ext2 counters itself. Increment
the count for every admitted writable session and reset it only after a
successful full check. Apply the stricter of the configured internal
caps and any enabled ext2 maximum-mount/check-interval fields. Unavailable
or backwards wall time, invalid counters, an elapsed interval, mount
limit, explicit maintenance or Recovery request all take the full check.
Use the matching pinned checker with `-n` alone only when all evidence
agrees and a full check is not due. In either path, reap the checker and
confirm a fresh matching clean superblock before opening the mount gate.

### Generic boot startup phases

The signed capsule may contain `ETC/EARLY-NETWORK` with exactly the bytes
`1\n`. The kernel reads it as `/etc/early-network` before loading modules.
An exact marker and usable explicit v3 operators allow full early xHCI and
the optional early NIC modules. Default Recovery uses the NIC-free
`/drivers/XHCI.MOD` when the marker is absent. A malformed marker, or an
early-network Recovery capsule without usable operators, leaves xHCI off
in Recovery. It cannot load the same path as a fallback because that path
could contain the full driver. The installer verifies agreement between
the signed capsule marker and the outer signed profile.

Default normal boot loads PS/2 input without xHCI and selects the
scheduler from the validated EFI handoff. The kernel logs a missing
configured scheduler and keeps the built-in policy. After checked
storage setup makes `/nix` available, the normal startup worker makes
one attempt to load `/nix/boot/drivers/XHCI.MOD`. An early xHCI attempt precludes a late load,
even if initialization failed. The late path starts the existing network
poller and runtime DHCP service when a NIC registers.

The normal checker runs with GOP ownership. After it succeeds, the
compositor copies and claims the boot framebuffer using the TTY reader
gate, then starts its thread. If a reader has not drained or the original
geometry changed, the worker retains GOP. Recovery and failed checks do
not start the compositor. On the unlocked local desktop, Ctrl+Alt+Delete
opens the checked shutdown prompt. After the settling interval, Tab
moves focus to Confirm and Enter confirms. Escape cancels.

### Software desktop display timeout

Generic normal Dell boots default to ten minutes of idle time after the
existing Dell Broadwell backlight probe admits the panel. **Turn off backlight
after** in Settings updates the live timeout and saves it under
`[Desktop] display_idle_seconds` in the normal home preferences. **Never**
restores the backlight and disables the timeout. The existing early boot
marker remains an override until saved desktop settings are applied. Recovery,
headless boots and panels that fail PWM qualification get no new automatic
timeout.

The controller changes only the duty field of the existing firmware PWM route.
Software INTLWL and Clearwater continue updating the same GOP plane, with the
same compositor, applications and lock screen. The firmware video link, eDP
panel rails and plane remain active. The physical input consumed by the normal
seat path resets the timer after the frame, including keyboard and touchpad
events on the lock screen. Input still goes to the normal consumer once.
Synthetic bridge events do not reset the generic Dell timer. Visible Wayland
idle inhibitors still hold a lit panel, and timed manual wake remains available
through the existing backlight operation when the bridge is already authorized.

For an attended physical check with the matched Settings package, verify the
software desktop is visible and Settings initially shows **10 minutes**. Select
**1 minute**, leave an editor focused and verify the internal panel becomes dark.
Use a touchpad move for one trial, then an ordinary typed key for another. Check
that the first move takes effect and the first key arrives once, with no stale
frame, glare or brightness jump. Repeat on a locked session and confirm it stays
locked. Verify an active video inhibitor holds the backlight. Reboot with the
one-minute choice, confirm it persisted, then choose **Never** and reconfirm the
panel stays lit past the previous deadline. If a bridge was already authorized
for the trial, compare `backlight status` before and after and exercise `backlight
off 5` with no local input. The admitted route should return to its exact saved
duty. If the probe refuses, record its reason. Host verification establishes
register and input behavior, and physical panel darkness and wake latency remain
unverified until this check.

### Glass renderer

Kernels built with `-DBROOK_GENERIC_DELL_GLASS=ON` (requires
`BROOK_GENERIC_DELL_MEDIA`) compile the Broadwell offscreen renderer's user
surface: desktop-layer capture, renderer capabilities, GPU output buffers and
the present handoff. Presents use the CPU copy into the GOP; the blitter and
zero-copy scanout paths stay guarded-kernel only. The signed capsule carries
`BOOT/VKSUP.ELF`, `BOOT/VKRENDER.ELF` and `ETC/BROOK-RENDER-BLUR`. The
installed `/nix/boot/INIT.RC` is shared with kernels that lack these
syscalls, so it is not changed. After it runs, the startup worker starts
`/boot/VKSUP.ELF --async-partial /boot/VKRENDER.ELF` as a uid 1000 service
when the Intel render path is enabled, both capsule binaries exist and
`/nix/var/brook/no-glass` is absent. Only `/boot/VKRENDER.ELF` can capture
desktop layers. The decision, the renderer's capabilities, handoff
attach/detach and the compositor's `glass: path=` result all go to KLog.

The renderer also needs HasVK at `/nix/system/graphics/intel-vulkan-26.0.6-brook1`
(the kernel then selects it with `VK_DRIVER_FILES`). On the installed Dell
that copy is stock Mesa 26.0.6 HasVK (sha256 `1e076802…`), not the
`optional-capture` build (`72e92c8b…`). Stock HasVK refuses to create a
device while `I915_PARAM_HAS_EXEC_CAPTURE` is 0. So the i915 shim reports exec
capture to the authorized boot renderer only, and accepts the flag as a
bounded hint, as it already did for the patched build's opt-in. Both builds
then work. If the directory is absent, Glass is skipped (`brook_icd=0` in the
KLog decision line). A file at `/nix/var/brook/glass-stock-hasvk` (create
`/nix/var/brook` first) starts it anyway on the profile's HasVK. As a
fail-safe, the renderer exits with status 79 after three failed Vulkan device
creations without a success (`DESKTOP_RENDERER_NO_VULKAN`). After three such
exits in a row the supervisor stops restarting it (`DESKTOP_SUPERVISOR_GIVE_UP`).

### One-shot primary trial

In the local `[slots]` section, `trial=B` (or `A`) names the slot other
than `confirmed`. Add `trial-id=1` to request one boot. An ID is a positive
decimal 64-bit integer without leading zeroes. A trial without an ID
remains advisory and is skipped, as with older generic loaders. To rearm,
increase the ID above the last recorded ID for that trial slot. Confirm
by editing `confirmed` to the accepted slot, removing `trial` and
`trial-id`, and optionally naming the old confirmed slot as `previous`.
An incomplete or malformed config follows the existing Recovery path.

The installer preallocates `BROOK/STATE/TRIAL.BIN` as two zeroed 512-byte
banks on a 512-byte logical-sector ESP. The loader verifies and retains
the configured confirmed pair before considering a trial. It verifies
the candidate's complete signed pair and then records the trial ID,
slot and exact signed manifest digest, bound to the loaded ESP identity
and extent. It writes only the older bank, flushes and closes the file,
then reopens the bank for exact readback. Missing, wrong-size, foreign,
torn or unreadable journal files and failed writes, flushes, closes or
readbacks leave the verified confirmed choice in place. Manual Recovery
does not open the journal. An unusable journal never changes the ordinary
confirmed, previous and Recovery ordering.

The loader does not create the journal, resize it or rewrite the config
or signed payloads. It does not use firmware variables. The journal is
local boot policy with a corruption check. Pair authenticity remains
independent of it. A firmware error can conservatively consume an ID
without a trial boot if its record reached storage before the reported
failure. The attempted ID must be raised before a retry.

### Private checker stall fixture

Only the generic QA build configured with `BROOK_GENERIC_FSCK_STALL_TEST=ON`
reads `opt/brook/generic-fsck-stall-seconds` from QEMU fw_cfg. For example,
pass `-fw_cfg name=opt/brook/generic-fsck-stall-seconds,string=30`. The switch
accepts a decimal duration from 1 to 120 seconds. A missing switch leaves
the normal check unchanged. Invalid input logs `BROOK_GENERIC_FSCK_STALL_INVALID`
and also proceeds without a delay.

The checker worker reserves the existing read-only view, logs
`BROOK_GENERIC_FSCK_STALL_BEGIN seconds=30` and sleeps before publishing
the checker process. The authenticated log worker and other scheduled work
remain available. `BROOK_GENERIC_FSCK_STALL_END seconds=30 reason=elapsed`
precedes the normal checker log. Shutdown aborts the unpublished process
and records `reason=shutdown`. This fixture models a responsive kernel
with a delayed checker. A transport hang in the checker itself requires
different evidence.
