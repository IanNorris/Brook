#!/usr/bin/env python3
"""Validate a local Brook flight-recorder .prof and print aggregate metadata."""

import argparse
import json
from pathlib import Path
import re
import struct

HEADER = struct.Struct("<8sIIIIQQQ32s32s")
BLOCK = struct.Struct("<II")
CPU = struct.Struct("<II6Q")
CHUNK = struct.Struct("<QII")
RECORD = struct.Struct("<IIQ")
TASK = struct.Struct("<IIQII32s")
END = struct.Struct("<QII")
MAX_CPUS = 12
HISTORY_US = 30_000_000
MAX_RECORDS_PER_CHUNK = 256
MAX_CHUNKS_PER_CPU = 4352 + 160
MAX_TASKS = 4095
LOSS_FIELDS = ("busy", "clock", "storage", "invalid_markers", "unknown_tasks", "overwrite")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def exact(source, size):
    data = source.read(size)
    require(len(data) == size, "truncated record")
    return data


def read_profile(source):
    fields = HEADER.unpack(exact(source, HEADER.size))
    magic, version, size, cpus, flags, uptime, wall, catalog, boot_id, stored_digest = fields
    require(magic == b"BRKFLT01" and version == 1 and size == HEADER.size, "unsupported header")
    require(0 < cpus <= MAX_CPUS and not flags & ~7, "invalid profile metadata")
    if flags & 1:
        require(re.fullmatch(b"[0-9a-f]{32}", boot_id) and boot_id != b"0" * 32, "invalid boot ID")
    else:
        require(not any(boot_id), "unexpected boot ID")
    require(bool(any(stored_digest)) == bool(flags & 2), "invalid stored kernel digest")
    require(bool(catalog) == bool(flags & 4), "invalid catalog ID")

    seen_cpus = []
    coverage = []
    task_slots = {}
    seen_tasks = set()
    task_started = False
    records = chunks = cpu_chunks = last_us = 0
    kinds = [0] * 6
    start_us = max(0, uptime - HISTORY_US)

    def add_token(token):
        if not token:
            return
        slot = token & MAX_TASKS
        require(token >> 12 and slot, "invalid task token")
        require(task_slots.setdefault(slot, token) == token, "reused task slot")

    for _ in range(MAX_CPUS * (1 + MAX_CHUNKS_PER_CPU) + MAX_TASKS + 1):
        tag, size = BLOCK.unpack(exact(source, BLOCK.size))
        if tag == 1:
            require(not task_started and len(seen_cpus) < cpus and size == CPU.size, "unexpected CPU block")
            i, reserved, *lost = CPU.unpack(exact(source, size))
            require(i == len(seen_cpus) and not reserved, "unordered CPU block")
            seen_cpus.append(dict(zip(LOSS_FIELDS, lost)))
            coverage.append({"first_us": None, "last_us": None})
            last_us = cpu_chunks = 0
        elif tag == 2:
            require(seen_cpus and not task_started and cpu_chunks < MAX_CHUNKS_PER_CPU and
                    CHUNK.size < size <= CHUNK.size + MAX_RECORDS_PER_CHUNK * RECORD.size,
                    "invalid chunk block")
            base, count, reserved = CHUNK.unpack(exact(source, CHUNK.size))
            require(0 < count <= MAX_RECORDS_PER_CHUNK and not reserved and
                    size == CHUNK.size + count * RECORD.size, "invalid chunk length")
            marker = None
            for time_and_kind, token, payload in RECORD.iter_unpack(exact(source, count * RECORD.size)):
                kind = time_and_kind >> 28
                at = base + (time_and_kind & ((1 << 28) - 1))
                require(0 < kind < len(kinds) and max(start_us, last_us) <= at <= uptime,
                        "invalid event type or timestamp")
                if marker is not None:
                    require(kind == 5 and at == marker and 1 <= token <= 5, "incomplete marker")
                    marker = None
                else:
                    require(kind != 5, "orphan marker value")
                    add_token(token)
                    if kind == 4:
                        marker = at
                    elif kind == 3:
                        add_token(payload & 0xffffffff)
                kinds[kind] += 1
                if coverage[-1]["first_us"] is None:
                    coverage[-1]["first_us"] = at
                coverage[-1]["last_us"] = last_us = at
            require(marker is None, "truncated marker")
            cpu_chunks += 1
            chunks += 1
            records += count
        elif tag == 3:
            require(len(seen_cpus) == cpus and size == TASK.size, "unexpected task table")
            task_started = True
            token, reserved, incarnation, _, _, name = TASK.unpack(exact(source, size))
            require(not reserved and incarnation and name.endswith(b"\0") and
                    task_slots.get(token & MAX_TASKS) == token and token not in seen_tasks,
                    "invalid task table entry")
            seen_tasks.add(token)
        elif tag == 4:
            require(size == END.size, "invalid footer length")
            actual = END.unpack(exact(source, size))
            require(actual == (records, len(seen_tasks), chunks) and len(seen_tasks) == len(task_slots) and
                    len(seen_cpus) == cpus and not source.read(1), "profile footer mismatch")
            return {
                "version": version, "cpus": cpus, "uptime_us": uptime, "wall_seconds": wall,
                "boot_id": boot_id.decode("ascii") if flags & 1 else None,
                "stored_kernel_sha256": stored_digest.hex() if flags & 2 else None,
                "kernel_elf_sha256": None,
                "catalog_id": catalog or None, "records": records, "chunks": chunks,
                "tasks": len(seen_tasks), "samples": kinds[1] + kinds[2],
                "requested_start_us": start_us, "coverage": coverage,
                "context_switches": kinds[3], "markers": kinds[4], "loss": seen_cpus,
            }
        else:
            raise ValueError("unknown profile block")
    raise ValueError("too many profile blocks")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    args = parser.parse_args()
    try:
        with args.profile.open("rb") as source:
            summary = read_profile(source)
    except (OSError, ValueError) as error:
        parser.exit(1, f"invalid profile: {error}\n")
    print(json.dumps(summary, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
