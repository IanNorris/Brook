#!/usr/bin/env python3
"""Check the linked kernel's sections and segment permissions.

Linking Rust code (task #21) adds input sections the C++ kernel never had. The
prebuilt core for x86_64-unknown-none is PIC, so its code goes through a GOT;
in this static link the GOT holds link-time constants and must stay read-only.
This post-link check fails when:
  * an allocated section is not one linker.ld places on purpose (an orphan),
    so a new section gets a reviewed linker.ld rule instead of a silent home;
  * .got/.got.plt lies outside [__kernel_ro_start, __kernel_ro_end) or in a
    writable segment;
  * a loadable segment is both writable and executable;
  * the image has dynamic linking structures (PT_DYNAMIC, PT_INTERP, .dynamic,
    .rela.dyn): the loader applies no relocations;
  * an allocated .eh_frame appears. The kernel has no unwinder and linker.ld
    discards unwind tables (task #27, after the objects audit (#25) has
    checked the Rust archive), so one in the image means that rule is gone.
"""

import struct
import sys

ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
PROGRAM_HEADER = struct.Struct("<IIQQQQQQ")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")
X86_64_MACHINE = 62
SHT_SYMTAB = 2
SHF_ALLOC = 0x2
PT_LOAD, PT_DYNAMIC, PT_INTERP = 1, 2, 3
PF_X, PF_W = 0x1, 0x2

# Allocated sections linker.ld places explicitly.
PLACED_SECTIONS = {".text", ".rodata", ".ksymtab", ".got", ".got.plt", ".data", ".syscall_table", ".bss"}
GLOBAL_OFFSET_TABLES = (".got", ".got.plt")
DYNAMIC_SECTIONS = (".dynamic", ".dynsym", ".rela.dyn", ".rela.plt", ".interp")
UNWIND_SECTIONS = (".eh_frame", ".eh_frame_hdr")
READ_ONLY_START, READ_ONLY_END = "__kernel_ro_start", "__kernel_ro_end"


def _string(blob, offset):
    end = blob.index(b"\0", offset)
    return blob[offset:end].decode("utf-8", "replace")


def parse(elf):
    """Return (segments, sections, symbols) of a little-endian x86-64 ELF."""
    ident, _, machine, _, _, phoff, shoff, _, _, phentsize, phnum, shentsize, shnum, shstrndx = (
        ELF_HEADER.unpack_from(elf))
    if ident[:7] != b"\x7fELF\x02\x01\x01" or machine != X86_64_MACHINE:
        raise ValueError("expected a little-endian x86-64 ELF")
    if phentsize != PROGRAM_HEADER.size or shentsize != SECTION_HEADER.size or not 0 < shstrndx < shnum:
        raise ValueError("invalid ELF header tables")
    segments = [PROGRAM_HEADER.unpack_from(elf, phoff + i * phentsize) for i in range(phnum)]
    headers = [SECTION_HEADER.unpack_from(elf, shoff + i * shentsize) for i in range(shnum)]
    names_offset = headers[shstrndx][4]
    sections, symbols = [], {}
    for name, kind, flags, address, offset, size, link, _, _, entsize in headers:
        sections.append((_string(elf, names_offset + name), flags, address, size))
        if kind == SHT_SYMTAB and entsize == SYMBOL.size:
            strings = headers[link][4]
            for i in range(size // entsize):
                symbol_name, _, _, _, value, _ = SYMBOL.unpack_from(elf, offset + i * entsize)
                symbols[_string(elf, strings + symbol_name)] = value
    return segments, sections, symbols


def containing_load(segments, address, size):
    for kind, flags, _, virtual_address, _, _, memory_size, _ in segments:
        if kind == PT_LOAD and virtual_address <= address and address + size <= virtual_address + memory_size:
            return flags
    return None


def problems(elf):
    segments, sections, symbols = parse(elf)
    found = []
    for kind, flags, _, virtual_address, *_ in segments:
        if kind in (PT_DYNAMIC, PT_INTERP):
            found.append(f"program header type {kind} (dynamic linking) at {virtual_address:#x}")
        if kind == PT_LOAD and flags & PF_W and flags & PF_X:
            found.append(f"segment at {virtual_address:#x} is writable and executable")
    read_only = (symbols.get(READ_ONLY_START), symbols.get(READ_ONLY_END))
    if None in read_only:
        found.append(f"missing {READ_ONLY_START}/{READ_ONLY_END}")
    for name, flags, address, size in sections:
        if not flags & SHF_ALLOC:
            continue
        if name in DYNAMIC_SECTIONS:
            found.append(f"{name}: dynamic linking section in a static kernel")
        elif name in UNWIND_SECTIONS:
            found.append(f"{name}: {size} bytes of unwind tables; linker.ld must discard them (see its /DISCARD/ rule)")
        elif name not in PLACED_SECTIONS:
            found.append(f"{name}: allocated orphan section ({size} bytes at {address:#x}); give it a linker.ld rule")
        if name in GLOBAL_OFFSET_TABLES and size:
            if None not in read_only and not (read_only[0] <= address and address + size <= read_only[1]):
                found.append(f"{name} at {address:#x}+{size:#x} is outside [{READ_ONLY_START}, {READ_ONLY_END})")
            segment_flags = containing_load(segments, address, size)
            if segment_flags is None or segment_flags & PF_W:
                found.append(f"{name} at {address:#x} is not in a read-only PT_LOAD")
    return found


def main(argv):
    if len(argv) != 2:
        print("usage: check_kernel_segments.py KERNEL.elf", file=sys.stderr)
        return 2
    with open(argv[1], "rb") as kernel:
        found = problems(kernel.read())
    for problem in found:
        print(f"error: {argv[1]}: {problem}", file=sys.stderr)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
