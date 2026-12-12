# Merge notes: Dell line into main (12 Dec)

Merge of `claude/dell-glass-12dec` (93d6d7c54, the Dell / generic-install line)
into main (171d88e36, the RTX line). Merge base d8e64ad00. Dell side: 126
commits; main side: 480 commits.

70 files conflicted (53 both-modified, 17 both-added). This file lists every
non-trivial resolution. Rule used throughout: where both sides changed the same
logic, gate per machine instead of picking one side. The macros that select a
machine are:

- RTX: `BROOK_NV_DISPLAY`, `BROOK_BRIDGE_V3`, `BROOK_RTX_PAIRING_RUNTIME`
  (paired helpers: `BROOK_BRIDGE_V3_PAIRED_HELPER`).
- Dell: `BROOK_GENERIC_INSTALL`, `BROOK_GENERIC_PAIRING_RUNTIME`,
  `BROOK_GENERIC_DELL_MEDIA`, `BROOK_GENERIC_DELL_GLASS` (implies
  `BROOK_BDW_OFFSCREEN_RENDERER`), loader `BROOK_GENERIC_BOOT_PUBLIC_KEY`
  (pairing receiver helpers: `BROOK_BRIDGE_V3_PAIRING_RECEIVER`).

CMake already forbids `BROOK_RTX_PAIRING_RUNTIME` together with
`BROOK_GENERIC_INSTALL`, so the two sets never meet in one kernel.

## Needs a human look

1. **Boot protocol flag bits** (`src/shared/boot_protocol/boot_protocol.h`).
   The frozen Dell generic loader uses bits 11 to 16. Main uses bit 12 for
   FeatureSafe, but only together with BootTimingBootStick, and the generic
   loader never sets BootStick, so the two meanings do not collide today. Both
   bit sets are kept with a comment. Main's note "bit 11 reserved for the
   encrypted-volume key" is wrong now: bit 11 is taken by the Dell loader. That
   reservation must move to bit 17 or higher before anyone implements it.
2. **Chrome shell wire version.** `ShellServiceVersion` stays 32 (main). The
   snapshot gained main's fields plus Dell's `pairingCode`; the snapshot size
   check covers the layout. A Dell CWSHELL.ELF built from the Dell branch will
   not match: rebuild CWSHELL from this tree before the next Dell image.
   Main's own `test_debug_pairing_desktop` asserted version 31, which was
   already broken on main; the merged test asserts 32.
3. **Pairing lifecycle.** `src/shared/update/debug_pairing_lifecycle.h` is
   main's (both sides started from the same blob). That changes the Dell's
   pairing `AttemptLifetime` from 15 s to 60 s. The shared pairing tool
   sources (`tools/debug_pairing_controller.*`, `tools/debug_pairing_store.*`,
   `src/shared/brook_debug_pairing_ui.h`, `tools/brook-settings-pkg/
   remote-debugging.h`) are main's supersets. The Dell BRKPAIR.ELF built from
   this tree therefore differs from the one built from 93d6d7c54 (the v1
   worker source itself is unchanged): it needs a Dell pairing re-test.
4. **Ctrl+Alt+Del.** Dell made Ctrl+Alt+Del open the local shutdown prompt.
   Main has no such binding. In `compositor.cpp` the
   `context.localDesktopShutdown` hook is set only under
   `BROOK_GENERIC_INSTALL`, so the RTX keeps its old behaviour. The
   `PromptShutdown` shortcut itself is in the shared table (`global_shortcuts.h`).
