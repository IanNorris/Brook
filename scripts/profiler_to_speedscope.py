#!/usr/bin/env python3
"""Convert Brook OS profiler serial output to Speedscope JSON format.

Usage:
    python3 profiler_to_speedscope.py serial.log [output] [--elf kernel.elf] [--symmap symbols.txt] [--folded]
    python3 profiler_to_speedscope.py --disk brook_disk.img   # extract profile + symbols from disk

    --elf <path>      Resolve symbols from kernel ELF (auto-detected from build/ if omitted)
    --symmap <path>   Use pre-generated symbol map (addr name, one per line)
    --ksym <path>     Use ksym_addr_table.cpp (auto-generated C++ symbol table)
    --disk <path>     Extract latest profile + KSYM_ADDR.TXT from a brook disk image
    --folded          Output folded stacks format instead of speedscope JSON
                      (compatible with flamegraph.pl and speedscope's import)
    --allow-partial   Explicitly allow an incomplete capture, with a warning

The serial log contains lines like:
    PROF_BEGIN <cpuCount> <startTick> [samplePeriodMs]
    P  <tick_dec> <pid_hex> <cpu> <flags> <rip_hex>;<rip_hex>;...
    CS <tick_dec> <cpu> <old_pid_hex> <new_pid_hex>
    ...
    PROF_END <totalSamples> <dropped>

Output: Speedscope JSON (https://www.speedscope.app/file-format-schema.json)
  - One profile per CPU (sampled type)
  - One profile per PID with enough samples (sampled type)
  - A "Context Switches" timeline profile showing scheduler activity
  - Frames are unique RIP addresses (hex), optionally resolved via symmap

If a kernel symbol map is provided (--symmap FILE), RIP addresses in the
kernel range are resolved to symbol names.  The symbol map format is one
line per symbol:  <hex_addr> <name>
"""

import json
import sys
import os
import re
from bisect import bisect_right
from collections import defaultdict


def load_symmap(path):
    """Load symbol map: {addr: name}"""
    syms = {}
    if not path:
        return syms
    with open(path) as f:
        for line in f:
            parts = line.strip().split(None, 1)
            if len(parts) == 2:
                try:
                    addr = int(parts[0], 16)
                    syms[addr] = parts[1]
                except ValueError:
                    continue
    return syms


def load_ksym_addr_table(path):
    """Load symbols from ksym_addr_table.cpp (auto-generated C++ symbol table).

    Format: { 0xffffffff80000000ULL, "KernelMain" },
    """
    syms = {}
    if not path:
        return syms
    pattern = re.compile(r'\{\s*(0x[0-9a-fA-F]+)ULL,\s*"([^"]+)"\s*\}')
    with open(path) as f:
        for line in f:
            m = pattern.search(line)
            if m:
                addr = int(m.group(1), 16)
                syms[addr] = m.group(2)
    return syms


def extract_from_disk(disk_img):
    """Extract the latest profile and KSYM_ADDR.TXT from a brook disk image.

    Returns (profile_path, ksym_path) as temp files, or (None, None) on failure.
    """
    import subprocess, tempfile, glob as glob_mod

    tmpdir = tempfile.mkdtemp(prefix='brook_profile_')

    # List files on disk to find profile(s)
    result = subprocess.run(['mdir', '-i', disk_img, '::'],
                            capture_output=True, text=True)
    if result.returncode != 0:
        print(f"  Failed to read disk image: {result.stderr.strip()}")
        return None, None

    # Find PROF_*.TXT files (take the latest by name which includes timestamp)
    prof_files = []
    ksym_found = False
    for line in result.stdout.splitlines():
        upper = line.upper()
        if 'PROF_' in upper and '.TXT' in upper:
            # Extract the long filename
            parts = line.split()
            for p in parts:
                if 'PROF_' in p.upper() and p.upper().endswith('.TXT'):
                    prof_files.append(p)
                    break
        if 'KSYM_ADDR' in upper:
            ksym_found = True

    profile_path = None
    ksym_path = None

    if prof_files:
        # Take the last (newest) profile
        latest = sorted(prof_files)[-1]
        profile_path = os.path.join(tmpdir, 'profile.txt')
        rc = subprocess.run(['mcopy', '-i', disk_img, f'::{latest}', profile_path],
                            capture_output=True, text=True)
        if rc.returncode == 0:
            print(f"  Extracted profile: {latest}")
        else:
            print(f"  Failed to extract {latest}: {rc.stderr.strip()}")
            profile_path = None

    if ksym_found:
        ksym_path = os.path.join(tmpdir, 'ksym_addr_table.cpp')
        rc = subprocess.run(['mcopy', '-i', disk_img, '::KSYM_ADDR.TXT', ksym_path],
                            capture_output=True, text=True)
        if rc.returncode == 0:
            print(f"  Extracted symbol table: KSYM_ADDR.TXT")
        else:
            print(f"  Failed to extract KSYM_ADDR.TXT: {rc.stderr.strip()}")
            ksym_path = None

    return profile_path, ksym_path


