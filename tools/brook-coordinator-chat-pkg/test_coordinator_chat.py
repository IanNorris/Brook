import json
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import Mock, patch
import urllib.error

from coordinator_chat import (
    ChatError, CoordinatorChat, DesktopSession, NoRedirect, Request, ROLE,
    DELIVERED, MARK_READ, ONLINE, READ, UNCERTAIN, endpoint, load_credentials, save_credentials,
)


REQUEST = "1234567890abcdef" * 2
LISTENER = {"online": True, "last_seen_at": "2026-12-03T00:00:00Z"}
RECEIPT = {
    "listener": LISTENER, "request_id": REQUEST, "message_id": "m000000321",
    "delivered_at": "2026-12-03T00:00:00Z", "read_at": None,
}


class CoordinatorChatTest(unittest.TestCase):
    def client(self, token=None):
        with patch("coordinator_chat.ssl.create_default_context") as trust, \
             patch("coordinator_chat.urllib.request.build_opener"):
            client = CoordinatorChat("https://mc.invalid:9150/", "/paired/ca", token)
            trust.assert_called_once_with(cafile="/paired/ca")
        return client

    @staticmethod
    def respond(client, result):
        stream = client.opener.open.return_value.__enter__.return_value
        stream.read.return_value = json.dumps(result).encode()

    def test_paired_send_and_check_receipt(self):
        client = self.client("scoped-token")
        self.respond(client, RECEIPT)
        self.assertEqual(client.send(REQUEST, "Hi"), RECEIPT)
        request = client.opener.open.call_args.args[0]
        self.assertEqual(request.full_url, "https://mc.invalid:9150/api/coordinator-chat")
        self.assertEqual(request.get_header("X-mc-device"), "scoped-token")
        self.assertEqual(json.loads(request.data), {"request_id": REQUEST, "text": "Hi"})
        self.assertNotIn("Authorization", request.headers)
        self.assertEqual(client.send(REQUEST, "Hi"), RECEIPT)
        self.assertEqual(client.opener.open.call_args.args[0].data, request.data)
        seen = {**RECEIPT, "read_at": "2026-12-03T00:00:01Z"}
        self.respond(client, seen)
        self.assertEqual(client.receipt(REQUEST), seen)
        self.assertEqual(client.opener.open.call_args.args[0].full_url,
                         "https://mc.invalid:9150/api/coordinator-chat?request_id=" + REQUEST)

    def test_robot_reads_only_the_paired_machine_route(self):
        client = self.client("scoped-token")
        feed = {"machine": "dell", "leases": {}, "commands": [], "recent": []}
        self.respond(client, feed)
        self.assertEqual(client.robot(), feed)
        self.assertEqual(client.opener.open.call_args.args[0].full_url,
                         "https://mc.invalid:9150/api/relay/robot")
        self.assertEqual(client.robot("dell"), feed)
        request = client.opener.open.call_args.args[0]
        self.assertEqual(request.full_url, "https://mc.invalid:9150/api/relay/robot/dell")
        self.assertEqual(request.get_header("X-mc-device"), "scoped-token")
        self.assertNotIn("Authorization", request.headers)
        with self.assertRaises(ChatError):
            client.robot("../../dell")
        with self.assertRaises(ChatError):
            client.robot("rtx")

    def test_thread_reads_and_marks_only_coordinator_history(self):
        client = self.client("scoped-token")
        reply = {"from": "coordinator", "at": "2026-12-03T00:00:00Z", "text": "Ready",
                 "read": False, "clipped": False, "id": "m000000321"}
        snapshot = {"messages": [reply], "unread": 1, "unread_through": "m000000321", "listener": LISTENER}
        self.respond(client, snapshot)
        self.assertEqual(client.thread(), snapshot)
        client.mark_thread_read("m000000321")
        request = client.opener.open.call_args.args[0]
        self.assertEqual(request.full_url, "https://mc.invalid:9150/api/coordinator-chat/thread")
        self.assertEqual(json.loads(request.data), {"shown": ["m000000321"]})
        with self.assertRaises(ChatError):
            client.mark_thread_read("../../invalid")
        self.respond(client, {**snapshot, "messages": [{**reply, "from": "another-agent"}]})
        with self.assertRaises(ChatError):
            client.thread()

    def test_session_joins_machine_activity_to_scoped_chat(self):
        client = Mock()
        client.robot.return_value = {
            "machine": "qemu", "commands": [{"agent": "a", "session_name": "Check boot", "op": "vm_doctor", "title": "Health check"}],
            "leases": {"rwx": {
                "holder": {"agent": "a", "display_name": "Fake agent", "session": "Check boot"},
                "queue": [{"agent": "b", "display_name": "Next", "session": "Game smoke"}],
            }},
            "recent": [{"display_name": "Fake agent", "op": "vm_info", "guest_outcome": "completed"}],
            "work": {"active": [{"name": "Reviewer", "task": "Check the release"}], "active_total": 3,
                     "ready": [{"title": "Capture a screenshot", "owner": "Tester"}], "ready_total": 1},
        }
        client.receipt.return_value = {"listener": LISTENER}
        client.thread.return_value = {"messages": [], "unread": 0, "unread_through": None, "listener": LISTENER}
        session = DesktopSession(lambda: client)
        idle = session.update(Request())
        self.assertEqual((idle.paired, idle.listener, idle.observed), (1, ONLINE, 1))
        self.assertEqual((idle.holders[0].agent, idle.holders[0].step), (b"Fake agent", b"Health check"))
        self.assertEqual((idle.queue_count, idle.queue[0].agent, idle.recent[0].status),
                         (1, b"Next", b"Completed"))
        self.assertEqual((idle.active_count, idle.active_total, idle.active[0].step),
                         (1, 3, b"Check the release"))
        self.assertEqual((idle.ready_count, idle.ready[0].agent, idle.ready[0].step),
                         (1, b"Tester", b"Capture a screenshot"))
        client.send.assert_not_called()

        mark = Request(action=1, kind=MARK_READ, argument=b"m000000321")
        self.assertEqual(session.update(mark).action, 1)
        session.update(mark)
        client.mark_thread_read.assert_called_once_with("m000000321")
        draft = Request(1, 0, REQUEST.encode(), b"Hello coordinator")
        client.send.side_effect = ChatError("Lost acknowledgement")
        self.assertEqual(session.update(draft).receipt, UNCERTAIN)
        client.receipt.side_effect = ChatError("No receipt yet")
        self.assertEqual(session.update(draft).receipt, UNCERTAIN)
        client.send.assert_called_once_with(REQUEST, "Hello coordinator")
        client.send.side_effect = None
        client.send.return_value = RECEIPT
        retry = Request(2, 0, REQUEST.encode(), b"Hello coordinator")
        self.assertEqual(session.update(retry).receipt, DELIVERED)
        self.assertEqual(client.send.call_count, 2)
        client.send.assert_called_with(REQUEST, "Hello coordinator")
        client.receipt.side_effect = None
        client.receipt.return_value = {**RECEIPT, "read_at": "2026-12-03T00:00:01Z"}
        self.assertEqual(session.update(retry).receipt, READ)
        client.robot.side_effect = ChatError("No broker feed")
        self.assertEqual(session.update(retry).observed, 0)  # Restore the local presence view.

    def test_pairing_requires_narrow_role(self):
        client = self.client()
        self.respond(client, {"role": "ordinary-browser", "token": "unused"})
        with self.assertRaises(ChatError):
            client.pair("pair-code", "desktop")
        self.respond(client, {"role": ROLE, "token": "desktop-token"})
        paired = client.pair("pair-code", "desktop")
        self.assertEqual(paired, {"role": ROLE, "origin": client.url, "ca": "/paired/ca",
                                  "token": "desktop-token"})
        request = client.opener.open.call_args.args[0]
        self.assertNotIn("X-mc-device", request.headers)
        self.assertEqual(json.loads(request.data), {"code": "pair-code", "name": "desktop"})

    def test_private_pairing_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / "brook" / "chat.json"
            data = {"token": "secret", "role": ROLE}
            save_credentials(path, data)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            self.assertEqual(load_credentials(path), data)
            link = root / "alias"
            link.symlink_to(path)
            with self.assertRaises(OSError):
                load_credentials(link)
            path.chmod(0o644)
            with self.assertRaises(ChatError):
                load_credentials(path)

    def test_reject_redirect_and_invalid_origins(self):
        self.assertIsNone(NoRedirect().redirect_request(Mock(), Mock(), 302, "", {},
                                                        "https://other.invalid/"))
        for address in ("http://mc.invalid", "https://mc.invalid/a", "https://token@mc.invalid"):
            with self.assertRaises(ChatError):
                endpoint(address)

    def test_failure_does_not_count_as_delivery(self):
        client = self.client("scoped-token")
        self.respond(client, {"listener": LISTENER, "message_id": "different"})
        with self.assertRaises(ChatError):
            client.send(REQUEST, "Hello")
        client.opener.open.side_effect = urllib.error.HTTPError("", 401, "revoked", {}, None)
        with self.assertRaisesRegex(ChatError, "refused"):
            client.receipt(REQUEST)
        with self.assertRaises(ChatError):
            client.send("a&thread=elsewhere", "Hello")


if __name__ == "__main__":
    unittest.main()