5. **Forced restart over the bridge** (`shutdown.cpp`). The two lines
   disagree. Main (1ed42cbe9): every fresh `restart_force` that reaches
   Closing auto-commits. Dell: only an authenticated bridge `restart_force`
   auto-commits (new `ShutdownBridgeCommand(..., bool authenticated)`);
   unauthenticated and lifecycle force restarts wait for an explicit commit.
   Git auto-merged this into a mix that broke Dell's test. Now gated:
   `BROOK_GENERIC_INSTALL` gets the Dell rule (escalate at start only for a
   stuck request; `automatic` from the authenticated flag), everything else
   gets main's rule (authenticated flag ignored). `debug_hardware.cpp` passes
   `DebugChannelReplyAuthenticated()` (Dell, auto-merged; no effect on RTX).
   `test_shutdown` runs main's `TestFreshBridgeForcedRestart`; a new
   `test_shutdown_generic` target builds the same file with
   `BROOK_GENERIC_INSTALL` and runs Dell's `TestAuthenticatedForceRestart`
   (its request ids were renamed e1..e6 so they cannot collide with main's
   c1..c6).
6. **Duplicated per-machine files** (to unify later, not now):
   - Kernel bridge v3: `src/kernel/src/debug_bridge_v3.cpp` is exactly main's
     file under `#if !defined(BROOK_GENERIC_INSTALL)`;
     `src/kernel/src/debug_bridge_v3_generic.cpp` (new) is exactly the Dell
     file under `#if defined(BROOK_GENERIC_INSTALL)`. The two had diverged
     too far to merge hunk by hunk (main: paired helpers, RO listener; Dell:
     generic suite, read-only serve). The Dell copy's `Serve` gained main's
     `bool readOnly` parameter (refuses when set) so the shared caller links,
     and it defines `DebugBridgeV3ReplySuite()` as
     `DebugBridgeV3ActiveSuite()`. `debug_bridge_v3.h` declares both.
   - Its host test `src/tests/test_debug_bridge_v3_listener/main.cpp`:
     `#if BROOK_GENERIC_INSTALL` Dell test, `#else` main test. CMake builds it
     twice (`test_debug_bridge_v3_listener` and
     `test_generic_debug_bridge_v3_listener`).
   - Pairing worker protocol: main's RTX worker protocol is v4 in
     `src/shared/brook_debug_pairing_worker.h` and
     `tools/debug_pairing_worker.cpp` (unchanged from main). The Dell v1
     protocol moves to the new `src/shared/brook_generic_pairing_worker.h`
     and `tools/generic_pairing_worker.cpp`. The Dell kernel side
     (`src/kernel/src/debug_pairing_worker.cpp`) includes the generic header.
     `scripts/build_debug_pairing_worker.py --generic` builds the Dell
     worker; `build/proof/build-userspace.sh` passes `--generic`. The RTX
     worker built from this tree is byte-identical to main's.
7. **Generic pairing desktop code is now compiled into RTX kernels.**
   `debug_pairing_desktop.cpp` (Dell's version, everything behind
   `BROOK_GENERIC_PAIRING_RUNTIME`) and the Dell compositor calls
   `DebugPairingFrame` / `DebugPairingDesktopLocked` are unconditional but
   inert on the RTX: there is no backend there, so the weak hooks are null.
   Input: the RTX seat block runs first, then the Dell
   `DebugPairingHandleInput` only `#if !defined(BROOK_RTX_PAIRING_RUNTIME)`.
   The locked frame uses main's plain `CompositorLockedFrame` on the RTX.
8. **Dell plain (non-generic) bridge.** A non-generic kernel built from the
   Dell branch used Dell's bridge v3 code; it now uses main's. Only matters
   if someone builds a non-generic kernel for the Dell.
9. **`presence_named_api`** capability: generic kernels report
   `DebugBridgeV3ActiveSuite()` without it (Dell); others keep main's line.
10. **Ungated shared changes from the Dell line.** Many Dell commits changed
    shared code without a machine gate and auto-merged (for example the
    resolv.conf create-if-missing path in `kernel.cpp`, `MouseInitDirect`
    fallback, `mouse.cpp`, `ext2_vfs.cpp`, `xhci_mod.cpp`, `lastlog.cpp`,
    `stall_watch.cpp`, `device.cpp` storage policy hooks, the
    `VfsApplyStoragePolicy` hook, which is a no-op when
    `DeviceGenericStorageEnabled` is false). These reach the RTX. They were
    not reviewed line by line here.
11. **Dell proof files.** The Dell line tracks 44 files under `build/proof/`
    (scripts, logs, one RTX bridge operator *public* key). They come into main
    with the merge.

