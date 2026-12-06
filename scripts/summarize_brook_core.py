#!/usr/bin/env python3
"""Report Brook x86-64 live-core thread PCs using ELF notes only."""

import argparse
import heapq
import json
import os
import stat
import struct

ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
PROGRAM_HEADER = struct.Struct("<IIQQQQQQ")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
NOTE_HEADER = struct.Struct("<III")
FILE_HEADER = struct.Struct("<QQ")
FILE_ENTRY = struct.Struct("<QQQ")
PT_NOTE = 4
NT_PRSTATUS = 1
NT_FILE = 0x46494C45
MAX_NOTE_BYTES = 16 << 20
MAX_THREADS = 4096
MAX_PROGRAM_HEADERS = 1 << 20
MAX_FILE_ENTRIES = 65536


def read_exact(fd, offset, size, file_size):
    if offset > file_size or size > file_size - offset:
        raise ValueError("truncated ELF data")
    value = os.pread(fd, size, offset)
    if len(value) != size:
        raise ValueError("short ELF read")
    return value


def read_notes(fd, file_size):
    header = ELF_HEADER.unpack(read_exact(fd, 0, ELF_HEADER.size, file_size))
    ident, kind, machine, version, _, phoff, shoff, _, ehsize, phsize, phnum, shsize, shnum, _ = header
    if (ident[:7] != b"\x7fELF\x02\x01\x01" or (kind, machine, version) != (4, 62, 1)
            or ehsize != ELF_HEADER.size or phsize != PROGRAM_HEADER.size or phoff < ehsize):
        raise ValueError("unsupported ELF core header")
    notes_begin = phoff + phnum * phsize
    if phnum == 0xffff:
        if shoff < notes_begin or shsize != SECTION_HEADER.size or shnum != 1:
            raise ValueError("invalid extended program header count")
        section = SECTION_HEADER.unpack(read_exact(fd, shoff, shsize, file_size))
        phnum = section[7]  # SHT_NULL sh_info contains the real phdr count.
        notes_begin = shoff + shsize
        if section[1] != 0 or phnum < 0xffff or shoff != phoff + phnum * phsize:
            raise ValueError("invalid extended program header count")
    if not (0 < phnum <= MAX_PROGRAM_HEADERS) or notes_begin > file_size:
        raise ValueError("invalid or excessive program header count")
    budget = MAX_NOTE_BYTES
    for first in range(0, phnum, 4096):
        programs = read_exact(fd, phoff + first * phsize, min(4096, phnum - first) * phsize, file_size)
        for program in PROGRAM_HEADER.iter_unpack(programs):
            kind, _, offset, _, _, size, _, _ = program
            if kind != PT_NOTE or size == 0:
                continue
            if offset < notes_begin or size > budget:
                raise ValueError("invalid or oversized PT_NOTE")
            budget -= size
            segment = read_exact(fd, offset, size, file_size)
            cursor = 0
            while cursor < size:
                if size - cursor < NOTE_HEADER.size:
                    raise ValueError("truncated ELF note")
                namesz, descsz, kind = NOTE_HEADER.unpack_from(segment, cursor)
                name = cursor + NOTE_HEADER.size
                desc = name + ((namesz + 3) & ~3)
                end = desc + ((descsz + 3) & ~3)
                if end > size:
                    raise ValueError("truncated ELF note descriptor")
                if namesz == 5 and segment[name:name + namesz] == b"CORE\0":
                    yield kind, segment[desc:desc + descsz]
                cursor = end


def file_mappings(desc):
    if len(desc) < FILE_HEADER.size:
        raise ValueError("truncated NT_FILE")
    count, page_size = FILE_HEADER.unpack_from(desc)
    if count > MAX_FILE_ENTRIES or page_size != 4096:
        raise ValueError("unsupported NT_FILE count or page size")
    names_offset = FILE_HEADER.size + count * FILE_ENTRY.size
    if names_offset > len(desc):
        raise ValueError("truncated NT_FILE ranges")
    paths = desc[names_offset:].split(b"\0", count)
    if len(paths) != count + 1 or paths[-1]:
        raise ValueError("malformed NT_FILE names")
    mappings = []
    for (start, end, pages), path in zip(
            FILE_ENTRY.iter_unpack(desc[FILE_HEADER.size:names_offset]), paths):
        if start >= end or pages > (2**64 - (end - start)) // page_size or not path.startswith(b"/"):
            raise ValueError("invalid NT_FILE mapping")
        mappings.append((start, end, pages * page_size, path))
    return mappings


def summarize(fd, file_size):
    threads = {}
    mappings = None
    for kind, desc in read_notes(fd, file_size):
        if kind == NT_PRSTATUS:
            if len(desc) != 336 or len(threads) == MAX_THREADS:
                raise ValueError("unsupported or excessive NT_PRSTATUS")
            tid, = struct.unpack_from("<i", desc, 32)
            orig_rax, rip, cs = struct.unpack_from("<QQQ", desc, 112 + 15 * 8)
            if tid <= 0 or tid in threads:
                raise ValueError("zero or duplicate thread ID")
            threads[tid] = (orig_rax, rip, cs)
        elif kind == NT_FILE:
            if mappings is not None:
                raise ValueError("duplicate NT_FILE")
            mappings = file_mappings(desc)
    if not threads:
        raise ValueError("no Brook NT_PRSTATUS notes")
    ordered_mappings = sorted(mappings or [])
    next_mapping = 0
    active = []
    summaries = []
    for tid, (orig_rax, rip, cs) in sorted(threads.items(), key=lambda entry: entry[1][1]):
        while next_mapping < len(ordered_mappings) and ordered_mappings[next_mapping][0] <= rip:
            start, end, offset, path = ordered_mappings[next_mapping]
            heapq.heappush(active, (end, start, offset, path))
            next_mapping += 1
        while active and active[0][0] <= rip:
            heapq.heappop(active)
        thread = {"tid": tid, "rip": hex(rip), "cs": hex(cs), "orig_rax": hex(orig_rax),
                  "mapping": "unique" if len(active) == 1 else "ambiguous" if active else "unavailable"}
        if len(active) == 1:
            _, start, offset, path = active[0]
            thread.update(module=os.fsdecode(os.path.basename(path)),
                          mapping_start=hex(start), mapping_file_offset=hex(offset),
                          instruction_file_offset=hex(offset + rip - start))
        summaries.append(thread)
    return sorted(summaries, key=lambda thread: thread["tid"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("core", help="owner-local Brook core regular file")
    args = parser.parse_args()
    try:
        fd = os.open(args.core, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
        try:
            metadata = os.fstat(fd)
            if not stat.S_ISREG(metadata.st_mode):
                raise ValueError("input must be a regular core file")
            threads = summarize(fd, metadata.st_size)
        finally:
            os.close(fd)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"core metadata refused: {exc}\n")
    print(json.dumps({"schema": "brook-core-pc/1", "threads": threads}, separators=(",", ":")))


if __name__ == "__main__":
    main()
