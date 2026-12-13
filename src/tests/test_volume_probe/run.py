#!/usr/bin/env python3
"""Compare volume_probe.h with blkid (an independent oracle) on real images.

Usage: run.py TEST_BINARY [NTFS_FIXTURE_DIR]
Builds FAT12/16/32 (labelled and unlabelled), ext2/3/4 and swap images with
the host mkfs tools; adds the NTFS and BitLocker fixtures when present
(scripts/make_ntfs_fixtures.py). Skips a tool that is not installed.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def blkid(path):
    result = subprocess.run(["blkid", "-p", "-o", "export", str(path)], capture_output=True, text=True)
    values = {}
    for line in result.stdout.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            values[key] = value.replace("\\ ", " ")
    return values


def main():
    binary = sys.argv[1]
    fixtures = Path(sys.argv[2]) if len(sys.argv) > 2 else None
    failures = []
    with tempfile.TemporaryDirectory(prefix="volprobe-") as scratch:
        root = Path(scratch)
        images = {}

        def image(name, mib, *command):
            if not shutil.which(command[0]):
                print(f"skip {name}: {command[0]} missing")
                return
            path = root / name
            with path.open("wb") as stream:
                stream.truncate(mib << 20)
            subprocess.run([*command, str(path)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            images[name] = path

        image("fat12.img", 2, "mkfs.vfat", "-F", "12", "-n", "SMALL")
        image("fat16.img", 64, "mkfs.vfat", "-F", "16", "-n", "MY STICK")
        image("fat32.img", 300, "mkfs.vfat", "-F", "32", "-n", "BIGSTICK")
        image("fat32-nolabel.img", 300, "mkfs.vfat", "-F", "32")
        image("fat32-4k.img", 300, "mkfs.vfat", "-F", "32", "-S", "4096", "-n", "FOURK")
        image("ext2.img", 16, "mkfs.ext2", "-q", "-L", "ext2 vol")
        image("ext3.img", 16, "mkfs.ext3", "-q", "-L", "journal")
        image("ext4.img", 16, "mkfs.ext4", "-q", "-L", "modern")
        image("swap.img", 4, "mkswap", "-L", "swappy")
        if fixtures and (fixtures / "main.img").exists():
            images["ntfs-main.img"] = fixtures / "main.img"
            images["ntfs-bitlocker.img"] = fixtures / "bitlocker.img"
        names = list(images)
        output = subprocess.run([binary, *[str(images[n]) for n in names]], check=True,
                                capture_output=True, text=True).stdout.splitlines()
        for name, line in zip(names, output):
            _, fs, label, uuid, unsupported = (line.split("\t") + [""] * 5)[:5]
            oracle = blkid(images[name])
            kind = oracle.get("TYPE", "")
            expected_fs = kind
            if kind == "vfat":
                expected_fs = {"FAT12": "fat12", "FAT16": "fat16", "FAT32": "fat32"}.get(oracle.get("VERSION"), "?")
            if kind == "BitLocker":
                expected_fs = "bitlocker"
            if "bitlocker" in name and not kind:
                expected_fs = "bitlocker"  # the fixture carries only the OEM ID
            if fs != expected_fs:
                failures.append(f"{name}: fs {fs} != blkid {kind}/{oracle.get('VERSION')}")
            if fs not in ("ntfs", "bitlocker", "swap") and label != oracle.get("LABEL", ""):
                failures.append(f"{name}: label {label!r} != blkid {oracle.get('LABEL', '')!r}")
            if fs not in ("swap", "bitlocker") and uuid != oracle.get("UUID", ""):
                failures.append(f"{name}: uuid {uuid!r} != blkid {oracle.get('UUID', '')!r}")
            if fs == "ext4" and not unsupported:
                failures.append(f"{name}: ext4 should be reported unsupported")
            print(f"{name}: fs={fs} label={label!r} uuid={uuid} {unsupported}")
    for failure in failures:
        print("FAIL", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
