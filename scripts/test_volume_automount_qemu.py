#!/usr/bin/env python3
"""Boot Brook with mixed volumes attached and prove /media automount end to end.

Disks (all attached WRITABLE, so any write by Brook would really land):
  virtio0  GPT (Microsoft basic-data types): p1 NTFS (fixture main.img,
           "BrookNTFS"), p2 FAT32 "DATA FAT" (UUID 1234-ABCD, listed in
           /etc/brook-volumes-rw, still read-only: a Windows disk), p3 ext2
           "FLOPPY", p4 ext4 (unsupported: skipped)
  virtio1  whole-disk FAT16 "FLOPPY" (superfloppy; de-duplicated to FLOPPY-2;
           UUID BEEF-0001 opted out in /etc/brook-volumes-ro)
  usb      MBR stick, p1 FAT16 "USBSTICK" (present at boot; read-write by
           default, only read)
  hotplug  QMP device_add at VOLQA_INSERT_NOW, device_del at VOLQA_REMOVE_NOW:
           FAT16 "HOTFAT" (read-write: takes a write, then uid-1000 eject),
           ext2 "HOTEXT" (read-write, only read, a file held open across
           removal), FAT32 "E2BSTICK" with _ISO/e2b (multi-boot: read-only),
           FAT32 "HOTREAD" (read-write, only read).
The guest (src/tests/test_volume_automount_guest) checks /proc/brook_volumes,
mountinfo escaping, EROFS on read-only volumes, uid-1000 reads, the eject
rules (EBUSY with an open file, EPERM for non-automount mounts) and
poll(POLLERR|POLLPRI) on /proc/self/mountinfo for insert and removal (what
GLib's GUnixMountMonitor waits for). The host then checks that every region
but HOTFAT hashes the same as before boot (mounting and reading never write,
not even on read-write mounts) and that HOTFAT holds the written file and
passes fsck.vfat.

Run inside the Brook dev shell after scripts/make_ntfs_fixtures.py (or with
--fixtures pointing at an existing build/ntfs-fixtures). Serialize QEMU runs
with `flock /tmp/brook-qemu.lock`.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_rtx_smoke_qemu import Qmp  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BASIC_DATA = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
LINUX_DATA = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
MIB = 1 << 20


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def sha256_range(path, start=0, length=None):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        stream.seek(start)
        remaining = length if length is not None else os.path.getsize(path) - start
        while remaining > 0:
            chunk = stream.read(min(MIB, remaining))
            if not chunk:
                break
            digest.update(chunk)
            remaining -= len(chunk)
    return digest.hexdigest()


def blank(path, size):
    with open(path, "wb") as stream:
        stream.truncate(size)


def fat_image(path, mib, label, files, fat_bits="16", volume_id=None):
    blank(path, mib * MIB)
    command = ["mkfs.vfat", "-F", fat_bits, "-n", label]
    if volume_id:
        command += ["-i", volume_id]
    run(*command, path, stdout=subprocess.DEVNULL)
    for name, text in files.items():
        source = path.with_suffix("." + name)
        source.write_text(text)
        run("mcopy", "-i", path, source, f"::{name}")
        source.unlink()


def ext_image(path, mib, label, files, kind="ext2"):
    tree = path.with_suffix(".tree")
    tree.mkdir()
    for name, text in files.items():
        (tree / name).write_text(text)
    blank(path, mib * MIB)
    run(f"mkfs.{kind}", "-q", "-F", "-L", label, "-d", tree, path)
    shutil.rmtree(tree)


def partitioned(disk, table, parts):
    """parts: [(image, type)]; partitions start at 1 MiB, 1 MiB aligned."""
    start = 2048
    lines = [f"label: {table}"]
    layout = []
    for image, kind in parts:
        sectors = image.stat().st_size // 512
        lines.append(f"start={start}, size={sectors}, type={kind}")
        layout.append((image, start * 512, sectors * 512))
        start += (sectors + 2047) // 2048 * 2048
    blank(disk, (start + 2048) * 512)
    run("sfdisk", "-q", disk, input=("\n".join(lines) + "\n").encode())
    for image, offset, _ in layout:
        run("dd", f"if={image}", f"of={disk}", "bs=1M", f"seek={offset // MIB}", "conv=notrunc,sparse", "status=none")
    return [(offset, size) for _, offset, size in layout]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--fixtures", type=Path, default=ROOT / "build/ntfs-fixtures")
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    parser.add_argument("--memory", type=int, default=2048)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    fixtures = args.fixtures.resolve()

    guest = output / "VOLQA.ELF"
    run(os.environ["MUSL_CC"], "-static", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        ROOT / "src/tests/test_volume_automount_guest/main.c", "-o", guest)
    probe = output / "probe"
    run(sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--output", probe,
        "--driver", "xhci", "--display-width", "800", "--display-height", "600",
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    initrd = probe / "payload/INITRD.IMG"
    etc = {"volatile-desktop": "1\n", "usb-hotplug": "1\n",
           "brook-volumes-rw": "# FAT32 \"DATA FAT\" on virtio0p2\n1234-ABCD\n",
           "brook-volumes-ro": "# the FLOPPY superfloppy\nBEEF-0001\n"}
    for name, text in etc.items():
        (output / name).write_text(text)
        run("mcopy", "-o", "-i", initrd, output / name, f"::ETC/{name}")
    startup = output / "INIT.RC"
    startup.write_text("set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/VOLQA.ELF\n")
    for path, name in ((startup, "BOOT/INIT.RC"), (guest, "BOOT/VOLQA.ELF")):
        run("mcopy", "-o", "-i", initrd, path, f"::{name}")
    stick = probe / "probe.raw"
    run("mcopy", "-o", "-i", f"{stick}@@1048576", initrd, "::INITRD.IMG")

    parts = output / "parts"
    parts.mkdir()
    ntfs = parts / "ntfs.img"
    run("cp", "--sparse=always", fixtures / "main.img", ntfs)
    data_fat = parts / "datafat.img"
    fat_image(data_fat, 64, "DATA FAT", {"data.txt": "fat data\n"}, fat_bits="32", volume_id="1234ABCD")
    linux = parts / "ext2.img"
    ext_image(linux, 16, "FLOPPY", {"hello.txt": "hello ext2\n"})
    modern = parts / "ext4.img"
    ext_image(modern, 16, "modern", {"new.txt": "ext4\n"}, kind="ext4")
    gpt = output / "gpt.raw"
    layout = partitioned(gpt, "gpt", [(ntfs, BASIC_DATA), (data_fat, BASIC_DATA), (linux, LINUX_DATA), (modern, LINUX_DATA)])
    floppy = output / "floppy.raw"
    fat_image(floppy, 16, "FLOPPY", {"floppy.txt": "superfloppy\n"}, volume_id="BEEF0001")
    usb_part = parts / "usb.img"
    fat_image(usb_part, 16, "USBSTICK", {"usb.txt": "usb mbr stick\n"})
    usb = output / "usb-mbr.raw"
    partitioned(usb, "dos", [(usb_part, "c")])
    hot_fat = output / "hot-fat.raw"
    fat_image(hot_fat, 16, "HOTFAT", {"hot.txt": "hot fat\n"})
    hot_ext = output / "hot-ext2.raw"
    ext_image(hot_ext, 16, "HOTEXT", {"hotext.txt": "hot ext2\n"})
    e2b_part = parts / "e2b.img"
    fat_image(e2b_part, 40, "E2BSTICK", {}, fat_bits="32")
    run("mmd", "-i", e2b_part, "::_ISO", "::_ISO/e2b")
    readme = parts / "readme.txt"
    readme.write_text("e2b payload\n")
    run("mcopy", "-i", e2b_part, readme, "::_ISO/e2b/readme.txt")
    hot_e2b = output / "hot-e2b.raw"
    partitioned(hot_e2b, "dos", [(e2b_part, "c")])
    hot_read = output / "hot-read.raw"
    fat_image(hot_read, 40, "HOTREAD", {"read.txt": "read only please\n"}, fat_bits="32")
    shutil.rmtree(parts)

    gpt_size = gpt.stat().st_size
    (p1, p1n), (p2, p2n), (p3, p3n), (p4, p4n) = layout
    regions = {
        "gpt:primary": (gpt, 0, p1), "gpt:p1-ntfs": (gpt, p1, p1n), "gpt:p2-fat-allowlisted": (gpt, p2, p2n),
        "gpt:p3-ext2": (gpt, p3, p3n),
        "gpt:p4-ext4": (gpt, p4, p4n), "gpt:backup": (gpt, p4 + p4n, gpt_size - p4 - p4n),
        "floppy": (floppy, 0, None), "usb-mbr-rw-read-only": (usb, 0, None),
        "hot-ext2-rw-read-only": (hot_ext, 0, None), "hot-e2b": (hot_e2b, 0, None),
        "hot-read-fat32-rw-read-only": (hot_read, 0, None),
    }
    before = {name: sha256_range(*spec) for name, spec in regions.items()}
    hot_fat_before = sha256_range(hot_fat)

    variables = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial, sock = output / "serial.log", output / "qmp.sock"
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", str(args.memory),
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
        "-device", "qemu-xhci,id=usb", "-device", "usb-hub,bus=usb.0,port=2",
        "-drive", f"if=none,id=stick,format=raw,readonly=on,file={stick}",
        "-device", "usb-storage,bus=usb.0,port=1,drive=stick,bootindex=1",
        "-drive", f"if=none,id=usbmbr,format=raw,file={usb}",
        "-device", "usb-storage,bus=usb.0,port=3,drive=usbmbr",
        "-drive", f"if=none,id=gpt,format=raw,file={gpt}", "-device", "virtio-blk-pci,drive=gpt",
        "-drive", f"if=none,id=floppy,format=raw,file={floppy}", "-device", "virtio-blk-pci,drive=floppy",
        "-drive", f"if=none,id=hotfat,format=raw,file={hot_fat}",
        "-drive", f"if=none,id=hotext,format=raw,file={hot_ext}",
        "-drive", f"if=none,id=hote2b,format=raw,file={hot_e2b}",
        "-drive", f"if=none,id=hotread,format=raw,file={hot_read}",
        "-serial", f"file:{serial}", "-qmp", f"unix:{sock},server=on,wait=off",
        # Second monitor for diagnosis (info registers) while the test holds the first.
        "-qmp", f"unix:{output / 'qmp-debug.sock'},server=on,wait=off",
    ]
    (output / "qemu-command.txt").write_text(" ".join(command) + "\n")
    result, events = None, []
    started = time.monotonic()
    env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY")}
    with (output / "qemu.log").open("w") as log:
        vm = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=env)
        qmp = None
        try:
            deadline = time.monotonic() + 420
            inserted = removed = False
            while time.monotonic() < deadline and vm.poll() is None:
                text = serial.read_text(errors="replace") if serial.exists() else ""
                if qmp is None and sock.exists():
                    qmp = Qmp(sock)
                if not inserted and "VOLQA_INSERT_NOW" in text and qmp:
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="2.1", drive="hotfat", id="hot-fat")
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="2.2", drive="hotext", id="hot-ext")
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="2.3", drive="hote2b", id="hot-e2b")
                    qmp.call("device_add", driver="usb-storage", bus="usb.0", port="2.4", drive="hotread", id="hot-read")
                    inserted = True
                    events.append(("inserted", round(time.monotonic() - started, 1)))
                if not removed and "VOLQA_REMOVE_NOW" in text and qmp:
                    qmp.call("device_del", id="hot-fat")
                    qmp.call("device_del", id="hot-ext")
                    qmp.call("device_del", id="hot-e2b")
                    qmp.call("device_del", id="hot-read")
                    removed = True
                    events.append(("removed", round(time.monotonic() - started, 1)))
                if "VOLQA_QEMU_PASS" in text or "VOLQA_QEMU_FAIL" in text:
                    result = "PASS" if "VOLQA_QEMU_PASS" in text else "FAIL"
                    time.sleep(3)  # FAT write-behind after sync()
                    break
                time.sleep(0.2)
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()
    elapsed = time.monotonic() - started
    text = serial.read_text(errors="replace") if serial.exists() else ""
    lines = text.splitlines()
    after = {name: sha256_range(*spec) for name, spec in regions.items()}
    problems = []
    if result != "PASS":
        problems.append(f"guest result {result}; see {serial}")
    problems += [line for line in lines if line.startswith("VOLQA_FAIL")]
    for name in regions:
        if before[name] != after[name]:
            problems.append(f"unwritten region {name} changed")
    # The read-write HOTFAT stick took the guest's write before the eject.
    proof = subprocess.run(["mtype", "-i", str(hot_fat), "::hot-proof.txt"], capture_output=True, text=True).stdout
    if proof != "written by brook automount\n":
        problems.append(f"hot-proof.txt not on HOTFAT ({proof!r})")
    fsck = subprocess.run(["fsck.vfat", "-n", str(hot_fat)], capture_output=True, text=True)
    if fsck.returncode != 0:
        problems.append(f"fsck.vfat on HOTFAT: {fsck.stdout[-300:]}")

    summary = {
        "result": "PASS" if not problems else "FAIL",
        "elapsed_seconds": round(elapsed, 1),
        "events": events,
        "hot_fat_changed": hot_fat_before != sha256_range(hot_fat),
        "regions_unchanged": sorted(n for n in regions if before[n] == after[n]),
        "serial_highlights": [l for l in lines if l.startswith(("VOLQA_", "volumes:", "xhci: hotplug", "usb-storage"))
                              and not l.startswith("VOLQA_DUMP /proc/self")][:160],
        "problems": problems[:50],
    }
    (output / "summary.json").write_text(json.dumps(summary, indent=1))
    print(json.dumps({k: v for k, v in summary.items() if k != "serial_highlights"}, indent=1))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
