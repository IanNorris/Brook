import unittest

from bridge_relay import RelayAgent, RelayLeases


class RelayLeasesTest(unittest.TestCase):
    def setUp(self):
        self.time = 0
        self.leases = RelayLeases(["rtx"], lambda: self.time)
        self.trial = RelayAgent("trial", "Trial", 1)
        self.background = RelayAgent("background", "Background", 0)
        self.coordinator = RelayAgent("coordinator", "Coordinator", 2)

    def request(self, agent, cls="rwx"):
        return self.leases.request("rtx", cls, agent, "fixture")

    def holder(self, cls="rwx"):
        return self.leases.snapshot()["rtx"][cls]["holder"]["agent"]

    def test_classes_own_separate_slots_and_ids_cannot_cross(self):
        write = self.request(self.trial)
        read = self.request(self.background, "ro")
        self.assertEqual(self.holder(), "trial")
        self.assertEqual(self.holder("ro"), "background")
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "ro", self.trial, write.id)
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "ro", self.coordinator, read.id)
        self.assertNotIn(read.id, str(self.leases.snapshot()))

    def test_release_drains_streams_then_prefers_priority(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.request(self.coordinator)
        self.leases.release("rtx", "rwx", self.trial, first.id)
        self.assertEqual(self.holder(), "trial")
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.leases.end("rtx", "rwx", first)
        self.assertEqual(self.holder(), "coordinator")

    def test_aging_and_idle_expiry(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.time = 1800
        self.request(self.coordinator)
        self.leases.end("rtx", "rwx", first)
        self.time += 601
        self.assertEqual(self.holder(), "background")

    def test_hard_expiration_fences_admission_until_stream_retires(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.time = 4 * 3600
        with self.assertRaises(PermissionError):
            self.leases.renew("rtx", "rwx", self.trial, first.id)
        self.assertTrue(self.leases.snapshot()["rtx"]["rwx"]["holder"]["retiring"])
        self.leases.end("rtx", "rwx", first)
        self.assertEqual(self.holder(), "background")

    def test_requests_deduplicate_and_queue_can_be_cancelled(self):
        first = self.request(self.trial)
        waiting = self.request(self.background)
        self.assertIs(waiting, self.request(self.background))
        self.leases.release("rtx", "rwx", self.background, waiting.id)
        self.leases.release("rtx", "rwx", self.trial, first.id)
        slot = self.leases.snapshot()["rtx"]["rwx"]
        self.assertIsNone(slot["holder"])
        self.assertEqual(slot["queue"], [])


if __name__ == "__main__":
    unittest.main()
