#!/usr/bin/env python3
"""Boot Brook with NTFS disks attached and prove read-only access end to end.

Disks (all attached WRITABLE, so any write by Brook would really land):
  virtio0  GPT disk, partition 1 = fixture main.img (like the RTX's P3)
  virtio1  ext2 copy target, mounted at /copy through BROOK.MNT
  virtio2  dirty.img (dirty flag + EFS-flagged file), whole disk
  virtio3  bitlocker.img (BitLocker OEM ID), whole disk
The guest hashes and copies the NTFS tree to /copy/tree; the host extracts it
with debugfs and compares with the ntfs-3g manifest, then checks that the
SHA-256 of every NTFS disk image is unchanged.

Run inside the Brook dev shell (MUSL_CC, OVMF_CODE, OVMF_VARS, mtools,
e2fsprogs) after scripts/make_ntfs_fixtures.py. Serialize QEMU runs with
`flock /tmp/brook-qemu.lock`.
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

ROOT = Path(__file__).resolve().parents[1]
BASIC_DATA = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def gpt_disk(partition_image, disk):
    size = partition_image.stat().st_size
    sectors = size // 512
    with open(disk, "wb") as stream:
        stream.truncate((2048 + sectors + 2048) * 512)
    script = f"label: gpt\nstart=2048, size={sectors}, type={BASIC_DATA}, name=\"Backup\"\n"
    run("sfdisk", "-q", disk, input=script.encode())
    run("dd", f"if={partition_image}", f"of={disk}", "bs=1M", "seek=1", "conv=notrunc,sparse", "status=none")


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
    manifest = json.loads((fixtures / "manifest.json").read_text())

    guest = output / "NTFSQA.ELF"
    run(os.environ["MUSL_CC"], "-static", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        ROOT / "src/tests/test_ntfs_guest/main.c", "-o", guest)
    probe = output / "probe"
    run(sys.executable, ROOT / "scripts/make_uefi_probe.py", "--build", args.build,
        "--output", probe, "--display-width", "800", "--display-height", "600",
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    initrd = probe / "payload/INITRD.IMG"
    marker = output / "volatile-desktop"
    marker.write_text("1\n")
    startup = output / "INIT.RC"
    startup.write_text("set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/NTFSQA.ELF\n")
    for path, name in ((marker, "ETC/volatile-desktop"), (startup, "BOOT/INIT.RC"), (guest, "BOOT/NTFSQA.ELF")):
        run("mcopy", "-o", "-i", initrd, path, f"::{name}")
    stick = probe / "probe.raw"
    run("mcopy", "-o", "-i", f"{stick}@@1048576", initrd, "::INITRD.IMG")

    ntfs_disk = output / "ntfs-gpt.raw"
    gpt_disk(fixtures / "main.img", ntfs_disk)
    dirty = output / "dirty.raw"
    bitlocker = output / "bitlocker.raw"
    run("cp", "--sparse=always", fixtures / "dirty.img", dirty)
    run("cp", "--sparse=always", fixtures / "bitlocker.img", bitlocker)
    ext2_root = output / "ext2-root"
    ext2_root.mkdir()
    (ext2_root / "BROOK.MNT").write_text("/copy\n")
    ext2 = output / "copy-ext2.raw"
    with ext2.open("wb") as image:
        image.truncate(768 << 20)
    run("mkfs.ext2", "-q", "-F", "-b", "4096", "-d", ext2_root, ext2)

    guarded = {"ntfs-gpt.raw": ntfs_disk, "dirty.raw": dirty, "bitlocker.raw": bitlocker}
    before = {name: sha256(path) for name, path in guarded.items()}
    (output / "hashes-before.json").write_text(json.dumps(before, indent=1))

    variables = output / "VARS.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = output / "serial.log"
    command = [
        "qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
        "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", str(args.memory),
        "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
        "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
        "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
        "-device", "qemu-xhci,id=usb",
        "-drive", f"if=none,id=stick,format=raw,readonly=on,file={stick}",
        "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=1",
        # Deliberately writable: a write by Brook would change the image hash.
        "-drive", f"if=none,id=ntfs,format=raw,file={ntfs_disk}", "-device", "virtio-blk-pci,drive=ntfs",
        "-drive", f"if=none,id=copy,format=raw,file={ext2}", "-device", "virtio-blk-pci,drive=copy",
        "-drive", f"if=none,id=dirty,format=raw,file={dirty}", "-device", "virtio-blk-pci,drive=dirty",
        "-drive", f"if=none,id=bitlocker,format=raw,file={bitlocker}", "-device", "virtio-blk-pci,drive=bitlocker",
        "-serial", f"file:{serial}",
    ]
    (output / "qemu-command.txt").write_text(" ".join(command) + "\n")
    result = None
    started = time.monotonic()
    with (output / "qemu.log").open("w") as log:
        vm = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 600
            while time.monotonic() < deadline and vm.poll() is None:
                if serial.exists():
                    text = serial.read_text(errors="replace")
                    if "NTFS_QEMU_PASS" in text or "NTFS_QEMU_FAIL" in text:
                        result = "PASS" if "NTFS_QEMU_PASS" in text else "FAIL"
                        time.sleep(3)  # let ext2 write-behind settle after sync()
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
    lines = serial.read_text(errors="replace").splitlines() if serial.exists() else []
    after = {name: sha256(path) for name, path in guarded.items()}
    (output / "hashes-after.json").write_text(json.dumps(after, indent=1))
    guest_log = output / "ntfs-guest.log"
    subprocess.run(["debugfs", "-R", f"dump /ntfs-guest.log {guest_log}", str(ext2)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if guest_log.exists():
        lines = guest_log.read_text(errors="replace").splitlines()
    problems = []
    if not guest_log.exists():
        problems.append("guest log missing from the ext2 disk")
    if result != "PASS":
        problems.append(f"guest result {result}; see {serial}")
    problems += [line for line in lines if line.startswith("NTFS_FAIL")]
    for name in guarded:
        if before[name] != after[name]:
            problems.append(f"{name} changed: {before[name]} -> {after[name]}")

    # Guest hashes of every file read through Brook against the ntfs-3g oracle.
    guest_files = {}
    for line in lines:
        fields = line.split(" ", 4)
        if line.startswith("NTFS_FILE ") and len(fields) == 5:
            _, digest, size, mtime, path = fields
            guest_files[path] = (digest, int(size), mtime)
    refused = {line.split()[1] for line in lines if line.startswith("NTFS_REFUSED ")}
    expected_files = {p: e for p, e in manifest.items() if e["type"] == "file"}
    for path, entry in expected_files.items():
        got = guest_files.get(path)
        if not got:
            problems.append(f"guest did not read {path}")
        elif got[0] != entry["sha256"] or got[1] != entry["size"]:
            problems.append(f"guest hash/size mismatch {path}")
    if refused != {"special/dedup.bin"}:
        problems.append(f"unexpected refused set {sorted(refused)}")

    # Copied tree on ext2, extracted on the host without mounting.
    extracted = output / "extracted"
    extracted.mkdir()
    run("debugfs", "-R", f"rdump /tree {extracted}", ext2, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    copied = extracted / "tree"
    compared = 0
    for path, entry in expected_files.items():
        target = copied / path
        if not target.is_file():
            problems.append(f"copy missing {path}")
            continue
        if target.stat().st_size != entry["size"] or sha256(target) != entry["sha256"]:
            problems.append(f"copy differs {path}")
            continue
        compared += 1
    copied_dirs = sum(1 for p in copied.rglob("*") if p.is_dir()) if copied.exists() else 0
    expected_dirs = sum(1 for e in manifest.values() if e["type"] == "dir")
    if copied_dirs != expected_dirs:
        problems.append(f"copied {copied_dirs} directories, expected {expected_dirs}")

    summary = {
        "result": "PASS" if not problems else "FAIL",
        "elapsed_seconds": round(elapsed, 1),
        "hashes_before": before, "hashes_after": after,
        "files_expected": len(expected_files), "files_read_in_guest": len(guest_files),
        "files_copied_and_matched": compared, "directories": copied_dirs, "refused": sorted(refused),
        "serial_highlights": [l for l in (serial.read_text(errors="replace").splitlines() if serial.exists() else []) if l.startswith(("NTFS_", "ntfs:", "device:")) and not l.startswith("NTFS_FILE")
                              or "BitLocker" in l or "mounted read-only" in l][:80],
        "problems": problems[:50],
    }
    (output / "summary.json").write_text(json.dumps(summary, indent=1))
    print(json.dumps({k: v for k, v in summary.items() if k != "serial_highlights"}, indent=1))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
