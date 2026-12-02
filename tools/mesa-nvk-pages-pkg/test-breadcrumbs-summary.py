#!/usr/bin/env python3
"""Exercise scoped timings, skipped CBs and the positional Windows join."""
import csv
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    analyzer = Path(__file__).with_name("nvk-breadcrumbs-summary.py")
    with tempfile.TemporaryDirectory() as temp:
        trace = Path(temp) / "trace"
        windows = Path(temp) / "windows"
        base = dict(q="0.0", f=8, sub=40, fmt=2)
        records = [
            dict(base, cb=44, s_cb=0, t0=100000, t1=131000, ev=[
                ["bar", 1, 3, 5, "host", 2],
                ["wev", 2, 9, 2, "host", 3],
                ["rp", 1, 2, 20, "3d", 5, 1],
                ["disp", 1, 22, 3, "cs", 8, 7],
            ]),
            dict(base, cb=45, s_cb=1, t0=134000, t1=145000, ev=[]),
            dict(base, cb=47, s_cb=3, t0=145000, t1=155000, ev=[]),
        ]
        trace.write_text("\n".join(map(json.dumps, records)))
        windows.write_text("cb start ms %frm draws disp rps\n"
                           "2 0.0 0.010 0.2 0 0 1\n"
                           "3 0.0 0.020 0.3 0 0 0\n")
        report = subprocess.check_output(
            [sys.executable, analyzer, trace, "--windows", windows], text=True)
    cb, rp, next_cb, skipped_cb = csv.DictReader(io.StringIO(report), delimiter="\t")
    assert cb["gpu_us"] == "31.000" and cb["unattributed_us"] == "8.000", cb
    assert cb["win_cb"] == "2" and cb["brook/win"] == "3.100", cb
    assert rp["api_ops"] == "1-5" and rp["drain_us"] == "5.000", rp
    assert rp["event_wait_us"] == "2.000" and rp["unattributed_us"] == "13.000", rp
    assert next_cb["prev_cb_gap_us"] == "3.000", next_cb
    assert skipped_cb["prev_cb_gap_us"] == "-" and skipped_cb["win_us"] == "-", skipped_cb
    print("GPU_BREADCRUMBS_SUMMARY_PASS")


if __name__ == "__main__":
    main()
