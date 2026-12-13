#!/usr/bin/env python3
"""USB-system boot on a Lexar-like disk: P3 NTFS automounts read-only and only
P1, P2 and P4 stay outside the block-layer seals.

The disposable disk is a sparse 2 TB file with the RTX Lexar's layout:
  P1  ESP (boot partition, the probe's FAT)       @ 1 MiB, 1343 MiB
  P2  BROOK_SYSTEM (linux data, record extent)    @ 1344 MiB
  P3  NTFS "Backup" (fixture main.img at start)   @ 478 GiB
  P4  RAW basic data, the encryption target       @ 1498652082176 bytes
It is attached as USB mass storage and booted through the USB-system path
(/etc/usb-system record; /etc/usb-system-no-mount, so BROOK_SYSTEM itself is
never touched). The kernel is built with BROOK_USB_SEAL_TEST_HOOKS, whose
self-test tries one write at each region and hashes NTFS files through the
automount (/media/<label>, USB_SEAL_MOUNT).

One boot with /etc/usb-read-only, as on the RTX. Phase 1 tries a write at every
region: seals refuse the GPT, gaps and P3 (also through usb0p3), and the xHCI
driver's windows refuse P1, P2 and P4. Phase 2 admits P4 through the BRKVOL
lane (UsbSystemAdmitBrkvolTarget: its own lease and window) and writes one
sector of P4 through that owner; the same owner is still refused on P3 and
across the P4 boundary, and the ordinary usb0p4 alias loses P4 to the lease.
The host checks every region's bytes before and after: only that one P4
sector may change.

Stick phase (same boot, after the self-test): the guest
(src/tests/test_volume_rw_guest) asks for two sticks hot-plugged on root ports:
RWSTICK (MBR, FAT16) must mount read-write through a per-device xHCI volume
window, take a file, refuse a uid-1000 unmount of the Lexar NTFS and accept a
uid-1000 eject; READSTICK (superfloppy FAT32) mounts read-write and is only
read, so its image must hash the same afterwards. The Lexar regions are
checked as above: the sticks' windows never reach the boot disk. The hook kernel also needs BROOK_VOLUME_ENCRYPTION=ON
(cmake build/usbseal/kernel -DBROOK_VOLUME_ENCRYPTION=ON).

Run in the dev shell after building the hook kernel (cmake -S . -B
build/usbseal -DBROOK_USB_SEAL_TEST_HOOKS=ON) and scripts/make_ntfs_fixtures.py.
This script does not take /tmp/brook-qemu.lock itself: wrap it in
`flock /tmp/brook-qemu.lock`.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from test_rtx_smoke_qemu import Qmp  # noqa: E402
SECTOR = 512
MIB = 1 << 20
DISK_SECTORS = 3907029168                       # 2 TB Lexar
P1 = (2048, 1343 * 2048)
P2 = (1344 * 2048, 478 * 2097152 - 2048 - 1344 * 2048)
P3 = (478 * 2097152, 1498652082176 // SECTOR - 2048 - 478 * 2097152)
P4 = (1498652082176 // SECTOR, DISK_SECTORS - 34 - 2048 - 1498652082176 // SECTOR + 1)
ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
LINUX_TYPE = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
BASIC_TYPE = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
# P3 mounts at /media/<NTFS label> (the fixture's "BrookNTFS"); the self-test
# prints the path it used (USB_SEAL_MOUNT) and hashes these files below it.
FILES = ("big/frag.bin", "sparse/striped.bin", "compressed/text.txt", "small/one")


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def region_hash(disk, start, length):
    digest = hashlib.sha256()
    with open(disk, "rb") as stream:
        stream.seek(start)
        while length:
            data = stream.read(min(4 * MIB, length))
            assert data
            digest.update(data)
            length -= len(data)
    return digest.hexdigest()


def p1_files(disk):
    """Every file on P1 (the ESP) by path and SHA-256."""
    volume = f"{disk}@@{P1[0] * SECTOR}"
    names = subprocess.check_output(["mdir", "-/", "-b", "-i", volume, "::/"], text=True).split()
    return {name: hashlib.sha256(subprocess.check_output(["mtype", "-i", volume, name])).hexdigest()
            for name in sorted(names) if not name.endswith("/")}


def regions(ntfs_bytes):
    return {
        "gpt-primary": (0, P1[0] * SECTOR),
        "p1": (P1[0] * SECTOR, P1[1] * SECTOR),
        "p2-head": (P2[0] * SECTOR, 16 * MIB),
        "gap-p2-p3": ((P2[0] + P2[1]) * SECTOR, 2048 * SECTOR),
        "p3-ntfs": (P3[0] * SECTOR, ntfs_bytes + 16 * MIB),
        "gap-p3-p4": ((P3[0] + P3[1]) * SECTOR, 2048 * SECTOR),
        "p4-head": (P4[0] * SECTOR, 16 * MIB),
        "p4-tail": ((P4[0] + P4[1]) * SECTOR - 16 * MIB, 16 * MIB),
        "gpt-backup": ((P4[0] + P4[1]) * SECTOR, (DISK_SECTORS - P4[0] - P4[1]) * SECTOR),
    }


def make_disk(output, probe_raw, ntfs_image):
    disk = output / "lexar.raw"
    with disk.open("wb") as stream:
        stream.truncate(DISK_SECTORS * SECTOR)
    p2_guid = uuid.uuid4()
    layout = (
        "label: gpt\nunit: sectors\nfirst-lba: 34\n"
        f"start={P1[0]}, size={P1[1]}, type={ESP_TYPE}, name=\"EFI\"\n"
        f"start={P2[0]}, size={P2[1]}, type={LINUX_TYPE}, uuid={p2_guid}, name=\"BROOK_SYSTEM\"\n"
        f"start={P3[0]}, size={P3[1]}, type={BASIC_TYPE}, name=\"Backup\"\n"
        f"start={P4[0]}, size={P4[1]}, type={BASIC_TYPE}, name=\"Basic data partition\"\n")
    run("sfdisk", "-q", "--no-reread", "--no-tell-kernel", disk, input=layout.encode())
    table = json.loads(subprocess.check_output(["sfdisk", "--json", str(disk)], text=True))["partitiontable"]
    assert [(p["start"], p["size"]) for p in table["partitions"]] == [P1, P2, P3, P4], table
    # P1 <- the probe's FAT; P3 <- the NTFS fixture.
    esp = json.loads(subprocess.check_output(["sfdisk", "--json", str(probe_raw)], text=True))
    esp = esp["partitiontable"]["partitions"][0]
    assert esp["start"] == P1[0] and esp["size"] <= P1[1], esp
    run("dd", f"if={probe_raw}", f"of={disk}", f"bs={SECTOR}", f"skip={esp['start']}", f"seek={P1[0]}",
        f"count={esp['size']}", "conv=notrunc,sparse", "status=none")
    run("dd", f"if={ntfs_image}", f"of={disk}", "bs=1M", f"seek={P3[0] * SECTOR // MIB}", "conv=notrunc,sparse",
        "status=none")
    fs_uuid = uuid.uuid4()
    record = f"BRKUSB1\n{p2_guid.bytes_le.hex()}\n{P2[0]},{P2[1]}\n{fs_uuid.hex}\n"
    return disk, record


QCODES = {" ": "spc", "-": "minus", "/": "slash", ".": "dot", "\n": "ret"}


def type_text(qmp, text):
    for char in text:
        if char.isupper():
            keys = ["shift", char.lower()]
        else:
            keys = [QCODES.get(char, char)]
        qmp.call("send-key", keys=[{"type": "qcode", "data": k} for k in keys])
        time.sleep(0.05)


def make_sticks(folder):
    """RWSTICK: MBR with one 32 MiB FAT16 at 1 MiB. READSTICK: FAT32 superfloppy."""
    rw_part, rw = folder / "rwstick-part.img", folder / "rw-stick.raw"
    with rw_part.open("wb") as stream:
        stream.truncate(32 * MIB)
    run("mkfs.vfat", "-F", "16", "-n", "RWSTICK", rw_part, stdout=subprocess.DEVNULL)
    text = folder / "stick.txt"
    text.write_text("rtx stick\n")
    run("mcopy", "-i", rw_part, text, "::stick.txt")
    with rw.open("wb") as stream:
        stream.truncate(34 * MIB)
    run("sfdisk", "-q", rw, input=b"label: dos\nstart=2048, size=65536, type=c\n")
    run("dd", f"if={rw_part}", f"of={rw}", "bs=1M", "seek=1", "conv=notrunc", "status=none")
    rw_part.unlink()
    read = folder / "read-stick.raw"
    with read.open("wb") as stream:
        stream.truncate(40 * MIB)
    run("mkfs.vfat", "-F", "32", "-n", "READSTICK", read, stdout=subprocess.DEVNULL)
    text.write_text("read only please\n")
    run("mcopy", "-i", read, text, "::read.txt")
    text.unlink()
    return {"rw": rw, "read": read}


def boot(name, args, fixtures, manifest):
    folder = args.output / name
    folder.mkdir()
    probe = folder / "probe"
    command = [sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", probe,
               "--driver", "xhci", "--display-width", "800", "--display-height", "600"]
    if name == "usb-read-only":
        command.append("--usb-read-only")
    run(*command, stdout=subprocess.DEVNULL)
    initrd = probe / "payload/INITRD.IMG"
    disk, record = make_disk(folder, probe / "probe.raw", fixtures / "main.img")
    files = {"ETC/usb-system": record, "ETC/usb-system-no-mount": "1\n", "ETC/usb-seal-selftest": "1\n",
             "ETC/usb-hotplug": "1\n"}
    for target, text in files.items():
        path = folder / target.replace("/", "_")
        path.write_text(text)
        run("mcopy", "-o", "-i", initrd, path, f"::{target}")
    # A no-mount USB-system boot runs no INIT.RC (only the inline kconsole
    # script), so the host types the launch into the Kernel Console.
    guest = folder / "VOLRW.ELF"
    run(os.environ["MUSL_CC"], "-static", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        ROOT / "src/tests/test_volume_rw_guest/main.c", "-o", guest)
    run("mcopy", "-o", "-i", initrd, guest, "::BOOT/VOLRW.ELF")
    run("mcopy", "-o", "-i", f"{disk}@@{P1[0] * SECTOR}", initrd, "::INITRD.IMG")
    sticks = make_sticks(folder)
    stick_before = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in sticks.items()}
    # STICK_SETS=1: the loader reports the boot volume's GPT identity (entry,
    # extent, GUID), which the USB-system path needs to find the boot disk.
    config = folder / "BROOK.CFG"
    config.write_bytes(subprocess.check_output(["mtype", "-i", f"{disk}@@{P1[0] * SECTOR}", "::BROOK.CFG"])
                       .rstrip(b"\r\n") + b"\nSTICK_SETS=1\n")
    run("mcopy", "-o", "-i", f"{disk}@@{P1[0] * SECTOR}", config, "::BROOK.CFG")
    ntfs_bytes = (fixtures / "main.img").stat().st_size
    areas = regions(ntfs_bytes)
    before = {key: region_hash(disk, *span) for key, span in areas.items()}
    files_before = p1_files(disk)

    variables = folder / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = folder / "serial.log"
    sock = folder / "qmp.sock"
    qemu = ["qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
            "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", "2048",
            "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
            "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
            "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
            "-device", "qemu-xhci,id=usb",
            "-drive", f"if=none,id=lexar,format=raw,file={disk}",
            "-device", "usb-storage,bus=usb.0,port=1,drive=lexar,bootindex=1",
            "-drive", f"if=none,id=rwstick,format=raw,file={sticks['rw']}",
            "-drive", f"if=none,id=readstick,format=raw,file={sticks['read']}",
            "-serial", f"file:{serial}", "-qmp", f"unix:{sock},server=on,wait=off"]
    (folder / "qemu-command.txt").write_text(" ".join(map(str, qemu)) + "\n")
    events = []
    with (folder / "qemu.log").open("w") as log:
        vm = subprocess.Popen(qemu, stdout=log, stderr=subprocess.STDOUT)
        qmp = None
        started = time.monotonic()
        try:
            deadline = time.monotonic() + 420
            inserted = removed = False
            typed_at = None
            while time.monotonic() < deadline and vm.poll() is None:
                text = serial.read_text(errors="replace") if serial.exists() else ""
                if qmp is None and sock.exists():
                    qmp = Qmp(sock)
                ready = "USB_SEAL_SELFTEST done" in text
                if ready and qmp and "BOOT: desktop presented" in text and "VOLRW_START" not in text and (
                        typed_at is None or time.monotonic() - typed_at > 30):
                    time.sleep(3)
                    type_text(qmp, "run --console --uid 0 /boot/VOLRW.ELF\n")
                    typed_at = time.monotonic()
                    time.sleep(2)
                    qmp.call("screendump", filename=str(folder / f"typed-{len(events)}.ppm"))
                    events.append(("typed", round(typed_at - started, 1)))
                if ready and not inserted and "VOLRW_INSERT_NOW" in text and qmp:
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="2", drive="rwstick", id="rw-stick")
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="3", drive="readstick", id="read-stick")
                    inserted = True
                    events.append(("inserted", round(time.monotonic() - started, 1)))
                if inserted and not removed and "VOLRW_REMOVE_NOW" in text:
                    qmp.call("device_del", id="rw-stick")
                    qmp.call("device_del", id="read-stick")
                    removed = True
                    events.append(("removed", round(time.monotonic() - started, 1)))
                if "VOLRW_QEMU_PASS" in text or "VOLRW_QEMU_FAIL" in text or len(events) > 4:
                    time.sleep(3)
                    break
                time.sleep(0.3)
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    text = serial.read_text(errors="replace") if serial.exists() else ""
    after = {key: region_hash(disk, *span) for key, span in areas.items()}
    files_after = p1_files(disk)
    p1_diff = {name: [files_before.get(name), files_after.get(name)] for name in sorted(set(files_before) | set(files_after))
               if files_before.get(name) != files_after.get(name)}
    stick_after = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in sticks.items()}
    results = {m["name"]: m for m in (re.match(
        r"USB_SEAL_SELFTEST name=(?P<name>\S+) device=(?P<device>\S+) offset=(?P<offset>\d+) "
        r"result=(?P<result>-?\d+) admission=(?P<admission>\S+)", line) for line in text.splitlines()) if m}
    files_seen = {}
    for line in text.splitlines():
        m = re.match(r"USB_SEAL_FILE (\S+) (\d+) ([0-9a-f]{64}) result=0", line)
        if m:
            files_seen[m.group(1)] = (int(m.group(2)), m.group(3))

    problems = []
    if "USB_SEAL_SELFTEST done" not in text:
        problems.append("self-test did not finish")
    mount = re.search(r"^USB_SEAL_MOUNT usb0p3 (/media/\S.*)$", text, re.M)
    root = mount.group(1) if mount else None
    if not root or not re.search(r"volumes: usb0p3 \(ntfs .*\) mounted read-only at " + re.escape(root), text):
        problems.append(f"usb0p3 was not automounted read-only (path {root})")
    if "usb0p4 is the encryption target" not in text:
        problems.append("P4 not identified")
    for target in ("mbr", "gpt-primary", "gpt-entries", "p3", "p3-alias", "gpt-backup", "p4-straddle"):
        got = results.get(target)
        if not got or got.group("result") != "-30" or got.group("admission") != "sealed":
            problems.append(f"{target}: expected sealed EROFS, got {got.groupdict() if got else None}")
    # Not sealed, but refused by the xHCI driver's windows (USB-system disks
    # are read-only outside the boot, system and BRKVOL windows).
    for target in ("p1", "p2", "p4", "p4-alias"):
        got = results.get(target)
        if not got or got.group("admission") != "admitted" or got.group("result") != "-30":
            problems.append(f"{target}: expected unsealed + driver EROFS, got {got.groupdict() if got else None}")
    # Phase 2, the BRKVOL lane's own lease and window on P4.
    if "USB_SEAL_BRKVOL admit stage=admitted error=0" not in text:
        problems.append("BRKVOL lane could not admit P4 under the seals")
    want = {"brkvol-p4": ("512", "leased"), "brkvol-p3": ("-30", "leased"),
            "brkvol-straddle": ("-30", "leased"), "p4-alias-leased": ("-30", "sealed")}
    for target, (result, admission) in want.items():
        got = results.get(target)
        if not got or (got.group("result"), got.group("admission")) != (result, admission):
            problems.append(f"{target}: expected {result}/{admission}, got {got.groupdict() if got else None}")
    for rel in FILES:
        path = f"{root}/{rel}"
        entry = manifest[rel]
        if files_seen.get(path) != (entry["size"], entry["sha256"]):
            problems.append(f"{path}: {files_seen.get(path)} != ntfs-3g {entry['size']} {entry['sha256'][:12]}")
    # P1 is the boot ESP: only the loader's own breadcrumb files may change
    # (LOADER.TXT / HALT.TXT, loader_breadcrumb.h); Brook's P1 write was refused.
    unexpected = [n for n in p1_diff if n.rsplit("/", 1)[-1].upper() not in ("LOADER.TXT", "HALT.TXT")]
    if unexpected:
        problems.append(f"P1 files changed beyond the loader breadcrumbs: {unexpected}")
    changed = sorted(k for k in areas if before[k] != after[k] and k != "p1")
    expected_changes = ["p4-head"]
    if changed != expected_changes:
        problems.append(f"changed regions {changed}, expected {expected_changes}")
    # Stick phase.
    if "VOLRW_QEMU_PASS" not in text:
        problems.append("stick phase did not pass: " + "; ".join(
            l for l in text.splitlines() if l.startswith("VOLRW_FAIL"))[:600])
    for marker in ("removable volume write window open", "removable volume write window closed"):
        if marker not in text:
            problems.append(f"serial lacks xHCI '{marker}'")
    if stick_before["read"] != stick_after["read"]:
        problems.append("READSTICK changed although it was only mounted and read")
    if stick_before["rw"] == stick_after["rw"]:
        problems.append("RWSTICK unchanged: the write did not land")
    rw_part = f"{sticks['rw']}@@{MIB}"
    proof = subprocess.run(["mtype", "-i", rw_part, "::rtx-proof.txt"], capture_output=True, text=True).stdout
    if proof != "written on a usb-system boot\n":
        problems.append(f"rtx-proof.txt not on RWSTICK ({proof!r})")
    part = folder / "rwstick-p1.img"
    run("dd", f"if={sticks['rw']}", f"of={part}", "bs=1M", "skip=1", "count=32", "status=none")
    fsck = subprocess.run(["fsck.vfat", "-n", str(part)], capture_output=True, text=True)
    if fsck.returncode != 0:
        problems.append(f"fsck.vfat on RWSTICK: {fsck.stdout[-300:]}")
    part.unlink()
    with disk.open("rb") as stream:
        stream.seek(P4[0] * SECTOR)
        head = stream.read(16 * MIB)
    tag = b"BROOK-P4-SEAL-SELFTEST brkvol-p4"
    if head[12288:12288 + len(tag)] != tag or any(head[12288 + len(tag):12800]):
        problems.append("P4 pattern missing at +12288")
    if any(head[:12288]) or any(head[12800:]):
        problems.append("P4 changed outside the leased self-test sector")
    summary = {"boot": name, "result": "PASS" if not problems else "FAIL", "regions_before": before,
               "regions_after": after, "changed": changed, "p1_changed": before["p1"] != after["p1"], "p1_file_changes": p1_diff,
               "writes": {k: {"device": v.group("device"), "result": int(v.group("result")),
                              "admission": v.group("admission")} for k, v in results.items()},
               "files": {k: v[1][:16] for k, v in files_seen.items()},
               "stick_events": events, "sticks_before": stick_before, "sticks_after": stick_after,
               "stick_highlights": [l for l in text.splitlines() if l.startswith(("VOLRW_", "volumes:"))
                                    or "removable volume write window" in l][:80],
               "serial_highlights": [l for l in text.splitlines() if l.startswith(("usb-system:", "device:", "ntfs:", "gpt:"))
                                     or "STICK:" in l or "USB_SYSTEM" in l][:60],
               "problems": problems}
    (folder / "summary.json").write_text(json.dumps(summary, indent=1))
    disk.unlink()    # sparse 2 TB file; regions were hashed above
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--fixtures", type=Path, default=ROOT / "build/ntfs-fixtures")
    parser.add_argument("--build", type=Path, default=ROOT / "build/usbseal")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    fixtures = args.fixtures.resolve()
    manifest = json.loads((fixtures / "manifest.json").read_text())
    results = [boot("usb-read-only", args, fixtures, manifest)]
    for result in results:
        print(json.dumps({k: result[k] for k in ("boot", "result", "changed", "writes", "files", "problems")}, indent=1))
    return 0 if all(r["result"] == "PASS" for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
