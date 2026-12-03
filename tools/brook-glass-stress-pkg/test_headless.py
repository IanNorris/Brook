#!/usr/bin/env python3
"""Bounded Linux host regression for the real headless worker lifecycle."""

import fcntl
import json
import os
from pathlib import Path
import resource
import select
import signal
import subprocess
import sys
import tempfile
import time


def await_workers(pid):
    children = Path(f"/proc/{pid}/task/{pid}/children")
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        if pids := children.read_text().split():
            return [int(child) for child in pids]
        time.sleep(0.005)
    raise AssertionError("no worker processes started")


def check_wakes(report):
    assert report["measured_wakes"] > 0, report
    latency = report["wake_latency_us"]
    assert 0 <= latency["p50"] <= latency["p99"] <= latency["max"], report


def check_reaped(report):
    assert report["workers_started"] == report["workers_reaped"], report
    assert report["processes_started"] == report["processes_reaped"], report
    assert report["stop_ms"] < 250, report


def check_bands(report):
    bands = report["priority_bands"]
    assert [b["nice"] for b in bands[:5]] == [-10, -5, 0, 10, 19], bands
    assert sum(b["workers_started"] for b in bands) == report["workers_started"], bands
    assert sum(b["measured_wakes"] for b in bands) == report["measured_wakes"], bands
    assert 0 < report["fairness_index"] <= 1, report
    assert abs(sum(b["expected_share_percent"] for b in bands if b["policy"] == "normal") - 100) < .01
    if len(bands) == 6:
        assert bands[5]["policy"] == "idle" and bands[5]["expected_share_percent"] is None, bands
    for band in bands:
        assert sum(count for _, count in band["wake_histogram"]) == band["measured_wakes"], band
        if band["measured_wakes"]:
            assert 0 <= band["wake_p50_us"] <= band["wake_p99_us"] <= band["wake_max_us"], band


def address_space_limit():
    # Only the temporary subprocess and its children get the low limit.
    resource.setrlimit(resource.RLIMIT_AS, (6 * 1024 * 1024,) * 2)


def check_spawn_limits(command):
    args = command + ["--threads", "128", "--processes", "3", "--priority", "wide-spread",
                      "--duration", "1", "--cpu", "15", "--wakeups", "500"]
    result = subprocess.run(args, preexec_fn=address_space_limit, capture_output=True, text=True,
                            check=True, timeout=6)
    report = json.loads(result.stdout)
    assert report["reason"] == "duration" and report["spawn_cap_reached"], report
    assert 0 < report["workers_started"] < report["settings"]["threads"], report
    assert report["workers_unstarted"] == 128 - report["workers_started"], report
    assert any(f["kind"] == "thread" and f["errno"] in (11, 12) and f["count"]
               for f in report["spawn_failures"]), report
    check_wakes(report)
    check_bands(report)
    check_reaped(report)
    print("constrained address space", report["processes_started"], report["workers_started"],
          report["spawn_failures"], report["stop_ms"])

    if os.geteuid() != 0:
        def no_children():
            resource.setrlimit(resource.RLIMIT_NPROC, (0, 0))

        args = command + ["--threads", "6", "--processes", "3", "--duration", "1"]
        result = subprocess.run(args, preexec_fn=no_children, capture_output=True, text=True,
                                check=True, timeout=3)
        report = json.loads(result.stdout)
        assert report["reason"] == "spawn-cap" and report["workers_unstarted"] == 6, report
        assert report["spawn_failures"] == [{"kind": "process", "errno": 11, "count": 3}], report
        check_reaped(report)
        print("constrained process count", report["spawn_failures"])


def check_controlled_output(command, output, drain):
    args = command + ["--control", "--stream", "--preset", "storm", "--priority", "wide-spread",
                      "--duration", "8", "--json", str(output)]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as runner:
        assert fcntl.fcntl(runner.stdout, fcntl.F_SETPIPE_SZ, 4096) == 4096
        assert select.select([runner.stdout], [], [], 3)[0], "no running sample"
        if drain:
            runner.send_signal(signal.SIGTERM)
            time.sleep(.020)  # Keep the first record queued while terminal output begins.
            rows = [json.loads(line) for line in runner.stdout]
            assert runner.wait(timeout=2) == 0, runner.stderr.read()
            assert rows[0]["reason"] == "running" and rows[-1]["reason"] == "stopped", rows
            assert rows[-1]["priority_bands"][-1]["wake_histogram"], rows[-1]
        else:
            assert runner.wait(timeout=5) == 1
            assert "controller did not drain output" in runner.stderr.read()
        report = json.loads(output.read_text())
        assert report["reason"] == ("stopped" if drain else "output-backpressure"), report
        check_reaped(report)
        print("slow reader" if drain else "stopped reader", report["reason"], report["stop_ms"])


