# Porting claude/tpm-encryption-11dec to the Dell line (main)

Branch `claude/tpm-encryption-11dec` starts at the RTX primary tip 4b40ce075.
Nothing here is enabled on any hardware set: every kernel part is behind the
CMake option `BROOK_VOLUME_ENCRYPTION` (OFF) and, inside it, the boot flags
`volume-encryption` and `tpm-seal` (both default off).

## Commits

| Commit | What | Ports to main |
|---|---|---|
| 218de3908 | `tools/brookvol` Python prototype (cherry-pick of 7feca7ce6) | clean (new files) |
| d602102e6 | `src/shared/crypt` (brkvol + primitives), `src/third_party/bearssl`, `test_brkvol`, `brkvolctl`, `test_brkvolctl.sh` | clean except `src/tests/host/CMakeLists.txt` (append-only conflict) |
| fc2cfce94 | `src/kernel/src/tpm2/*` seal library, `test_tpm2_seal` + transcript | clean except `src/tests/host/CMakeLists.txt` |
| 8fc699b4e | kernel hooks: `cryptvol.{h,cpp}`, `tpm.cpp/.h`, `kernel.cpp`, `shell.cpp`, `platform_power.cpp`, kernel `CMakeLists.txt`, `feature_flags.h`, QEMU proof harness | **needs the RTX TPM driver and feature-flag registry first** |
| f5195d6e6 and later | cryptvol fixes, spec, docs | follow 8fc699b4e |

`git merge-tree --merge-base=4b40ce075 main HEAD` (11 Dec, main 05fd57ea9) reports:

- **modify/delete:** `src/kernel/src/tpm.cpp`, `src/kernel/src/tpm.h`,
  `src/shared/update/feature_flags.h`. main has no TPM driver (`tpm.cpp`,
  `tpm_crb.h`, `tpm_fifo.h`, `tpm_wire.h`, `tpm_deadline.h`) and no boot
  feature-flag registry (`feature_flags.h`, `boot_features.*`).
- **content:** `src/kernel/CMakeLists.txt`, `kernel.cpp`, `shell.cpp`,
  `platform_power.cpp`, `src/tests/host/CMakeLists.txt`. All of these are small
  insertions next to code that moved; resolve by re-inserting the hunks.

## Recommended order for the Dell

1. Port the self-contained parts first; they need nothing from the RTX line:
   `src/shared/crypt/`, `src/third_party/bearssl/`, `src/kernel/src/tpm2/`,
   `src/tests/test_brkvol/`, `src/tests/test_tpm2_seal/`, `tools/brookvol/`,
   `docs/brkvol1-format.md`, plus the host CMake block (brook_crypt_host,
   test_brkvol, brkvolctl, test_brkvolctl, test_tpm2_seal). `tpm2_client.cpp`
   needs only `src/shared/update/payload.h` (BrookSha256), which main has.
2. Port the RTX TPM driver (P1 fd14f6056, P2 895e62b93 and their parents) to
   main. That is a separate, already-reviewed change set; Ian gates it (Dell first).
3. Then the kernel hook commit. On main, replace the two boot flags with what
   the Dell uses for boot-time switches (for example an `/etc` marker in the
   initrd) or bring the flag registry along. `cryptvol.cpp` reads the flags only
   in `ReadFlags()`; that is the single place to change.
4. `kernel.cpp`: the claim hook sits in the virtio GPT loop, before
   `ProbeAndMountDevice`. For the Dell's real data partition it must also sit in
   the AHCI partition path (not done on either line yet).

## Flags and options

| Name | Kind | Default | Meaning |
|---|---|---|---|
| `BROOK_VOLUME_ENCRYPTION` | CMake | OFF | compile crypt library, tpm2 client and cryptvol into the kernel |
| `BROOK_CRYPTVOL_QEMU_TEST` | CMake | OFF | disposable QEMU kernels: flags default on, test secrets from initrd files; refuses hardware options |
| `BROOK_CRYPTVOL_ROLE` | CMake string | `dev` | role string measured into PCR 12 |
| `volume-encryption` | boot flag | off | claim BRKVOL1 partitions, unlock, mount at `/mnt/crypt` |
| `tpm-seal` | boot flag | off | arm the seal command path, PCR 12 authority + cap, TPM unlock/enrol |
