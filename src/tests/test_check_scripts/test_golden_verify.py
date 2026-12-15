#!/usr/bin/env python3
"""Known-bad controls for `scripts/rust_golden.py verify`.

A scratch tree holds a copy of the script, the golden writer and a tiny
capture program whose output the test steers through environment variables.
It captures a golden, then expects: identical output verifies; one changed
record, a different record count and a different seed each fail with their own
message; a missing golden, a corrupt golden and a failing capture build fail
too. Run inside the dev shell (HOST_CXX).
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

Root = Path(__file__).resolve().parents[3]
Module = "control"
MismatchExit, UsageExit = 1, 2

CaptureSource = r'''
// golden-source: src/control_source.h
#include <cstdlib>
#include <string>
#include "GoldenWriter.h"
#include "control_source.h"
using namespace brook::golden;

static uint64_t Setting(const char* name, uint64_t fallback) {
    const char* value = std::getenv(name);
    return value ? std::stoull(value) : fallback;
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter writer(argv[1], Setting("CONTROL_SEED", 7));
    const uint64_t count = Setting("CONTROL_COUNT", 5);
    for (uint64_t i = 0; i < count; i++) {
        const uint32_t value = (i == Setting("CONTROL_CHANGED_RECORD", ~0ULL)) ? ControlValue + 1 : ControlValue;
        writer.Add(Record().U64(i).U32(value));
    }
    writer.WriteTo(argv[2]);
    return 0;
}
'''


class GoldenVerifyControl(unittest.TestCase):
    def setUp(self):
        if not os.environ.get("HOST_CXX"):
            raise AssertionError("HOST_CXX is required: run inside the dev shell")
        self.scratch = Path(tempfile.mkdtemp(prefix="brook-golden-control-"))
        self.addCleanup(shutil.rmtree, self.scratch, True)
        (self.scratch / "scripts").mkdir()
        shutil.copy2(Root / "scripts/rust_golden.py", self.scratch / "scripts")
        common = self.scratch / "src/tests/goldens/common"
        common.mkdir(parents=True)
        shutil.copy2(Root / "src/tests/goldens/common/GoldenWriter.h", common)
        capture = self.scratch / "src/tests/goldens/capture"
        capture.mkdir(parents=True)
        (capture / f"{Module}.cpp").write_text(CaptureSource)
        (self.scratch / "src").mkdir(exist_ok=True)
        (self.scratch / "src/control_source.h").write_text("constexpr unsigned ControlValue = 41;\n")
        self.golden = self.scratch / "src/tests/goldens/rust" / f"{Module}.bin"
        self.run_golden("capture")

    def run_golden(self, action, **environment):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CONTROL_")}
        env.update({k: str(v) for k, v in environment.items()})
        return subprocess.run([sys.executable, "-B", str(self.scratch / "scripts/rust_golden.py"), action, Module],
                              capture_output=True, text=True, env=env)

    def test_identical_capture_verifies(self):
        result = self.run_golden("verify")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("golden OK", result.stdout)

    def test_changed_record_is_reported_with_its_index(self):
        result = self.run_golden("verify", CONTROL_CHANGED_RECORD=3)
        self.assertEqual(result.returncode, MismatchExit)
        self.assertIn("first difference at record 3", result.stderr)

    def test_extra_record_is_a_count_difference(self):
        result = self.run_golden("verify", CONTROL_COUNT=6)
        self.assertEqual(result.returncode, MismatchExit)
        self.assertIn("record count differs: golden 5, fresh 6", result.stderr)

    def test_missing_record_is_a_count_difference(self):
        result = self.run_golden("verify", CONTROL_COUNT=4)
        self.assertEqual(result.returncode, MismatchExit)
        self.assertIn("record count differs: golden 5, fresh 4", result.stderr)

    def test_different_seed_is_reported(self):
        result = self.run_golden("verify", CONTROL_SEED=8)
        self.assertEqual(result.returncode, MismatchExit)
        self.assertIn("corpus seed differs", result.stderr)

    def test_missing_golden_fails(self):
        self.golden.unlink()
        result = self.run_golden("verify")
        self.assertEqual(result.returncode, UsageExit)
        self.assertIn("no golden file", result.stderr)

    def test_corrupt_golden_fails(self):
        self.golden.write_bytes(b"not a golden")
        result = self.run_golden("verify")
        self.assertEqual(result.returncode, UsageExit)
        self.assertIn("not a golden file", result.stderr)

    def test_truncated_golden_fails(self):
        data = self.golden.read_bytes()
        self.golden.write_bytes(data[:-3])
        result = self.run_golden("verify")
        self.assertEqual(result.returncode, UsageExit)
        self.assertIn("truncated", result.stderr)

    def test_capture_that_does_not_build_fails(self):
        (self.scratch / "src/control_source.h").write_text("this is not C++\n")
        result = self.run_golden("verify")
        self.assertEqual(result.returncode, UsageExit)
        self.assertIn("capture build failed", result.stderr)


if __name__ == "__main__":
    unittest.main()
