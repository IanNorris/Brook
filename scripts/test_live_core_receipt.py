#!/usr/bin/env python3
import contextlib
import pathlib
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

from live_core_receipt import await_core_receipt

# The production capture helper can be tested without opening a transport.
with patch.dict(sys.modules, {"hardware": types.SimpleNamespace(Hardware=object),
                             "hardware_bulk_workflow": types.SimpleNamespace(BulkRun=object)}):
    import dell_proc_dump
import test_secret_mappings_qemu as qemu_fixture


def terminal(**overrides):
    return {"bytes": 4096, "threads": 2, "dropped_data_pages": 0, "excluded_secret_ranges": 2,
            "excluded_secret_pages": 2, "exe": "/nix/bin/sample", **overrides}


def status(state="complete", **overrides):
    return terminal(**{"ticket": 47, "pid": 12, "mode": "full", "state": state,
                       "incarnation": 59, "errno": 0, **overrides})


class ReceiptTest(unittest.TestCase):
    def observe(self, initial, replies, *, deadline=1):
        now = [0.0]
        queries = []

        def clock():
            return now[0]

        def sleep(delay):
            now[0] += delay

        def query(ticket, timeout):
            queries.append((ticket, timeout))
            return next(replies)

        return (await_core_receipt(initial, query, pid=12, mode="full", deadline=deadline,
                                   clock=clock, sleep=sleep), queries)

    def test_older_completion_returns_without_status(self):
        reply, queries = self.observe(terminal(), iter([]))
        self.assertEqual(reply, terminal())
        self.assertEqual(queries, [])

    def test_status_poll_keeps_ticket_and_receipt(self):
        expected = status(duration_ms=300)
        observed, queries = self.observe({"ticket": 47, "mode": "full"},
                                         iter([status("queued"), status("writing"), expected]))
        self.assertEqual(observed, expected)
        self.assertEqual([ticket for ticket, _ in queries], [47, 47, 47])
        self.assertLess(queries[-1][1], queries[0][1])

    def test_rejected_inconsistent_failed_and_timed_out(self):
        cases = [
            ({"error": "busy"}, [], "refused"),
            ({"ticket": True, "mode": "full"}, [], "invalid ticket"),
            ({"ticket": 47, "mode": "notes-only"}, [], "invalid ticket"),
            ({"ticket": 47, "mode": "full"}, [status(ticket=48)], "changed identity"),
            ({"ticket": 47, "mode": "full"}, [status("writing"), status(incarnation=60)], "changed identity"),
            ({"ticket": 47, "mode": "full"}, [status("failed", errno=5)], "without a complete"),
            ({"ticket": 47, "mode": "full"}, [status("canceled", errno=125)], "without a complete"),
            ({"ticket": 47, "mode": "full"}, [status("writing")] * 4, "unresolved"),
        ]
        for initial, replies, pattern in cases:
            with self.subTest(pattern=pattern), self.assertRaisesRegex(RuntimeError, pattern):
                self.observe(initial, iter(replies))

    def test_qemu_fixture_only_polls_status_after_one_submit(self):
        calls = []

        def request(port, command, deadline, timeout):
            calls.append((port, command))
            if len(calls) == 1:
                return {"ticket": 47, "mode": "full"}
            return status()

        with patch.object(qemu_fixture, "request_core_command", request):
            self.assertEqual(qemu_fixture.request_full_dump(1234, 12, float("inf")), status())
        self.assertEqual(calls, [(1234, "proc dump 12 /data/full.core --full"),
                                 (1234, "proc dump-status 47")])


class CaptureTest(unittest.TestCase):
    def run_mock(self, *, old=False, changed=False, ambiguous=False):
        calls = []
        boot = "boot-id"
        generation = "attach-generation"
        testcase = self

        class Bridge:
            def load_session(self, session):
                current_boot = "different" if changed and calls else boot
                return {"guest_boot_id": current_boot, "generation": generation}

            @contextlib.contextmanager
            def session_lock(self, session):
                yield self.load_session(session)

            def guest(self, guest, command, timeout):
                calls.append(command)
                if len(calls) == 1:
                    if ambiguous:
                        raise TimeoutError("request dispatched, reply unknown")
                    return terminal() if old else {"ticket": 47, "mode": "full"}
                testcase.assertEqual(command, "proc dump-status 47")
                return status()

        class Bulk:
            def __init__(self, bridge, root):
                self.root = root

            def execute(self, *args, **kwargs):
                calls.append("bulk")
                self.root.mkdir()
                out = self.root / "artifact.bin"
                out.write_bytes(b"A" * 4096)
                return {"artifact_path": str(out), "guest_boot_id": boot}

        with patch.object(dell_proc_dump, "BulkRun", Bulk), tempfile.TemporaryDirectory() as tmp:
            out = pathlib.Path(tmp) / "core.bin"
            def capture():
                return dell_proc_dump.capture(Bridge(), "session", 12, out, None, full=True)
            if changed or ambiguous:
                error = TimeoutError if ambiguous else RuntimeError
                with self.assertRaises(error):
                    capture()
                self.assertFalse(out.exists())
            else:
                result = capture()
                self.assertEqual(result["exe"], "/nix/bin/sample")
                self.assertEqual(out.stat().st_size, 4096)
                self.assertEqual(out.stat().st_mode & 0o777, 0o600)
        self.assertEqual(sum(command.startswith("proc dump ") for command in calls), 1)
        return calls[1:]

    def test_older_and_async_capture(self):
        self.assertEqual(self.run_mock(old=True), ["bulk"])
        self.assertEqual(self.run_mock(), ["proc dump-status 47", "bulk"])

    def test_changed_boot_and_ambiguous_dispatch(self):
        self.assertEqual(self.run_mock(changed=True), [])
        self.assertEqual(self.run_mock(ambiguous=True), [])


if __name__ == "__main__":
    unittest.main()
