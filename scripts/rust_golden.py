#!/usr/bin/env python3
"""Capture and verify C++ golden files for the Rust port.

  rust_golden.py capture <Module>   run the C++ capture program, write src/tests/goldens/rust/<Module>.bin
  rust_golden.py verify  <Module>   re-run it and compare byte for byte with the stored golden

The capture program is src/tests/goldens/capture/<Module>.cpp. Its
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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["capture", "verify"])
    ap.add_argument("module")
    args = ap.parse_args()
    golden_path = os.path.join(GOLDEN_DIR, args.module + ".bin")
    if args.action == "capture":
        os.makedirs(GOLDEN_DIR, exist_ok=True)
        run_capture(args.module, golden_path)
        _, records = parse(open(golden_path, "rb").read(), "capture")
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
