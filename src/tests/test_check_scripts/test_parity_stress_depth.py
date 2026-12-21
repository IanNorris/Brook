#!/usr/bin/env python3
"""Positive and negative controls for the live-parity stress-depth guard."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

Script = Path(__file__).resolve().parents[3] / "scripts" / "check_parity_stress_depth.py"


class StressDepthControls(unittest.TestCase):
    def run_fixture(self, scaling=True, stress_depth=1000000, missing_stress=False):
        with tempfile.TemporaryDirectory(prefix="brook-stress-depth-") as directory:
            root = Path(directory)
            fixed_or_scaling = 'int(os.environ["BROOK_PARITY_CASES"]) + 42' if scaling else "42"
            (root / "compare.py").write_text(
                f'import os\nprint(f"parity fixture: OK, {{{fixed_or_scaling}}} cases (cpp == rust)")\n')
            command = f'"{sys.executable}" "{root / "compare.py"}"'
            stress = "" if missing_stress else f"""
add_test(parity_fixture_stress {command})
set_tests_properties(parity_fixture_stress PROPERTIES LABELS "rust;parity;parity-scaling;stress"
    ENVIRONMENT "BROOK_PARITY_CASES={stress_depth}")
"""
            # These exact registered roles are not live C++/Rust comparisons.
            (root / "CTestTestfile.cmake").write_text(f"""
add_test(parity_fixture {command})
set_tests_properties(parity_fixture PROPERTIES LABELS "rust;parity;parity-scaling")
{stress}
add_test(parity_old_golden {command})
set_tests_properties(parity_old_golden PROPERTIES LABELS "rust;parity;golden")
add_test(parity_control_example {command})
set_tests_properties(parity_control_example PROPERTIES LABELS "rust;parity")
""")
            return subprocess.run([sys.executable, "-B", str(Script), str(root)],
                                  text=True, capture_output=True, timeout=30)

    def test_scaling_pair(self):
        result = self.run_fixture()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("observed counts 47->49", result.stdout)
        self.assertIn("1/1 live pairs passed", result.stdout)

    def test_fixed_count_fails(self):
        result = self.run_fixture(scaling=False)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("observed counts 42->42 did not increase", result.stdout)

    def test_same_depth_fails(self):
        result = self.run_fixture(stress_depth=20000)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("stress registration does not request a higher depth", result.stdout)

    def test_missing_stress_fails(self):
        result = self.run_fixture(missing_stress=True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("parity_fixture_stress", result.stdout)


if __name__ == "__main__":
    unittest.main()
