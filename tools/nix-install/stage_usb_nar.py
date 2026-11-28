"""Stream signed bridge archives into private USB staging paths."""

import base64
from contextlib import contextmanager
import errno
import hashlib
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import threading
from zipfile import BadZipFile

from stage_nar import (CACHE_METADATA_LIMIT, CHUNK, PackedCache, ensure_path,
                       parse_narinfo, rename_no_replace, verify_installed, verify_tree)


class StreamingNar:
    """Authenticate a bounded canonical NAR while building an unpublished tree."""

    def __init__(self, source, entry):
        self.source = source
        self.digest = hashlib.sha256()
        self.remaining = entry["narSize"]
        self.inodes = entry["storeInodes"]

    def read(self, size):
        if size > self.remaining:
            raise ValueError("NAR exceeds the signed size")
        data = self.source.read(size)
        if len(data) != size:
            raise ValueError("Truncated NAR")
        self.remaining -= size
        self.digest.update(data)
        return data

    def length(self):
        return struct.unpack("<Q", self.read(8))[0]

    def pad(self, size):
        if any(self.read(-size % 8)):
            raise ValueError("Noncanonical NAR padding")

    def string(self, limit=64):
        size = self.length()
        if size > limit:
            raise ValueError("Oversized NAR token")
        value = self.read(size)
        self.pad(size)
        return value

    def expect(self, expected):
        if self.string() != expected:
            raise ValueError(f"Expected NAR token {expected!r}")

    def node(self, path, depth=0):
        self.inodes -= 1
        if self.inodes < 0 or depth >= 128:
            raise ValueError("NAR exceeds the signed inode count or nesting limit")
        self.expect(b"(")
        self.expect(b"type")
        kind = self.string()
        if kind == b"directory":
            path.mkdir(mode=0o755)
            previous = b""
            while (field := self.string()) != b")":
                if field != b"entry":
                    raise ValueError("Expected a NAR directory entry")
                self.expect(b"(")
                self.expect(b"name")
                name = self.string(255)
                if name <= previous or name in (b".", b"..") or b"/" in name or b"\0" in name:
                    raise ValueError("Invalid or out-of-order NAR entry name")
                previous = name
                self.expect(b"node")
                self.node(path / os.fsdecode(name), depth + 1)
                self.expect(b")")
            return
        if kind == b"regular":
            field = self.string()
            executable = field == b"executable"
            if executable:
                self.expect(b"")
                field = self.string()
            if field != b"contents":
                raise ValueError("Expected NAR file contents")
            length = self.length()
            if length > self.remaining:
                raise ValueError("NAR file exceeds the signed size")
            flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW
            mode = 0o755 if executable else 0o644
            with os.fdopen(os.open(path, flags, mode), "wb", buffering=CHUNK) as output:
                remaining = length
                while remaining:
                    data = self.read(min(CHUNK, remaining))
                    if output.write(data) != len(data):
                        raise OSError("Short write while extracting NAR")
                    remaining -= len(data)
            self.pad(length)
        elif kind == b"symlink":
            self.expect(b"target")
            target = self.string(4095)
            if not target or b"\0" in target:
                raise ValueError("Invalid NAR symlink target")
            path.symlink_to(os.fsdecode(target))
        else:
            raise ValueError(f"Invalid NAR node type {kind!r}")
        self.expect(b")")

    def unpack(self, path, entry):
        self.expect(b"nix-archive-1")
        self.node(path)
        digest = "sha256-" + base64.b64encode(self.digest.digest()).decode("ascii")
        if self.remaining or self.source.read(1) or digest != entry["narHash"]:
            raise ValueError("Streamed NAR does not match the signed plan")


@contextmanager
def decompressed_member(compressed, compression, tools):
    if compression == "none":
        with io.BufferedReader(compressed, buffer_size=CHUNK) as source:
            yield source
        return
    if compression not in ("xz", "zstd"):
        raise ValueError(f"Unsupported NAR compression {compression!r}")
    with subprocess.Popen([tools[compression], "-d", "-c"], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, bufsize=CHUNK) as child:
        errors = []

        def feed():
            try:
                with child.stdin:
                    shutil.copyfileobj(compressed, child.stdin, CHUNK)
            except (OSError, BadZipFile, ValueError) as error:
                errors.append(error)

        worker = threading.Thread(target=feed)
        worker.start()
        try:
            yield child.stdout
            if child.wait():
                raise ValueError("Packed NAR decompression failed")
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            worker.join()
        if errors:
            raise ValueError(f"Packed NAR transfer failed: {errors[0]}")


class StreamingCache(PackedCache):
    """Use the pinned runtime's ZIP admission rules and stream its members."""

    @contextmanager
    def member(self, name, entry):
        metadata, member = self.members[name[:32] + ".narinfo"]
        try:
            with metadata.open(member) as stream:
                location, compression = parse_narinfo(stream.read(CACHE_METADATA_LIMIT + 1), name, entry)
            if location not in self.members:
                raise ValueError(f"Missing packed NAR {location} for {name}")
            bundle, member = self.members[location]
            if compression == "none" and member.file_size != entry["narSize"]:
                raise ValueError(f"Packed NAR size disagrees with the signed plan for {name}")
            with bundle.open(member) as compressed:
                yield compressed, compression
        except BadZipFile as error:
            raise ValueError(f"Corrupt packed archive for {name}") from error

    def unpack(self, name, destination, entry, tools):
        with self.member(name, entry) as (compressed, compression):
            with decompressed_member(compressed, compression, tools) as source:
                StreamingNar(source, entry).unpack(destination, entry)



def ensure_usb_path(store, name, entry, cache, tools, *, legacy_paths=None, packed_cache):
    target = store / name
    if os.path.lexists(target) or not packed_cache.contains(name):
        return ensure_path(store, name, entry, cache, tools, legacy_paths=legacy_paths,
                           packed_cache=packed_cache)
    with tempfile.TemporaryDirectory(prefix=".brook-nar-", dir=store) as directory:
        unpacked = Path(directory) / "path"
        packed_cache.unpack(name, unpacked, entry, tools)
        # Check the actual contents of the writable system volume once,
        # independently of the streamed input hash, before making it visible.
        try:
            verify_tree(unpacked, entry)
        except (OSError, ValueError) as error:
            raise ValueError(f"Extracted store path failed verification for {name}: {error}") from error
        try:
            rename_no_replace(unpacked, target)
        except OSError as error:
            if error.errno != errno.EEXIST:
                raise
            verify_installed(target, entry, legacy_paths)
            return "present"
        return "bridge"
