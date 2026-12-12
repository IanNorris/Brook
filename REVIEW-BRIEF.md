# Review brief: BRKVOL1 volume encryption + TPM sealing (claude/tpm-encryption-11dec)

For Codex/Astra, morning of 11 Dec. Host and QEMU only. **Nothing here has run
on hardware, and nothing may until Ian approves the items in section 6.**

Design: `/data/Programming/Brook/notes/night-9dec/pq-encryption-design.md`
(sections 4, 5, 5.4; Ian's answers incl. item 11, 11 Dec). Frozen format:
`docs/brkvol1-format.md`. Port notes: `PORT-TO-DELL.md`.

## 1. What changed

| Area | Files |
|---|---|
| Format library (C, freestanding, kernel + host) | `src/shared/crypt/brkvol.{h,c}` |
| Primitives | `src/shared/crypt/crypt_prims.{h,c}`: SHA-384/512, HMAC, HKDF (Monocypher), AES-256 / GCM / XTS on vendored BearSSL constant-time `aes_ct64` + `ghash_ctmul64` (`src/third_party/bearssl`, unmodified upstream files + `inner.h` shim) |
| Host tool | `tools/brookvol/brkvolctl.cpp`: format, inspect, check, add-passphrase, add-recovery, remove-slot, rekey (full re-encryption with checkpoints), decrypt |
| TPM 2.0 seal client | `src/kernel/src/tpm2/tpm2_wire.h` (marshalling + **allowlist**), `tpm2_client.{h,cpp}`, `tpm2_brkvol.{h,cpp}` |
| Kernel (compiled only with `BROOK_VOLUME_ENCRYPTION=ON`) | `cryptvol.{h,cpp}`; hooks in `tpm.cpp/.h` (seal transport), `kernel.cpp` (claim + boot unlock), `shell.cpp` (`cryptvol` command), `platform_power.cpp` (key wipe before the final TPM Shutdown) |
| Flags | `volume-encryption`, `tpm-seal` appended to `kFlags`, both default **off** |
| Tests | `test_brkvol`, `test_brkvolctl`, `test_tpm2_seal`; harness `tools/brookvol/qemu_cryptvol_proof.py` |

**Owner decision (Ian, 11 Dec): TPM-only slots.** Dev/test machines unlock with
no PIN. A slot may hold the factor set {TPM} alone (mask 0x4); the KEK comes only
from the TPM-sealed 32-byte secret (PolicyPCR 4/7/12, noDA, no NV, no persistent
handles). `cryptvol enroll` with no argument enrols TPM-only; `cryptvol enroll
tpm-pin FILE` keeps TPM+PIN. Passphrase and recovery slots stay. The post-unlock
PCR 12 cap and the binding-id check are unchanged. Trade-off (recorded in design
5.4): no knowledge factor, so security rests on the PCR binding (loader, Secure
Boot state, update authority) plus possession of the disk **and** that TPM.

## 2. Where to look hardest (risk areas)

### Crypto correctness
- `crypt_prims.c`: the SHA-384 IV swap on Monocypher's SHA-512 context (layout
  `static_assert`ed), GCM (96-bit IV only, tag compared in constant time,
  plaintext wiped on failure), XTS tweak handling (128-bit LE unit number, whole
  units only, K1 != K2 refused). KATs: 172 XTS (NIST + 12 pyca 4096-byte units),
  128 GCM, 129 each SHA-384/512, HKDF and HMAC vectors in `src/tests/test_brkvol/kat.txt`
  (`tools/brookvol/gen_c_kats.py` regenerates them).
- `brkvol.c`: AAD construction (56-byte header AAD ‖ slot index ‖ slot[0,2944)),
  KEK ikm ordering, the MAC-after-unwrap key commitment, newest-copy-only
  selection, rekey previous-VMK wrap. The C library reproduces every slot of the
  Python prototype's vector image byte for byte and interoperates both ways with
  `brookvol.py`.
- Argon2id is Monocypher's; its memory comes from callbacks and is capped
  (kernel 1 GiB, host 4 GiB). A header asking for more is skipped, not obeyed.
- `cryptvol.cpp` block adapter: sub-unit read-modify-write under a per-volume
  KMutex with one bounce unit (wiped after use). Writes encrypt in the bounce
  buffer, never in the caller's page. Simple, slow, correct first; per-CPU
  bounce and AES-NI are later (design 7).

### TPM command set (`tpm2_wire.h` `SealCommandAllowed`)
The kernel's seal path refuses any command this function rejects; the host test
checks every recorded command against it and checks forbidden shapes.
- Allowed: GetCapability (caps 0/5/6/8), PCR_Read, PCR_Event **PCR 12 only**,
  CreatePrimary **owner hierarchy, byte-exact Brook SRK templates only**, Create
  (exact sealed-object attributes, 32-byte policy, no auth value), Load, Unseal
  (policy session only), StartAuthSession (TPM_RH_NULL/NULL: unsalted, unbound,
  policy, SHA-256, no symmetric), PolicyPCR, PolicyGetDigest, FlushContext
  (transient/session handles only).
