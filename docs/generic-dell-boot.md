# Generic Dell boot formats

The generic Dell EFI target can verify and load a signed pair. This is a development path. Kernel data-volume resolution, write admission and trial-attempt persistence are not ready for an installed system.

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

The loader attempts confirmed, then previous when configured, followed by signed recovery. It reports any configured trial as skipped pending attempt persistence. Setting the desired normal slot as confirmed directly is the fixture's way to choose A or B. F5 selects only the signed recovery directory. If all candidates fail, the loader halts with a signature failure message. Its binary excludes the legacy selectors, update catalog, raw kernel and optional unsigned initrd paths.

Before considering a normal slot, the loader resolves the actual Loaded Image handle's device path and partition Block I/O. This first Dell SATA profile requires a PCI root, a chain of one or more PCI nodes, directly attached SATA with LUN 0, and a single GPT partition node. The PCI I/O locator must consume exactly the controller path, and its reported device and function must match the final PCI node. The loader checks partition media bounds and matches the configured ESP PARTUUID to the loaded partition. Missing or malformed volumes and an unsupported or unanchored boot device select signed recovery. F5 selects signed recovery directly.

A successful normal boot advertises a 216-byte version-1 volume record at the end of the unchanged version-5 BootProtocol prefix. This record carries the loaded ESP identity and geometry and the normalized data selector. Its former write-list fields are reserved and must be zero. An 80-byte version-1 tail carries the scheduler choice and explicit operator public keys. A separate tag advertises the 400-byte version-1 access record, which carries the normalized lists, write-list presence and removable ceiling. The tag is required even when `[access]` is absent. Recovery carries none of these blocks. The kernel takes validated copies before reclaiming the handoff storage. The resolver must require the new access tag before authorizing generic writes and must confirm the real data partition, rejecting missing, duplicate or dirty candidates before mounting or authorizing writes. This intermediate build is for host fixtures only.

The independently tagged 56-byte version-1 storage record carries the PCI segment, bus, device and function, SATA physical port, and actual GPT ESP identity and geometry. A normal handoff also has to agree with the volume record. Verified recovery can receive this storage record when the loaded device is independently anchored, even when config is unusable. It receives no normal install policy. An unsupported transport or ambiguous path still permits verified recovery with no storage anchor. The record is descriptive. Kernel device matching and checked repair admission are separate steps.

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
