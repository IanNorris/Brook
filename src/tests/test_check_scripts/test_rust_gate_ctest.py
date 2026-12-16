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
        # intermittent: fails on its 1st and 4th runs, so it passes the rerun but not the solo confirmation.
        # The counter file counts every run, so the controls can see how many happened.
        self.intermittent_runs = self.directory / "intermittent-runs"
        intermittent = (f"n=$(( $(cat {self.intermittent_runs} 2>/dev/null || echo 0) + 1 )); "
                        f"echo $n > {self.intermittent_runs}; [ $n -ne 1 ] && [ $n -ne 4 ]")
        self.flaky_runs = self.directory / "flaky-runs"
        (source / "CMakeLists.txt").write_text(textwrap.dedent(f"""\
            cmake_minimum_required(VERSION 3.20)
            project(gate_ctest_control NONE)
            enable_testing()
            add_test(NAME passing COMMAND sh -c "exit 0")
            add_test(NAME flaky COMMAND sh -c "echo x >> {self.flaky_runs}; [ -e {marker} ] && exit 0; touch {marker}; echo flaky-first-output; exit 1")
            add_test(NAME intermittent COMMAND sh -c "{intermittent}")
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
        result = self.run_gate("-LE", "stress", "-E", "intermittent")
        self.assertEqual(result.returncode, Failed, result.stdout + result.stderr)
        self.assertIn("FLAKY (failed once, then passed a rerun and 5 solo runs): flaky", result.stdout)
        self.assertIn("broken", result.stdout.split("REGRESSION")[1])
        self.assertEqual(self.log("flaky.txt").split(), ["flaky"])
        self.assertIn("flaky-first-output", self.log("test.flaky.first.log"))
        self.assertIn("broken-output", self.log("test.broken.first.log"))
        self.assertIn("broken-output", self.log("test.broken.rerun.log"))
        rerun = self.log("ctest-rerun.log")
        self.assertNotIn("passing", rerun)  # only the failures are rerun
        # ...by name: --rerun-failed replays a filtered run's indices and would rerun "intermittent" here.
        self.assertNotIn("intermittent", rerun)
        self.assertIn("broken", rerun)

    def test_flake_alone_passes(self) -> None:
        result = self.run_gate("-LE", "stress", "-E", "broken|intermittent")
        self.assertEqual(result.returncode, Passed, result.stdout + result.stderr)
        self.assertIn("FLAKY (failed once, then passed a rerun and 5 solo runs): flaky", result.stdout)
        # One full run, one rerun, five solo confirmation runs.
        self.assertEqual(len(self.flaky_runs.read_text().split()), 7)
        self.assertIn("flaky", self.log("test.flaky.confirm.log"))

    def test_failure_in_a_solo_confirmation_run_is_a_regression(self) -> None:
        result = self.run_gate("-R", "intermittent")
        self.assertEqual(result.returncode, Failed, result.stdout + result.stderr)
        self.assertIn("intermittent passed its rerun but failed a solo confirmation run", result.stdout)
        self.assertIn("intermittent", result.stdout.split("REGRESSION")[1])
        self.assertEqual(self.log("flaky.txt").strip(), "")
        self.assertEqual(self.intermittent_runs.read_text().strip(), "4")  # until-fail stopped at the failure

    def test_clean_run_passes_without_a_rerun(self) -> None:
        result = self.run_gate("-R", "passing")
        self.assertEqual(result.returncode, Passed, result.stdout + result.stderr)
        self.assertFalse((self.logs / f"{RunId}.ctest-rerun.log").exists())

    def test_missing_summary_fails(self) -> None:
        shutil.rmtree(self.build)
        self.build.mkdir()  # no CTestTestfile: ctest prints no summary
        self.assertEqual(self.run_gate().returncode, Failed)


class StepCacheControls(unittest.TestCase):
    """gate_cache_step_pass (rust_gate_lib.sh): a host-tests pass with a FLAKY test is never cached."""

    def setUp(self) -> None:
        self.directory = Path(tempfile.mkdtemp(prefix="brook-gate-cache-"))
        self.cache = self.directory / "tree.txt"
        self.flaky_names = self.directory / "run.flaky.txt"

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    def record(self) -> None:
        library = Script.parent / "rust_gate_lib.sh"
        subprocess.run(["bash", "-c", f'SCRIPT_DIR="{Script.parent}"; source "{library}"; '
                        f'gate_cache_step_pass "{self.cache}" host-tests 33 "{self.flaky_names}"'], check=True)

    def test_flaky_outcome_writes_no_pass_line(self) -> None:
        self.flaky_names.write_text("test_sched_lock_owner\n")
        self.record()
        self.assertFalse(self.cache.exists())

    def test_clean_pass_writes_one_pass_line(self) -> None:
        self.flaky_names.write_text("")  # rust_gate_ctest.sh leaves it empty when nothing was flaky
        self.record()
        self.assertEqual([line.split()[:3] for line in self.cache.read_text().splitlines()],
                         [["PASS", "host-tests", "33s"]])


if __name__ == "__main__":
    unittest.main()
