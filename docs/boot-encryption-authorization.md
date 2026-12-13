# RTX boot encryption authorization

The EFI loader can authorize a selected RTX kernel and INITRD for the
encrypted-volume unlock path. The loader continues ordinary boot selection
when authorization fails, including a fallback to PREV. Authorization
alone confers no permission to access a disk or hand a key to the kernel.
The successful result carries the compiled signer, role, minimum security
version and admitted pair version for a later measurement step.

## Loader configuration

Set both `BROOK_BOOT_ENCRYPTION_KEY` (32-byte Ed25519 public key in lowercase
hex) and `BROOK_BOOT_ENCRYPTION_MIN_VERSION` (a positive decimal value that fits
in a uint32) in the standalone EFI CMake build. The compiled RTX normal-boot
role is 1. Generic loaders omit both options. The compression verifier continues
to use its own configured key.

The signing authority must assign a security version before signing the proof.
Increasing the minimum version requires replacing the trusted loader. The floor
assumes that firmware boots a trusted loader with the intended configuration.

## Version 1 proof format

The exact 152-byte `ENCBOOT.BIN` file holds the following values.

| Byte offset | Length | Value |
| --- | --- | --- |
| 0 | 16 | ASCII `BROOK-ENC-BOOT1` followed by a NUL byte |
| 16 | 4 | Role 1 as a little-endian uint32 |
| 20 | 4 | Security version as a little-endian uint32 |
| 24 | 32 | SHA-256 of the exact stored kernel file |
| 56 | 32 | SHA-256 of the exact stored INITRD file |
| 88 | 64 | Ed25519 signature of the first 88 bytes |

Hash the whole file in each case. For compressed payloads this includes the
capsule header, signature and compressed bytes as stored. The loader checks
those digests against the bytes used by the ordinary pair-selection path and
verifies the proof with the compiled public key.

For a manual fixture, put the sidecar at the ESP root for a root stick set,
inside `PREV` or `PREV2` for the corresponding legacy slot, or in the
`SETS/<id>` directory for a catalog entry. Only the chosen slot's proof is
considered. Recovery, configured-file fallback, and Dell pair selection leave
the volume locked. A missing, malformed or mismatched proof also leaves the
volume locked. A debug-text boot prints the result. Version 1 authorizes
the pair for inspection and always leaves the volume locked.

## Version 2 proof format

Version 2 uses the domain `BROOK-ENC-BOOT2`, followed by the same role and
security version fields, then an extra little-endian uint32 at byte 24.
The only defined bit is bit 0, which authorizes the kernel's
`BootVolumeKeyRef` version 1 contract. The kernel and INITRD digests begin
at bytes 28 and 60. The signature covers the first 92 bytes, and the complete
proof is 156 bytes. An unknown bit makes the proof invalid.

`scripts/boot_encryption_signing_bytes.py KERNEL INITRD VERSION OUTPUT`
prepares the unsigned 92-byte prefix. Supply the exact stored raw kernel ELF
and raw INITRD. It derives the bit from the linked kernel's structured
`.brook_capabilities` section. Only a build with the real encrypted-volume
consumer advertises `brkvol-key-handoff:1`. The disposable kernel test mode
and guarded recovery kernels leave it absent. Enable `volume-encryption` in
the production kernel's boot feature settings and leave the kernel's
disposable `tpm-seal` path disabled. The owner signs the prefix and appends the 64-byte detached
Ed25519 signature. The helper never handles a key.

The loader considers version 2 for key delivery on a verified RTX root,
PREV or PREV2 stick set, or the active RTX catalog entry. Catalog fallback,
F5 recovery, Dell slots and the configured-file fallback boot with encrypted
storage locked. (Until 13 Dec, PREV and PREV2 were locked too; they unlock now
because each set carries its own proof, below, under the same loader.)

### Where the proof lives (13 Dec, reseal option B)

For the selected stick set the loader reads, in order:

1. the sidecar `ENCBOOT.BIN` (`PREV\ENCBOOT.BIN`, `PREV2\ENCBOOT.BIN`, or
   `SETS/<id>/ENCBOOT.BIN` for a catalog entry);
2. for a stick set, one line `ENCBOOT=<312 lowercase hex digits>` in that
   set's `BROOK.CFG` (`PREV\BROOK.CFG`, `PREV2\BROOK.CFG`);
3. a compiled `BROOK_BOOT_ENCRYPTION_PROOF`, root set only (transition
   builds; no longer used by the RTX set builder).

The RTX updater installs, archives and verifies `BROOK.CFG` with its pair,
so the proof follows the pair into `PREV` and `PREV2` with no manifest change,
and the loader binary is the same for every set. A kernel or INITRD push
therefore leaves PCR 4 unchanged, and the TPM-only slot keeps unlocking. The
line only transports bytes: it is verified exactly like a sidecar (compiled
key, floor, this exact pair), and two `ENCBOOT=` lines, upper-case hex or a
wrong length are rejected. The loader's configuration parser ignores the key.

Before automated rollout, the updater must publish and verify the proof with
its selected pair, preserving it when a slot moves. Before an authorized pair
can unlock, the loader must also bind the configured disk and partition,
perform its TPM measurements, and pass a checked handoff.

## PCR measurement and cap

