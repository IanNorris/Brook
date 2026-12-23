#!/usr/bin/env python3
"""Capture and verify C++ golden files for the Rust port.

  rust_golden.py capture <Module>   run the C++ capture program, write src/tests/goldens/rust/<Module>.bin
  rust_golden.py verify  <Module>   re-run it and compare byte for byte with the stored golden
  rust_golden.py digests            check every golden against src/tests/goldens/rust/GoldenDigests.sha256

The capture program is src/tests/goldens/capture/<Module>.cpp. After a module's
cutover the program is gone and the golden is frozen: verify says so, capture refuses. Its
`// golden-source: <path>` comment lines name the C++ files under test; those
are hashed into the golden header (provenance only, so refactors that keep the
behaviour do not invalidate goldens) and any .cpp among them is compiled in.
The format is documented in src/tests/goldens/common/GoldenWriter.h.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CAPTURE_DIR = os.path.join(ROOT, "src/tests/goldens/capture")
COMMON_DIR = os.path.join(ROOT, "src/tests/goldens/common")
GOLDEN_DIR = os.path.join(ROOT, "src/tests/goldens/rust")
# sha256sum format, one line per golden file. Parity replay checks a golden against it, so a frozen
# golden cannot change without this file changing in the same commit.
DIGEST_MANIFEST = os.path.join(GOLDEN_DIR, "GoldenDigests.sha256")
# Goldens whose C++ capture program was deleted at cutover. Only these may verify without a capture
# program, so a deleted capture for any other module fails instead of reading as frozen. Each is
# checked by its parity replay (add_parity_test GOLDEN_ONLY).
FROZEN_MODULES = frozenset(["ext2_extended_time", "ext2_options", "lastlog_format", "debug_job_wire", "hw_inventory_pci", "hw_inventory_pci_resume", "hw_inventory_tables"])

HEADER_BYTES = 8 + 32 + 8 + 8
MAGIC = b"BRKGOLD1"
SHOWN_BYTES = 64


def die(message):
    print("rust_golden: " + message, file=sys.stderr)
    sys.exit(2)


def source_files(capture_cpp):
    text = open(capture_cpp).read()
    names = re.findall(r"^//\s*golden-source:\s*(\S+)\s*$", text, re.M)
    if not names:
        die("%s has no '// golden-source:' line" % capture_cpp)
    paths = [os.path.join(ROOT, n) for n in names]
    for p in paths:
        if not os.path.isfile(p):
            die("golden-source not found: " + p)
    return paths


def source_sha256(paths):
    digest = hashlib.sha256()
    for p in sorted(paths):
        digest.update(open(p, "rb").read())
    return digest.hexdigest()


def run_capture(module, out_path):
    capture_cpp = os.path.join(CAPTURE_DIR, module + ".cpp")
    if not os.path.isfile(capture_cpp):
        die("no capture program: " + capture_cpp)
    sources = source_files(capture_cpp)
    compiler = os.environ.get("HOST_CXX") or os.environ.get("CXX") or "c++"
    include_dirs = sorted({os.path.dirname(p) for p in sources} | {COMMON_DIR})
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "capture")
        cmd = [compiler, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror"]
        # -iquote, not -I: kernel source dirs hold freestanding stddef.h/string.h that would shadow libc++.
        cmd += ["-iquote" + d for d in include_dirs]
        cmd += [capture_cpp] + [p for p in sources if p.endswith(".cpp")] + ["-o", exe]
        built = subprocess.run(cmd, capture_output=True, text=True)
        if built.returncode != 0:
            die("capture build failed:\n" + built.stderr[:3000])
        ran = subprocess.run([exe, source_sha256(sources), out_path], capture_output=True, text=True)
        if ran.returncode != 0:
            die("capture program failed (%d):\n%s" % (ran.returncode, ran.stderr))


def parse(data, label):
    """Returns (seed, records) after validating the header and framing."""
    if len(data) < HEADER_BYTES or data[:8] != MAGIC:
        die("%s: not a golden file (bad magic or too short)" % label)
    seed = int.from_bytes(data[40:48], "little")
    count = int.from_bytes(data[48:56], "little")
    records, pos = [], HEADER_BYTES
    for _ in range(count):
        if pos + 4 > len(data):
            die("%s: truncated record length" % label)
        n = int.from_bytes(data[pos:pos + 4], "little")
        pos += 4
        if pos + n > len(data):
            die("%s: truncated record body" % label)
        records.append(data[pos:pos + n])
        pos += n
    if pos != len(data):
        die("%s: %d trailing bytes" % (label, len(data) - pos))
    return seed, records


def hexdump(b):
    shown = b[:SHOWN_BYTES].hex(" ")
    return shown + (" ..." if len(b) > SHOWN_BYTES else "")


def compare(golden, fresh):
    g_seed, g_records = parse(golden, "golden")
    f_seed, f_records = parse(fresh, "fresh capture")
    if g_seed != f_seed:
        return "corpus seed differs: golden %#x, fresh %#x" % (g_seed, f_seed)
    for i in range(min(len(g_records), len(f_records))):
        if g_records[i] != f_records[i]:
            return "first difference at record %d:\n  golden: %s\n  fresh:  %s" % (
                i, hexdump(g_records[i]), hexdump(f_records[i]))
    if len(g_records) != len(f_records):
        return "record count differs: golden %d, fresh %d (first %d records match)" % (
            len(g_records), len(f_records), min(len(g_records), len(f_records)))
    return None


def file_sha256(path):
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def read_manifest():
    entries = {}
    if os.path.isfile(DIGEST_MANIFEST):
        for line in open(DIGEST_MANIFEST).read().splitlines():
            digest, _, name = line.partition("  ")
            entries[name] = digest
    return entries


def write_manifest(entries):
    with open(DIGEST_MANIFEST, "w") as stream:
        for name in sorted(entries):
            stream.write("%s  %s\n" % (entries[name], name))


def check_digests():
    entries = read_manifest()
    names = sorted(n for n in os.listdir(GOLDEN_DIR) if n.endswith(".bin"))
    problems = []
    for name in names:
        if name not in entries:
            problems.append("%s has no digest in %s" % (name, os.path.basename(DIGEST_MANIFEST)))
        elif entries[name] != file_sha256(os.path.join(GOLDEN_DIR, name)):
            problems.append("%s: sha256 differs from the manifest (recapture, or revert the golden)" % name)
    for name in sorted(set(entries) - set(names)):
        problems.append("manifest lists %s, which does not exist" % name)
    if problems:
        print("golden digests MISMATCH:\n  " + "\n  ".join(problems), file=sys.stderr)
        return 1
    print("golden digests OK: %d files" % len(names))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["capture", "verify", "digests"])
    ap.add_argument("module", nargs="?")
    args = ap.parse_args()
    if args.action == "digests":
        return check_digests()
    if not args.module:
        die("%s needs a module name" % args.action)
    golden_path = os.path.join(GOLDEN_DIR, args.module + ".bin")
    capture_cpp = os.path.join(CAPTURE_DIR, args.module + ".cpp")
    if not os.path.isfile(capture_cpp):
        # A missing capture program is only legitimate for a module the cutover froze; anything else
        # means the program was deleted by accident, and must not verify as frozen.
        if args.module not in FROZEN_MODULES:
            die("no capture program for %s and it is not in FROZEN_MODULES" % args.module)
        if args.action == "capture":
            die("%s is frozen at cutover (its C++ was deleted); it can no longer be recaptured" % args.module)
        if not os.path.isfile(golden_path):
            die("no golden file: %s" % golden_path)
        print("golden frozen at cutover: %s (checked by its parity replay, not by capture)" % args.module)
        return 0
    if args.action == "capture":
        os.makedirs(GOLDEN_DIR, exist_ok=True)
        run_capture(args.module, golden_path)
        _, records = parse(open(golden_path, "rb").read(), "capture")
        entries = read_manifest()
        entries[args.module + ".bin"] = file_sha256(golden_path)
        write_manifest(entries)
        print("captured %d records to %s" % (len(records), os.path.relpath(golden_path, ROOT)))
        return 0
    if not os.path.isfile(golden_path):
        die("no golden file: %s (run capture first)" % golden_path)
    with tempfile.TemporaryDirectory() as tmp:
        fresh_path = os.path.join(tmp, "fresh.bin")
        run_capture(args.module, fresh_path)
        problem = compare(open(golden_path, "rb").read(), open(fresh_path, "rb").read())
    if problem:
        print("golden MISMATCH for %s: %s" % (args.module, problem), file=sys.stderr)
        return 1
    print("golden OK: %s" % args.module)
    return 0


if __name__ == "__main__":
    sys.exit(main())
