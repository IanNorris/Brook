#!/usr/bin/env python3
"""Ratchet on compile-time machine and flavour gates.

Counts preprocessor blocks (#if, #ifdef, #ifndef, #elif) whose condition names
a tracked macro, in src/ (without src/tests and src/third_party) and tools/.
A block whose condition names several tracked macros counts once for each.

Fails when:
  * a tracked macro's count rises above scripts/machine_gates_baseline.json;
  * a machine-named macro (BROOK_*DELL*, *RTX*, *XPS*, BROOK_NV_*) appears
    that the baseline does not list.
Hardware-specific behaviour belongs in vendor code and the runtime quirk table
(src/kernel/src/platform/), not in new #if gates. When a count falls, rerun
with --update to lower the baseline (the ratchet only moves down).
"""
import argparse
import json
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASELINE = Path(__file__).resolve().with_name('machine_gates_baseline.json')
SCAN = ('src', 'tools')
SKIP = ('src/tests', 'src/third_party')
SUFFIX = re.compile(r'\.(c|cc|cpp|h|hpp|inc|S)$')
CONDITION = re.compile(r'^\s*#\s*(?:if|ifdef|ifndef|elif)\b(.*)')
MACRO = re.compile(r'\bBROOK_[A-Z0-9_]+\b')
MACHINE = re.compile(r'^BROOK_(?:\w*(?:DELL|RTX|XPS)\w*|NV_\w+)$')
TRACKED = re.compile(r'^BROOK_(?:GENERIC_\w+|\w*(?:DELL|RTX|XPS)\w*|NV_\w+|BDW_\w+|BRIDGE_V3\w*|MULTI_OUTPUT|'
                     r'IA32_ENTRY|HIGHRES_TRANSIENT|SSD_AUTO_RECOVERY|SSD_GUARDED_DESKTOP|'
                     r'XHCI_BOOTSTRAP_NO_NETWORK|UPDATE_SYSTEM|BULK_\w+)$')
# Test-only names (they never ship) and include guards.
IGNORED = re.compile(r'(?:_TEST|_TEST_HOOKS|_TEST_STAGE|_FIXTURE|_QEMU_PANEL|_H)$|^BROOK_GENERIC_ESP_TEST$')


def scan(root):
    counts = {}
    for top in SCAN:
        base = root / top
        for directory, dirs, files in os.walk(base):
            rel = Path(directory).relative_to(root).as_posix()
            if any(rel == s or rel.startswith(s + '/') for s in SKIP):
                dirs[:] = []
                continue
            dirs.sort()
            for name in sorted(files):
                if not SUFFIX.search(name):
                    continue
                text = (Path(directory) / name).read_text(errors='replace')
                for line in text.splitlines():
                    match = CONDITION.match(line)
                    if not match:
                        continue
                    for macro in set(MACRO.findall(match.group(1))):
                        if TRACKED.match(macro) and not IGNORED.search(macro):
                            counts[macro] = counts.get(macro, 0) + 1
    return dict(sorted(counts.items()))


def check(counts, baseline):
    errors = []
    for macro, count in counts.items():
        if macro not in baseline:
            if MACHINE.match(macro):
                errors.append(f'new machine gate {macro} ({count} blocks): use vendor code or a platform quirk')
            else:
                errors.append(f'new tracked gate {macro} ({count} blocks): not in the baseline')
        elif count > baseline[macro]:
            errors.append(f'{macro}: {count} blocks, baseline {baseline[macro]} (gates may only decrease)')
    lowered = [m for m, c in baseline.items() if counts.get(m, 0) < c]
    return errors, lowered


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('--baseline', type=Path, default=BASELINE)
    parser.add_argument('--update', action='store_true', help='lower the baseline to the current counts')
    parser.add_argument('--print', action='store_true', help='print the current counts')
    args = parser.parse_args(argv)
    counts = scan(args.root.resolve())
    if args.print:
        for macro, count in counts.items():
            print(f'{count:5d} {macro}')
    baseline = json.loads(args.baseline.read_text()) if args.baseline.exists() else {}
    errors, lowered = check(counts, baseline)
    if args.update:
        if errors and baseline:
            print('\n'.join(errors), file=sys.stderr)
            print('check_machine_gates: refusing to raise the baseline', file=sys.stderr)
            return 1
        args.baseline.write_text(json.dumps(counts, indent=1, sort_keys=True) + '\n')
        print(f'check_machine_gates: baseline written ({sum(counts.values())} blocks)')
        return 0
    if errors:
        print('\n'.join(errors), file=sys.stderr)
        return 1
    if lowered:
        print('check_machine_gates: counts fell for ' + ', '.join(lowered) + '; run with --update to lock them in')
    print(f'check_machine_gates: ok ({sum(counts.values())} tracked gate blocks, {len(counts)} macros)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