The EFI measurement primitive accepts a verified authorization, checks that
the TCG2 protocol reports a present TPM, an active SHA-256 bank and support for
the TCG2 event log, then submits a PCR 12 event through `HashLogExtendEvent`.
The event bytes are SHA-384 over the following concatenation.

| Field | Encoding |
| --- | --- |
| Domain | ASCII `BRKPCR12 authority v2` followed by a NUL |
| Signer | The 32-byte public key from the verified authorization |
| Role | Little-endian uint32 |
| Security floor | Little-endian uint32 from the trusted loader configuration |

TCG2 hashes these event bytes for each active bank. Image hashes and the
admitted image version are excluded from the authority event, so a release
within the same verified authority and floor reproduces its value. The
loader never extends firmware-owned PCR 4 or 7 here.

After the caller completes unlock and any reseal, it can extend PCR 12 with
the ASCII bytes `brook: volume unlocked` without a terminating NUL. Both
events require an exact `EFI_SUCCESS` result. A warning or error permanently
closes the attempt because the firmware may already have changed the PCR.
Only a confirmed cap allows the caller to publish a key handoff.

The normal loader calls the primitive through the volume provider only for
an eligible version 2 pair with a configured volume identity.

## Loader updates: TPM pre-seal (13 Dec, reseal option C)

PCR 4 includes the firmware's Authenticode hash of the loader, so a new
loader would normally need the recovery key once. Before an authorized
promotion (`BOOT_STICK_LOADER_PROMOTE`, signed by the update signer) the
production kernel seals an extra TPM-only slot for the staged loader:

- The loader hands over, beside the key (timing bit 19, `BootTpmContext`, no
  secrets), the PCR 4, 7 and 12 values it read after the authority event and
  before the cap, and the SHA-256 digests of this boot's PCR 4 events from the
  TCG2 log.
- The kernel replays those digests and requires the result to equal PCR 4,
  requires exactly one `EV_EFI_BOOT_SERVICES_APPLICATION` event whose digest
  equals its own Authenticode hash of `EFI/BOOT/BOOTX64.EFI`, then replaces
  that digest with the staged loader's hash (`src/shared/update/pcr4_prediction.h`).
- It seals a new slot labelled `tpm-next` to {predicted PCR 4, PCR 7, PCR 12}
  with transient TPM objects only (CreatePrimary, Create, FlushContext through
  `tpm2::SealCommandAllowed`), writes it to a free header slot and commits the
  header. The old slot stays, so the old loader still unlocks.
- A refusal (no context, replay mismatch, no free slot, TPM error) is logged in
  `/proc/brook_cryptvol` and never blocks the promotion; the next boot then
  asks for the recovery key once and the loader reseals as before.

PCR 7 and 12 are carried over, so the prediction holds only when the staged
loader keeps the Secure Boot state, authority key, role and floor. A floor
change still needs the recovery key once.

On a confirmed root or catalog boot unlocked by a TPM-only slot whose policy
matches the boot's PCRs, the kernel removes other TPM-only slots bound to the
same TPM whose policy differs (an old loader's). It sends no TPM command and
skips trial and fallback boots. The boot volume's VMK stays in kernel memory
only when the loader supplied this context, so the header can be re-MACed.

## Bound volume and EFI credential provider

The optional `BROOK_BOOT_ENCRYPTION_VOLUME_V1` EFI CMake setting enables the
provider. Its value consists of 136 lowercase hex digits encoding 68 bytes.

| Byte offset | Length | Field |
| --- | --- | --- |
| 0 | 16 | GPT disk GUID in on-disk byte order |
| 16 | 16 | GPT data partition GUID in on-disk byte order |
| 32 | 16 | BRKVOL1 UUID in on-disk byte order |
| 48 | 4 | One-based GPT partition number, little-endian |
| 52 | 8 | First 512-byte LBA, little-endian |
| 60 | 8 | Count of 512-byte sectors, little-endian |

The loaded ESP must resolve to a unique whole disk with a USB messaging node.
Both GPT copies must agree and match the named disk and extent. The provider
then checks both BRKVOL1 header banks, matches the UUID and refuses an active
rekey. GPT labels play no part in selecting the encrypted volume.

After the authority event and a SHA-256 PCR 4, 7 and 12 snapshot, the provider
tries the local TPM-only slot. The EFI console offers P for passphrase, R for
the recovery key and Esc to skip. It reads credentials without echo, allows
three bounded attempts and times out each attempt after two minutes. It
identifies a bad recovery-key checksum separately. Type passphrases in NFC
form. The console encodes supported UEFI characters directly to UTF-8.

A successful human credential can refresh an existing TPM-only slot tied to
the same TPM before the cap. The provider restricts writes to the two bound
header banks through the shared reseal API and flushes each bank before
continuing. It reports human authentication and the reseal step independently.
An uncertain write or flush suppresses the key result. Credentials, temporary
keys, and TPM buffers are cleared when the operation finishes.

The provider yields a private key result only after the cap is confirmed and
the selected medium still matches. The loader places that key in a dedicated
zero-padded page below 4 GiB. It advertises the reference only after the final
firmware memory map proves that this page has an exact, separate Reserved
descriptor. It repeats that check if ExitBootServices needs a new map and
scrubs the key on any rejected handoff.
