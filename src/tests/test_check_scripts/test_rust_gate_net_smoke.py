#!/usr/bin/env python3
"""Net smoke fixture controls with real ext2 images and a fake smoke launcher."""

import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

Helper = Path(__file__).resolve().parents[3] / "scripts" / "rust_gate_net_smoke.sh"


class NetSmokeFixtureControls(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="brook-net-smoke-control-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.helper = self.root / Helper.name
        shutil.copy(Helper, self.helper)
        stub = self.root / "smoke-test.sh"
        stub.write_text("""#!/usr/bin/env bash
set -euo pipefail
test "${BROOK_SKIP_UPDATE_DISK:-0}" = 0
test "$*" = '--release --scenario=net'
test -w "${BROOK_NIX_DISK}"
printf '%s' "${BROOK_NIX_DISK}" > "${CONTROL_TRACE}"
printf 'changed by guest' >> "${BROOK_NIX_DISK}"
exit "${CONTROL_EXIT}"
""")
        stub.chmod(0o755)
        self.trace = self.root / "trace"
        self.environment = dict(os.environ, CONTROL_TRACE=str(self.trace), CONTROL_EXIT="0")
        self.environment.pop("BROOK_NIX_DISK", None)
        self.environment.pop("BROOK_SKIP_UPDATE_DISK", None)

    def image(self, name, content=b"curl", mode=0o755):
        tree = self.root / (name + "-tree")
        (tree / "bin").mkdir(parents=True)
        if content is not None:
            curl = tree / "bin" / "curl"
            curl.write_bytes(content)
            curl.chmod(mode)
        disk = self.root / (name + ".img")
        subprocess.run(["mkfs.ext2", "-q", "-d", str(tree), str(disk), "4096"],
                       check=True, capture_output=True)
        return disk

    def run_smoke(self, default):
        return subprocess.run(["bash", str(self.helper), str(default), "--release", "--scenario=net"],
                              capture_output=True, text=True, env=self.environment)

    def assert_private_copy(self, source, expected_exit):
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        result = self.run_smoke(source)
        self.assertEqual(result.returncode, expected_exit, result.stdout + result.stderr)
        scratch = Path(self.trace.read_text())
        self.assertNotEqual(scratch, source)
        self.assertFalse(scratch.parent.exists())
        self.assertEqual(hashlib.sha256(source.read_bytes()).hexdigest(), digest)
        self.assertIn(str(source), result.stdout)

    def test_default_image_is_used_and_source_preserved(self):
        self.assert_private_copy(self.image("valid"), 0)

    def test_explicit_image_overrides_missing_default(self):
        source = self.image("override")
        self.environment["BROOK_NIX_DISK"] = str(source)
        result = self.run_smoke(self.root / "missing.img")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(str(source), result.stdout)
        self.assertFalse(Path(self.trace.read_text()).parent.exists())

    def test_guest_failure_propagates_and_copy_is_cleaned(self):
        self.environment["CONTROL_EXIT"] = "7"
        self.assert_private_copy(self.image("valid"), 7)

    def test_bad_images_fail_before_launch(self):
        for source, message in (
            (self.root / "missing.img", "image missing"),
            (self.image("no-curl", None), "lacks a regular /nix/bin/curl"),
            (self.image("non-executable", mode=0o644), "not executable"),
            (self.image("empty", b""), "is empty"),
        ):
            with self.subTest(source=source):
                result = self.run_smoke(source)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(message, result.stderr)
                self.assertIn("Provision a disposable NIXSTORE image", result.stderr)
                self.assertFalse(self.trace.exists())


if __name__ == "__main__":
    unittest.main()