def resolve_rip(rip, syms, sorted_addrs):
    """Resolve RIP to nearest symbol name, or hex string."""
    if not sorted_addrs:
        return f"0x{rip:016x}"
    lo, hi = 0, len(sorted_addrs) - 1
    if rip < sorted_addrs[0]:
        return f"0x{rip:016x}"
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if sorted_addrs[mid] <= rip:
            lo = mid
        else:
            hi = mid - 1
    addr = sorted_addrs[lo]
    # Kernel modules occupy a separate mapping arena (virtual_memory.h).
    # A kernel-only map must not label module code as a huge offset into
    # the kernel's final function. Explicit module symbols still resolve.
    module_base = 0xFFFFFFFF90000000
    if rip >= module_base and addr < module_base:
        return f"0x{rip:016x}"
    offset = rip - addr
    name = syms[addr]
    if offset == 0:
        return name
    return f"{name}+0x{offset:x}"


# Regex for sample lines: P <tick> <pid_hex> <cpu> <flags> <rip0;rip1;...>
SAMPLE_RE = re.compile(r'^P (\d+) ([0-9a-fA-F]{1,4}) (\d+) (\d) (.+)$')
# Regex for context-switch lines: CS <tick> <cpu> <old_pid_hex> <new_pid_hex> [<rip0;rip1;...>]
# The trailing stack is the OUTGOING process's kernel callstack at yield.
CS_RE = re.compile(r'^CS (\d+) (\d+) ([0-9a-fA-F]{1,4}) ([0-9a-fA-F]{1,4})(?: (.+))?$')


def parse_serial_log(path, allow_partial=False):
    """Parse profiler lines from serial log."""
    cpuCount = 0
    startTick = 0
    sample_period_ms = 10
    samples = []
    context_switches = []  # (tick, cpu, old_pid, new_pid)
    dropped = 0
    in_profile = False
    incomplete = False

    with open(path, 'rb') as f:
        for raw_line in f:
            try:
                line = raw_line.decode('ascii', errors='ignore').strip()
            except:
                continue

            if line.startswith('PROF_BEGIN'):
                if in_profile:
                    incomplete = True
                parts = line.split()
                if len(parts) >= 3:
                    cpuCount = int(parts[1])
                    startTick = int(parts[2])
                    sample_period_ms = int(parts[3]) if len(parts) >= 4 else 10
                    if sample_period_ms <= 0:
                        raise ValueError('invalid profile sample period')
                in_profile = True
                continue

            if line.startswith('PROF_END'):
                match = re.fullmatch(r'PROF_END ([0-9]+) ([0-9]+)', line)
                if in_profile and match and raw_line.endswith(b'\n'):
                    dropped = int(match.group(2))
                    in_profile = False
                continue

            if in_profile:
                m = SAMPLE_RE.match(line)
                if m:
                    tick = int(m.group(1))
                    pid = int(m.group(2), 16)
                    cpu = int(m.group(3))
                    flags = int(m.group(4))
                    rip_str = m.group(5)
                    ring = 'user' if (flags & 1) else 'kernel'
                    stack = [int(r, 16) for r in rip_str.split(';') if r]
                    samples.append((tick, pid, cpu, ring, stack))
                    continue

                m = CS_RE.match(line)
                if m:
                    tick     = int(m.group(1))
                    cpu      = int(m.group(2))
                    old_pid  = int(m.group(3), 16)
                    new_pid  = int(m.group(4), 16)
                    rip_str  = m.group(5)
                    cs_stack = [int(r, 16) for r in rip_str.split(';') if r] if rip_str else []
                    context_switches.append((tick, cpu, old_pid, new_pid, cs_stack))

    if in_profile or incomplete:
        if not allow_partial:
            raise ValueError('profile is incomplete: a PROF_END record is missing')
        print('Warning: incomplete profile; results cover only recorded events', file=sys.stderr)
    return cpuCount, startTick, samples, context_switches, dropped, sample_period_ms


