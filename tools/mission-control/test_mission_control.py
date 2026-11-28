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
             "--state", str(self.dir / "state.json"), "--token", str(self.dir / "token"), "--seed", str(self.dir / "seed"), "--media", str(self.dir / "media")],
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

    # ---- screenshots
    def png(self, w=3, h=2, pad=0):
        import zlib

        def chunk(k, d):
            c = struct.pack(">I", len(d)) + k + d
            return c + struct.pack(">I", zlib.crc32(k + d) & 0xFFFFFFFF)
        raw = b"".join(b"\x00" + b"\x80\x40\xc0" * w for _ in range(h))
        return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"") + b"\0" * pad)

    def upload(self, data, query="", auth=True, token=None):
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/media" + query, data=data, method="POST")
        if auth:
            r.add_header("Authorization", "Bearer " + (token or self.token))
        try:
            with urllib.request.urlopen(r, timeout=10) as resp:
                return resp.status, json.loads(resp.read())
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def test_media_upload_and_get(self):
        img = self.png()
        self.assertEqual(self.upload(img, auth=False)[0], 401)
        self.assertEqual(self.upload(img, token="wrong-token-wrong")[0], 401)
        st, res = self.upload(img, "?task=t1&agent=a1&caption=Hello%20%26%20bye")
        self.assertEqual(st, 201)
        row = res["row"]
        self.assertEqual((row["task"], row["agent"], row["caption"], row["w"], row["h"]), ("t1", "a1", "Hello & bye", 3, 2))
        self.assertTrue(row["file"].endswith(".png"))
        self.assertEqual((self.dir / "media" / row["file"]).read_bytes(), img)
        self.assertFalse(list((self.dir / "media").glob(".up-*")))
        r = urllib.request.urlopen(f"http://127.0.0.1:{self.port}/media/{res['id']}", timeout=5)  # open read
        self.assertEqual(r.read(), img)
        self.assertEqual(r.headers["Content-Type"], "image/png")
        self.assertIn("immutable", r.headers["Cache-Control"])
        self.assertEqual(r.headers["X-Content-Type-Options"], "nosniff")
        self.assertEqual(self.status_of("GET", "/media/nope", auth=False), 404)
        self.assertEqual(self.status_of("GET", "/media/..%2Fstate.json", auth=False), 404)
        self.assertIn(res["id"], self.req("GET", "/api/shots", auth=False))
        # header fields work too; bad task id rejected
        r2 = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/media", data=img, method="POST",
                                    headers={"Authorization": "Bearer " + self.token, "X-MC-Caption": "via%20header"})
        self.assertEqual(json.loads(urllib.request.urlopen(r2).read())["row"]["caption"], "via header")
        self.assertEqual(self.upload(img, "?task=bad%20id")[0], 400)
        # events may reference a shot
        ev = self.req("POST", "/api/events", {"who": "a1", "text": "x", "shot": res["id"]})
        self.assertEqual(ev["row"]["shot"], res["id"])
        self.assertEqual(self.status_of("POST", "/api/events", {"who": "a", "text": "x", "shot": "bad id"}), 400)
        # plain DELETE archives; ?purge=1 really deletes
        self.req("DELETE", f"/api/shots/{res['id']}")
        self.assertFalse((self.dir / "media" / row["file"]).exists())
        self.assertEqual(self.status_of("GET", f"/media/{res['id']}", auth=False), 404)
        self.assertEqual(self.req("GET", f"/archive/{res['row']['at'][:7]}/{row['file']}", auth=False), img)
        st, r3 = self.upload(img)
        self.req("DELETE", f"/api/shots/{r3['id']}?purge=1")
        self.assertFalse(list((self.dir / "media" / "archive").glob(f"*/{r3['row']['file']}")))

    def test_media_rejects_bad_images_and_size(self):
        self.assertEqual(self.upload(b"GIF89a....")[0], 415)
        self.assertEqual(self.upload(b"<html>not an image</html>")[0], 415)
        self.assertEqual(self.upload(b"")[0], 400)
        self.assertEqual(self.upload(b"RIFF\0\0\0\0WAVEfmt ")[0], 415)
        jpeg = b"\xff\xd8\xff\xc0\x00\x0b\x08\x00\x10\x00\x20\x01\x01\x11\x00" + b"\xff\xd9"
        st, res = self.upload(jpeg)
        self.assertEqual((st, res["row"]["w"], res["row"]["h"]), (201, 32, 16))
        webp = b"RIFF\x1a\0\0\0WEBPVP8X\x0a\0\0\0\0\0\0\0\x63\0\0\x31\0\0"
        st, res = self.upload(webp)
        self.assertEqual((st, res["row"]["w"], res["row"]["h"], res["row"]["file"][-5:]), (201, 100, 50, ".webp"))
        # over the cap: refused with a proper status, nothing stored
        before = len(self.req("GET", "/api/shots", auth=False))
        st, res = self.upload(self.png(pad=8 * 1024 * 1024))
        self.assertEqual(st, 413)
        self.assertEqual(len(self.req("GET", "/api/shots", auth=False)), before)
        self.assertEqual(self.upload(self.png(pad=8 * 1024 * 1024 - 100))[0], 201)  # just under is fine

    def test_shots_retention_and_ws_delivery(self):
        c = WsTestClient(self.port)
        try:
            self.assertEqual(c.recv()["type"], "state")
            st, res = self.upload(self.png(), "?task=t1&caption=first")
            m = c.recv()
            self.assertEqual((m["type"], m["collection"], m["id"], m["row"]["caption"]), ("put", "shots", res["id"], "first"))
            self.req("DELETE", f"/api/shots/{res['id']}?purge=1")
            self.assertEqual(c.recv()["type"], "delete")
        finally:
            c.close()
        # seed 300 old rows plus files via import, then one upload evicts the oldest
        media = self.dir / "media"
        rows = {}
        for i in range(300):
            name = f"old{i:04d}.png"
            (media / name).write_bytes(self.png())
            rows[f"old{i:04d}"] = {"at": f"2026-01-01T00:{i // 60:02d}:{i % 60:02d}Z", "caption": str(i), "file": name}
        self.req("POST", "/api/import", {"shots": rows})
        c = WsTestClient(self.port)
        try:
            c.recv()
            st, res = self.upload(self.png())
            got = [c.recv(), c.recv()]
            self.assertEqual([(m["type"], m["id"]) for m in got], [("put", res["id"]), ("delete", "old0000")])
        finally:
            c.close()
        shots = self.req("GET", "/api/shots", auth=False)
        self.assertEqual(len(shots), 300)
        self.assertNotIn("old0000", shots)
        self.assertFalse((media / "old0000.png").exists())  # moved, not deleted
        self.assertEqual((media / "archive" / "2026-01" / "old0000.png").read_bytes(), self.png())
        self.assertTrue((media / "old0001.png").exists())
        index = [json.loads(l) for l in (media / "archive.jsonl").read_text().splitlines()]
        self.assertEqual([(r["id"], r["month"], r["caption"]) for r in index], [("old0000", "2026-01", "0")])
        self.assertIn(b"2026-01", self.req("GET", "/archive", auth=False))
        self.assertIn(b"old0000.png", self.req("GET", "/archive?month=2026-01", auth=False))
        self.assertEqual(self.status_of("GET", "/archive/2026-01/..%2Ftoken", auth=False), 404)
        self.stop()
        self.start()
        self.assertEqual(len(self.req("GET", "/api/shots", auth=False)), 300)

    # ---- summoning Ian
    def test_ack_needs_no_token_and_is_validated(self):
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "needs-ian", "detail": "Switch the KVM"})
        body = {"collection": "agents", "id": "a1", "detail": "Switch the KVM"}
        r = self.req("POST", "/api/ack", body, auth=False)
        self.assertEqual((r["id"], r["row"]["collection"], r["row"]["id"]), ("agents:a1", "agents", "a1"))
        self.assertTrue(r["row"]["at"].endswith("Z"))
        self.assertEqual(self.req("GET", "/api/acks/agents:a1", auth=False)["detail"], "Switch the KVM")
        self.assertIn("agents:a1", self.req("GET", "/api/state", auth=False)["acks"])
        self.assertEqual(self.status_of("POST", "/api/ack", {"collection": "agents", "id": "nope"}, auth=False), 404)
        self.assertEqual(self.status_of("POST", "/api/ack", {"collection": "events", "id": "x"}, auth=False), 400)
        self.assertEqual(self.status_of("POST", "/api/ack", {"collection": "agents", "id": "bad id"}, auth=False), 400)
        # other writes to acks still need the token
        self.assertEqual(self.status_of("PUT", "/api/acks/x", {"id": "x"}, auth=False), 401)

    def test_summon_needs_token_and_acks_over_websocket(self):
        self.assertEqual(self.status_of("POST", "/api/summon", {"message": "hi"}, auth=False), 401)
        self.assertEqual(self.status_of("POST", "/api/summon", {"message": " "}), 400)
        ws = WsTestClient(self.port)
        try:
            self.assertEqual(ws.recv()["type"], "state")
            r = self.req("POST", "/api/summon", {"who": "Desktop agent", "message": "Switch the KVM"})
            sid = r["id"]
            m = ws.recv()
            self.assertEqual((m["type"], m["collection"], m["id"], m["row"]["message"]), ("put", "summons", sid, "Switch the KVM"))
            self.req("POST", "/api/ack", {"collection": "summons", "id": sid}, auth=False)
            m = ws.recv()
            self.assertEqual((m["type"], m["collection"], m["id"]), ("put", "acks", f"summons:{sid}"))
            self.assertEqual((m["row"]["collection"], m["row"]["id"]), ("summons", sid))
        finally:
            ws.close()

    def mc(self, *args, timeout=15):
        env = dict(os.environ, MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN=self.token)
        return subprocess.Popen([sys.executable, str(HERE / "mc"), *args], env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_mc_wait_ack_returns_on_ack(self):
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "needs-ian", "detail": "d"})
        p = self.mc("wait-ack", "agents", "a1", "--timeout", "10", "--interval", "0.2")
        time.sleep(0.8)
        self.assertIsNone(p.poll())  # still blocked
        self.req("POST", "/api/ack", {"collection": "agents", "id": "a1", "detail": "d"}, auth=False)
        out, err = p.communicate(timeout=10)
        self.assertEqual(p.returncode, 0, err)
        self.assertEqual(json.loads(out)["id"], "a1")
        # a later ack releases a fresh wait; timeout exits non-zero
        p = self.mc("wait-ack", "agents", "a1", "--timeout", "0.6", "--interval", "0.2")
        p.communicate(timeout=10)
        self.assertEqual(p.returncode, 1)
        self.assertIn("agents:a1", json.loads(self.mc("acks").communicate(timeout=10)[0]))

    def test_mc_summon_wait(self):
        p = self.mc("summon", "--who", "t", "--wait", "--timeout", "10", "--interval", "0.2", "Please", "look")
        sid = p.stdout.readline().strip()
        self.assertEqual(self.req("GET", f"/api/summons/{sid}", auth=False)["message"], "Please look")
        self.req("POST", "/api/ack", {"collection": "summons", "id": sid}, auth=False)
        out, err = p.communicate(timeout=10)
        self.assertEqual(p.returncode, 0, err)
        self.assertEqual(json.loads(out)["id"], sid)

    def test_acks_and_summons_are_capped(self):
        rows = {f"s{i:04d}": {"at": f"2026-01-01T00:{i // 60:02d}:{i % 60:02d}Z", "who": "w", "message": str(i)} for i in range(100)}
        self.req("POST", "/api/import", {"summons": rows})
        self.req("POST", "/api/summon", {"message": "newest"})
        sm = self.req("GET", "/api/summons", auth=False)
        self.assertEqual(len(sm), 100)
        self.assertNotIn("s0000", sm)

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