- Every authorization is an empty password session or a policy session with an
  empty HMAC: **no auth value is ever presented to the TPM**, so nothing can be
  counted by the dictionary-attack logic. The sealed object and SRK are `noDA`.
- Never: NV_*, EvictControl, persistent handles (0x81…), Clear/ClearControl,
  ChangeEPS/PPS, HierarchyControl, DictionaryAttackLockReset/Parameters,
  HierarchyChangeAuth, Startup, Shutdown (the diagnostic path keeps Shutdown).
- SRK creation is refused when `TPM_PT_PERMANENT.ownerAuthSet` is set, so a
  Windows-owned TPM never sees a wrong owner authorization.
- `tpm.cpp` `TpmSealTransact`: shares the owner/busy guard, the sticky
  uncertainty flag and the final-shutdown seal with the diagnostic path; nothing
  runs until `tpm-seal` armed it. CRB/FIFO transfers gained a `capacity`
  parameter whose default keeps the old 27-byte diagnostic shape check.

### Failure paths
- PCR mismatch: PolicyGetDigest is compared with the stored policy and Unseal
  is **not sent**; all handles flushed (`test_tpm2_seal`, QEMU pcr12/loader phases).
- Foreign TPM: binding id mismatch means the unseal callback is never called and
  zero TPM commands are sent for that slot (`test_tpm2_seal`, `test_brkvol`).
- Wrong PIN: the TPM unseal succeeds (PCR policy only), the AEAD wrap fails in
  software; the TPM never sees the PIN.
- Torn header write: checksum drops the copy, older copy wins. Tampered newest
  copy: E_TAMPER, no fallback.
- Interrupted rekey: the kernel refuses to mount (finish with brkvolctl).

### DA safety
- Nothing in this path can increment `lockoutCounter`; QEMU shows it flat at 0
  across every boot (section 4). swtpm only counts a disorderly reset when a
  DA-protected authorization happened in that cycle; this path never makes one.

## 3. Known gaps and deviations (decide or fix before hardware)

1. **The kernel, not the loader, measures the authority and unlocks.** Design 5.3
   puts both in the EFI loader. In this branch a kernel that skips the
   measurement or the cap could unseal: the PCR 4 loader measurement only helps
   if that loader refuses kernels it did not verify. Before any TPM-only slot on
   hardware: move the PCR 12 authority event and the unlock into the loader, or
   make the loader refuse unsigned kernels whenever a TPM slot exists.
2. Kernel and initrd are not measured (by design: PCR 12 carries the signing
   authority, not image hashes). This relies on the loader's signature check.
3. The PCR 12 authority event has the role and the update-signer key but no
   **security-version floor** yet (design 5.4); rollback within one authority is
   not caught.
4. Passphrase/recovery prompts: not written. QEMU test kernels read secrets from
   initrd files (`BROOK_CRYPTVOL_QEMU_TEST`, which refuses hardware options).
5. Only virtio GPT partitions are claimed. The AHCI/NVMe/USB data partition paths
   are not hooked.
