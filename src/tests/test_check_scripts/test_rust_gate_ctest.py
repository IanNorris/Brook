#!/usr/bin/env python3
"""Controls for scripts/rust_gate_ctest.sh, the gate's flake/regression rule (task #32).

A scratch CTest project holds a passing test, a flaky test (fails on its first
run only), a broken test (always fails) and a stress-labelled failure. The
script must rerun failures once, pass flakes with a FLAKY report, fail on a
test that fails twice, and keep each failing test's verbose output in the log
directory. Needs cmake and ctest; fails rather than skips without them.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

Script = Path(__file__).resolve().parents[3] / "scripts" / "rust_gate_ctest.sh"
RunId = "control"
Passed, Failed = 0, 1


class GateCtestControls(unittest.TestCase):
    def setUp(self) -> None:
        for tool in ("cmake", "ctest", "flock"):
            self.assertIsNotNone(shutil.which(tool), f"{tool} is required")
        self.directory = Path(tempfile.mkdtemp(prefix="brook-gate-ctest-"))
        source, self.build, self.logs = self.directory / "source", self.directory / "build", self.directory / "logs"
        source.mkdir()
        marker = self.directory / "flaky-ran-once"
        (source / "CMakeLists.txt").write_text(textwrap.dedent(f"""\
            cmake_minimum_required(VERSION 3.20)
            project(gate_ctest_control NONE)
            enable_testing()
            add_test(NAME passing COMMAND sh -c "exit 0")
            add_test(NAME flaky COMMAND sh -c "[ -e {marker} ] && exit 0; touch {marker}; echo flaky-first-output; exit 1")
            add_test(NAME broken COMMAND sh -c "echo broken-output; exit 1")
            add_test(NAME stress_only COMMAND sh -c "exit 1")
            set_tests_properties(stress_only PROPERTIES LABELS stress)
            """))
        subprocess.run(["cmake", "-S", str(source), "-B", str(self.build)], check=True, capture_output=True)

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    def run_gate(self, *selection: str) -> subprocess.CompletedProcess[str]:
        environment = {**os.environ, "GATE_BUILD_LOCK": str(self.directory / "build.lock"), "GATE_JOBS": "2"}
        return subprocess.run(["bash", str(Script), str(self.build), str(self.logs), RunId, *selection],
                              capture_output=True, text=True, env=environment)

    def log(self, name: str) -> str:
        return (self.logs / f"{RunId}.{name}").read_text()

    def test_regression_fails_and_flake_is_reported(self) -> None:
        result = self.run_gate("-LE", "stress")
        self.assertEqual(result.returncode, Failed, result.stdout + result.stderr)
        self.assertIn("FLAKY (failed once, passed on the rerun): flaky", result.stdout)
        self.assertIn("REGRESSION (failed twice): broken", result.stdout)
        self.assertEqual(self.log("flaky.txt").split(), ["flaky"])
        self.assertIn("flaky-first-output", self.log("test.flaky.first.log"))
        self.assertIn("broken-output", self.log("test.broken.first.log"))
        self.assertIn("broken-output", self.log("test.broken.rerun.log"))
        self.assertNotIn("passing", self.log("ctest-rerun.log"))  # only the failures are rerun

    def test_flake_alone_passes(self) -> None:
        result = self.run_gate("-LE", "stress", "-E", "broken")
        self.assertEqual(result.returncode, Passed, result.stdout + result.stderr)
        self.assertIn("FLAKY (failed once, passed on the rerun): flaky", result.stdout)

    def test_clean_run_passes_without_a_rerun(self) -> None:
        result = self.run_gate("-R", "passing")
        self.assertEqual(result.returncode, Passed, result.stdout + result.stderr)
        self.assertFalse((self.logs / f"{RunId}.ctest-rerun.log").exists())

    def test_missing_summary_fails(self) -> None:
        shutil.rmtree(self.build)
        self.build.mkdir()  # no CTestTestfile: ctest prints no summary
        self.assertEqual(self.run_gate().returncode, Failed)


if __name__ == "__main__":
    unittest.main()
