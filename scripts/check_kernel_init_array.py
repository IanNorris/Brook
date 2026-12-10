#!/usr/bin/env python3
"""Fail if a linked Brook kernel needs static constructors.

The kernel never runs .init_array/.ctors, so any dynamically initialized
global silently stays zero. Dell d2ea6990 (-Os) left g_synGesture's touchpad
thresholds at zero this way. Use BROOK_CONSTINIT (kernel_constinit.h).
"""

import struct
import sys

ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")
SHT_SYMTAB, SHT_NOBITS = 2, 8
CONSTRUCTOR_SECTIONS = (".init_array", ".ctors", ".preinit_array")


def _cstr(blob, offset):
    end = blob.index(b"\0", offset)
    return blob[offset:end].decode("utf-8", "replace")


def constructor_report(elf):
    """Return (sections, symbols): non-empty constructor sections and the
    _GLOBAL__sub_I_* functions that would have run."""
    ident, kind, machine, _, _, _, shoff, _, _, _, _, shentsize, shnum, shstrndx = ELF_HEADER.unpack_from(elf)
    if ident[:7] != b"\x7fELF\x02\x01\x01" or machine != 62:
        raise ValueError("expected a little-endian x86-64 ELF")
    if shentsize != SECTION_HEADER.size or not 0 < shstrndx < shnum or shoff + shentsize * shnum > len(elf):
        raise ValueError("invalid ELF section table")
    headers = [SECTION_HEADER.unpack_from(elf, shoff + i * shentsize) for i in range(shnum)]
    names_offset = headers[shstrndx][4]
    sections, symbols = [], []
    for name, kind, _, _, offset, size, link, _, _, entsize in headers:
        section = _cstr(elf, names_offset + name)
        if (section in CONSTRUCTOR_SECTIONS or section.startswith(".init_array.")
                or section.startswith(".ctors.")) and size:
            sections.append((section, size))
        if kind == SHT_SYMTAB and entsize == SYMBOL.size:
            strings = headers[link][4]
            for i in range(size // entsize):
                symbol_name = SYMBOL.unpack_from(elf, offset + i * entsize)[0]
                text = _cstr(elf, strings + symbol_name)
                if text.startswith("_GLOBAL__sub_I_"):
                    symbols.append(text)
    return sections, sorted(set(symbols))


def main(argv):
    if len(argv) != 2:
        print("usage: check_kernel_init_array.py KERNEL.elf", file=sys.stderr)
        return 2
    with open(argv[1], "rb") as f:
        elf = f.read()
    sections, symbols = constructor_report(elf)
    if not sections:
        return 0
    print(f"error: {argv[1]} has static constructors the kernel never runs:", file=sys.stderr)
    for section, size in sections:
        print(f"  {section}: {size} bytes ({size // 8} entries)", file=sys.stderr)
    for symbol in symbols:
        print(f"  {symbol}", file=sys.stderr)
    print("Make those globals constant-initialized (BROOK_CONSTINIT, constexpr constructors,"
          " `T g{}` for aggregates).", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