## Resolutions by file

Kernel:
- `window.cpp`, `vfs.h`, `syscall_exec.cpp`, `chrome_shell.h`, `global_shortcuts.h`,
  `xhci_mod.cpp`, `gpt.cpp`: both sides kept (independent additions).
- `shutdown.cpp`: Dell's `VfsFinishCheckedGenericBacking` (generic only) runs
  before main's "final storage completion" print.
- `scheduler.cpp`: main's RTX lease retire block, then the generic
  `DebugPairingWorkerExiting` / `PairedReceiverExiting` block.
- `chrome_shell_model.h`, `shell_service.cpp`, `chrome_shell.cpp`: taskbar
  init carries `agentBusy`, `robotUnread` (main) and `pairingCode` (Dell);
  main's robot badge plus Dell's `PairingIndicator`.
- `procfs.cpp`, `process.h`, `procfs_objects.inc` (20 PID entries), `net.cpp`,
  `mouse.cpp`, `fido_hidraw.cpp`, `serial.h/.cpp`, `monocypher.h`,
  `feature_flags.h`, `kernel/CMakeLists.txt` (init-array script): main's.
  `net.cpp` hunks were equivalent core-live code. `monocypher.c`: Dell's
  (equivalent `ge_public_key_is_strict` refactor). `input.cpp`: Dell's.
- `kernel/CMakeLists.txt`: adds `debug_bridge_v3_generic.cpp`.
- `fatfs_glue.cpp`: only `g_driveBootOwner`; Dell moved
  `g_drivePrivateBootWriter` below the lock.
- `lastlog.cpp`: main's boot-id fallback plus Dell's xHCI/input diagnostics,
  which now copy the boot id with `LastLogCopyBootId`.
- `compositor.cpp`: capture check combines main's overlay trust with Dell's
  `DebugPairingCaptureCurrent()`; input and lock-frame gating as in item 7;
  Ctrl+Alt+Del as in item 4.
- `syscall_brook_desktop.cpp`: union of includes; `(void)nv` only without the
  BDW renderer; capability check keeps main's EPERM and adds Dell's
  `BROOK_GENERIC_DELL_GLASS` accept; `sys_brook_debug_pairing_ui` is main's
  under `BROOK_RTX_PAIRING_RUNTIME` (not inert), Dell's otherwise.
  `syscall.cpp`: Dell's `DEBUG_PAIRING_UI` registration only without
  `BROOK_RTX_PAIRING_RUNTIME`.
- `kernel.cpp`: Dell's `CoreAutoStart`/`CoreLiveStart` gating on
  `!genericRecovery`; after main's register-test-hooks block, Dell's
  `BROOK_GENERIC_DELL_MEDIA` `/etc/cpu-idle-deep` boot policy. The HLT idle
  default in `cpu_idle.cpp` is already gated by `BROOK_GENERIC_DELL_MEDIA`.
- `vfs.cpp`: hand merged. Dell's storage policy hook runs in
  `VfsMountConfigureAs`. A new `UnmountPathLocked` combines Dell's
  `BootBackingPinned` and publication checks with main's owner / close-error
  handling; `VfsUnmountInternal`, `VfsUnmount`, `VfsUnmountClosingOwner` and
  the generic `RetireCheckedProfileLocked` all use it.
- `debug_hardware.cpp`: see item 9.
- `debug_overlay.cpp`: `DebugTcpStoppedForPairing` (generic pairing), main's
  `DebugTcpSpawnOnce`; generic `DebugTcpStart` spawns only `debug_tcp` (no RO
  listener), others keep main's `DebugTcpSpawn`.
- `debug_jobs.cpp`: union of includes and Job fields; child creation is
  Dell's `PrepareDellReceiver` on generic, main's `ShellCreateDebugJob(...,
  requiredImage)` otherwise; Dell's `QueueJob` refactor plus main's
  `DebugBridgeV3CopyJobGrant` under `BROOK_RTX_PAIRING_RUNTIME`.
