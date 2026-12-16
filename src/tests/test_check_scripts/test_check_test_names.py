#!/usr/bin/env python3
"""Controls for scripts/check_test_names.py, the gate's disappeared-test check (task #32).

Each case builds a scratch repository whose src/tests/host/CMakeLists.txt
registers a few tests. A base commit registers the tests, a second commit
drops one in some way, and the check must fail when the drop is silent and
pass only when a commit in the range declares it with a Removes-Test trailer. Needs git, cmake, ctest and ninja; it
fails rather than skips without them.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

Script = Path(__file__).resolve().parents[3] / "scripts" / "check_test_names.py"
Identity = {"GIT_AUTHOR_NAME": "Brook Agent", "GIT_COMMITTER_NAME": "Brook Agent",
            "GIT_AUTHOR_EMAIL": "noreply@brook.invalid", "GIT_COMMITTER_EMAIL": "noreply@brook.invalid"}
Passed, Failed = 0, 1
Header = "cmake_minimum_required(VERSION 3.20)\nproject(names_control NONE)\nenable_testing()\n"


def registration(name: str) -> str:
    return f'add_test(NAME {name} COMMAND sh -c "exit 0")\n'


BaseHostCMake = Header + registration("kept") + registration("dropped") + registration("dropped_sibling")


class CheckTestNamesControls(unittest.TestCase):
    def setUp(self) -> None:
        for tool in ("git", "cmake", "ctest", "ninja"):
            self.assertIsNotNone(shutil.which(tool), f"{tool} is required")
        self.directory = Path(tempfile.mkdtemp(prefix="brook-test-names-"))
        self.repository = self.directory / "repo"
        self.names = self.directory / "names"
        self.repository.mkdir()
        self.git("init", "-q", "-b", "main")
        self.base = self.commit(BaseHostCMake, "base")

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    def git(self, *arguments: str) -> str:
        result = subprocess.run(["git", "-C", str(self.repository), *arguments], capture_output=True, text=True,
                                env={**os.environ, **Identity})
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.strip()

    def commit(self, host_cmake: str, message: str) -> str:
        path = self.repository / "src/tests/host/CMakeLists.txt"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(host_cmake)
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", message)
        return self.git("rev-parse", "HEAD")

    def check(self, sha: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, "-B", str(Script), "--root", str(self.repository), "--base", self.base,
                               "--sha", sha, "--names-dir", str(self.names), "--selection", "-LE stress"], capture_output=True, text=True)

    def test_undeclared_silent_loss_fails(self) -> None:
        # The registration is still in the file but no longer reached, the way a build option loses a test.
        silent = BaseHostCMake.replace(registration("dropped"), "if(FALSE)\n" + registration("dropped") + "endif()\n")
        result = self.check(self.commit(silent, "reshuffle"))
        self.assertEqual(result.returncode, Failed, result.stdout)
        self.assertIn("MISSING: dropped", result.stdout)
        self.assertNotIn("MISSING: kept", result.stdout)

    def test_deleted_registration_line_without_a_trailer_fails(self) -> None:
        # Deleting the add_test line is not a declaration: the trailer is the only escape.
        result = self.check(self.commit(BaseHostCMake.replace(registration("dropped"), ""), "drop the test"))
        self.assertEqual(result.returncode, Failed, result.stdout)
        self.assertIn("MISSING: dropped", result.stdout)
        self.assertIn("deleting or relabelling the test alone is not enough", result.stdout)

    def test_declared_removal_passes(self) -> None:
        result = self.check(self.commit(BaseHostCMake.replace(registration("dropped"), ""),
                                        "cut over\n\nRemoves-Test: dropped"))
        self.assertEqual(result.returncode, Passed, result.stdout)
        self.assertIn("declared removal: dropped", result.stdout)

    def test_declaration_in_an_earlier_commit_of_the_range_counts(self) -> None:
        self.commit(BaseHostCMake, "announce\n\nRemoves-Test: dropped, dropped_sibling")
        edited = BaseHostCMake.replace(registration("dropped"), "").replace(registration("dropped_sibling"), "")
        result = self.check(self.commit(edited, "drop both"))
        self.assertEqual(result.returncode, Passed, result.stdout)

    def test_declaring_another_name_does_not_excuse(self) -> None:
        # A trailer for dropped_sibling must not excuse "dropped".
        edited = BaseHostCMake.replace(registration("dropped"), "")
        result = self.check(self.commit(edited, "drop\n\nRemoves-Test: dropped_sibling"))
        self.assertEqual(result.returncode, Failed, result.stdout)
        self.assertIn("MISSING: dropped\n", result.stdout)

    def test_added_test_passes_and_lists_are_cached_per_tree(self) -> None:
        sha = self.commit(BaseHostCMake + registration("new_one"), "add a test")
        result = self.check(sha)
        self.assertEqual(result.returncode, Passed, result.stdout)
        self.assertIn("1 added", result.stdout)
        tree = self.git("rev-parse", f"{sha}^{{tree}}")
        cached = list(self.names.glob(f"{tree}.*.test-names.txt"))  # <tree>.<selection digest>
        self.assertEqual(len(cached), 1, cached)
        self.assertIn("new_one", cached[0].read_text().split())

    def test_test_relabelled_stress_fails(self) -> None:
        # Still registered, but it leaves the gate's -LE stress run: as good as gone.
        relabelled = BaseHostCMake + "set_tests_properties(dropped PROPERTIES LABELS stress)\n"
        result = self.check(self.commit(relabelled, "move to stress"))
        self.assertEqual(result.returncode, Failed, result.stdout)
        self.assertIn("MISSING: dropped", result.stdout)

    def test_trailer_is_read_fresh_for_an_identical_tree(self) -> None:
        # Two commits with the same tree, one declaring the removal: the name-list cache must not reuse the verdict.
        edited = BaseHostCMake.replace(registration("dropped"), "")
        undeclared = self.commit(edited, "drop")
        self.assertEqual(self.check(undeclared).returncode, Failed)
        self.git("commit", "-q", "--amend", "-m", "drop\n\nRemoves-Test: dropped")
        declared = self.git("rev-parse", "HEAD")
        result = self.check(declared)
        self.assertEqual(result.returncode, Passed, result.stdout)

    def test_configure_failure_fails(self) -> None:
        result = self.check(self.commit(Header + "add_test(\n", "broken cmake"))
        self.assertEqual(result.returncode, Failed, result.stdout)
        self.assertIn("check_test_names: FAIL", result.stdout)


if __name__ == "__main__":
    unittest.main()