6. No automatic reseal after a loader update (design 5.4: "passphrase once, then
   resealed automatically"). Today: unlock with the passphrase, then `cryptvol enroll`.
7. Header writer does not refuse a higher minor version (spec section 8).
8. `cryptvol` handles volume 0 only in console commands.
9. Hybrid KEM slots (factor 8) are parsed and unwrapped by the library but there
   is no writer or ML-KEM code yet.

## 4. Results

- Host ctest (`build/host`): `test_brkvol`, `test_brkvolctl`, `test_tpm2_seal`,
  `test_tpm_wire`, `test_feature_flags`, `test_platform_power` pass. Full
  `ctest -LE stress`: see section 4.1.
- `test_tpm2_seal` replays a 94-command transcript recorded against swtpm
  0.10.1: TPM-only and TPM+PIN enrol + unlock, wrong PIN, foreign binding sends
  zero commands, PCR 12 cap and a different authority refuse without Unseal,
  binding stable across 4 TPM power cycles, lockoutCounter 0 throughout.
- Kernel: `BROOK_VOLUME_ENCRYPTION=ON` + QEMU test, and the default RTX profile
  (option off) both build.
- QEMU proof: section 4.2.

### 4.1 Full host ctest
`ctest -LE stress -j4` on `build/host`: 536 of 542 pass. The 6 others are
unrelated to this branch (no changed file is involved; not re-run at the base):
five targets do not build (`test_debug_pairing_desktop`: `static_assert(ShellServiceVersion==31)`
vs 32 in `chrome_shell_wire.h`; `test_debug_paired_helper`: missing
`debug_paired_helper_policy.h`; `test_rtx_paired_command`: `serial.h` include
path; `test_gpu_capture_queue`, `test_input_origin`: undefined
`MouseGetPositionTimed` / flight-recorder symbols), and
`test_brook_profile` (label `nix`) needs the nix profile environment.

### 4.2 QEMU proof (swtpm 0.10.1, OVMF with TPM, CRB through the ready-shim)
Kernel sha256 f72d0d67… (`BROOK_VOLUME_ENCRYPTION` + `BROOK_CRYPTVOL_QEMU_TEST`,
commit 5b1894fc3), set files-4b40ce07 (RTX tip), 4 GB guest, one swtpm state for
the whole run, swtpm restarted per boot with auto-shutdown disabled. Data disk:
virtio GPT partition formatted by `brkvolctl` (passphrase + recovery slots, ext2
payload with `proof.txt`). Logs: `/data/Programming/Brook/notes/night-9dec/tpm/cryptvol-proof-run2/`.

| Phase | Boots | Result | lockoutCounter |
|---|---|---|---|
| enrol | 1 | passphrase unlock (slot 0), ext2 mounted, `proof.txt` read through XTS; `cryptvol enroll tpm-only` → slot 2, `enroll tpm-pin` → slot 3 | 0 |
| tpm-only | 10 | every boot: unlocked via TPM-only slot 2 (factors 0x4), no secret supplied, mounted, `proof.txt` read, PCR 12 capped | 0 ×10 |
| tpm-pin | 1 | unlocked via TPM+PIN slot 3 (factors 0x5) | 0 |
| wrong-pin | 1 | TPM+PIN fails in software (`auth-failed`; the TPM never sees the PIN), then TPM-only slot 2 | 0 |
| pcr12 | 1 | different update signer in the initrd: PCR 12 differs, `pcr-policy-mismatch` at PolicyGetDigest, **TPM2_Unseal not sent**, volume stays locked | 0 |
| loader | 1 | one CHAR16 string byte of the Brook loader changed (PCR 4 differs, PCR 12 identical): same refusal, Unseal not sent | 0 |
| again | 1 | original media: TPM-only unlock works again | 0 |

All 16 boots: `Shutdown(CLEAR) rc=0x0`, lockoutCounter `[0 × 16]`. Run 1 (before
the `exact_factors` fix) found that a PIN-bearing unlock succeeded through the
lower-index TPM-only slot and tried the PIN against the passphrase slot; fixed
in 5b1894fc3. Run 1 also had one OVMF boot that failed to enumerate the USB
stick (firmware, before Brook); the harness now retries such a boot once (none
needed in run 2). The FIFO/TIS transport path was not exercised (CRB only).

## 5. How to run

```sh
nix-shell shell.nix --run 'cmake -S src/tests/host -B build/host -DCMAKE_CXX_COMPILER="$HOST_CXX" -DBROOK_ROOT=$PWD -G Ninja && ninja -C build/host -j6'
ctest --test-dir build/host -j4 -R 'test_brkvol|test_tpm2_seal'
# re-record the TPM transcript against a fresh swtpm:
src/tests/test_tpm2_seal/record.sh build/host/test_tpm2_seal
# QEMU kernel:
cmake -S src/kernel -B build/kernel-cryptvol -G Ninja -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/toolchains/kernel-x86_64-clang.cmake \
  -DCMAKE_BUILD_TYPE=Release -DBROOK_VOLUME_ENCRYPTION=ON -DBROOK_CRYPTVOL_QEMU_TEST=ON (+ the RTX profile options)
# proof (one QEMU at a time):
BROOK_SOCK_DIR=/tmp flock /tmp/brook-qemu.lock nix-shell shell.nix --run \
  'python3 tools/brookvol/qemu_cryptvol_proof.py build/kernel-cryptvol/BROOK.elf OUT --brkvolctl build/host/brkvolctl'
```

## 6. Needs Ian's approval before anything touches hardware

1. Expanding the kernel TPM allowlist beyond GetCapability + Shutdown to the
   seal set in section 2 (CreatePrimary under the owner hierarchy, Create, Load,
   Unseal, sessions, PolicyPCR/GetDigest, PCR_Read, PCR_Event on PCR 12,
   FlushContext). Dell first (Ian, 9 Dec answer 3).
2. Building any hardware kernel with `BROOK_VOLUME_ENCRYPTION=ON`, and turning on
   `tpm-seal` / `volume-encryption` on a machine.
3. Extending PCR 12 on real hardware (volatile, but it is shared PCR space; check
   nothing else on the machine uses PCR 12).
4. CreatePrimary on the RTX TPM, which BitLocker also uses (no NV and no
   persistent handle, but it is still a new command class there). The
   ownerAuthSet read-only check comes first.
5. TPM-only slots on any machine with data worth a knowledge factor (the 11 Dec
   decision covers dev/test machines).
6. Gap 1 in section 3 (loader vs kernel unlock) resolved, or explicitly
   accepted for dev machines.
7. Formatting any real partition as BRKVOL1 (the Dell's new data partition first,
   per answer 1), and where its recovery key is shown and kept.
8. The Argon2id defaults for the Dell (m=256 MiB, t=3, p=4 measured on the host;
   calibrate to 1–2 s on the Dell).
