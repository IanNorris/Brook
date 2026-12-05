# Generic Dell boot formats

The generic Dell EFI target can verify and load a signed pair. This is a development path. Kernel data-volume resolution, write admission and trial-attempt persistence are not ready for an installed system.

## Local configuration

Both documents use printable ASCII and LF or CRLF. Space around keys and values is ignored. Blank lines and whole-line `#` comments are accepted. A file is limited to 1,024 bytes, and each line to 128 bytes. Unknown fields, repeated singleton fields, invalid characters, and conflicting slot declarations report a one-based line number. Missing required fields and other file-wide errors report line zero. A caller supplies the filename when reporting the diagnostic.

`VOLUMES.CFG` requires `version=1`, `esp=partuuid:<GUID>` and `data=partuuid:<GUID>` or `data=label:<label>`. GUIDs are dashed and nonzero, with case-insensitive hex. The parser converts them to GPT on-disk byte order. The data label is case-sensitive and bounded to the 16-byte ext2 label size. The same partition cannot fill both roles. Up to eight repeated `write-allow=partuuid:<GUID>` lines record distinct explicitly listed GPT partitions. The later resolver must reject a label that identifies zero or multiple volumes, and must check the ESP against the actually loaded image's device.

`SLOTS.CFG` requires `version=1` and `confirmed=A` or `confirmed=B`. It may name the inactive slot as `previous` or `trial`. In a two-slot layout, a trial occupies the slot that could otherwise be previous, so the fields cannot appear together. An eligible trial is attempted first, followed by confirmed and verified recovery. Without a trial the order is confirmed, previous if present, then verified recovery. The trial eligibility decision is advisory. A skipped trial is not a fallback. If the slots file is absent or malformed, the policy's only candidate is verified recovery.

Config supplies data and fixed slot choices only. A trusted generic release public key authenticates every candidate before it can run.

## Fixture EFI target

Configure the usual pinned UEFI toolchain with `-DBROOK_GENERIC_BOOT_PUBLIC_KEY=<64-digit-lowercase-hex-release-public-key>` and build `bootloader_generic_dell` to produce `BROOKGEN.efi`. The key is a generic build trust pin. Configure legacy compressed loaders separately. The generic target reads `BROOK/VOLUMES.CFG` and `BROOK/SLOTS.CFG` on the ESP that loaded it. It reads each candidate's `PAIR.SIG`, `KERNEL.ELF` and `INITRD.IMG` from fixed directories `BROOK/SLOTS/A/`, `BROOK/SLOTS/B/` and `BROOK/RECOVERY/`.

The loader attempts confirmed, then previous when configured, followed by signed recovery. It reports any configured trial as skipped pending attempt persistence. Setting the desired normal slot as confirmed directly is the fixture's way to choose A or B. F5 selects only the signed recovery directory. If all candidates fail, the loader halts with a signature failure message. Its binary excludes the legacy selectors, update catalog, raw kernel and optional unsigned initrd paths.

Before considering a normal slot, the loader resolves the actual Loaded Image handle's device path and partition Block I/O. It requires a single GPT path and consistent partition media bounds, and matches the configured ESP PARTUUID to that path. Missing or malformed volumes and an unanchored ESP select signed recovery, without trying a normal slot. F5 selects signed recovery directly.

A successful normal boot advertises a 216-byte version-1 volume record at the end of the unchanged version-5 BootProtocol prefix. This record carries the loaded ESP identity and geometry, the normalized data selector and the explicit write UUID list. Recovery does not advertise it. The kernel takes a validated copy before reclaiming the handoff storage. A later kernel resolver must confirm the real data partition and reject missing, duplicate or dirty candidates before mounting or authorizing writes. This record alone authorizes no writes.

## Signed pair manifest

`PAIR.SIG` is exactly 192 bytes. Its first 128 bytes are a fixed header and its final 64 bytes are an Ed25519 signature. Sign the ASCII domain `BROOK-SIGNED-BOOT-PAIR-V1` followed by one NUL and the exact header bytes. The verifier takes the release public key from its caller's trust pin. The complete verified manifest SHA-256 identifies the release pair.

| Offset | Type | Content |
| --- | --- | --- |
| 0 | 8 bytes | `BRKPAIR1` |
| 8 | Little-endian u32 | Role 1 for normal or 2 for recovery |
| 12 | Little-endian u32 | Reserved, zero |
| 16 | Little-endian u64 | Exact kernel bytes, 64 through 16 MiB |
| 24 | Little-endian u64 | Exact initrd bytes, 512 through 64 MiB |
| 32 | 32 bytes | SHA-256 of the exact kernel file |
| 64 | 32 bytes | SHA-256 of the exact initrd file |
| 96 | 32 bytes | SHA-256 of canonical `INSTALL.INV` bytes for normal, zero for recovery |
| 128 | 64 bytes | Strict Ed25519 signature |

A normal manifest can move between slots A and B. Recovery has a separate signed role. The manifest carries no machine identity, writable partition, file path or key. The C++ verifier checks the signature before it exposes read lengths, then verifies both full buffers within the signed sizes. It checks the kernel ELF using the existing shared validator and checks the initrd's minimal raw boot-sector marker. Only the same verified buffers may be given to the loader. This version uses raw artifacts.

The host library in `scripts/signed_boot_pair.py` verifies the signature, sets read bounds, checks exact payload hashes and compares the canonical inventory bytes. Canonical inventory construction and full directory verification are installer responsibilities. The inventory covers release-owned boot and data files, excluding the manifest/signature files and generated local config. The installer must also verify useful structure on the staged initrd, for example with a non-writing FAT consistency check, before disk selection or any target writes. The Python wire verifier does not perform that structural check. The boot path does not rehash mutable user data.

The cross-language fixture uses the public deterministic seed with byte values 0 through 31. It is only for tests. Its signed vector was generated by the Python encoder and is checked by the C++ verifier using Monocypher. Neither library selects or stores a production signing key.
