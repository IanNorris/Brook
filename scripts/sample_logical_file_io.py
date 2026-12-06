#!/usr/bin/env python3
"""Sample Brook logical file I/O and retain separate filesystem/device readings."""

import argparse
import json
import math
import sys
import time
from pathlib import Path
from uuid import UUID


SCOPE = "regular-vfs:ext2,fatfs,tmpfs"
COUNTERS = ("logical_file_bytes", "logical_ext2_bytes")


def parse_task(text, pid):
    lines = text.splitlines()
    rows = dict(line.split(" ", 1) for line in lines)
    if (len(rows) != 6 or len(lines) != 6 or rows.get("version") != "1"
            or rows.get("scope") != SCOPE or int(rows.get("tgid", 0)) != pid):
        raise ValueError("unexpected group record")
    incarnation = int(rows["group_incarnation"])
    total, ext2 = (int(rows[key]) for key in COUNTERS)
    if not (0 < incarnation < 2**64 and 0 <= ext2 <= total < 2**64):
        raise ValueError("invalid group record")
    return incarnation, total, ext2


def snapshot(proc, pids):
    tasks, unavailable = {}, 0
    start = time.monotonic_ns()
    selected = pids or {int(entry.name) for entry in proc.iterdir() if entry.name.isascii() and entry.name.isdecimal()}
    for pid in sorted(selected):
        try:
            with (proc / str(pid) / "brook_file_io").open(encoding="ascii") as stream:
                tasks[pid] = (time.monotonic_ns(), *parse_task(stream.read(1024), pid))
        except (OSError, ValueError, KeyError):
            unavailable += 1
    backing = {}
    for filename in ("ext2writeback", "diskstats"):
        timestamp = time.monotonic_ns()
        try:
            backing[filename] = {"monotonic_ns": timestamp, "text": (proc / filename).read_text()}
        except OSError as error:
            backing[filename] = {"monotonic_ns": timestamp, "unavailable_errno": error.errno}
    return {"start_ns": start, "finish_ns": time.monotonic_ns(), "tasks": tasks,
            "unavailable_records": unavailable, "backing": backing}


def compare(before, after):
    first, last = before["tasks"], after["tasks"]
    rows, unpaired = [], 0
    for pid in first.keys() | last.keys():
        old, new = first.get(pid), last.get(pid)
        if (not old or not new or new[1] != old[1] or new[0] <= old[0]
                or new[2] < old[2] or new[3] < old[3]):
            unpaired += 1
            continue
        elapsed_ns = new[0] - old[0]
        total, ext2 = new[2] - old[2], new[3] - old[3]
        if ext2 > total:
            # Under monotonic counters the subtotal cannot outgrow the total.
            unpaired += 1
            continue
        if total:
            rows.append({"tgid": pid, "group_incarnation": new[1], "elapsed_ns": elapsed_ns,
                         **dict(zip(COUNTERS, (total, ext2))),
                         "logical_file_bytes_per_second": round(total * 1e9 / elapsed_ns, 1),
                         "logical_ext2_bytes_per_second": round(ext2 * 1e9 / elapsed_ns, 1)})
    rows.sort(key=lambda row: (-row["logical_ext2_bytes_per_second"],
                               -row["logical_file_bytes_per_second"], row["tgid"]))
    return rows, unpaired


def boot_id(proc):
    identity = UUID((proc / "sys/kernel/random/boot_id").read_text().strip())
    if not identity.int:
        raise ValueError("boot identity unavailable")
    return str(identity)


def sample(proc, pids, seconds):
    identity = boot_id(proc)
    before = snapshot(proc, pids)
    time.sleep(seconds)
    after = snapshot(proc, pids)
    if boot_id(proc) != identity:
        raise ValueError("boot identity changed")
    if not before["tasks"] or not after["tasks"]:
        raise ValueError("no readable logical I/O records in one sample; check the boot feature and permissions")
    rows, unpaired = compare(before, after)
    return {"version": 1, "boot_id": identity, "scope": SCOPE,
            "logical_deltas": rows, "unpaired_or_inconsistent_groups": unpaired,
            "samples": [{**state, "tasks": len(state["tasks"])} for state in (before, after)]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=float, default=5.0)
    parser.add_argument("--pid", type=int, action="append", help="Sample only this TGID; may be repeated")
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or not 0.05 <= args.seconds <= 60:
        parser.error("--seconds must be between 0.05 and 60")
    if any(pid <= 0 for pid in args.pid or ()):
        parser.error("--pid must be positive")
    try:
        result = sample(Path("/proc"), set(args.pid or ()), args.seconds)
    except (OSError, ValueError) as error:
        print(f"sample_logical_file_io: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
