#!/usr/bin/env python3
"""Exercise bounded, hash-checked NAR streaming into the USB store."""

import base64
import hashlib
import io
import os
import stat
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from zipfile import ZipFile

from stage_nar import verify_tree
from stage_selected_space import tree_inodes
from stage_usb_nar import StreamingCache, StreamingNar, ensure_usb_path


NAME = "0" * 32 + "-streaming-test"


def entry_for(data, inodes):
    return {
        "source": "brook", "references": [], "narSize": len(data),
        "narHash": "sha256-" + base64.b64encode(hashlib.sha256(data).digest()).decode(),
        "storeInodes": inodes,
    }


def make_bundle(path, data, entry, compression="none"):
    metadata = (
        f"StorePath: /nix/store/{NAME}\nURL: nar/test.nar\nCompression: {compression}\n"
        f"NarSize: {entry['narSize']}\nNarHash: {entry['narHash']}\nReferences: \n"
    )
    with ZipFile(path, "w") as archive:
        archive.writestr(NAME[:32] + ".narinfo", metadata)
        archive.writestr("nar/test.nar", data)


@unittest.skipUnless(shutil.which("nix-store"), "requires Nix")
class StreamedUsbNar(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="brook-streamed-nar-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        tree = self.root / "original"
        tree.mkdir()
        executable = tree / "app"
        self.payload = bytes(range(256)) * 8193
        executable.write_bytes(self.payload)
        executable.chmod(0o755)
        (tree / "empty").mkdir()
        (tree / "sym").symlink_to("app")
        (tree / "zero").touch()
        self.archive = subprocess.check_output(["nix-store", "--dump", tree])
        self.entry = entry_for(self.archive, tree_inodes(tree))
        self.store = self.root / "store"
        self.store.mkdir()
        self.bundle = self.root / "cache.zip"

    def apply(self, tools=None):
        with StreamingCache([self.bundle]) as cache:
            return ensure_usb_path(self.store, NAME, self.entry, {}, tools or {}, packed_cache=cache)

    def test_streams_once_and_checks_published_tree(self):
        make_bundle(self.bundle, self.archive, self.entry)
        with patch.object(StreamingCache, "archive", side_effect=AssertionError("spooled archive")):
            self.assertEqual(self.apply(), "bridge")
        target = self.store / NAME
        verify_tree(target, self.entry)
        self.assertEqual((target / "app").read_bytes(), self.payload)
        self.assertTrue((target / "app").stat().st_mode & 0o100)
        self.assertEqual((target / "sym").readlink(), Path("app"))
        self.assertEqual((target / "zero").stat().st_size, 0)
        self.assertEqual(self.apply(), "present")
        (target / "zero").write_bytes(b"damaged")
        with self.assertRaisesRegex(ValueError, "Existing store path failed verification"):
            self.apply()
        self.assertEqual((target / "zero").read_bytes(), b"damaged")

    def test_accepts_conservative_signed_inode_budget(self):
        self.entry["storeInodes"] += 5
        make_bundle(self.bundle, self.archive, self.entry)
        self.assertEqual(self.apply(), "bridge")

    def test_umask_cannot_make_extracted_nodes_writable_to_other_users(self):
        make_bundle(self.bundle, self.archive, self.entry)
        previous = os.umask(0)
        try:
            self.assertEqual(self.apply(), "bridge")
        finally:
            os.umask(previous)
        target = self.store / NAME
        self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE((target / "app").stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE((target / "zero").stat().st_mode), 0o644)

    def test_failed_input_or_extracted_tree_is_never_published(self):
        altered = bytearray(self.archive)
        altered[altered.index(self.payload[:256])] ^= 1
        for data, reason in ((altered, "does not match"), (self.archive[:-1], "size disagrees")):
            with self.subTest(reason=reason):
                make_bundle(self.bundle, data, self.entry)
                with self.assertRaisesRegex(ValueError, reason):
                    self.apply()
                self.assertEqual(list(self.store.iterdir()), [])
        make_bundle(self.bundle, self.archive, self.entry)
        with patch("stage_usb_nar.verify_tree", side_effect=OSError("disk read error")):
            with self.assertRaisesRegex(ValueError, "Extracted store path failed verification"):
                self.apply()
        self.assertEqual(list(self.store.iterdir()), [])

    def test_rejects_noncanonical_grammar_with_matching_digest(self):
        for data, inodes, reason in (
            (self.archive.replace(b"app\0", b"../\0", 1), self.entry["storeInodes"], "entry name"),
            (self.archive.replace(b"app\0", b"zpp\0", 1), self.entry["storeInodes"], "out-of-order"),
            (self.archive, self.entry["storeInodes"] - 1, "inode count"),
            (self.archive + b"x", self.entry["storeInodes"], "does not match"),
        ):
            with self.subTest(reason=reason):
                entry = entry_for(data, inodes)
                self.entry = entry
                make_bundle(self.bundle, data, entry)
                with self.assertRaisesRegex(ValueError, reason):
                    self.apply()
                self.assertEqual(list(self.store.iterdir()), [])

    def test_streams_compressed_members(self):
        for compression in ("xz", "zstd"):
            with self.subTest(compression=compression):
                tool = shutil.which(compression)
                if tool is None:
                    continue
                data = subprocess.check_output([tool, "-c"], input=self.archive)
                make_bundle(self.bundle, data, self.entry, compression)
                self.assertEqual(self.apply({compression: tool}), "bridge")
                verify_tree(self.store / NAME, self.entry)
                shutil.rmtree(self.store / NAME)

    def test_read_size_bound_before_creating_oversized_file(self):
        marker = b"contents" + len(self.payload).to_bytes(8, "little")
        changed = self.archive.replace(marker, b"contents" + (1 << 32).to_bytes(8, "little"), 1)
        sandbox = self.root / "private"
        entry = entry_for(changed, self.entry["storeInodes"])
        with self.assertRaisesRegex(ValueError, "file exceeds"):
            StreamingNar(io.BytesIO(changed), entry).unpack(sandbox, entry)
        self.assertFalse((sandbox / "app").exists())


if __name__ == "__main__":
    unittest.main()
