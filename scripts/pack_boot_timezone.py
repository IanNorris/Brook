#!/usr/bin/env python3
"""Pack the selected IANA TZif files and the taskbar's UTC-offset schedule."""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import struct
import subprocess

ZONE = re.compile(r"[A-Za-z0-9_+-]+(?:/[A-Za-z0-9_+-]+)*")
UTC = "Etc/UTC"
MAX_TRANSITIONS = 1024


def offset_schedule(path):
    # zdump expands TZif's recurring future rule as well as explicit transitions.
    # Its timestamp is expressed in the new local offset, not UTC.
    lines = subprocess.check_output(
        ["zdump", "-i", "-c", "1970,2101", str(path)],
        env=dict(os.environ, LC_ALL="C"), text=True,
    )
    records = []
    for line in lines.splitlines():
        if not line or line.startswith('TZ="'):
            continue
        date, clock, offset, *_ = line.split("\t")
        match = re.fullmatch(r"([+-])(\d{2})(\d{2})?(\d{2})?", offset)
        if match is None:
            raise ValueError(f"Invalid UTC offset from zdump: {offset}")
        sign, h, m, s = match.groups()
        seconds = (-1 if sign == "-" else 1) * (3600 * int(h) + 60 * int(m or 0) + int(s or 0))
        if date == clock == "-":
            start = 0
        else:
            fields = clock.split(":")
            clock = ":".join(fields + ["00"] * (3 - len(fields)))
            start = int(datetime.fromisoformat(date + "T" + clock).replace(tzinfo=timezone.utc).timestamp()) - seconds
        if not records or seconds != records[-1][1]:
            records.append((start, seconds))
    if (not records or records[0][0] != 0 or len(records) > MAX_TRANSITIONS
            or any(a[0] >= b[0] for a, b in zip(records, records[1:]))):
        raise ValueError(f"Invalid UTC offset schedule for {path}")
    return b"".join(struct.pack("<Qi", start, offset) for start, offset in records)


def pack(image, zone, zoneinfo):
    if (len(zone) > 95 or not ZONE.fullmatch(zone)
            or zone.split("/")[0] in ("posix", "right")):
        raise ValueError(f"Invalid IANA time zone: {zone!r}")
    root = zoneinfo.resolve(strict=True)
    if not root.is_dir():
        raise ValueError(f"Zoneinfo is not a directory: {root}")

    def file_for(name):
        path = (root / name).resolve(strict=True)
        data = path.read_bytes() if path.is_relative_to(root) and path.is_file() else b""
        if not data.startswith(b"TZif"):
            raise ValueError(f"Missing TZif data for {name}")
        return path, data

    def copy(path, data):
        subprocess.run(["mcopy", "-o", "-i", image, "-", "::" + path], input=data, check=True)
        subprocess.run(["mattrib", "-i", image, "+r", "::" + path], check=True)

    selected, data = file_for(zone)
    utc = file_for(UTC)[1]
    schedule = offset_schedule(selected)
    directories = {"/usr/share", "/usr/share/zoneinfo"}
    for name in {zone, UTC}:
        prefix = Path("/usr/share/zoneinfo") / name
        directories.update(str(parent) for parent in prefix.parents if len(parent.parts) >= 3)
    for path in sorted(directories, key=lambda path: (path.count("/"), path)):
        subprocess.run(["mmd", "-i", image, "::" + path], check=True)
    copy("/usr/share/zoneinfo/" + UTC, utc)
    if zone != UTC:
        copy("/usr/share/zoneinfo/" + zone, data)
    copy("/etc/timezone", (zone + "\n").encode("ascii"))
    copy("/etc/brook-tz-offsets", schedule)
    # The RAM FAT backend exposes this inode as a symlink after RTC setup.
    copy("/etc/localtime", b"")
    print(f"  packed: {zone} and UTC zoneinfo")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image")
    parser.add_argument("zone")
    parser.add_argument("zoneinfo", type=Path)
    args = parser.parse_args()
    try:
        pack(args.image, args.zone, args.zoneinfo)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Unable to package time zone: {error}\n")
