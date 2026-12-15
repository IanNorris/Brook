#!/usr/bin/env python3
"""Exercise the unsafe registry wrapper with a disposable portdb database."""

import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest


CHECKER = Path(__file__).resolve().parents[3] / "scripts/check_rust_unsafe_registry.py"
PORTDB = Path(os.environ.get("PORTDB_TOOL", "/data/Programming/Brook/notes/rust-port/portdb.py")).resolve()
RUST_FILE = "rust/kernel/src/runtime/Read.rs"
SOURCE = """pub fn read(value: &u32) -> u32 {
    // SAFETY: the reference keeps the pointer aligned and valid for the read.
    unsafe { core::ptr::read(value) }
}
"""


class RegistryTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="brook-unsafe-registry-")
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.root = self.directory / "candidate"
        self.root.mkdir()
        self.db = self.directory / "port.db"
        self.portdb("fixture-proposer", "init")

    def put(self, relative_path, content):
        path = self.root / relative_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        return path

    def portdb(self, agent, *args):
        result = subprocess.run(
            [sys.executable, PORTDB, "--agent", agent, "--db", self.db, "--json", *args],
            cwd=self.directory, capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return json.loads(result.stdout)

    def check(self, expected_exit):
        result = subprocess.run(
            [sys.executable, CHECKER, "--root", self.root, "--portdb", PORTDB,
             "--db", self.db, "--agent", "fixture-checker"],
            cwd=self.directory, capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, expected_exit, result.stdout + result.stderr)
        return result.stdout

    def test_discovery(self):
        expected = [
            self.put(RUST_FILE, SOURCE),
            self.put("src/kernel/src/rust_facade/net/Read.h", "#pragma once\n"),
        ]
        self.put("rust/target/release/build/generated.rs", SOURCE)
        self.put("src/tests/standalone/src/main.rs", SOURCE)
        self.put("src/kernel/src/Unrelated.h", "#pragma once\n")

        candidate_files = runpy.run_path(str(CHECKER))["candidate_files"]
        self.assertEqual(candidate_files(self.root), sorted(expected))

    def test_unregistered_site_fails(self):
        self.put(RUST_FILE, SOURCE)
        self.assertIn(f"{RUST_FILE}:3", self.check(3))

    def test_safety_edit_invalidates_approval_without_changing_votes(self):
        source = self.put(RUST_FILE, SOURCE)
        proposal = self.portdb(
            "fixture-proposer", "unsafe", "add", "--file", RUST_FILE, "--line", "3",
            "--fingerprint", "auto", "--root", self.root,
            "--justification", "The shared reference is aligned and valid for reading.",
        )
        entry = str(proposal["id"])
        fingerprint = proposal["fingerprint"]
        self.portdb("fixture-astra", "unsafe", "vote", entry, "--reviewer", "astra",
                    "--approve", "--fingerprint", fingerprint)
        self.assertIn("not_approved", self.check(3))
        self.portdb("fixture-fable", "unsafe", "vote", entry, "--reviewer", "fable",
                    "--approve", "--fingerprint", fingerprint)
        self.assertIn("unsafe check: ok", self.check(0))
        approved = self.portdb("fixture-checker", "unsafe", "show", entry)
        self.assertEqual(approved["status"], "approved")

        source.write_text(SOURCE.replace("aligned and valid", "aligned and initialized"), encoding="utf-8")
        rejection = self.check(3)
        self.assertIn(f"{RUST_FILE}:3", rejection)
        self.assertIn("unregistered", rejection)
        self.assertEqual(self.portdb("fixture-checker", "unsafe", "show", entry), approved)

        source.write_text(SOURCE, encoding="utf-8")
        self.assertIn("unsafe check: ok", self.check(0))


if __name__ == "__main__":
    unittest.main()
