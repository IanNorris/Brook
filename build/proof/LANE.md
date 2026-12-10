# Dell P1 input diagnostics

Goal: compare matched normal Dell boots to isolate the physical Synaptics failure while preserving USB and Recovery by default. No installation, physical access, live services, or production signing.

- Device checkout `/data/Programming/Codex/Brook/build/dell-aux-diagnostics-10dec`, branch `claude/dell-aux-diagnostics-10dec`, exact base `13c8efe2f8456ad598a01fae717eeebebaf13fa8`, exact tip `918adde10ec6cc1c0507f530ce560ad4d7133b13`.
- A Dell normal lastlog record with a verified loader slot gets both bounded AUX init routes, reset/ACK/ID, Synaptics replies and parser, F4/controller readback, IRQ12 and queued/full/seat-dequeued counts, plus xHCI handoff state. Counters identify delivery to the seat consumer. They do not certify visible pointer dispatch to an application. Existing lastlog timing and storage safeguards apply.
- The signed normal INITRD marker `/etc/xhci-skip-legacy-handoff` must contain exactly `1\n`. The kernel latches it before early modules. It is absent by default and ignored in Recovery or without a verified slot. The skip arm reads ownership and SMI enables only. If PCI MMIO decode is off, BIOS ownership remains, OS ownership was never granted, SMI is enabled, or discovery is malformed, it leaves the controller undriven. The ordinary arm retains the old handoff.
- Host proof `build/proof/dell-aux-final-host.log`. PS/2/mock Synaptics/F4, xHCI read-only ownership, and lastlog CRC/format host tests pass. The 12 exact Release syntax arms include full/bootstrap xHCI. Reproduce under `flock /tmp/brook-build.lock` with `c++ -std=c++17 -Wall -Wextra -Werror -iquote src/kernel/src src/tests/test_ps2_aux_reset/main.cpp -o build/proof/test_ps2_aux_reset` and the same command for `test_xhci_ownership` and `test_lastlog_format`, run these binaries, then `python3 build/proof/check-dell-aux-syntax.py`.
- Installer builder checkout `build/dell-aux-diagnostics-builder-10dec`, branch `claude/dell-aux-diagnostics-builder-10dec`, base `dc4469ee0b436ebce78fc9de8b3fb1e86a3bb640`, tip `5e4a95efefd326c6b67897658ebd6bb9572b6d83`. The existing raw INITRD tool takes `--xhci-skip-legacy-handoff`. The release verifier's explicit `dell-xhci-skip` profile admits the exact marker for normal slots and verifies Recovery as `default`. 7/7 host tests, including exact approved BusyBox, marker-only file difference, malformed/absent markers and wrong-profile rejection. Log in the builder checkout at `build/proof/dell-xhci-profile-host.log`.
- Matched unsigned artifacts are in `build/unsigned-dell-input-diagnostics-918adde1`. The 6,790,608-byte Dell Release kernel fits the 8 MiB cap with 1,598,000 bytes of headroom. A single full link under `-j6` and the build lock resolved 17 module targets. Independent final artifact link readback verified the five selected modules. All 11 final file checksums passed.
- The original packaging rerun was cancelled while queued behind a live guest. Only the narrowed `bash build/proof/build-matched-dell-diagnostic.sh --fat-only` step ran without the build lock, using the pinned already-linked kernel and module files. Verified raw FAT readback differs only by `ETC/XHCI-SKIP-LEGACY-HANDOFF` with exact `1\n`. Normal INITRD SHA-256 `f5400675c559c13c986a1dd3d404d6db30f8a0d9070bf751ced0863cc5de0354`, skip INITRD `244fd6349170a3fbc9a701ac7f8d6b1e38bb4c369571212f9330f3d464294d74`, kernel `321e5ad5ce767f05bcf5446293439d87a533a36c946ec00dce674ee3d203c506`. See `build/proof/dell-diagnostic-fat-readback.log` and artifact `MODULES.json`.
- No boot/signing kit was produced. The existing loader needs an approved signed normal pair with a verified slot to admit the marker, so these raw images cannot establish the boot behavior alone. The attended A/B plan is in `build/proof/OWNER-AB.md`. The physical touchpad root cause is still open, and the separate Dell opt-in pairing port is on hold.

