#!/usr/bin/env python3
"""Create NTFS test images for the read-only NTFS driver (host only).

Images are written with mkntfs and populated through ntfs-3g (FUSE) inside an
unprivileged user namespace, so no root or loop devices are needed. ntfs-3g
is also the independent oracle: the manifest of names, sizes and SHA-256
digests is taken through the ntfs-3g mount, not from Brook's parser.

Outputs in --output (keep it under build/, never in the repository):
  main.img        clean volume with the full fixture tree
  manifest.json   oracle listing of main.img (plus record numbers)
  dirty.img       main.img with VOLUME_IS_DIRTY set and one file marked EFS
  hiber.img       main.img plus a hiberfil.sys that starts with "HIBR"
  bitlocker.img   first 4 MiB of main.img with the BitLocker OEM ID

Run inside `nix-shell -p ntfs3g` (needs mkntfs, ntfs-3g, unshare, fusermount).
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import time

IMAGE_MIB = 384
FRAG_CHUNK = 64 * 1024


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


# ---------------------------------------------------------------- populate

def populate(root: Path):
    rng = random.Random(0x4E544653)
    special = {}

    many = root / "many"
    many.mkdir()
    for i in range(3000):
        name = f"file-{i:05d}-" + "x" * (i % 37) + ".dat"
        (many / name).write_bytes(rng.randbytes(i % 2000))

    deep = root / "deep"
    current = deep
    for depth in range(40):
        current = current / f"level{depth:02d}"
    current.mkdir(parents=True)
    (current / "leaf.txt").write_text("bottom of the deep tree\n")

    unicode = root / "unicode"
    unicode.mkdir()
    for name in ["日本語ファイル.txt", "emoji-😀-🎉.bin", "Ünïcödé-ñ.txt", "Ελληνικά", "кириллица.md",
                 "mixed Space & (parens) [1].txt", "L" * 255]:
        (unicode / name).write_bytes(name.encode() * 3)
    case = root / "case"
    case.mkdir()
    (case / "Readme.txt").write_text("mixed case\n")
    (case / "README.txt").write_text("upper case\n")
    (case / "readme.txt").write_text("lower case\n")

    small = root / "small"
    small.mkdir()
    (small / "empty").write_bytes(b"")
    (small / "one").write_bytes(b"1")
    (small / "resident.txt").write_bytes(b"r" * 300)
    (small / "page.bin").write_bytes(rng.randbytes(4096))
    (small / "odd.bin").write_bytes(rng.randbytes(123457))
    os.utime(small / "one", ns=(981173106_789000000, 981173106_789000000))

    links = root / "links"
    links.mkdir()
    (links / "a.txt").write_text("hard linked\n")
    os.link(links / "a.txt", links / "b.txt")

    big = root / "big"
    big.mkdir()
    (big / "contiguous.bin").write_bytes(rng.randbytes(3 << 20))
    sparse = root / "sparse"
    sparse.mkdir()
    with open(sparse / "holes.bin", "wb") as stream:
        stream.truncate(64 << 20)
        for offset in (0, 10 << 20, (40 << 20) + 1234, (64 << 20) - 4096):
            stream.seek(offset)
            stream.write(rng.randbytes(4096))
    with open(sparse / "tail-hole.bin", "wb") as stream:
        stream.write(b"head" * 1024)
        stream.truncate(8 << 20)

    compressed = root / "compressed"
    compressed.mkdir()
    # FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_COMPRESSED: new files inherit it.
    os.setxattr(compressed, "system.ntfs_attrib_be", struct.pack(">I", 0x10 | 0x800))
    text = "".join(f"line {i}: the quick brown fox jumps over the lazy dog\n" for i in range(40000))
    (compressed / "text.txt").write_text(text)
    (compressed / "random.bin").write_bytes(rng.randbytes(300000))
    with open(compressed / "mixed.bin", "wb") as stream:
        stream.write(b"A" * 70000)
        stream.write(rng.randbytes(50000))
        stream.seek(1 << 20)
        stream.write(b"tail after a hole" * 100)
    (compressed / "small.txt").write_text("tiny compressed-dir file\n")

    streams = root / "streams"
    streams.mkdir()
    (streams / "ads.txt").write_text("main stream\n")
    os.setxattr(streams / "ads.txt", "user.extra", b"alternate data stream contents")

    special_dir = root / "special"
    special_dir.mkdir()
    (special_dir / "efs.txt").write_text("would be encrypted\n")
    try:
        os.symlink("../small/one", special_dir / "link")
    except OSError as error:
        print("symlink unsupported:", error)
    # A reparse point (IO_REPARSE_TAG_DEDUP): its $DATA must not be served.
    reparse = special_dir / "dedup.bin"
    reparse.write_bytes(b"stub")
    tag = struct.pack("<IHH", 0x80000013, 8, 0) + b"\0" * 8
    os.setxattr(reparse, "system.ntfs_reparse_data", tag)

    # Fragmentation: fill most of the free space with 64 KiB files (keeping a
    # margin, ntfs-3g misbehaves at ENOSPC), delete every other one, then
    # write large files that must use the holes.
    filler = root / "filler"
    filler.mkdir()
    block = b"\0" * FRAG_CHUNK
    count = 0
    while True:
        st = os.statvfs(root)
        if st.f_bavail * st.f_frsize < (8 << 20):
            break
        (filler / f"{count:06d}").write_bytes(block)
        count += 1
    for index in range(0, count, 2):
        (filler / f"{index:06d}").unlink()
    for name, mib in (("frag.bin", 40), ("frag2.bin", 6)):
        with open(big / name, "wb") as stream:
            for _ in range(mib):
                stream.write(rng.randbytes(1 << 20))
    for index in range(1, count, 2):
        (filler / f"{index:06d}").unlink()
    filler.rmdir()
    # Thousands of alternating data/hole runs: far more mapping pairs than
    # fit in one MFT record, so $DATA is split over $ATTRIBUTE_LIST extents.
    with open(sparse / "striped.bin", "wb") as stream:
        for index in range(3000):
            stream.seek(index * 8192)
            stream.write(rng.randbytes(4096))
    return special


def manifest_of(root: Path):
    entries = {}
    for directory, names, files in os.walk(root):
        rel_dir = os.path.relpath(directory, root)
        for name in names + files:
            path = Path(directory) / name
            rel = os.path.normpath(os.path.join(rel_dir, name))
            st = os.lstat(path)
            record = {"ino": st.st_ino, "mtime_ns": st.st_mtime_ns}
            if os.path.islink(path):
                record.update(type="link", target=os.readlink(path))
            elif os.path.isdir(path):
                record.update(type="dir")
            else:
                record.update(type="file", size=st.st_size, sha256=sha256_file(path), nlink=st.st_nlink)
            entries[rel] = record
    return entries


def inner(args):
    """Runs as root of an unprivileged user namespace."""
    image, mnt = Path(args.image), Path(args.mount)
    mnt.mkdir(exist_ok=True)
    options = "no_detach,streams_interface=xattr,compression"
    daemon = subprocess.Popen(["ntfs-3g", "-o", options, str(image), str(mnt)])
    try:
        deadline = time.monotonic() + 30
        while not os.path.ismount(mnt):
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("ntfs-3g did not mount")
            time.sleep(0.05)
        if args.action == "populate":
            populate(mnt)
            os.sync()
            Path(args.manifest).write_text(json.dumps(manifest_of(mnt), indent=1, sort_keys=True))
        elif args.action == "hiber":
            (mnt / "hiberfil.sys").write_bytes(b"HIBR" + b"\0" * 8188)
        os.sync()
    finally:
        subprocess.run(["umount", str(mnt)], check=False)
        daemon.wait(timeout=60)
    if daemon.returncode:
        raise RuntimeError(f"ntfs-3g exited {daemon.returncode}")


def userns(script_args):
    command = ["unshare", "--map-root-user", "--map-auto", "-m", sys.executable, "-I",
               str(Path(__file__).resolve()), "--inner"] + script_args
    env = dict(os.environ, PATH="/run/wrappers/bin:" + os.environ.get("PATH", ""))
    run(*command, env=env)


# ---------------------------------------------------------------- patching

def read_mft_runs(image):
    with open(image, "rb") as stream:
        boot = stream.read(512)
        bps = struct.unpack_from("<H", boot, 11)[0]
        cluster = bps * boot[13]
        mft_lcn = struct.unpack_from("<q", boot, 0x30)[0]
        raw = struct.unpack_from("<b", boot, 0x40)[0]
        record_size = raw * cluster if raw > 0 else 1 << -raw
        stream.seek(mft_lcn * cluster)
        record = bytearray(stream.read(record_size))
    fixup(record)
    offset = struct.unpack_from("<H", record, 0x14)[0]
    while True:
        kind, length = struct.unpack_from("<II", record, offset)
        if kind == 0x80 and record[offset + 9] == 0:
            break
        offset += length
    attr = record[offset:offset + length]
    at = struct.unpack_from("<H", attr, 0x20)[0]
    runs, vcn, lcn = [], 0, 0
    while attr[at]:
        header = attr[at]; at += 1
        lb, ob = header & 15, header >> 4
        count = int.from_bytes(attr[at:at + lb], "little"); at += lb
        lcn += int.from_bytes(attr[at:at + ob], "little", signed=True); at += ob
        runs.append((vcn, lcn, count)); vcn += count
    return cluster, record_size, runs


def fixup(record):
    usa, count = struct.unpack_from("<HH", record, 4)
    for i in range(1, count):
        record[i * 512 - 2:i * 512] = record[usa + 2 * i:usa + 2 * i + 2]


def record_offset(image, number):
    cluster, record_size, runs = read_mft_runs(image)
    byte = number * record_size
    for vcn, lcn, count in runs:
        if vcn * cluster <= byte < (vcn + count) * cluster:
            return lcn * cluster + byte - vcn * cluster, record_size
    raise RuntimeError(f"record {number} outside $MFT runs")


def patch_attribute(image, number, kind, value_offset, transform):
    """Patch bytes of a resident attribute value in place (outside USA slots)."""
    offset, record_size = record_offset(image, number)
    with open(image, "r+b") as stream:
        stream.seek(offset)
        raw = bytearray(stream.read(record_size))
        record = bytearray(raw)
        fixup(record)
        at = struct.unpack_from("<H", record, 0x14)[0]
        while True:
            attr_kind, length = struct.unpack_from("<II", record, at)
            if attr_kind == 0xFFFFFFFF:
                raise RuntimeError(f"attribute {kind:#x} not in record {number}")
            if attr_kind == kind and record[at + 8] == 0:
                break
            at += length
        position = at + struct.unpack_from("<H", record, at + 0x14)[0] + value_offset
        if position % 512 >= 508:
            raise RuntimeError("patch would cross an update sequence slot")
        old = bytes(record[position:position + 4])
        new = transform(old)
        raw[position:position + 4] = new
        stream.seek(offset)
        stream.write(raw)


def sparse_copy(source, target):
    run("cp", "--sparse=always", source, target)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--inner", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--action", help=argparse.SUPPRESS)
    parser.add_argument("--image", help=argparse.SUPPRESS)
    parser.add_argument("--mount", help=argparse.SUPPRESS)
    parser.add_argument("--manifest", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.inner:
        inner(args)
        return
    if not args.output:
        parser.error("--output is required")
    for tool in ("mkntfs", "ntfs-3g", "unshare"):
        if not shutil.which(tool):
            parser.error(f"missing {tool}; run inside nix-shell -p ntfs3g")
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    main_img = out / "main.img"
    for name in ("main.img", "dirty.img", "hiber.img", "bitlocker.img", "manifest.json"):
        (out / name).unlink(missing_ok=True)
    with open(main_img, "wb") as stream:
        stream.truncate(IMAGE_MIB << 20)
    run("mkntfs", "-q", "-F", "-f", "-L", "BrookNTFS", "-c", "4096", "-p", "2048", "-H", "255", "-S", "63", main_img)
    manifest = out / "manifest.json"
    userns(["--action", "populate", "--image", str(main_img), "--mount", str(out / "mnt"),
            "--manifest", str(manifest)])
    entries = json.loads(manifest.read_text())

    dirty = out / "dirty.img"
    sparse_copy(main_img, dirty)
    # $Volume (record 3) $VOLUME_INFORMATION flags at value offset 0x0A.
    patch_attribute(dirty, 3, 0x70, 0x08, lambda b: b[:2] + struct.pack("<H", struct.unpack("<H", b[2:])[0] | 1))
    # $STANDARD_INFORMATION file attributes at value offset 0x20: FILE_ATTRIBUTE_ENCRYPTED.
    efs = entries["special/efs.txt"]["ino"]
    patch_attribute(dirty, efs, 0x10, 0x20, lambda b: struct.pack("<I", struct.unpack("<I", b)[0] | 0x4000))

    hiber = out / "hiber.img"
    sparse_copy(main_img, hiber)
    userns(["--action", "hiber", "--image", str(hiber), "--mount", str(out / "mnt")])

    bitlocker = out / "bitlocker.img"
    with open(main_img, "rb") as source, open(bitlocker, "wb") as target:
        head = bytearray(source.read(4 << 20))
        head[3:11] = b"-FVE-FS-"
        target.write(head)
    digests = {name: sha256_file(out / name) for name in ("main.img", "dirty.img", "hiber.img", "bitlocker.img")}
    (out / "images.sha256.json").write_text(json.dumps(digests, indent=1, sort_keys=True))
    print(json.dumps({"output": str(out), "entries": len(entries), "images": digests}, indent=1))


if __name__ == "__main__":
    main()
