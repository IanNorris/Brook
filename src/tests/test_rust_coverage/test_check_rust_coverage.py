#!/usr/bin/env python3
"""Self-test for scripts/check_rust_coverage.py against the fixture workspace.

Each case copies fixture/ to a scratch directory, edits it the way a careless
change would (drop a unit test, drop an exemption), and checks the verdict and
the named function. Run inside nix-shell (needs cargo-llvm-cov).
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TestDirectory = Path(__file__).resolve().parent
FixtureDirectory = TestDirectory / "fixture"
Checker = TestDirectory.parent.parent.parent / "scripts" / "check_rust_coverage.py"
SharedLibrary = "rust/shared/src/lib.rs"
ExemptList = "rust/policy/coverage-exempt.txt"


def remove_unit_test(source: str, test_name: str) -> str:
    """Delete one `#[test] fn test_name() { ... }` block (fixture formatting)."""
    pattern = re.compile(r"\n    #\[test\]\n    fn " + re.escape(test_name) + r"\(\) \{\n.*?\n    \}\n", re.DOTALL)
    edited, count = pattern.subn("\n", source)
    if count != 1:
        raise AssertionError(f"fixture has no unit test {test_name}")
    return edited


class CoverageGateTest(unittest.TestCase):
    def setUp(self) -> None:
        self.scratch = Path(tempfile.mkdtemp(prefix="brook-coverage-fixture-"))
        self.root = self.scratch / "repo"
        shutil.copytree(FixtureDirectory, self.root)

    def tearDown(self) -> None:
        shutil.rmtree(self.scratch, ignore_errors=True)

    def edit(self, relative_path: str, change) -> None:
        path = self.root / relative_path
        path.write_text(change(path.read_text()))

    def run_checker(self, *extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(Checker), "--root", str(self.root), *extra],
            capture_output=True,
            text=True,
        )

    def assert_uncovered(self, result: subprocess.CompletedProcess, expected: list[str]) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        reported = re.findall(r"^(\S+:\d+:\d+): fn (\w+) has no test hits$", result.stderr, re.MULTILINE)
        self.assertEqual(sorted(name for _, name in reported), sorted(expected), result.stderr)

    def test_fixture_passes(self) -> None:
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_removed_unit_test_names_the_function(self) -> None:
        self.edit(SharedLibrary, lambda s: remove_unit_test(s, "doubled_doubles"))
        result = self.run_checker()
        self.assert_uncovered(result, ["doubled"])
        self.assertIn(f"{SharedLibrary}:23:", result.stderr)

    def test_closure_counts_towards_enclosing_function(self) -> None:
        self.edit(SharedLibrary, lambda s: remove_unit_test(s, "sum_plus_one_of_empty_is_zero"))
        self.assert_uncovered(self.run_checker(), ["sum_plus_one"])

    def test_generic_counts_once_over_instantiations(self) -> None:
        self.edit(SharedLibrary, lambda s: s.replace("        assert_eq!(identity(4u16), 4);\n", ""))
        self.assertEqual(self.run_checker().returncode, 0)
        self.edit(SharedLibrary, lambda s: remove_unit_test(s, "identity_returns_its_argument"))
        self.assert_uncovered(self.run_checker(), ["identity"])

    def test_exemption_list_is_the_only_exemption(self) -> None:
        self.edit(ExemptList, lambda s: "".join(l for l in s.splitlines(True) if "listed_untested" not in l))
        self.assert_uncovered(self.run_checker(), ["listed_untested"])
        self.edit(ExemptList, lambda s: "".join(l for l in s.splitlines(True) if "exports" not in l))
        self.assert_uncovered(self.run_checker(), ["listed_untested", "exported_untested"])

    def test_exemption_without_reason_fails(self) -> None:
        self.edit(ExemptList, lambda s: s + "rust/shared/src/lib.rs::add_one\n")
        result = self.run_checker()
        self.assertEqual(result.returncode, 1)
        self.assertIn("exemption needs a reason", result.stderr)

    def test_failing_unit_test_fails_the_gate(self) -> None:
        self.edit(SharedLibrary, lambda s: s.replace("assert_eq!(add_one(1), 2)", "assert_eq!(add_one(1), 3)"))
        self.assertNotEqual(self.run_checker().returncode, 0)

    def test_stale_exemption_path_fails(self) -> None:
        self.edit(ExemptList, lambda s: s + "rust/kernel/src/Gone.rs | removed file\n")
        result = self.run_checker()
        self.assertEqual(result.returncode, 1)
        self.assertIn("exempt path rust/kernel/src/Gone.rs does not exist", result.stderr)


if __name__ == "__main__":
    unittest.main()
