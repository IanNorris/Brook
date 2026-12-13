#!/usr/bin/env python3
"""Compare Brook's NTFS parser with the ntfs-3g oracle on fixture images.

usage: run.py TEST_BINARY FIXTURE_DIR

The fixtures come from scripts/make_ntfs_fixtures.py. When they are missing
this script generates them through `nix-shell -p ntfs3g` (unprivileged user
namespace + FUSE); if that is impossible it exits 77 (skipped).
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
IMAGES = ("main.img", "dirty.img", "hiber.img", "bitlocker.img")
failures = []


def check(condition, message):
    if not condition:
        failures.append(message)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def ensure_fixtures(directory):
    if all((directory / name).exists() for name in IMAGES + ("manifest.json",)):
        return True
    if os.environ.get("BROOK_NTFS_FIXTURE_GENERATE", "1") == "0" or not shutil.which("nix-shell"):
        return False
    generator = ROOT / "scripts/make_ntfs_fixtures.py"
    env = {k: v for k, v in os.environ.items() if k not in ("WAYLAND_DISPLAY", "DISPLAY")}
    result = subprocess.run(["nix-shell", "-p", "ntfs3g", "--run",
                             f"python3 {generator} --output {directory}"], env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=900)
    if result.returncode:
        print(result.stderr[-2000:], file=sys.stderr)
        return False
    return True


def dump(binary, image):
    before = sha256(image)
    output = subprocess.run([binary, "--dump", str(image)], check=True, capture_output=True, text=True).stdout
    after = sha256(image)
    check(before == after, f"{image.name}: image bytes changed ({before} -> {after})")
    records = [json.loads(line) for line in output.splitlines()]
    # A staged (user-buffer) read must never pass the caller's buffer to the
    # device read: in the kernel that address reached virtio-blk DMA (13 Dec).
    for stats in (r for r in records if r.get("kind") == "stats"):
        check(stats.get("guard_violations") == 0,
              f"{image.name}: {stats.get('guard_violations')} device read(s) into caller memory")
    volume = next((r for r in records if r.get("kind") in ("volume", "mount")), None)
    entries = {r["path"]: r for r in records if "path" in r and r.get("kind") in ("dir", "file", "error")}
    lookups = {r["path"]: r for r in records if r.get("kind") == "lookup"}
    return volume, entries, lookups, before


# Brook shows the ntfs-3g Interix symlink as the regular file it is on disk,
# and refuses reparse points.
SPECIAL = {"special/link": "plain-file", "special/dedup.bin": "refused"}


def compare_tree(name, entries, manifest, skip=()):
    for path, expected in manifest.items():
        if path in skip:
            continue
        got = entries.get(path)
        if not got:
            check(False, f"{name}: missing {path}")
            continue
        check(got.get("lookup") == 0 and got.get("lookup_ino") == got["ino"], f"{name}: lookup {path}: {got}")
        check(got["ino"] == expected["ino"], f"{name}: {path} record {got['ino']} != ntfs-3g inode {expected['ino']}")
        mtime = got["mtime"] * 1000000000 + got["mtime_nsec"]
        check(mtime == expected["mtime_ns"], f"{name}: {path} mtime {mtime} != {expected['mtime_ns']}")
        special = SPECIAL.get(path)
        if special == "plain-file":
            check(got["kind"] == "file" and got.get("open") == 0 and got.get("read") == 0, f"{name}: {path} {got}")
            continue
        if special == "refused":
            check(got["kind"] == "file" and got.get("open") == -95 and got.get("reparse") == 1,
                  f"{name}: reparse point {path} not refused: {got}")
            continue
        if expected["type"] == "dir":
            check(got["kind"] == "dir", f"{name}: {path} should be a directory")
            continue
        check(got["kind"] == "file", f"{name}: {path} should be a file")
        check(got.get("open") == 0 and got.get("read") == 0, f"{name}: {path} open/read failed: {got}")
        check(got.get("size") == expected["size"] and got.get("bytes") == expected["size"],
              f"{name}: {path} size {got.get('size')}/{got.get('bytes')} != {expected['size']}")
        check(got.get("sha256") == expected["sha256"], f"{name}: {path} content differs (staged read)")
        check(got.get("sha256_direct") == expected["sha256"], f"{name}: {path} content differs (direct read)")
        check(got.get("links") == expected["nlink"], f"{name}: {path} links {got.get('links')} != {expected['nlink']}")
    extra = set(entries) - set(manifest)
    return extra


def main():
    binary, directory = sys.argv[1], Path(sys.argv[2])
    if not ensure_fixtures(directory):
        print("NTFS fixtures unavailable (need nix-shell -p ntfs3g); skipping")
        return 77
    manifest = json.loads((directory / "manifest.json").read_text())

    volume, entries, lookups, digest = dump(binary, directory / "main.img")
    check(volume and volume["kind"] == "volume" and volume["label"] == "BrookNTFS" and volume["version"] == "3.1",
          f"main: volume {volume}")
    check(volume and not volume["dirty"] and not volume["hibernated"] and volume["free_error"] == 0
          and 0 < volume["free"] < volume["clusters"], f"main: volume flags {volume}")
    extra = compare_tree("main", entries, manifest)
    check(not extra, f"main: unexpected entries {sorted(extra)[:5]}")
    striped = entries.get("sparse/striped.bin", {})
    check(striped.get("runs", 0) > 1000, f"main: striped.bin should need an attribute list: {striped.get('runs')}")
    frag = entries.get("big/frag.bin", {})
    check(frag.get("runs", 0) > 20, f"main: frag.bin not fragmented: {frag.get('runs')}")
    text = entries.get("compressed/text.txt", {})
    check(text.get("stream_compressed") == 1, "main: compressed/text.txt was not read as LZNT1")
    check(lookups.get("/deep/level00/level01/../level01/./level02", {}).get("error") == 0, "main: dot-dot lookup")
    check(lookups.get("/missing", {}).get("error") == -2, "main: missing lookup")
    check(lookups.get("/small/one/x", {}).get("error") == -20, "main: lookup through a file")
    check(lookups.get("", {}).get("ino") == 5, "main: root lookup")
    check(lookups["/case/README.txt"]["ino"] != lookups["/case/readme.txt"]["ino"], "main: case-sensitive lookup")
    summary = {"main.img": {"sha256": digest, "entries": len(entries), "files": sum(1 for e in entries.values() if e["kind"] == "file"),
                            "frag_runs": frag.get("runs"), "striped_runs": striped.get("runs")}}

    volume, entries, _, digest = dump(binary, directory / "dirty.img")
    check(volume and volume.get("dirty") == 1, f"dirty: dirty flag not reported: {volume}")
    efs = entries.get("special/efs.txt", {})
    check(efs.get("encrypted") == 1 and efs.get("open") == -95, f"dirty: EFS file not refused: {efs}")
    extra = compare_tree("dirty", entries, manifest, skip=("special/efs.txt",))
    check(not extra, f"dirty: unexpected entries {sorted(extra)[:5]}")
    summary["dirty.img"] = {"sha256": digest, "dirty": volume and volume.get("dirty"), "efs_open": efs.get("open")}

    volume, entries, _, digest = dump(binary, directory / "hiber.img")
    check(volume and volume.get("hibernated") == 1 and not volume.get("dirty"), f"hiber: {volume}")
    extra = compare_tree("hiber", entries, manifest)
    check(extra == {"hiberfil.sys"}, f"hiber: unexpected entries {sorted(extra)[:5]}")
    summary["hiber.img"] = {"sha256": digest, "hibernated": volume and volume.get("hibernated")}

    volume, entries, _, digest = dump(binary, directory / "bitlocker.img")
    check(volume == {"kind": "mount", "error": -95} and not entries, f"bitlocker: not refused: {volume}")
    summary["bitlocker.img"] = {"sha256": digest, "mount": volume}

    # Corrupted-sector walk: must not crash or hang (ASan builds catch more).
    image = directory / "main.img"
    before = sha256(image)
    fuzz = subprocess.run([binary, "--fuzz", str(image), "1", "60"], capture_output=True, text=True, timeout=600)
    check(fuzz.returncode == 0 and "mounted" in fuzz.stdout, f"fuzz failed: {fuzz.returncode} {fuzz.stderr[-500:]}")
    check(sha256(image) == before, "fuzz changed main.img")
    summary["fuzz"] = fuzz.stdout.strip()

    print(json.dumps(summary, indent=1))
    if failures:
        for failure in failures[:40]:
            print("FAIL", failure)
        print(f"{len(failures)} failure(s)")
        return 1
    print("test_ntfs_images: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