def main():
    executable = str(Path(sys.argv[1]).resolve())
    command = [executable, "--headless"]
    cpus = sorted(os.sched_getaffinity(0))[:2]
    os.sched_setaffinity(0, cpus)

    with tempfile.TemporaryDirectory(prefix="brook-glass-stress-") as workdir:
        output = Path(workdir) / "stats.json"
        for preset, load, multiplier in (("calm", 20, 1), ("busy", 55, 2), ("storm", 100, 4)):
            args = command + ["--preset", preset, "--duration", "2", "--json", str(output)]
            if preset == "calm":
                args.extend(["--memory-mib", "1"])
            result = subprocess.run(args, check=True, capture_output=True, text=True, timeout=6)
            assert not result.stdout
            report = json.loads(output.read_text())
            assert report["reason"] == "duration", report
            assert report["settings"]["cpu_percent"] == load, report
            assert report["settings"]["threads"] == len(cpus) * multiplier, report
            assert report["workers_started"] == len(cpus) * multiplier, report
            assert report["worker_errors"] == 0, report
            check_bands(report)
            assert report["elapsed_sec"] >= 1.99, report
            assert report["per_core_cpu_percent"], report
            assert report["context_switches_per_second"] > 0, report
            runnable = report["runnable"]
            assert isinstance(runnable, (int, float)) and runnable >= 0 and int(runnable) == runnable, report
            assert report["run_queue_depth"] is None, report
            assert report["tagged_io_blocked"] is None, report
            rain = report["rain_intensity"]
            assert rain is None or 0 <= rain <= 1, report
            if preset == "calm":
                assert report["memory_touched_bytes"] == 1024 * 1024, report
            check_wakes(report)
            check_reaped(report)
            print(preset, report["measured_wakes"], report["wake_latency_us"], report["stop_ms"])

        bad = subprocess.run(command + ["--duration", "1801"], capture_output=True, text=True)
        assert bad.returncode == 2 and "1800" in bad.stderr, bad
        check_spawn_limits(command)
        check_controlled_output(command, output, drain=True)
        check_controlled_output(command, output, drain=False)

        # A stopped run produces live data, then the terminal sample. Measure
        # all the way from the external signal through process exit.
        args = command + ["--preset", "storm", "--duration", "10", "--stream"]
        with subprocess.Popen(args, stdout=subprocess.PIPE, text=True) as process:
            try:
                first = json.loads(process.stdout.readline())
                assert first["reason"] == "running", first
                started = time.monotonic()
                process.send_signal(signal.SIGTERM)
                output_text, _ = process.communicate(timeout=3)
                stop_ms = (time.monotonic() - started) * 1000
                final = json.loads(output_text.splitlines()[-1])
                assert process.returncode == 0, final
                assert final["reason"] == "stopped" and final["worker_errors"] == 0, final
                assert stop_ms < 200, (stop_ms, final)
                check_reaped(final)
                print("stop signal to process exit", round(stop_ms, 1), "ms")
            finally:
                if process.poll() is None:
                    process.kill()

        # A killed child must surface in JSON and stop its peers.
        args = command + ["--preset", "busy", "--duration", "10"]
        with subprocess.Popen(args, stdout=subprocess.PIPE, text=True) as process:
            try:
                workers = await_workers(process.pid)
                os.kill(workers[0], signal.SIGKILL)
                output_text, _ = process.communicate(timeout=3)
                failure = json.loads(output_text)
                assert process.returncode == 1, failure
                assert failure["reason"] == "worker-error", failure
                assert failure["first_worker_error"] == {
                    "pid": workers[0], "exit_status": -1, "signal": signal.SIGKILL
                }, failure
                check_reaped(failure)
                assert all(not Path(f"/proc/{pid}").exists() for pid in workers), workers
                print("worker death reported and peers reaped")
            finally:
                if process.poll() is None:
                    process.kill()


if __name__ == "__main__":
    main()
