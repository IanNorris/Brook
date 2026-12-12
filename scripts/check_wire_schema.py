#!/usr/bin/env python3
"""Refuse a kernel and userland binaries whose versioned wires disagree.

Every kernel<->userland wire that is checked here prints a fixed marker from
both sides, compiled from the same header (for the Clearwater shell:
"BROOK_SHELL_SCHEMA wire=N hash=<16 hex> sections=N aux=<16 hex>",
chrome_shell_wire.h; for the Glass renderer: "BROOK_DESKTOP_WIRE layers=.. ...",
brook_desktop_wire.h).
A build that puts a kernel and a userland binary in one image calls
require_matching_wires(kernel, {name: path}); a binary that carries an older
or different marker than the kernel (a reused prebuilt) fails the build.

Exact equality is required at build time: binaries built from the kernel's
own commit always match. The runtime handshake is more tolerant (compatible
schemas are accepted), but an image should never rely on that.

CLI: check_wire_schema.py KERNEL NAME=PATH ... (exit 1 on mismatch).
"""
import argparse
from pathlib import Path
import re
import sys

# name -> marker regex; group 0 is compared byte for byte.
WIRES = {
    'clearwater-shell': re.compile(rb'BROOK_SHELL_SCHEMA wire=\d+ hash=[0-9a-f]{16} sections=\d+(?: aux=[0-9a-f]{16})?'),
    # brook_desktop_wire.h: desktop layer/focus/surface/caps/body versions and sizes.
    'desktop': re.compile(rb'BROOK_DESKTOP_WIRE(?: [a-z_]+=[0-9u.]+)+'),
}
# Userland files that must carry each wire's marker.
WIRE_BINARIES = {
    'CWSHELL.ELF': ('clearwater-shell',),
    'VKRENDER.ELF': ('desktop',),
    'BROOK-DESKTOP-RENDERER': ('desktop',),
}


def markers(data, wire):
    return sorted(set(m.group(0) for m in WIRES[wire].finditer(data)))


def check(kernel, binaries):
    """Return a list of problems (empty when every wire matches)."""
    problems = []
    kernel_data = Path(kernel).read_bytes()
    for name, path in binaries.items():
        wires = WIRE_BINARIES.get(Path(name).name.upper())
        if not wires:
            problems.append(f'{name}: no wire schema is known for this binary')
            continue
        data = Path(path).read_bytes()
        for wire in wires:
            want, have = markers(kernel_data, wire), markers(data, wire)
            if len(want) != 1:
                problems.append(f'{wire}: kernel {kernel} carries {len(want)} schema markers (want 1)')
            elif have != want:
                shown = b', '.join(have).decode() or 'none (built before this wire marker)'
                problems.append(f'{wire}: {name} ({path}) has {shown}; kernel has {want[0].decode()}. '
                                f'Rebuild {name} from the kernel commit.')
    return problems


def require_matching_wires(kernel, binaries):
    problems = check(kernel, binaries)
    if problems:
        raise SystemExit('wire schema mismatch:\n  ' + '\n  '.join(problems))
    return {name: markers(Path(path).read_bytes(), wire).pop().decode()
            for name, path in binaries.items() for wire in WIRE_BINARIES[Path(name).name.upper()]}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('kernel', type=Path)
    parser.add_argument('binaries', nargs='+', metavar='NAME=PATH')
    args = parser.parse_args(argv)
    binaries = {}
    for item in args.binaries:
        name, sep, path = item.partition('=')
        if not sep:
            parser.error(f'expected NAME=PATH, got {item!r}')
        binaries[name] = Path(path)
    for name, marker in require_matching_wires(args.kernel, binaries).items():
        print(f'{name}: {marker}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
