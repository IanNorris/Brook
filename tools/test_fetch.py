"""Verify receipt retention and replay identity without contacting a guest."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from fetch import fetch_attempt, resume_producer
from hardware_bulk_workflow import BulkRun


class Bridge:
    def __init__(self):
        self.boot = "a" * 32
        self.calls = []

    def load_session(self, session):
        return {"guest_boot_id": self.boot}

    def guest_run(self, session, ident, **request):
        self.calls.append((session, ident, request))
        raise TimeoutError("challenge timed out")


class FetchTests(unittest.TestCase):
    def test_successive_attempts_keep_the_exact_failed_producer_requests(self):
        bridge = Bridge()

        def execute(run, session, key, action, guest_file):
            run.output.mkdir()
            run.save(state="prepared", session=session, guest_boot_id=bridge.boot,
                     guest_file=guest_file)
            try:
                run.stage_guest_file(session, bridge.boot, guest_file, "b" * 32)
            except TimeoutError:
                run.save(state="needs_inspection")

        with TemporaryDirectory() as directory, patch.object(BulkRun, "execute", execute):
            base = Path(directory)
            first = fetch_attempt(bridge, "s", "/data/test", base, "/test/python")
            second = fetch_attempt(bridge, "s", "/data/test", base)
            a, b = (Path(result["receipt_path"]) for result in (first, second))
            self.assertNotEqual(a.parent, b.parent)
            saved = a.read_bytes()
            self.assertEqual(json.loads(saved)["producer_request"]["argv"][0], "/test/python")
            with self.assertRaisesRegex(TimeoutError, "challenge"):
                resume_producer(bridge, "s", a)
            self.assertEqual(bridge.calls[0][:2], bridge.calls[-1][:2])
            self.assertEqual(bridge.calls[0][2]["argv"], bridge.calls[-1][2]["argv"])
            self.assertEqual(a.read_bytes(), saved)
            bridge.boot = "c" * 32
            with self.assertRaisesRegex(ValueError, "different guest boot"):
                resume_producer(bridge, "s", a)

    def test_error_before_transfer_keeps_a_local_receipt(self):
        with TemporaryDirectory() as directory, patch.object(
            BulkRun, "execute", side_effect=RuntimeError("probe failed")
        ):
            result = fetch_attempt(Bridge(), "s", "/data/test", Path(directory))
            self.assertEqual(result["state"], "not_dispatched")
            self.assertTrue(Path(result["receipt_path"]).is_file())


if __name__ == "__main__":
    unittest.main()
