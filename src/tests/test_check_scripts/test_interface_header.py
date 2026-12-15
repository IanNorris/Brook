#!/usr/bin/env python3
"""Known-bad control for scripts/check_rust_interface_header.sh.

Copies the script, its cmake driver, the Rust workspace and the checked-in
header into a scratch tree (the script locates everything relative to itself),
then checks: the untouched copy passes; a new export makes the header stale,
exit 1, naming the new symbol; a header that lost an export is stale too.
Run inside the dev shell (cbindgen, cargo).
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

Root = Path(__file__).resolve().parents[3]
HeaderPath = "src/rust_interface/generated/brook_rust.h"
ExportsPath = "rust/kernel/src/exports/RuntimeExports.rs"
NewSymbol = "brook_rust_control_added_export"
NewExport = f'''
#[unsafe(no_mangle)]
pub extern "C" fn {NewSymbol}() -> u32 {{
    0
}}
'''
StaleExit, PassExit = 1, 0


class InterfaceHeaderControl(unittest.TestCase):
    def setUp(self):
        if not (shutil.which("cbindgen") and os.environ.get("BROOK_CARGO")):
            raise AssertionError("cbindgen and BROOK_CARGO are required: run inside the dev shell")
        self.scratch = Path(tempfile.mkdtemp(prefix="brook-header-control-"))
        self.addCleanup(shutil.rmtree, self.scratch, True)
        shutil.copytree(Root / "rust", self.scratch / "rust", ignore=shutil.ignore_patterns("target"))
        for relative in ("scripts/check_rust_interface_header.sh", "cmake/BrookRustCargo.cmake", HeaderPath):
            destination = self.scratch / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(Root / relative, destination)

    def run_check(self):
        return subprocess.run([str(self.scratch / "scripts/check_rust_interface_header.sh")],
                              capture_output=True, text=True)

    def test_current_header_passes(self):
        result = self.run_check()
        self.assertEqual(result.returncode, PassExit, result.stderr)

    def test_new_export_makes_header_stale_and_is_named(self):
        with open(self.scratch / ExportsPath, "a", encoding="utf-8") as exports:
            exports.write(NewExport)
        result = self.run_check()
        self.assertEqual(result.returncode, StaleExit, result.stderr)
        self.assertIn(NewSymbol, result.stderr)
        self.assertIn("out of date", result.stderr)

    def test_header_missing_an_export_is_stale(self):
        header = self.scratch / HeaderPath
        lines = [line for line in header.read_text().splitlines() if "brook_rust_" not in line]
        header.write_text("\n".join(lines) + "\n")
        result = self.run_check()
        self.assertEqual(result.returncode, StaleExit, result.stderr)


if __name__ == "__main__":
    unittest.main()
