#!/usr/bin/env python3
"""Regular-file controls for sample_logical_file_io."""

import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import sample_logical_file_io as io


BOOT = "31b7efcc-20e5-4f03-a801-e353033bf46b"


class SampleTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.proc = Path(self.temp.name)
        self.write("sys/kernel/random/boot_id", BOOT + "\n")
        self.write("ext2writeback", "ext2 counters\n")
        self.write("diskstats", "device counters\n")

    def write(self, name, text):
        path = self.proc / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def record(self, pid, group, total, ext2):
        self.write(f"{pid}/brook_file_io", f"version 1\ntgid {pid}\ngroup_incarnation {group}\n"
                   f"scope {io.SCOPE}\nlogical_file_bytes {total}\nlogical_ext2_bytes {ext2}\n")

    def test_sample_reports_only_matched_deltas_and_independent_backing(self):
        self.record(3, 21, 100, 40)
        self.record(4, 30, 8000, 2000)
        self.record(6, 57, 0, 0)
        self.record(7, 91, 35, 15)

        def next_sample(_):
            self.record(3, 21, 115, 49)
            self.record(4, 31, 16000, 8000)  # recycled TGID
            self.record(5, 56, 5000, 0)  # new
            self.record(6, 57, 0, 0)  # unchanged
            self.record(7, 91, 31, 14)  # reset or inconsistent
            self.write("diskstats", "later device counters\n")

        with patch.object(io.time, "sleep", side_effect=next_sample):
            result = io.sample(self.proc, set(), 1)
        self.assertEqual(result["boot_id"], BOOT)
        self.assertEqual(result["unpaired_or_inconsistent_groups"], 3)
        row, = result["logical_deltas"]
        self.assertEqual((row["tgid"], row["group_incarnation"]), (3, 21))
        self.assertEqual((row["logical_file_bytes"], row["logical_ext2_bytes"]), (15, 9))
        self.assertEqual(result["samples"][0]["backing"]["ext2writeback"]["text"], "ext2 counters\n")
        self.assertEqual(result["samples"][1]["backing"]["diskstats"]["text"], "later device counters\n")

    def test_changed_boot_refuses(self):
        self.record(3, 1, 0, 0)
        with patch.object(io.time, "sleep",
                          side_effect=lambda _: self.write("sys/kernel/random/boot_id", "1" * 32)):
            with self.assertRaisesRegex(ValueError, "boot identity changed"):
                io.sample(self.proc, {3}, 1)

    def test_missing_and_wrong_identity_refuse(self):
        self.record(3, 1, 0, 0)
        self.write("5/brook_file_io", (self.proc / "3/brook_file_io").read_text())
        with patch.object(io.time, "sleep"):
            with self.assertRaisesRegex(ValueError, "no readable logical I/O"):
                io.sample(self.proc, {5}, 1)

    def test_inconsistent_and_duplicate_rows_refuse(self):
        self.record(3, 1, 10, 11)
        bad = (self.proc / "3/brook_file_io").read_text()
        with self.assertRaises(ValueError):
            io.parse_task(bad, 3)
        with self.assertRaises(ValueError):
            io.parse_task(bad.replace(" 11", " 9") + "version 1\n", 3)


if __name__ == "__main__":
    unittest.main()
