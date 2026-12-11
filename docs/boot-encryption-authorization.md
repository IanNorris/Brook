# RTX boot encryption authorization

The EFI loader can authorize a selected RTX kernel and INITRD for the future
encrypted-volume unlock path. The result stays inside the loader. In this
revision the loader leaves the volume locked after either result and continues
ordinary boot selection, including a fallback to PREV. Authorization alone
confers no permission to access a disk or hand a key to the kernel.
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

## Proof format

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
volume locked. A debug-text boot prints the result.

Before automated rollout, the updater must publish and verify the proof with
its selected pair, preserving it when a slot moves. Before an authorized pair
can unlock, the loader must also bind the configured disk and partition,
perform its TPM measurements, and pass a checked handoff.
