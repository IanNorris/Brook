#!/usr/bin/env python3
"""Structural read-only check: the NTFS sources contain no block write path.

Comments are stripped first; any remaining reference to a block-layer write,
flush, unmap or write-window entry point fails the test.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SOURCES = ["src/kernel/src/fs/ntfs_volume.h", "src/kernel/src/fs/ntfs_volume.cpp",
           "src/kernel/src/fs/ntfs_vfs.h", "src/kernel/src/fs/ntfs_vfs.cpp"]
FORBIDDEN = re.compile(r"DeviceWrite|DeviceFlush|DeviceUsbUnmap|DeviceReservePrivateBootWrite|"
                       r"DEVICE_IOCTL_(FLUSH|WRITE_WINDOW|USB_UNMAP|USB_SYSTEM_WINDOW)|"
                       r"ops->write\b|->ioctl\s*\(|\bpwrite\b")


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def main():
    failures = []
    for relative in SOURCES:
        code = strip_comments((ROOT / relative).read_text())
        for number, line in enumerate(code.splitlines(), 1):
            if FORBIDDEN.search(line):
                failures.append(f"{relative}:{number}: {line.strip()}")
    # The parser's only I/O capability is NtfsIo::read.
    header = strip_comments((ROOT / SOURCES[0]).read_text())
    io = re.search(r"struct NtfsIo\s*{(.*?)};", header, flags=re.S)
    members = re.findall(r"\(\*(\w+)\)", io.group(1)) if io else []
    if members != ["read"]:
        failures.append(f"NtfsIo must expose only read, found {members}")
    for failure in failures:
        print("FAIL", failure)
    print("test_ntfs_no_write_paths:", "FAIL" if failures else "PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