## Pre-paired bridge (owner approval 10 Dec: sign 918adde1 with the bridge pre-paired "as on the RTX")

- No kernel or INITRD change is needed or possible. The generic Dell kernel refuses a compiled allowlist (`BROOK_GENERIC_INSTALL=ON` + `BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE` is a CMake FATAL_ERROR), and the generic INITRD builder/verifier refuses `ETC/BRIDGE-V3-OPERATORS`. Operators come only from the `[operators]` section of the ESP `BROOK.CFG`, which the signed EFI loader copies into the boot policy handoff (`src/bootloader/src/generic_signed_boot.cpp` `NormalizePolicy`, parser `src/shared/update/install_boot_config.h`). `BROOK.CFG` is install-local and not part of the signed release inventory, so the matched unsigned set `build/unsigned-dell-input-diagnostics-918adde1` (SHA256SUMS `e83d5935…`) is signed unchanged for both arms.
- Pre-pairing is one device-side `BROOK.CFG` edit: insert, directly after `[slots]`/`confirmed=…` (and any `previous=`/`trial=` rows), the two lines
  `[operators]` and `key=6408c41cb81a4024636b0761dd9a66f823a6a040c4ffbe5759d3ada77659bccc`. That is the RTX public policy (`5f4f4429-public`, in 73ebb612's INITRD `ETC/bridge-v3-operators`), canonical file `build/proof/bridge-v3-operators-rtx-public`, SHA-256 `14bc0148…0be9`, which the kernel prints back as `BRIDGE_V3_LOCAL policy_sha256=`. Public key only.
- Transport unchanged: the default (keyless, no `ETC/EARLY-NETWORK`) INITRD defers xHCI, and after the checked `/nix` mount the kernel loads the installed full `/nix/boot/drivers/XHCI.MOD` (compound xHCI + USB CDC-ECM Ethernet) and runs DHCP; the listener (`DEBUG_TCP` port 1234, v3) is queued at boot on the wildcard address. This is the same USB CDC-ECM path as 13c8efe2/d7880da5: no early-network INITRD, no NIC module and no USB re-plugging. The bridge is reachable after mount, not pre-mount (pre-mount would need a separately signed early-network profile, which the builder refuses to combine with the xHCI skip marker).
- The installed pairing worker (`/nix/boot/BRKPAIR.ELF`) keeps the ESP operators only while `/nix/brook/debug-pairing` is absent (LEGACY_MISSING path). A valid stored pairing record (including an Off record from Settings) overrides them to its own set; an invalid one fences the bridge.
- KVM proof `build/proof/dell-prepair-kvm.log` (script `build/proof/prepair-kvm.py`): the fixture-signed unified install with only that `BROOK.CFG` stanza added booted signed slot A to the desktop with `operators=1 ready=1`, `policy_sha256=14bc0148…`, BRKPAIR then `DEBUG_TCP: listening on port 1234`. Same disk without the stanza: `operators=0 ready=0`. The 918adde1 kernel itself cannot boot in KVM unsigned; its bridge source is identical to the unified kernel (lane commits touch only input/xHCI diagnostics and lastlog).
- Skip-arm caveat: the bridge rides the same xHCI controller. If the skip arm finds BIOS ownership/SMI still set (or MMIO decode off) it leaves xHCI undriven, which also drops the CDC-ECM Ethernet, so that arm can have `operators=1 ready=1` with no network. Its evidence then comes from the persisted lastlog, as already planned in `OWNER-AB.md`. Both arms also need the matched full `xhci.mod` (`5bf6bffb…`) as the installed `/nix/boot/drivers/XHCI.MOD`, per the existing owner procedure.

## Signing and install follow-up (10 Dec): blocked before kit or KVM rehearsal

The work stopped here, before a signing kit or fixture rehearsal. Two source findings make the signed arms useless or unsafe on the installed Dell as built:

1. **The diagnostics are inert under the generic signed loader.** `DellNormalInputDiagnostics()` (`src/kernel/src/lastlog.cpp:45`) requires `GuardSlotKeyValid(BootTimingHandoffSlot())`. The kernel takes that slot only when the loader sets `BootTimingGuardSlot` (`boot_protocol.h` `BootHasGuardSlot`). In the generic path (`BROOK_GENERIC_BOOT_PUBLIC_KEY`), neither the installed production EFI `3e472c44` (frozen source `dell-smoke/unified-9dec/efi/src`, `main.cpp` 186-203 and the `#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)` block at 424) nor this tree's loader ever sets a guard slot. On the Dell, a signed 918adde1 boot therefore writes no `Dell input diagnostics` lastlog section, records no AUX/xHCI snapshot (`mouse.cpp:740`, `lastlog.cpp:250/361/397`), and ignores the skip marker (`lastlog.cpp:56`). The two arms would behave the same. A fix needs a kernel gating decision, for example generic normal verified boot (`BootTimingInstallPolicy` set, not Recovery) with a different identity than the selector digest. The production loader also lacks the verified-kernel handoff, so that decision belongs to the coordinator, and the rebuilt set changes.
2. **Root xHCI module versus the fallback.** The generic kernel late-loads the fixed path `/nix/boot/drivers/XHCI.MOD`, which is shared by both slots. The old root module `e8995c9c` loads under 918adde1 (ABI 67, exports only added) but has no Dell xHCI handoff recording or skip support. The matched `xhci.mod` `5bf6bffb` imports `DellXhciSkipLegacyHandoff` and `DellXhciRecordHandoff`, which the A kernel `775a8cd6` does not export. Installing it in root would make the confirmed A fallback lose xHCI, which means USB input and the CDC-ECM bridge. The xHCI half of the experiment needs a slot-safe module path or a kernel-side change.

What would be signed once the above is fixed: per arm, (a) the capsule `INITRD.signing-message` (`kit/prepare-signing.py capsule <raw> <dir>`), then (b) one normal-role `BRKPAIR1` manifest for `BROOK/SLOTS/B`. That manifest binds the arm kernel, the signed capsule, and the inventory hash of the Dell's existing `BROOK/INSTALL.INV` (production `f5a5f86955fa97c036e9ecbc77024c8c082bfd7b8f855b3343c96fd881968b62`, `variant-production/media/RELEASE-MEDIA.json`). Two arms need four owner signatures. A and Recovery stay untouched. The loader does not check inventory content (`LoadPair` verifies signature and payloads only), but the offline installer verifier will report B as differing from the inventory until B is restored. Staging uses the production loader's one-shot trial: `BROOK.CFG` `[slots]` `confirmed=A`, `trial=B`, `trial-id=<new decimal>`. The loader journals the attempt in `BROOK/STATE/TRIAL.BIN` and boots B once; the next boot is A.

**Install path: the paired Command bridge cannot do it, so a rescue-stick session is needed.** Even after Ian enables Remote debugging and pairs, the paired suite-2 Command bridge can run root guest jobs. Jobs receive at most 32 KiB per request in 64-byte `put` chunks, with null stdin. They see only `/nix` (writable ext2) and the INITRD. Missing pieces:
- The generic normal kernel does not mount the ESP. `GenericBootStorageInitialize` handles only `/nix`, and the `/media/system` AHCI ESP mount is compiled out under `BROOK_GENERIC_INSTALL`.
- There are no raw block device nodes for userspace.
- Paired Update, Bulk and Store are refused on the Dell (Command only).
- Legacy HWUPSYS does not understand the generic `BROOK.CFG`/`PAIR.SIG` layout, and the generic managed updater (`8f87398a`) is not in 13c8efe2.

So neither slot B staging nor the `[operators]` stanza can be written over the bridge. The fallback is one attended rescue-stick session. Mount the ESP read-write, back up `BROOK.CFG`, `BROOK/SLOTS/B/*` and `BROOK/STATE/TRIAL.BIN`, write the B payloads and `PAIR.SIG`, add `trial=B`, `trial-id` and `[operators]`, read everything back, and verify `PAIR.SIG` against the production public key with `signed_boot_pair.verify_manifest`. The operators stanza can go in during that same session even without the arms.

## d2ea6990: blockers fixed, kit and KVM rehearsal (10 Dec, supersedes 918adde1)

- **Activation gate and its reasoning.** The installed generic loader hands off no guard slot and
  no verified-kernel digest. It does hand off the install policy, and only after verifying a signed
  normal pair: it halts when no pair verifies, and Recovery boots set `BootTimingRecovery` with no
  policy. `DellNormalInputDiagnostics()` therefore needs three things: generic build, not Recovery,
  and `BootTimingInstallPolicy` with a present handoff (`lastlog.cpp`). That is the smallest existing
  signal that means "verified normal pair" on this loader, with no loader change.
  - Boot identity in the lastlog header is the lastlog `boot_id` plus the kernel's measured INITRD
    SHA-256. That digest names the signed arm exactly: normal `9d56885d…`, skip `efb6b552…`.
  - The skip marker is still latched only when that gate holds, so never in Recovery.
- **Slot-safe xHCI.** Each diagnostic INITRD carries its kernel's matched full xHCI as
  `DRIVERS/XHCIDIAG.MOD`. On a gated boot, the late xHCI loads it from the INITRD if it is a regular
  file, else falls back to `/nix/boot/drivers/XHCI.MOD` (`generic_startup.cpp`). The A kernel
  (775a8cd6) has no such code and still loads the unchanged /nix module e8995c9c. Nothing in the
  installed root changes.
  - Builder `8bd92f67` (branch `claude/dell-aux-diagnostics-builder-10dec`) adds the normal profile
    `dell-diagnostic`. It requires the module in `dell-diagnostic` and `dell-xhci-skip` and refuses it
    in default, early-network and Recovery.
- **Set** `build/unsigned-dell-input-diagnostics-d2ea6990`, SHA256SUMS `36926a22…`.
  - Kernel `2eff9ebf…`, 6,790,672 bytes (1,597,936 bytes under 8 MiB).
  - Module exports resolve: 17 modules and 5 selected, 169 exports.
  - FAT readback: normal and skip differ only by the marker; XHCIDIAG equals `xhci.mod` `5bf6bffb…`;
    the other members equal the reference.
- **Host checks.**
  - Syntax: 14 arms pass. The 12 previous arms plus `generic_startup` with and without the generic
    build.
  - Focused ctest 28/28 (`dell-diag-focused-ctest.log`): test_generic_startup with 3 new
    diagnostic-xhci modes, test_ps2_aux_reset, test_xhci_ownership and test_lastlog_format.
  - Builder and release verifier unit tests 23/23 (`dell-diagnostic-profile-host-lz4.log`).
- **Kit** `build/proof/kit/dell-diag-kit.py` (messages, pairs, finalize, verify-slot). Production kit
  `build/dell-diag-kit-d2ea6990-production`; owner commands are in `OWNER-SIGNING.md`.
- **KVM rehearsal** (`dell-diag-rehearsal.log`). A new disposable Ed25519 key was destroyed after use.
  The fixture EFI was built from the frozen production source; its control build reproduced
  3e472c44. The 13c8efe2-equivalent fixture install was re-keyed (`kit/rehearsal-rekey.py`). The
  arms were staged by `kit/rehearsal-stage.sh` with `trial=B`, `trial-id=1001` and `[operators]`.
  - Normal trial: B booted once, `operators=1 ready=1`, XHCIDIAG loaded, and the lastlog
    `Dell input diagnostics ... initrd_sha256=9d56885d… xhci_skip=0` with `DELL_XHCI handoff=normal`.
  - Next boot: `Trial skipped: this trial-id was already used.` A loaded `/nix/boot/drivers/XHCI.MOD`
    (736,720 bytes, e8995c9c read back from ext2) and registered the USB mouse. `operators=1 ready=1`.
  - Skip trial: `xhci_skip=1`, `handoff=skip-no-cap` (QEMU's xHCI has no legacy capability, so it
    still drives).
  - All boots ended with a clean keyboard power-off, and both filesystems check clean afterwards.
- **Install path.** The rescue-stick session is in `OWNER-RESCUE-SESSION.md`. The paired Command
  bridge cannot write the ESP (see above).

## d2cebb48 single normal arm with USB hot-plug (10 Dec, visit 2)

Hardware result from d2ea6990 trial 1001: the bridge works; the touchpad was dead because the kernel
never runs `.init_array` (fixed by the coordinator in d2cebb483). The generic INITRD also lacked the
`/etc/usb-hotplug` marker, so `XhciHotplugThread` never started. xhci_mod tests presence of
`/etc/usb-hotplug` or `/etc/boot-status`; the Dell image builder writes `ETC/usb-hotplug` = `1\n`.

- Builder fec8481c (`claude/dell-aux-diagnostics-builder-10dec`): `--usb-hotplug` writes
  `ETC/USB-HOTPLUG` = exactly `1\n`; admitted only in the Dell diagnostic profiles, any other
  contents refused. Builder tests 24/24 (`dell-diagnostic-hotplug-host.log` there).
- Set `build/unsigned-dell-input-diagnostics-d2cebb48` (SHA256SUMS `a58011c6…`), one arm, profile
  `dell-diagnostic`: kernel `d7ade81d…` 6,982,592 bytes, no `.init_array` (build asserts it), raw
  INITRD `326f341b…` = reference + `DRIVERS/XHCIDIAG.MOD` + `ETC/USB-HOTPLUG` only. Modules
  unchanged from d2ea6990 (xhci.mod `5bf6bffb…`, the bytes that already ran on the Dell).
  Note: xhci.mod and xhci_bootstrap.mod still carry an 8-byte `.init_array` (the default
  constructors of `g_controllers`/`g_devices`), and nothing in the kernel runs module constructors.
  Every default member initializer in those types is zero/false/null, so the objects stay
  correctly zero in `.bss`; harmless today, but the kernel-only POST_BUILD guard does not cover
  modules.
- Host checks: syntax 14 arms (`dell-aux-syntax-d2cebb48.log`), focused ctest 29/29
  (`dell-diag-focused-ctest-d2cebb48.log`), module symbols and FAT delta in the build log.
- Kit `build/dell-diag-kit-d2cebb48-production` (SHA256SUMS `2da5269d…`), inventory f5a5f869,
  capsule message `f4526b6b…`. `dell-diag-kit.py messages` now takes `--arm NAME=PROFILE`
  (default `normal=dell-diagnostic`); later phases follow PLAN.json.
- KVM visit-2 rehearsal (`dell-diag-rehearsal-d2cebb48.log`): trial 1002 from a visit-1 cfg,
  operators=1 ready=1, XHCIDIAG loaded, a QMP-hot-plugged mouse bound.
- `rehearsal-stage.sh` and the rescue cfg script accept the existing `[operators]` stanza (same
  key only) and replace earlier `trial`/`trial-id` lines; a reused trial-id is refused.

## Last-visit lane (10 Dec late): scope changed to spec-only

Owner: one dev key for both machines (candidate `shared/dell/hardware-update-key`, derived Ed25519),
RTX line primary, Dell branch minimal, Codex implements. No code changed on this lane. The
implementation spec (writer, Update/Bulk for operators, 16 MiB -O2, dell_update.py, visit, KVM,
port-back list, Codex task order) is `notes/night-9dec/dell-last-visit-minimal-spec.md`.
