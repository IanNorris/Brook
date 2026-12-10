# Dell input diagnostics d2ea6990: owner signing (supersedes 918adde1, 10 Dec)

Do not sign 918adde1: its diagnostics are inert under the installed loader. Sign the d2ea6990 kit.
It signs two diagnostic arms for the **inactive slot B** only. A (13c8efe2), Recovery, the EFI and
the installed root are untouched. Installation is the rescue-stick session in
`build/proof/OWNER-RESCUE-SESSION.md`, which also adds the bridge `[operators]` stanza. KVM rehearsal
with a disposable key: `build/proof/dell-diag-rehearsal.log`.

- Set `build/unsigned-dell-input-diagnostics-d2ea6990`, with SHA256SUMS digest
  `36926a2264879b7944c26eef206884eac242c5c2decd39ed662cc2b498e6d607`.
  - Kernel `2eff9ebf…`, 6,790,672 bytes (8 MiB limit).
  - Raw INITRDs: normal `9d56885d…` (profile `dell-diagnostic`) and skip `efb6b552…` (profile
    `dell-xhci-skip`). Both carry the matched full xHCI as `DRIVERS/XHCIDIAG.MOD`.
- Kit `build/dell-diag-kit-d2ea6990-production`, with SHA256SUMS digest
  `67c3651996b5a183a7efe37d843f0fbfde294ef360d748127ab269ce518b2153`. Bound inventory is
  `f5a5f869…` (the Dell's installed `BROOK/INSTALL.INV`).
- Four Ed25519 messages, in two phases:

| # | Message | SHA-256 |
|---|---|---|
| 1 | `normal/INITRD.signing-message` (capsule) | `7b8492346d39273025d61d8a9085d54d243bac6a2faf22ea8cdd4197120f1e7d` |
| 2 | `skip/INITRD.signing-message` (capsule) | `e0849388448ef794d965dbf7b55877682f58a04203efa52e624e17211d115412` |
| 3 | `normal/B.signing-message` (normal-role PAIR for SLOTS/B) | known after 1 |
| 4 | `skip/B.signing-message` | known after 2 |

```bash
set -euo pipefail
: "${owner_release_private_key:?Set the owner-host Ed25519 PEM path in this shell}"
lane=/data/Programming/Codex/Brook/build/dell-aux-diagnostics-10dec
kit=$lane/build/dell-diag-kit-d2ea6990-production
tool=$lane/build/proof/kit/dell-diag-kit.py
pub=/data/Programming/Brook/shared/dell/generic-release-key.pub.raw
py=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
openssl=/nix/store/46fx7z9wfh7svbi9igjl04xwad9smq46-openssl-3.6.5-bin/bin/openssl
export PYTHONDONTWRITEBYTECODE=1 BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
sigs=$(mktemp -d)
(cd "$kit" && sha256sum -c --quiet SHA256SUMS)
printf '%s  %s\n' bb2ee4c09953e667ad1581bd7bf9aa7617855c84f8874a17d55c1c9964937795 "$pub" | sha256sum -c -
printf '%s  %s\n' 7b8492346d39273025d61d8a9085d54d243bac6a2faf22ea8cdd4197120f1e7d "$kit/normal/INITRD.signing-message" \
                  e0849388448ef794d965dbf7b55877682f58a04203efa52e624e17211d115412 "$kit/skip/INITRD.signing-message" | sha256sum -c -
# Phase 1: the two capsules
for arm in normal skip; do
  "$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
    -in "$kit/$arm/INITRD.signing-message" -out "$sigs/$arm-INITRD.sig"
  test "$(wc -c < "$sigs/$arm-INITRD.sig")" -eq 64
done
"$py" -B "$tool" pairs "$kit" --public-key "$pub" --signatures "$sigs"
# Phase 2: the two slot B pair manifests
for arm in normal skip; do
  "$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
    -in "$kit/$arm/B.signing-message" -out "$sigs/$arm-B.sig"
  test "$(wc -c < "$sigs/$arm-B.sig")" -eq 64
done
"$py" -B "$tool" finalize "$kit" --public-key "$pub" --signatures "$sigs"
cat "$kit/MEDIA.json"
```

- `pairs` checks each capsule signature against the production pin, and that the signed capsule
  expands to the planned raw INITRD. Only then does it write the pair messages.
- `finalize` checks the pair signatures, payloads, inventory binding and INITRD profile. It then
  writes `<arm>/SLOTS-B/{KERNEL.ELF,INITRD.IMG,PAIR.SIG}` and `MEDIA.json`.
- Neither step reads a private key. Hand `MEDIA.json` and the `SLOTS-B` directories to the rescue
  session.

# Owner signing: unified Dell candidate (claude/dell-unified-9dec, Option A)

DRAFT for the coordinator. Nothing here was signed with the production key. No agent read
`shared/dell/generic-release-key.pem`.

Source: `claude/dell-unified-9dec` = `e9e9844c1543dfbc8e19637d8868b7519b14c602` (codex/dell-unified-source-6dec),
no managed updater, no pairing-agent delta yet. Installer `dc4469ee0b436ebce78fc9de8b3fb1e86a3bb640`
(`--remote-debugging off`). Production EFI is the unchanged public-pinned loader
`3e472c443b13fb6c3f4b63c72b33b9ffd696e94664964f6facd98afdd6bf1022`; `efi/build-efi.sh` rebuilt it
byte-for-byte from the frozen source as a control.

## The four messages

The owner signs four Ed25519 messages, in this order: the capsule, then A, B and Recovery.

| # | Message | Where | SHA-256 |
|---|---|---|---|
| 1 | Capsule `INITRD.signing-message` (`BROOK-BOOT-COMPRESSION-V1\0` + 64-byte header) | `variant-production/kit/capsule/INITRD.signing-message` | `56a6e3bbd303736cf800d669a7abe1b2df22b9c46de50e8e8d32474f66068d8f` |
| 2 | `A.signing-message` (normal role, binds kernel, signed capsule, full inventory) | `variant-production/media/pair-messages/A.signing-message`, written by `prepare` | known only after step 1 |
| 3 | `B.signing-message` (normal role, same payloads) | `.../B.signing-message` | known only after step 1 |
| 4 | `RECOVERY.signing-message` (Recovery role, no inventory) | `.../RECOVERY.signing-message` | known only after step 1 |

Messages 2 to 4 cannot be drafted before the owner signs message 1. Each pair manifest hashes the
signed capsule (header + 64-byte signature + body), and the normal-role inventory hashes the
production EFI. This is the same two-phase flow as d7880da5. The fixture run below exercised both
phases end to end with a disposable key.

Exact payloads (identical in the fixture and production variants; only the EFI and the key differ):

- Kernel `775a8cd6157c5c70cf2110d7c5cd8c131c1ae1a878dfadf73969c5bb32d5a951`, 6,780,504 bytes
  (8 MiB limit, 1,608,104 bytes headroom). Options: `build/proof/kernel-options.txt` in the branch.
- Raw default INITRD `91d5b368a73063410fadae33bf33e7928c9e85aef55c932506ecec9048d44e8c`. Capsule header
  `8dcaf274…`, body `44f2922a…`.
- Root replacements: `boot/INIT.RC` (d7880da5 bytes `e4e7fa12…`), `boot/CWSHELL.ELF` `d051f917…`
  (wire 23), `boot/drivers/XHCI.MOD` `e8995c9c…`, and
  `store/19azwfs7…-brook-settings-0.1/bin/brook-settings` `1b9098b1…`.
- Root additions (root:root 0755): `boot/BRKPAIR.ELF` `4192b8dd…` and `bin/debug` `f9ad794e…`.
- Everything else is the canonical c25d39f1 release tree (inventory `859d3925…`, verified first with
  its original fixture key).

## Procedure (owner host, Bash)

```bash
set -euo pipefail
: "${owner_release_private_key:?Set the owner-host Ed25519 PEM path in this shell}"
top=/data/Programming/Brook/dell-smoke/unified-9dec
v="$top/variant-production"
py=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
export PYTHONDONTWRITEBYTECODE=1 BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
openssl=/nix/store/46fx7z9wfh7svbi9igjl04xwad9smq46-openssl-3.6.5-bin/bin/openssl
sigs=$(mktemp -d)
test ! -e "$v/media"
(cd "$top" && sha256sum -c SHA256SUMS)
printf '%s  %s\n' bb2ee4c09953e667ad1581bd7bf9aa7617855c84f8874a17d55c1c9964937795 "$v/release.pub" | sha256sum -c -
printf '%s  %s\n' 3e472c443b13fb6c3f4b63c72b33b9ffd696e94664964f6facd98afdd6bf1022 "$v/release.efi" | sha256sum -c -
printf '%s  %s\n' 56a6e3bbd303736cf800d669a7abe1b2df22b9c46de50e8e8d32474f66068d8f \
    "$v/kit/capsule/INITRD.signing-message" | sha256sum -c -
# 1. capsule
"$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
  -in "$v/kit/capsule/INITRD.signing-message" -out "$sigs/INITRD.sig"
test "$(wc -c < "$sigs/INITRD.sig")" -eq 64
env -u WAYLAND_DISPLAY -u DISPLAY flock /tmp/brook-qemu.lock \
  "$py" -B "$top/kit/unified-owner-release.py" prepare --variant "$v" --signatures "$sigs"
# 2-4. A, B, Recovery
for slot in A B RECOVERY; do
  "$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
    -in "$v/media/pair-messages/$slot.signing-message" -out "$sigs/$slot.sig"
  test "$(wc -c < "$sigs/$slot.sig")" -eq 64
done
env -u WAYLAND_DISPLAY -u DISPLAY flock /tmp/brook-qemu.lock \
  "$py" -B "$top/kit/unified-owner-release.py" finalize --variant "$v" --signatures "$sigs"
cat "$v/media/RELEASE-MEDIA.json"
```

`prepare` boots the rescue guest (KVM, 4 GiB, no NIC) over a private qcow2 overlay of the c25d39f1
chain. It verifies the capsule signature against the production pin and that the production EFI pins
that key twice and does not pin the old fixture key. It applies exactly the planned delta, rederives
the inventory and refuses any other change. `finalize` checks all three detached signatures before
writing any `PAIR.SIG`, then reruns the dc4469ee installer verifier over the whole tree.

## KVM acceptance with the signed release (coordinator)

```bash
top=/data/Programming/Brook/dell-smoke/unified-9dec
export BROOK_UNIFIED_VARIANT=production PYTHONDONTWRITEBYTECODE=1 \
  BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
py=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
r="$top/variant-production/media/RELEASE-MEDIA.json"; k="$top/kvm"; a=prod-1
"$py" "$top/kit/unified-accept.py" preflight "$r"
env -u WAYLAND_DISPLAY -u DISPLAY "$py" "$top/kit/unified-accept.py" install "$r" "$k/dell-prod-kvm-install-$a"
env -u WAYLAND_DISPLAY -u DISPLAY "$py" "$top/kit/unified-accept.py" normal "$k/dell-prod-kvm-install-$a" "$k/dell-prod-kvm-normal-$a"
env -u WAYLAND_DISPLAY -u DISPLAY "$py" "$top/kit/unified-accept.py" recovery "$k/dell-prod-kvm-install-$a" "$k/dell-prod-kvm-normal-$a" "$k/dell-prod-kvm-recovery-$a"
"$py" "$top/kit/unified-accept.py" fsck "$k/dell-prod-kvm-install-$a" "$k/dell-prod-kvm-normal-$a" "$k/dell-prod-kvm-recovery-$a" "$k/dell-prod-kvm-fsck-$a"
```

(The harness takes `/tmp/brook-qemu.lock` itself.)

## Rescue ISO change (read before media)

The KVM-tested rescue ISO pinned for d7880da5 (`/nix/store/784qbmh8…`, SHA-256 `5185d490…`) is no longer
in the host store; it was garbage-collected. Both the release continuation and the installer arm use
`rescue-iso/result` instead. That is a rebuild of `nix/dell-installer.nix --arg generic true`
at dell-generic-release `ef971c79` with the old public fixture key, SHA-256
`4c12ad2790c2811dbaabaae6e1c2158ec86896e198b890d712c265460910f82b`. It carries every pinned tool path the
guest scripts use, including python env `zbdai1a2…` with PyNaCl. The ISO's built-in verifier/key is
not used. Any rescue stick written for the physical reinstall must come from this ISO (verify the
hash), or the stick's pinned tool paths must be rechecked.
