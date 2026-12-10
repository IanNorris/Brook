# Dell input diagnostics d2cebb48: owner signing (visit 2, supersedes the skip arm, 10 Dec)

One arm only: `normal`, profile `dell-diagnostic`, for the **inactive slot B**. A (13c8efe2),
Recovery, the EFI and the installed root are untouched. The d2ea6990 kit (below the fold in git
history) is superseded: its skip arm is dropped and its normal arm already ran as trial 1001.
Installation is visit 2 of `build/proof/OWNER-RESCUE-SESSION.md` (trial-id 1002; `[operators]` is
already present). KVM rehearsal with a disposable key: `dell-diag-rehearsal-d2cebb48.log`.

- Set `build/unsigned-dell-input-diagnostics-d2cebb48`, SHA256SUMS digest
  `a58011c6d656bca78923c0b9dc52c69f58c08f0f5e859d985ed6699d16d42e5a`.
  - Kernel from d2cebb483 (constinit globals; `.init_array` absent, checked by the build):
    `d7ade81de232644f7543e281eca23945cc34d6cd6de5c33166738642f49b74dd`, 6,982,592 bytes (8 MiB limit).
  - Raw INITRD `326f341b0a49dbedb0ac6c48ff3ba23d5775de98cdb1db0d7d551cadd72eef60`: the reference
    INITRD plus exactly `DRIVERS/XHCIDIAG.MOD` (matched full xHCI `5bf6bffb…`) and `ETC/USB-HOTPLUG`
    (`1\n`, starts the xHCI hot-plug worker). Builder fec8481c.
- Kit `build/dell-diag-kit-d2cebb48-production`, SHA256SUMS digest
  `2da5269d6692098d6aadf7453628441c748c9e1b74b3d5b241abae5bb1e81b11`. Bound inventory is
  `f5a5f869…` (the Dell's installed `BROOK/INSTALL.INV`).
- Two Ed25519 messages, in two phases:

| # | Message | SHA-256 |
|---|---|---|
| 1 | `normal/INITRD.signing-message` (capsule) | `f4526b6b7f617034eca69dd183b8bbbbc328f62ea801509ba5dcb6b56b7d38b1` |
| 2 | `normal/B.signing-message` (normal-role PAIR for SLOTS/B) | known after 1 |

```bash
set -euo pipefail
: "${owner_release_private_key:?Set the owner-host Ed25519 PEM path in this shell}"
lane=/data/Programming/Codex/Brook/build/dell-aux-diagnostics-10dec
kit=$lane/build/dell-diag-kit-d2cebb48-production
tool=$lane/build/proof/kit/dell-diag-kit.py
pub=/data/Programming/Brook/shared/dell/generic-release-key.pub.raw
py=/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3
openssl=/nix/store/46fx7z9wfh7svbi9igjl04xwad9smq46-openssl-3.6.5-bin/bin/openssl
export PYTHONDONTWRITEBYTECODE=1 BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
sigs=$(mktemp -d)
(cd "$kit" && sha256sum -c --quiet SHA256SUMS)
printf '%s  %s\n' bb2ee4c09953e667ad1581bd7bf9aa7617855c84f8874a17d55c1c9964937795 "$pub" | sha256sum -c -
printf '%s  %s\n' f4526b6b7f617034eca69dd183b8bbbbc328f62ea801509ba5dcb6b56b7d38b1 "$kit/normal/INITRD.signing-message" | sha256sum -c -
# Phase 1: the capsule
"$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
  -in "$kit/normal/INITRD.signing-message" -out "$sigs/normal-INITRD.sig"
test "$(wc -c < "$sigs/normal-INITRD.sig")" -eq 64
"$py" -B "$tool" pairs "$kit" --public-key "$pub" --signatures "$sigs"
# Phase 2: the slot B pair manifest
"$openssl" pkeyutl -sign -rawin -inkey "$owner_release_private_key" \
  -in "$kit/normal/B.signing-message" -out "$sigs/normal-B.sig"
test "$(wc -c < "$sigs/normal-B.sig")" -eq 64
"$py" -B "$tool" finalize "$kit" --public-key "$pub" --signatures "$sigs"
cat "$kit/MEDIA.json"
```

- `pairs` checks the capsule signature against the production pin, and that the signed capsule
  expands to the planned raw INITRD. Only then does it write the pair message.
- `finalize` checks the pair signature, payloads, inventory binding and INITRD profile. It then
  writes `normal/SLOTS-B/{KERNEL.ELF,INITRD.IMG,PAIR.SIG}` and `MEDIA.json`.
- Neither step reads a private key. Hand `MEDIA.json` and `normal/SLOTS-B` to the rescue session.

The d2ea6990 instructions (two arms, kit `build/dell-diag-kit-d2ea6990-production`) are in git
history at ca5ba068b; do not sign its skip arm.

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
