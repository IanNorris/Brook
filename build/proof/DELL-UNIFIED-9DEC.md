# Dell unified candidate, 9 Dec (WP3, Option A)

Branch `claude/dell-unified-9dec` starts at `e9e9844c1` (codex/dell-unified-source-6dec), with no source
change. The managed updater (8f87398a) is **not** included; Ian decides that later. Installer pin
`dc4469ee` (separate lineage, not merged). Artefacts and evidence:
`/data/Programming/Brook/dell-smoke/unified-9dec/`.

## Pairing integration point

The coordinator may later add Dell pairing deltas. Merge them on this branch, then rerun the
pipeline in this order. Every step is parameterized, and the release delta is a plan, not code:

1. `build/proof/build-kernel.sh` (generic install, pairing runtime, -Os; refuses > 8 MiB)
2. `build/proof/build-userspace.sh <out>` (BRKPAIR.ELF, CWSHELL.ELF, `debug`) plus
   `nix-build tools/brook-settings-pkg` (Settings, linked against the Dell closure)
3. `initrd/build-initrd.sh` (fresh modules, symbol check, default INITRD, unsigned capsule)
4. `kit/make-variant.py fixture|production` (PLAN.json: replace/add rows; add new root files there)
5. `kit/unified-owner-release.py prepare|finalize` (rescue guest, KVM)
6. `kit/unified-accept.py preflight|install|normal|recovery|fsck`

The copies under `build/proof/{kit,efi,initrd}` are the scripts as run. The live copies are in the
dell-smoke directory.

## What changes against the installed d7880da5

- Kernel: unified e9e9844c, `BROOK_GENERIC_INSTALL=ON BROOK_GENERIC_PAIRING_RUNTIME=ON
  BROOK_KERNEL_OPTIMIZE_SIZE=ON`, keyless (no operator file).
- INITRD: fresh PS2_KBD/PS2_MOUSE/SCHED_EEVDF/bootstrap XHCI modules (ABI 67, 167 exports resolve).
  BusyBox, E2FSCK, FATFSCK, PANICLOG and HWUPSYS are byte-identical to the signed default.
  HWUPSYS keeps its d7880da5 bytes. Its source gained a BRIDGE_V3 claim/await step (d402846a). The
  old helper therefore fails closed for paired Update, which the Dell does not offer (Command only).
- Root (/nix): `boot/CWSHELL.ELF` (wire 23), `boot/drivers/XHCI.MOD`, `boot/INIT.RC` (d7880da5
  bytes), Settings binary inside the existing store path `19azwfs7…-brook-settings-0.1` (same
  RUNPATH/interpreter as the Dell closure; .desktop and icon unchanged), new `boot/BRKPAIR.ELF` and
  `bin/debug` (root:root 0755). `bin` is not on the terminal PATH: run `/nix/bin/debug enable`.
  Settings > Remote debugging is the primary entry.
- EFI: the production loader is unchanged. Its source predates e4615968 (verified-kernel digest
  handoff), so the optional panic-identity digest stays absent. The kernel handles that, because
  old loaders omit the tag.

## Results (fixture key only)

- Host: `ctest -LE stress` (src/tests/host, clang 18): 540/552 passed in the plain environment.
  With the pinned python env, nacl/cairosvg/openssl tests also pass. These remain and are all
  pre-existing at e9e9844c (no source change on this branch):
  - Not built (host-harness compile/link drift): test_inotify_core, test_gpu_capture_queue,
    test_window_surfaces, test_syscall_user_memory and test_fat_image_ext2.
  - test_selected_qemu needs libext2fs (environment).
  - test_brook_profile: the compat desktop drvPath pin no longer matches, because the Settings
    sources changed.
  - test_chrome_goldens: 476/1073 taskbar/launcher goldens drift and were never regenerated
    after d7880da5.
- Dell syntax units: 19 + 5 async PASS (`check-dell-syntax.py` and `check-dell-async-syntax.py`
  against the full unified build).
- Installer dc4469ee: test_install_dell_linux 17, test_dell_linux_install_contract 2,
  test_dell_install 5 and test_verify_dell_install_release 15 all OK.
- Module imports: 5 modules, 167 exports, all resolve. Kernel 6,780,504 B (<= 8 MiB).
- EFI control rebuild reproduces production 3e472c44 byte-for-byte. Fixture loader `109f8ffb…`.
- Release continuation: prepare and finalize in the rescue guest passed. The delta exactly
  matches the plan. Inventory `d977ac48…`.
- KVM (attempt fix-2, 4 GiB, NIC-free): install, normal, Recovery and fsck all passed.
  - Normal: PS/2 protocol 4, checked guest power-off, and
    `BRIDGE_V3_LOCAL build=e9e9844c1 operators=0 ready=0` with no pairing-worker error.
  - Recovery: 0 block writes.
  - fsck: FAT and ext2 clean.