def pid_label(pid):
    return f"PID {pid}" if pid != 0xFFFF else "idle"


def _symmap_from_elf(elf_path):
    """Extract demangled symbols from ELF via nm+llvm-cxxfilt, return temp file path."""
    import subprocess, tempfile
    try:
        nm = subprocess.run(['nm', '-n', elf_path], capture_output=True, text=True)
        if nm.returncode != 0:
            print(f"  nm failed: {nm.stderr.strip()}")
            return None
        # Filter text symbols and demangle
        lines = []
        for line in nm.stdout.splitlines():
            parts = line.split(None, 2)
            if len(parts) == 3 and parts[1] in ('T', 't'):
                lines.append(f"{parts[0]} {parts[2]}\n")
        # Symbol addresses remain useful without a demangler. The bridge
        # can run outside nix-shell, where nm is available but llvm-cxxfilt
        # is not; don't discard the successfully extracted ELF symbols.
        symbol_text = ''.join(lines)
        try:
            demangled = subprocess.run(['llvm-cxxfilt'], input=symbol_text,
                                       capture_output=True, text=True)
            if demangled.returncode == 0:
                symbol_text = demangled.stdout
        except FileNotFoundError:
            pass
        tmp = tempfile.NamedTemporaryFile(mode='w', suffix='.symmap', delete=False)
        tmp.write(symbol_text)
        tmp.close()
        count = len(lines)
        print(f"  Generated symmap: {count} symbols from {os.path.basename(elf_path)}")
        return tmp.name
    except FileNotFoundError as e:
        print(f"  Symbol extraction unavailable ({e}); addresses will be raw hex")
        return None


def read_user_maps(lines):
    """Load file-backed executable mappings from one captured proc maps snapshot."""
    mappings = []
    for line in lines:
        fields = line.split(maxsplit=5)
        # Brook maps print cacheId in the inode field. A mutable file can
        # have cacheId zero while still carrying a real executable path.
        if len(fields) != 6 or 'x' not in fields[1]:
            continue
        start, end = (int(value, 16) for value in fields[0].split('-'))
        path = fields[5].rstrip('\n')
        if start >= end or not path.startswith('/'):
            continue
        mappings.append((start, end, int(fields[2], 16), path))
    mappings.sort()
    if any(first[1] > second[0] for first, second in zip(mappings, mappings[1:])):
        raise ValueError('overlapping executable mappings')
    return [mapping[0] for mapping in mappings], mappings


def load_user_maps(specs):
    by_pid = {}
    for spec in specs:
        pids, path = spec.split('=', 1)
        ids = [int(pid) for pid in pids.split(',')]
        if any(not 0 < pid < 0xffff for pid in ids):
            raise ValueError('thread IDs must be between 1 and 65534')
        with open(path, encoding='utf-8', errors='surrogateescape') as stream:
            address_space = read_user_maps(stream)
        for pid in ids:
            by_pid[pid] = address_space
    return by_pid


def resolve_user_rip(rip, address_space):
    if address_space:
        starts, mappings = address_space
        index = bisect_right(starts, rip) - 1
        if index >= 0:
            start, end, offset, path = mappings[index]
            if rip < end:
                return f'{path}+0x{rip - start + offset:x}'
    return f'0x{rip:x}'