- `shell.cpp`: union of includes; `ExecScript(..., bool checkedDesktopBoot)`
  so the generic installed init gets Dell's yield-native behaviour.
- `flight_recorder_runtime.cpp`: clean 3-way merge (generic recorder off).
- `debug_pairing_desktop.cpp`: Dell's (needed for the RTX build, see item 7).
  `debug_pairing_desktop.h`, `debug_pairing_sheet.cpp`: main's.

Shared / boot:
- `boot_protocol.h`: item 1. Struct layout unchanged.
- Bootloader `main.cpp`: main's F8 FeatureSafe prompt is compiled out of the
  generic loader (`#if !defined(BROOK_GENERIC_BOOT_PUBLIC_KEY)`).

Tools and helpers:
- `tools/bridge_v3_posix.h`: both helper kinds kept, each behind its macro.
  Main's paired-helper path (`BROOK_BRIDGE_V3_PAIRED_HELPER`: `Active`,
  `Dispatch`, `Prepare`, `WaitListener`, kernel-authenticated accept) and
  Dell's pairing-receiver path (`BROOK_BRIDGE_V3_PAIRING_RECEIVER`: lease
  `Current`, `Claim`, `AwaitConnection`, paired/typed accept) are mutually
  exclusive (`#error` if both). `BridgeV3PosixExact` keeps main's argument
  order (session last) and checks both `Active` and `Current`, each of which
  is a no-op without its macro. The 250 ms poll slice applies to either
  helper kind. Answer buffer is Dell's larger `BrookBridgeV3DeviceServerBytes`.
- `tools/hardware_bulk.c`, `tools/hardware_rtx_update.c`: Dell receivers use
  `AwaitConnection`; otherwise main's `WaitListener` + accept + paired-helper
  listener close.
- `tools/brook-settings-pkg`: main's page layout and tests (Features page,
  rain, weather, wheel scroll); Dell's display-idle row and its persistence
  test are kept (they were outside the conflict); both persistence checks run.
