# Dell rescue-stick session: stage a diagnostic arm in slot B, pre-pair the bridge

For the coordinator and Ian. The Dell runs production 13c8efe2: confirmed A, B identical to A,
Recovery, 200 MB ESP, installed `--remote-debugging off`. The paired Command bridge cannot write the
ESP (see `LANE.md`), so every slot B change goes through the rescue stick. This follows the 13c8efe2
install session (`notes/night-9dec/RESUME-coordinator.md`, "13c8efe2 PHYSICALLY INSTALLED"; evidence
in `notes/m5/hw/dell-install-prep/production-13c8efe2/evidence-13c8-1`):
- E2B stick `_ISO/LINUX/brook-dell-rescue-4c12ad27.iso`, whose hash was verified after remount;
- key-only ssh to the rescue;
- files fetched from the host (open ports 9000-9200).

The whole flow was rehearsed in KVM with a disposable key (`dell-diag-rehearsal.log`).

**Visit 2 (current):** arm `normal` from `build/dell-diag-kit-d2cebb48-production` (d2cebb48
kernel with the `.init_array` fix, plus the USB hot-plug marker), `trial-id=1002`. Visit 1 already ran
d2ea6990 normal as trial 1001 and added `[operators]`; the cfg step below keeps that stanza (same key)
and replaces the old `trial`/`trial-id` lines. The d2ea6990 skip arm is superseded and not staged.
Visit 2 was rehearsed in KVM from a visit-1 `BROOK.CFG` (`dell-diag-rehearsal-d2cebb48.log`).

Inputs come from the finalized production kit after the OWNER-SIGNING steps. Per arm, `<arm>/SLOTS-B/{KERNEL.ELF,INITRD.IMG,PAIR.SIG}`, `MEDIA.json`, the
operator policy `build/proof/bridge-v3-operators-rtx-public` and the production public key.

## Plan for the two arms

The firmware one-time boot menu picks each boot. Keep the stick inserted the whole time, so no USB
re-plugging is needed.

1. Rescue: back up, then stage `normal` with `trial-id=1001` and add `[operators]`.
2. Internal disk: the loader verifies A, then boots B **once**. Do the OWNER-AB input actions, wait
   one lastlog interval, and shut down from the desktop.
3. Internal disk again: the next boot is A (13c8efe2), with `operators=1 ready=1` because A also reads
   the ESP stanza. The bridge can read A's lastlog/previous record over the unchanged USB CDC-ECM path.
4. Rescue (visit 2): stage the d2cebb48 `normal` arm with `trial-id=1002`. Never reuse a trial-id; a
   used one is skipped. `[operators]` stays as it is.
5. Internal disk: the d2cebb48 trial runs once (touchpad and USB hot-plug checks), then the next
   boot is A.
6. Rescue (optional): restore B from the backup and remove the `trial`/`trial-id` lines. Keep
   `[operators]` if Ian wants the bridge to stay pre-paired.

A torn or invalid `BROOK.CFG` makes the loader select signed Recovery. Restore it from the backup.

## Rescue commands (root shell on the rescue, one arm per visit)

```bash
set -euo pipefail
arm=normal
trial_id=1002         # visit 2 (visit 1 used 1001); always a new decimal
key=6408c41cb81a4024636b0761dd9a66f823a6a040c4ffbe5759d3ada77659bccc
kit=/root/diag-kit    # copy of the finalized d2cebb48 kit fetched from the host; check MEDIA.json first

# 1. Identify the disk exactly as in the 13c8efe2 session.
#    Samsung PM851, serial S1D3NYAFC17877, sda1 "Brook EFI" at LBA 2048 (390625 sectors).
lsblk -o NAME,SIZE,MODEL,SERIAL,PARTUUID,PARTLABEL
esp=/dev/sda1
mkdir -p /mnt/esp && mount -t vfat -o rw,flush "$esp" /mnt/esp
grep -c "^esp=partuuid:$(blkid -s PARTUUID -o value "$esp")$" /mnt/esp/BROOK.CFG   # must print 1

# 2. Back up the files this visit changes, and check the installed inventory.
b=/root/backup-$(date -u +%Y%m%dT%H%M%SZ)-$arm; mkdir -p "$b/B"
cp /mnt/esp/BROOK.CFG /mnt/esp/BROOK/INSTALL.INV /mnt/esp/BROOK/STATE/TRIAL.BIN "$b/"
cp /mnt/esp/BROOK/SLOTS/B/{KERNEL.ELF,INITRD.IMG,PAIR.SIG} "$b/B/"
(cd "$b" && sha256sum -b * B/* > ../$(basename "$b").sha256)
sha256sum /mnt/esp/BROOK/SLOTS/A/* /mnt/esp/BROOK/RECOVERY/* /mnt/esp/EFI/BOOT/BOOTX64.EFI > "$b.untouched.sha256"
test "$(sha256sum < /mnt/esp/BROOK/INSTALL.INV | cut -d' ' -f1)" = \
     f5a5f86955fa97c036e9ecbc77024c8c082bfd7b8f855b3343c96fd881968b62
#    Copy "$b" and its .sha256 back to the host (scp) before writing anything.

# 3. Write slot B, then BROOK.CFG.
cp "$kit/$arm/SLOTS-B/KERNEL.ELF" "$kit/$arm/SLOTS-B/INITRD.IMG" "$kit/$arm/SLOTS-B/PAIR.SIG" \
   /mnt/esp/BROOK/SLOTS/B/
python3 - "$b/BROOK.CFG" /root/BROOK.CFG.new "$trial_id" "$key" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
anchor = "\n[slots]\nconfirmed=A\n"
assert text.count(anchor) == 1 and not re.search(r"(?m)^previous=", text)
# Visit 2: drop visit 1's one-shot lines (trial=B, trial-id=1001); never reuse a trial-id.
assert sys.argv[3] not in re.findall(r"(?m)^trial-id=([0-9]+)$", text)
assert re.findall(r"(?m)^trial=(.*)$", text) in ([], ["B"])
text = re.sub(r"(?m)^(trial|trial-id)=.*\n", "", text)
assert text.count("[operators]") <= 1
operators = "" if "[operators]" in text else f"[operators]\nkey={sys.argv[4]}\n"
if "[operators]" in text:
    assert f"\nkey={sys.argv[4]}\n" in text, "a different operator key is already present"
text = text.replace(anchor, f"{anchor}trial=B\ntrial-id={sys.argv[3]}\n{operators}")
open(sys.argv[2], "w").write(text)
PY
cp /root/BROOK.CFG.new /mnt/esp/BROOK.CFG
sync; umount /mnt/esp

# 4. Check the filesystem, remount read-only and read everything back.
fsck.fat -n "$esp"
mount -t vfat -o ro "$esp" /mnt/esp
cmp /mnt/esp/BROOK.CFG /root/BROOK.CFG.new
sha256sum /mnt/esp/BROOK/SLOTS/B/{KERNEL.ELF,INITRD.IMG,PAIR.SIG}   # must equal MEDIA.json arms.<arm>.files
diff "$b/BROOK.CFG" /mnt/esp/BROOK.CFG || true                      # visit 2: only trial-id 1001 -> 1002
sha256sum -c "$b.untouched.sha256"                                  # A, Recovery and the EFI unchanged
mkdir -p /root/readback && cp /mnt/esp/BROOK/SLOTS/B/* /mnt/esp/BROOK/INSTALL.INV /mnt/esp/BROOK.CFG /root/readback/
umount /mnt/esp
```