def write_folded(outpath, samples, syms, sorted_addrs, maps_by_pid):
    """Write folded stacks format: 'frame\\tcount' per unique frame."""
    from collections import Counter
    counts = Counter()
    for _tick, pid, _cpu, ring, stack in samples:
        if stack:
            if ring == 'user' and maps_by_pid:
                frame = '[user] ' + resolve_user_rip(stack[0], maps_by_pid.get(pid))
            else:
                frame = resolve_rip(stack[0], syms, sorted_addrs)
            counts[frame] += 1
    with open(outpath, 'w') as f:
        for frame, count in counts.most_common():
            f.write(f"{frame} {count}\n")
    print(f"Wrote {outpath} ({len(counts)} unique frames, {sum(counts.values())} samples)")


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} serial.log [output] [--symmap symbols.txt] [--elf kernel.elf] [--ksym ksym_addr_table.cpp] [--disk brook_disk.img] [--maps TID=FILE] [--folded]")
        sys.exit(1)

    inpath = None
    outpath = None
    symmap_path = None
    ksym_path = None
    elf_path = None
    disk_path = None
    maps_by_pid = {}
    folded = False
    allow_partial = False

    i = 1
    while i < len(sys.argv):
        if sys.argv[i] == '--symmap' and i + 1 < len(sys.argv):
            symmap_path = sys.argv[i + 1]
            i += 2
        elif sys.argv[i] == '--elf' and i + 1 < len(sys.argv):
            elf_path = sys.argv[i + 1]
            i += 2
        elif sys.argv[i] == '--ksym' and i + 1 < len(sys.argv):
            ksym_path = sys.argv[i + 1]
            i += 2
        elif sys.argv[i] == '--disk' and i + 1 < len(sys.argv):
            disk_path = sys.argv[i + 1]
            i += 2
        elif sys.argv[i] == '--maps':
            try:
                maps_by_pid.update(load_user_maps([sys.argv[i + 1]]))
            except (IndexError, OSError, ValueError) as error:
                sys.exit(f'Invalid --maps TID=FILE: {error}')
            i += 2
        elif sys.argv[i] == '--folded':
            folded = True
            i += 1
        elif sys.argv[i] == '--allow-partial':
            allow_partial = True
            i += 1
        elif not sys.argv[i].startswith('--'):
            if inpath is None:
                inpath = sys.argv[i]
            elif outpath is None:
                outpath = sys.argv[i]
            i += 1
        else:
            i += 1

    # --disk mode: extract profile + symbols from disk image
    if disk_path:
        disk_profile, disk_ksym = extract_from_disk(disk_path)
        if disk_ksym and not ksym_path and not symmap_path:
            ksym_path = disk_ksym
        if disk_profile:
            if not inpath:
                # No positional args given: disk provides input
                inpath = disk_profile
            elif not outpath:
                # One positional arg: in disk mode, it's the output (disk provides input)
                outpath = inpath
                inpath = disk_profile

    if not inpath:
        print("Error: no input file specified (provide a serial log or use --disk)")
        sys.exit(1)

    # Load symbols from ksym_addr_table.cpp if provided
    if ksym_path and not symmap_path:
        syms_from_ksym = load_ksym_addr_table(ksym_path)
        if syms_from_ksym:
            print(f"Loaded {len(syms_from_ksym)} symbols from ksym_addr_table")

    # Auto-detect ELF if no symbol source given
    if elf_path is None and symmap_path is None and ksym_path is None:
        script_dir = os.path.dirname(os.path.abspath(__file__))
        root = os.path.dirname(script_dir)
        # Check for ksym_addr_table.cpp first (faster, no nm/cxxfilt needed)
        for candidate in [
            os.path.join(root, 'build', 'release', 'kernel', 'ksym_addr_table.cpp'),
            os.path.join(root, 'build', 'debug', 'kernel', 'ksym_addr_table.cpp'),
        ]:
            if os.path.exists(candidate):
                ksym_path = candidate
                print(f"Auto-detected ksym table: {ksym_path}")
                break
        # Fall back to ELF
        if not ksym_path:
            for candidate in [
                os.path.join(root, 'build', 'release', 'kernel', 'BROOK.elf'),
                os.path.join(root, 'build', 'debug', 'kernel', 'BROOK.elf'),
            ]:
                if os.path.exists(candidate):
                    elf_path = candidate
                    print(f"Auto-detected ELF: {elf_path}")
                    break

    # Generate symmap from ELF using nm + llvm-cxxfilt
    if elf_path and not symmap_path and not ksym_path:
        symmap_path = _symmap_from_elf(elf_path)

    if outpath is None:
        stem = inpath.rsplit('.', 1)[0]
        outpath = stem + '.folded' if folded else stem + '.speedscope.json'

    # Load symbols: prefer ksym_addr_table.cpp, then symmap, then ELF-generated
    if ksym_path:
        syms = load_ksym_addr_table(ksym_path)
        if not syms:
            print(f"Warning: no symbols loaded from {ksym_path}")
    else:
        syms = load_symmap(symmap_path)
    sorted_addrs = sorted(syms.keys()) if syms else []

    try:
        cpuCount, startTick, samples, context_switches, dropped, sample_period_ms = parse_serial_log(inpath, allow_partial)
    except ValueError as error:
        print(f'Error: {error}', file=sys.stderr)
        sys.exit(1)

    if not samples and not context_switches:
        print("No profiler events found in log. Look for PROF_BEGIN/P/CS/PROF_END lines.")
        sys.exit(1)

    print(f"Parsed: {cpuCount} CPUs, {len(samples)} samples, "
          f"{len(context_switches)} context switches, {dropped} dropped")

    if folded:
        write_folded(outpath, samples, syms, sorted_addrs, maps_by_pid)
        return

    # Build frame table (unique RIP → index)
    frame_map = {}
    frames = []

    def get_frame(rip, ring, pid):
        key = (rip, ring, pid if ring == 'user' and pid in maps_by_pid else None)
        if key not in frame_map:
            if ring == 'user' and maps_by_pid:
                name = '[user] ' + resolve_user_rip(rip, maps_by_pid.get(pid))
            else:
                name = resolve_rip(rip, syms, sorted_addrs)
                if ring == 'user':
                    name = f"[user] {name}"
            frame_map[key] = len(frames)
            frames.append({"name": name})
        return frame_map[key]

    # Pre-create frames for CS pid labels (so they show nicely in the timeline)
    cs_pid_frame = {}
    def get_cs_frame(pid):
        if pid not in cs_pid_frame:
            cs_pid_frame[pid] = len(frames)
            frames.append({"name": pid_label(pid)})
        return cs_pid_frame[pid]

    # Group samples by CPU and PID
    by_cpu = defaultdict(list)
    by_pid = defaultdict(list)
    for tick, pid, cpu, ring, stack in samples:
        by_cpu[cpu].append((tick, pid, ring, stack))
        by_pid[pid].append((tick, cpu, ring, stack))

    profiles = []

    def make_sample_stack(ring, stack, pid):
        """Convert a stack trace to Speedscope frame indices (bottom-to-top)."""
        frame_indices = []
        for rip in reversed(stack):
            fi = get_frame(rip, ring, pid)
            frame_indices.append(fi)
        return frame_indices

    # Per-CPU sampled profiles
    for cpu in sorted(by_cpu.keys()):
        cpu_samples = by_cpu[cpu]
        if not cpu_samples:
            continue
        ss = []
        weights = []
        for tick, pid, ring, stack in cpu_samples:
            ss.append(make_sample_stack(ring, stack, pid))
            weights.append(sample_period_ms)
        profiles.append({
            "type": "sampled",
            "name": f"CPU {cpu}",
            "unit": "milliseconds",
            "startValue": cpu_samples[0][0],
            "endValue": cpu_samples[-1][0] + sample_period_ms,
            "samples": ss,
            "weights": weights,
        })

    # Per-PID sampled profiles (only PIDs with enough samples)
    for pid in sorted(by_pid.keys()):
        pid_samples = by_pid[pid]
        if len(pid_samples) < 5:
            continue
        ss = []
        weights = []
        for tick, cpu, ring, stack in pid_samples:
            ss.append(make_sample_stack(ring, stack, pid))
            weights.append(sample_period_ms)
        profiles.append({
            "type": "sampled",
            "name": pid_label(pid),
            "unit": "milliseconds",
            "startValue": pid_samples[0][0],
            "endValue": pid_samples[-1][0] + sample_period_ms,
            "samples": ss,
            "weights": weights,
        })

    # Context-switch timeline: one sampled profile per CPU showing which PID
    # was running at each point.  Each CS event ends the previous PID's slice
    # and starts the new one.  Weight = duration of the slice in ticks (≈ ms).
    by_cs_cpu = defaultdict(list)
    for tick, cpu, old_pid, new_pid, cs_stack in sorted(context_switches):
        by_cs_cpu[cpu].append((tick, old_pid, new_pid, cs_stack))

    for cpu in sorted(by_cs_cpu.keys()):
        events = by_cs_cpu[cpu]
        if not events:
            continue
        ss = []
        weights = []
        prev_tick = events[0][0]
        for i, (tick, old_pid, new_pid, cs_stack) in enumerate(events):
            # Slice weight = ticks since last switch
            w = max(tick - prev_tick, 1)
            ss.append([get_cs_frame(old_pid)])
            weights.append(w)
            prev_tick = tick
        # Final slice to end of recording
        if samples:
            last_tick = max(s[0] for s in samples)
            w = max(last_tick - prev_tick, 1)
            ss.append([get_cs_frame(events[-1][2])])
            weights.append(w)

        profiles.append({
            "type": "sampled",
            "name": f"Scheduler CPU {cpu} (context switches)",
            "unit": "milliseconds",
            "startValue": events[0][0],
            "endValue": (events[-1][0] + weights[-1]) if ss else events[-1][0],
            "samples": ss,
            "weights": weights,
        })

    # Summary: per-PID time spent running (from CS events)
    pid_run_ms = defaultdict(int)
    for cpu_events in by_cs_cpu.values():
        for i, ev in enumerate(cpu_events):
            tick = ev[0]
            if i > 0:
                prev = cpu_events[i-1]
                pid_run_ms[prev[2]] += tick - prev[0]
    if pid_run_ms:
        print("\nPID run time from context switches (ticks ≈ ms):")
        for pid, ms in sorted(pid_run_ms.items(), key=lambda x: -x[1]):
            print(f"  {pid_label(pid):12s} {ms:6d} ms")

    # Per-PID yield-stack histogram: when a PID context-switches OUT, what
    # kernel call site did it yield from? Top entries point at the blocking
    # primitive each PID is parked on (KMutex, futex, VirtioBlk poll, etc.).
    yield_stacks = defaultdict(lambda: defaultdict(int))
    for cpu_events in by_cs_cpu.values():
        for tick, old_pid, new_pid, cs_stack in cpu_events:
            if cs_stack:
                # Use leaf RIP as the bucketing key.
                yield_stacks[old_pid][cs_stack[0]] += 1
    if yield_stacks:
        print("\nTop yield sites per PID (where each pid kept context-switching out):")
        for pid in sorted(yield_stacks.keys(),
                          key=lambda p: -sum(yield_stacks[p].values()))[:20]:
            sites = sorted(yield_stacks[pid].items(), key=lambda x: -x[1])
            total = sum(c for _, c in sites)
            top3 = sites[:3]
            print(f"  {pid_label(pid):12s} ({total} CS):")
            for rip, count in top3:
                print(f"      0x{rip:016x}  x{count}")

    speedscope = {
        "$schema": "https://www.speedscope.app/file-format-schema.json",
        "shared": {"frames": frames},
        "profiles": profiles,
        "name": f"Brook OS Profile ({len(samples)} samples, {len(context_switches)} CS, {cpuCount} CPUs)",
        "activeProfileIndex": 0,
        "exporter": "brook-profiler",
    }

    with open(outpath, 'w') as f:
        json.dump(speedscope, f, separators=(',', ':'))

    print(f"\nWrote {outpath} ({len(frames)} frames, {len(profiles)} profiles)")
    size_kb = os.path.getsize(outpath) / 1024
    print(f"  {size_kb:.1f} KB — open at https://www.speedscope.app/")


if __name__ == '__main__':
    main()