- Pairing tools taken from main (both sides added them from the same Dell
  blob; main's are supersets): `build_debug_pairing_worker.py`,
  `debug_pairing_wire_fixture.py`, `remote-debugging.h`,
  `debug_pairing_controller.*`, `debug_pairing_store.*`,
  `brook_debug_pairing_ui.h` (reserved -> flags, ABI compatible).

Scripts:
- `prepare_hardware_kernel_pair.py`, `verify_guarded_desktop_candidate.py`,
  `build_dell_image.py`: main's `--kernel-slot-mib` and Dell's
  `--include-dell-ps2` / `--expect-dell-ps2` both kept.

Tests:
- `src/tests/host/CMakeLists.txt`: Dell's new tests added
  (`test_device_generic_storage`, `test_pairing_local_prompt`,
  `test_pairing_receiver_transport`, `test_dell_update_transport`,
  `test_dell_receiver_scope`, `test_generic_debug_bridge_v3_listener`);
  duplicate Dell copies of the pairing desktop/store/wire/lifecycle tests
  removed in favour of main's; write-admission test links `gpt.cpp`.
- `test_global_shortcuts`: adds the Dell shutdown shortcut check.
- `test_shutdown`: item 5. Main's tests now dispatch through the test's
  `BridgeCommand` wrapper (the kernel function gained a default argument, so
  its address no longer matches the dispatch type).
- `test_debug_pairing_desktop`: Dell's test, asserting wire version 32.

## Fixes made after the merge (build and test)

- `debug_overlay.cpp`: `g_debugRoSpawned` only without
  `BROOK_GENERIC_INSTALL` (unused there; broke the Dell kernel with -Werror).
- `test_debug_bridge_v3_listener` (generic half): its
  `DebugChannelSetReplyWriter` stub takes main's extra `readOnly` argument.
- `test_device_generic_storage`: links `gpt.cpp` (main moved
  `PartitionWriteWithAdmission` there).
- `test_syscall_user_memory`: the `UsbSystemFsckOpenLinux` fake takes Dell's
  `BootFsckAccess` argument (main passed this test; the Dell signature broke it).
- `test_fat_image_ext2`: fake `FatFsBoundDevice` (Dell's vfs storage policy
  references it; it is a no-op without generic storage).
- `test_window_surfaces`: fake `DebugPairingTray` (Dell's taskbar calls it).
- `test_shutdown`: see item 5.

## Pre-existing failures (not fixed here)

- On main 171d88e36 (host toolchain from `nix-shell`): `test_brook_profile`
  (nix drv pin), and five targets that do not build:
  `test_debug_paired_helper`, `test_rtx_paired_command`,
  `test_gpu_capture_queue`, `test_input_origin`, `test_debug_pairing_desktop`.
  The last two build in the merge.
- On the Dell parent 93d6d7c54 with the same toolchain:
  `test_generic_startup`, `test_generic_startup_glass`,
  `test_signed_boot_pair` and `test_dell_receiver_scope` do not build
  (`-I src/shared` puts Brook's freestanding `stdint.h` in front of libc++'s).
  They build and pass with the toolchain in `build/proof/run-host-tests.sh`,
  in the Dell parent and in the merge. Also `test_window_surfaces`,
  `test_gpu_capture_queue`, `test_syscall_user_memory` and
  `test_fat_image_ext2` do not build on the Dell parent.
- The QEMU test project (`src/tests`, kernel toolchain): `test_device_registry`
  does not link (`PartitionWriteWithAdmission`), same sources as main.

## Build and test results (12 Dec, this tree, before commit)

Kernels, compile and link only (no hardware, no QEMU), clang 18 Release:
- RTX smoke options (`build_rtx_smoke_files.py` KERNEL_FLAGS + NV_GSP +
  IA32_ENTRY): OK, BROOK.elf 11,324,768 B.
- RTX pairing set options (`build_rtx_pairing_set.py` KERNEL_OPTIONS, dummy
  worker digest): OK, 11,542,064 B.
- Dell (`build/proof/build-kernel.sh` options): OK, 9,692,528 B (cap 16 MiB).
- Dell + `BROOK_GENERIC_DELL_MEDIA` + `BROOK_GENERIC_DELL_GLASS`: OK,
  9,889,912 B.
- Default `scripts/build.sh Release` kernel and loader: OK. Generic loader
  (dummy `BROOK_GENERIC_BOOT_PUBLIC_KEY`): OK.
- Pairing workers: the RTX worker (`build_debug_pairing_worker.py`) is
  byte-identical to main's; the generic worker (`--generic`) builds.

Host tests, `ctest -LE stress -j8`, nix-shell host toolchain:
- main 171d88e36: 534/540 pass (6 pre-existing, listed above).
- Dell 93d6d7c54: 529/571 pass (42 fail; all are non-building targets).
- Merge: 565/606 pass. The 41 failures are all pre-existing in a parent:
  main's 4 (`test_brook_profile`, `test_debug_paired_helper`,
  `test_rtx_paired_command`, `test_gpu_capture_queue`) and Dell's
  toolchain-only 37 (`test_generic_startup*`, `test_signed_boot_pair`,
  `test_dell_receiver_scope`). With the Dell toolchain those 37 pass on the
  merge.

## Follow-up: slot-local Clearwater shell (generic installs)

The merged kernel speaks shell wire 32. The Dell's installed
`/nix/boot/CWSHELL.ELF` speaks 23, and the 23 to 32 change is not additive
(fields inserted in the middle of `ChromeShellModel`, new ops, registration
now checks the snapshot size and feature row count), so a compat path would
need frozen copies of the old model types. Instead a signed capsule may carry
`BOOT/CWSHELL.ELF` built for its own kernel. On `BROOK_GENERIC_INSTALL`
kernels, an exec of exactly `/nix/boot/CWSHELL.ELF` runs `/boot/CWSHELL.ELF`
when that is a regular file, and the shell service accepts either path. The
installed supervisor and INIT.RC are unchanged. A capsule without a shell, and
every older kernel (the B slot), keeps the installed shell, so rollback stays
per slot. Host test: `test_generic_shell_path`.