Back on the host, verify the PAIR.SIG of the read-back copy (scp `/root/readback` to `$rb`) against
the production pin. This step uses only the public key:

```bash
lane=/data/Programming/Codex/Brook/build/dell-aux-diagnostics-10dec
export PYTHONDONTWRITEBYTECODE=1 BROOK_IMAGE_LZ4_LIBRARY=/nix/store/fy28r1ynjk65gnj898k9dabyvzz9mryc-lz4-1.10.0-lib/lib/liblz4.so.1
/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3 -B "$lane/build/proof/kit/dell-diag-kit.py" \
  verify-slot "$lane/build/dell-diag-kit-d2cebb48-production" "$arm" "$rb" "$rb/INSTALL.INV" \
  --public-key /data/Programming/Brook/shared/dell/generic-release-key.pub.raw
```

`verify-slot` checks the following:
- the signature against the production key;
- the kernel and capsule bytes;
- the bound inventory `f5a5f869…` against the Dell's `INSTALL.INV`;
- the capsule expands to the planned raw INITRD;
- the INITRD passes its builder profile (`dell-diagnostic` or `dell-xhci-skip`).

## Expected boots

- **Visit 2 trial boot (d2cebb48):** as below, but `BRIDGE_V3_LOCAL build=87abc154e` (the lane
  commit that built it; kernel source d2cebb483), `initrd_sha256=326f341b…`, `xhci_skip=0`, and a
  device plugged in after the desktop is up enumerates (`BOOT_POINTER usb_bound`). The touchpad
  should now track (`g_synGesture` is constant-initialised).
- **Visit 1 trial boot (d2ea6990, done):** `Brook signed slot A: verified`, `Brook signed slot B: verified`,
  `Trial attempt recorded and verified; booting trial slot once.`, then
  `BRIDGE_V3_LOCAL build=d2ea69905 ... operators=1 ready=1` and `policy_sha256=14bc0148…`. After the
  checked `/nix` mount, `module: loading '/drivers/XHCIDIAG.MOD'` (the diagnostic INITRD's matched
  xHCI). The lastlog has `== Dell input diagnostics boot_id=… initrd_sha256=<arm raw INITRD> xhci_skip=0|1 ==`.
  The arm raw INITRDs are normal `9d56885d…` and skip `efb6b552…`.
- **Next boot:** `Trial skipped: this trial-id was already used.`, then A (`build=e9e9844c1`), with
  `module: loading '/nix/boot/drivers/XHCI.MOD'` (e8995c9c, 736,720 bytes, unchanged) and
  `operators=1 ready=1`.
- If the installed root has a valid `/nix/brook/debug-pairing` record (Settings > Remote debugging
  was used), the pairing worker replaces the ESP operators with that record.
- The installer's offline verifier reports slot B as differing from `INSTALL.INV` until B is
  restored. The loader does not check inventory content.

## Restore (optional final visit)

Mount the ESP rw. Copy `$b/B/*` from the **first** visit's backup back to `BROOK/SLOTS/B/`. Rewrite
`BROOK.CFG` from that backup, adding `[operators]` and `key=…` after the `[slots]` rows if the bridge
should stay pre-paired. Leave `BROOK/STATE/TRIAL.BIN` as the loader wrote it. Then sync, run
`fsck.fat -n`, and read back with sha256 against the backup hashes.
