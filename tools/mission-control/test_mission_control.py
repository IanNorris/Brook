#!/usr/bin/env python3
"""API tests for Brook Mission Control. Run: python3 test_mission_control.py"""

import base64
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class WsTestClient:
    """Minimal blocking WebSocket client (masked text frames)."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            head += self.sock.recv(1)
        assert head.startswith(b"HTTP/1.1 101"), head
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        assert b"Sec-WebSocket-Accept: " + accept in head, head  # browsers reject a wrong accept

    def _read(self, n):
        out = b""
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise ConnectionError("closed")
            out += chunk
        return out

    def recv(self):
        while True:
            b1, b2 = self._read(2)
            n = b2 & 0x7F
            if n == 126:
                (n,) = struct.unpack("!H", self._read(2))
            elif n == 127:
                (n,) = struct.unpack("!Q", self._read(8))
            data = self._read(n)
            if b1 & 0x0F == 0x1:
                return json.loads(data)

    def close(self):
        mask = os.urandom(4)
        self.sock.sendall(bytes([0x88, 0x80]) + mask)
        self.sock.close()


class MissionControlTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        seed = self.dir / "seed" / "data" / "mc" / "machines"
        seed.mkdir(parents=True)
        (seed / "rtx.json").write_text(json.dumps({"name": "RTX desktop", "state": "up", "updated": "2026-01-01T00:00:00Z"}))
        (seed / ".rtx.json,by-others").write_text("{}")
        self.port = free_port()
        self.start()
        self.token = (self.dir / "token").read_text().strip()

    def tearDown(self):
        self.stop()
        self.tmp.cleanup()

    def start(self):
        self.proc = subprocess.Popen(
            [sys.executable, str(HERE / "server.py"), "--bind", "127.0.0.1", "--port", str(self.port),
             "--state", str(self.dir / "state.json"), "--token", str(self.dir / "token"), "--seed", str(self.dir / "seed")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for _ in range(100):
            try:
                self.req("GET", "/healthz", auth=False)
                return
            except (urllib.error.URLError, ConnectionError):
                time.sleep(0.05)
        self.fail("server did not start: " + self.proc.stdout.read())

    def stop(self):
        self.proc.terminate()
        self.proc.wait(5)
        self.proc.stdout.close()

    def req(self, method, path, body=None, auth=True, token=None):
        data = None if body is None else json.dumps(body).encode()
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if auth:
            r.add_header("Authorization", "Bearer " + (token or self.token))
        with urllib.request.urlopen(r, timeout=5) as resp:
            ctype = resp.headers.get("Content-Type", "")
            raw = resp.read()
            return json.loads(raw) if "json" in ctype else raw

    def status_of(self, *a, **kw):
        try:
            self.req(*a, **kw)
            return 200
        except urllib.error.HTTPError as e:
            return e.code

    def test_token_file_and_seed(self):
        self.assertEqual(os.stat(self.dir / "token").st_mode & 0o777, 0o600)
        st = self.req("GET", "/api/state", auth=False)
        self.assertEqual(st["machines"]["rtx"]["updated"], "2026-01-01T00:00:00Z")
        self.assertEqual(list(st["machines"]), ["rtx"])  # dotfile metadata ignored
        self.assertIn(b"Brook Mission Control", self.req("GET", "/", auth=False))

    def test_writes_need_token(self):
        body = {"name": "x"}
        self.assertEqual(self.status_of("PUT", "/api/agents/a1", body, auth=False), 401)
        self.assertEqual(self.status_of("PUT", "/api/agents/a1", body, token="wrong-token-wrong"), 401)
        self.assertEqual(self.status_of("POST", "/api/events", {"who": "x", "text": "y"}, auth=False), 401)
        self.assertEqual(self.status_of("DELETE", "/api/machines/rtx", auth=False), 401)
        self.assertEqual(self.status_of("POST", "/api/import", {}, auth=False), 401)
        self.assertEqual(self.status_of("PUT", "/api/agents/a1", body), 200)
        self.assertEqual(self.status_of("PUT", "/api/nope/a1", body), 404)
        self.assertEqual(self.status_of("PUT", "/api/agents/bad%20id", body), 400)

    def test_merge_replace_delete(self):
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "running", "progress": 10, "updated": "old"})
        row = self.req("GET", "/api/agents/a1", auth=False)
        self.assertNotEqual(row["updated"], "old")  # server stamps updated
        self.req("PATCH", "/api/agents/a1", {"progress": 40, "detail": "step 2"})
        row = self.req("GET", "/api/agents/a1", auth=False)
        self.assertEqual((row["name"], row["status"], row["progress"], row["detail"]), ("A", "running", 40, "step 2"))
        self.req("PATCH", "/api/agents/a1", {"detail": None})
        self.assertNotIn("detail", self.req("GET", "/api/agents/a1", auth=False))
        self.req("PUT", "/api/agents/a1", {"name": "B"})
        row = self.req("GET", "/api/agents/a1", auth=False)
        self.assertEqual(set(row), {"name", "updated"})
        # tasks are not stamped
        self.req("PUT", "/api/tasks/t1", {"title": "T", "status": "queued"})
        self.assertNotIn("updated", self.req("GET", "/api/tasks/t1", auth=False))
        self.req("DELETE", "/api/agents/a1")
        self.assertEqual(self.status_of("GET", "/api/agents/a1", auth=False), 404)

    def test_events_stamped_and_capped(self):
        r = self.req("POST", "/api/events", {"who": "Desktop agent", "text": "hello"})
        self.assertIn("desktop-agent", r["id"])
        self.assertTrue(r["row"]["at"].endswith("Z"))
        rows = {f"e{i:04d}": {"at": f"2026-01-01T00:{i // 60:02d}:{i % 60:02d}Z", "who": "w", "text": str(i)} for i in range(600)}
        self.req("POST", "/api/import", {"events": rows})
        ev = self.req("GET", "/api/events", auth=False)
        self.assertEqual(len(ev), 500)
        self.assertIn(r["id"], ev)  # newest kept, oldest dropped
        self.assertNotIn("e0000", ev)

    def test_websocket_deltas_to_two_clients(self):
        c1, c2 = WsTestClient(self.port), WsTestClient(self.port)
        try:
            for c in (c1, c2):
                first = c.recv()
                self.assertEqual(first["type"], "state")
                self.assertIn("rtx", first["state"]["machines"])
            self.req("PATCH", "/api/machines/rtx", {"state": "busy"})
            for c in (c1, c2):
                m = c.recv()
                self.assertEqual((m["type"], m["collection"], m["id"], m["row"]["state"]), ("put", "machines", "rtx", "busy"))
                self.assertEqual(m["row"]["name"], "RTX desktop")  # full merged row
            self.req("DELETE", "/api/machines/rtx")
            for c in (c1, c2):
                m = c.recv()
                self.assertEqual((m["type"], m["collection"], m["id"]), ("delete", "machines", "rtx"))
            c1.close()
            self.req("POST", "/api/events", {"who": "t", "text": "after close"})  # dead client must not break others
            m = c2.recv()
            self.assertEqual((m["type"], m["row"]["text"]), ("put", "after close"))
        finally:
            c2.close()

    def test_persistence_across_restart(self):
        self.req("PUT", "/api/tasks/t1", {"title": "Persist me", "status": "ready"})
        self.req("POST", "/api/events", {"who": "t", "text": "kept"})
        self.req("DELETE", "/api/machines/rtx")
        self.stop()
        self.assertFalse(list(self.dir.glob(".state-*.tmp")))
        self.start()
        st = self.req("GET", "/api/state", auth=False)
        self.assertEqual(st["tasks"]["t1"]["title"], "Persist me")
        self.assertEqual([e["text"] for e in st["events"].values()], ["kept"])
        self.assertEqual(st["machines"], {})  # seed is not re-imported once state exists
        self.assertEqual((self.dir / "token").read_text().strip(), self.token)


if __name__ == "__main__":
    unittest.main(verbosity=2)
