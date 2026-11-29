#!/usr/bin/env python3
"""API tests for Brook Mission Control. Run: python3 test_mission_control.py"""

import asyncio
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


class WsRefused(Exception):
    def __init__(self, status):
        super().__init__(status)
        self.status = status


class WsTestClient:
    """Minimal blocking WebSocket client (masked text frames)."""

    def __init__(self, port, token=None, cookie=None, device=None, extra=""):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        auth = ""
        if token:
            auth += f"Authorization: Bearer {token}\r\n"
        if cookie:
            auth += f"Cookie: mc_device={cookie}\r\n"
        if device:
            auth += f"X-MC-Device: {device}\r\n"
        self.sock.sendall((f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n{auth}{extra}"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            head += self.sock.recv(1)
        self.status = int(head.split(b" ", 2)[1])
        if self.status != 101:
            self.sock.close()
            raise WsRefused(self.status)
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
        st = self.req("GET", "/api/state")
        self.assertEqual(st["machines"]["rtx"]["updated"], "2026-01-01T00:00:00Z")
        self.assertEqual(list(st["machines"]), ["rtx"])  # dotfile metadata ignored
        self.assertIn(b"Brook Mission Control", self.req("GET", "/"))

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
        row = self.req("GET", "/api/agents/a1")
        self.assertNotEqual(row["updated"], "old")  # server stamps updated
        self.req("PATCH", "/api/agents/a1", {"progress": 40, "detail": "step 2"})
        row = self.req("GET", "/api/agents/a1")
        self.assertEqual((row["name"], row["status"], row["progress"], row["detail"]), ("A", "running", 40, "step 2"))
        self.req("PATCH", "/api/agents/a1", {"detail": None})
        self.assertNotIn("detail", self.req("GET", "/api/agents/a1"))
        self.req("PUT", "/api/agents/a1", {"name": "B"})
        row = self.req("GET", "/api/agents/a1")
        self.assertEqual(set(row), {"name", "updated"})
        # tasks are not stamped
        self.req("PUT", "/api/tasks/t1", {"title": "T", "status": "queued"})
        self.assertNotIn("updated", self.req("GET", "/api/tasks/t1"))
        self.req("DELETE", "/api/agents/a1")
        self.assertEqual(self.status_of("GET", "/api/agents/a1"), 404)

    def test_events_stamped_and_capped(self):
        r = self.req("POST", "/api/events", {"who": "Desktop agent", "text": "hello"})
        self.assertIn("desktop-agent", r["id"])
        self.assertTrue(r["row"]["at"].endswith("Z"))
        rows = {f"e{i:04d}": {"at": f"2026-01-01T00:{i // 60:02d}:{i % 60:02d}Z", "who": "w", "text": str(i)} for i in range(600)}
        self.req("POST", "/api/import", {"events": rows})
        ev = self.req("GET", "/api/events")
        self.assertEqual(len(ev), 500)
        self.assertIn(r["id"], ev)  # newest kept, oldest dropped
        self.assertNotIn("e0000", ev)

    def test_websocket_deltas_to_two_clients(self):
        c1, c2 = WsTestClient(self.port, self.token), WsTestClient(self.port, self.token)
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
        r = urllib.request.urlopen(urllib.request.Request(f"http://127.0.0.1:{self.port}/media/{res['id']}",
                                                          headers={"Authorization": "Bearer " + self.token}), timeout=5)
        self.assertEqual(r.read(), img)
        self.assertEqual(r.headers["Content-Type"], "image/png")
        self.assertIn("immutable", r.headers["Cache-Control"])
        self.assertEqual(r.headers["X-Content-Type-Options"], "nosniff")
        self.assertEqual(self.status_of("GET", "/media/nope"), 404)
        self.assertEqual(self.status_of("GET", "/media/..%2Fstate.json"), 404)
        self.assertIn(res["id"], self.req("GET", "/api/shots"))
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
        self.assertEqual(self.status_of("GET", f"/media/{res['id']}"), 404)
        self.assertEqual(self.req("GET", f"/archive/{res['row']['at'][:7]}/{row['file']}"), img)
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
        before = len(self.req("GET", "/api/shots"))
        st, res = self.upload(self.png(pad=8 * 1024 * 1024))
        self.assertEqual(st, 413)
        self.assertEqual(len(self.req("GET", "/api/shots")), before)
        self.assertEqual(self.upload(self.png(pad=8 * 1024 * 1024 - 100))[0], 201)  # just under is fine

    def test_shots_retention_and_ws_delivery(self):
        c = WsTestClient(self.port, self.token)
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
        c = WsTestClient(self.port, self.token)
        try:
            c.recv()
            st, res = self.upload(self.png())
            got = [c.recv(), c.recv()]
            self.assertEqual([(m["type"], m["id"]) for m in got], [("put", res["id"]), ("delete", "old0000")])
        finally:
            c.close()
        shots = self.req("GET", "/api/shots")
        self.assertEqual(len(shots), 300)
        self.assertNotIn("old0000", shots)
        self.assertFalse((media / "old0000.png").exists())  # moved, not deleted
        self.assertEqual((media / "archive" / "2026-01" / "old0000.png").read_bytes(), self.png())
        self.assertTrue((media / "old0001.png").exists())
        index = [json.loads(l) for l in (media / "archive.jsonl").read_text().splitlines()]
        self.assertEqual([(r["id"], r["month"], r["caption"]) for r in index], [("old0000", "2026-01", "0")])
        self.assertIn(b"2026-01", self.req("GET", "/archive"))
        self.assertIn(b"old0000.png", self.req("GET", "/archive?month=2026-01"))
        self.assertEqual(self.status_of("GET", "/archive/2026-01/..%2Ftoken"), 404)
        self.stop()
        self.start()
        self.assertEqual(len(self.req("GET", "/api/shots")), 300)

    # ---- summoning Ian
    def test_ack_needs_no_token_and_is_validated(self):
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "needs-ian", "detail": "Switch the KVM"})
        body = {"collection": "agents", "id": "a1", "detail": "Switch the KVM"}
        r = self.hreq("POST", "/api/ack", body, device=self.dev())
        self.assertEqual((r["id"], r["row"]["collection"], r["row"]["id"]), ("agents:a1", "agents", "a1"))
        self.assertTrue(r["row"]["at"].endswith("Z"))
        self.assertEqual(self.req("GET", "/api/acks/agents:a1")["detail"], "Switch the KVM")
        self.assertIn("agents:a1", self.req("GET", "/api/state")["acks"])
        self.assertEqual(self.hstatus("POST", "/api/ack", {"collection": "agents", "id": "nope"}, device=self.dev()), 404)
        self.assertEqual(self.hstatus("POST", "/api/ack", {"collection": "events", "id": "x"}, device=self.dev()), 400)
        self.assertEqual(self.hstatus("POST", "/api/ack", {"collection": "agents", "id": "bad id"}, device=self.dev()), 400)
        # other writes to acks still need the token
        self.assertEqual(self.status_of("PUT", "/api/acks/x", {"id": "x"}, auth=False), 401)

    def test_summon_needs_token_and_acks_over_websocket(self):
        self.assertEqual(self.status_of("POST", "/api/summon", {"message": "hi"}, auth=False), 401)
        self.assertEqual(self.status_of("POST", "/api/summon", {"message": " "}), 400)
        ws = WsTestClient(self.port, self.token)
        try:
            self.assertEqual(ws.recv()["type"], "state")
            r = self.req("POST", "/api/summon", {"who": "Desktop agent", "message": "Switch the KVM"})
            sid = r["id"]
            m = ws.recv()
            self.assertEqual((m["type"], m["collection"], m["id"], m["row"]["message"]), ("put", "summons", sid, "Switch the KVM"))
            self.hreq("POST", "/api/ack", {"collection": "summons", "id": sid}, device=self.dev())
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
        self.hreq("POST", "/api/ack", {"collection": "agents", "id": "a1", "detail": "d"}, device=self.dev())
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
        self.assertEqual(self.req("GET", f"/api/summons/{sid}")["message"], "Please look")
        self.hreq("POST", "/api/ack", {"collection": "summons", "id": sid}, device=self.dev())
        out, err = p.communicate(timeout=10)
        self.assertEqual(p.returncode, 0, err)
        self.assertEqual(json.loads(out)["id"], sid)

    def test_acks_and_summons_are_capped(self):
        rows = {f"s{i:04d}": {"at": f"2026-01-01T00:{i // 60:02d}:{i % 60:02d}Z", "who": "w", "message": str(i)} for i in range(100)}
        self.req("POST", "/api/import", {"summons": rows})
        self.req("POST", "/api/summon", {"message": "newest"})
        sm = self.req("GET", "/api/summons")
        self.assertEqual(len(sm), 100)
        self.assertNotIn("s0000", sm)

    def test_persistence_across_restart(self):
        self.req("PUT", "/api/tasks/t1", {"title": "Persist me", "status": "ready"})
        self.req("POST", "/api/events", {"who": "t", "text": "kept"})
        self.req("DELETE", "/api/machines/rtx")
        self.stop()
        self.assertFalse(list(self.dir.glob(".state-*.tmp")))
        self.start()
        st = self.req("GET", "/api/state")
        self.assertEqual(st["tasks"]["t1"]["title"], "Persist me")
        self.assertEqual([e["text"] for e in st["events"].values()], ["kept"])
        self.assertEqual(st["machines"], {})  # seed is not re-imported once state exists
        self.assertEqual((self.dir / "token").read_text().strip(), self.token)

    # ---- pairing and chat
    def hreq(self, method, path, body=None, device=None, bearer=None, anon=False):
        """JSON request; defaults to the agent token unless a device token (X-MC-Device) is given or anon=True."""
        data = None if body is None else json.dumps(body).encode()
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if device:
            r.add_header("X-MC-Device", device)
        if bearer or not (device or anon):
            r.add_header("Authorization", "Bearer " + (bearer or self.token))
        with urllib.request.urlopen(r, timeout=5) as resp:
            return json.loads(resp.read())

    def hstatus(self, *a, **kw):
        try:
            self.hreq(*a, **kw)
            return 200
        except urllib.error.HTTPError as e:
            return e.code

    def pair_raw(self, name="phone", code=None):
        """Pair and return (name, Set-Cookie header value)."""
        code = code or self.req("POST", "/api/pair/code", {})["code"]
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/pair", data=json.dumps({"code": code, "name": name}).encode(), method="POST")
        with urllib.request.urlopen(r, timeout=5) as resp:
            return json.loads(resp.read())["name"], resp.headers["Set-Cookie"]

    def pair(self, name="phone"):
        """Pair and return the device token (taken from the cookie the server sets)."""
        return self.pair_raw(name)[1].split(";")[0].split("=", 1)[1]

    def dev(self):
        if not hasattr(self, "_dev"):
            self._dev = self.pair("ack-device")
        return self._dev

    def creq(self, method, path, body=None, cookie=None, csrf=True, extra=None):
        """Request authenticated only by the cookie (like a browser). Returns (status, headers, raw body)."""
        data = None if body is None else json.dumps(body).encode()
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if cookie:
            r.add_header("Cookie", "mc_device=" + cookie)
        if csrf:
            r.add_header("X-MC-CSRF", "1")
        for k, v in (extra or {}).items():
            r.add_header(k, v)
        try:
            with urllib.request.urlopen(r, timeout=5) as resp:
                return resp.status, resp.headers, resp.read()
        except urllib.error.HTTPError as e:
            return e.code, e.headers, e.read()

    def test_pairing_code_single_use_and_device_token(self):
        self.assertEqual(self.status_of("POST", "/api/pair/code", {}, auth=False), 401)  # code needs the agent token
        c = self.req("POST", "/api/pair/code", {})
        self.assertRegex(c["code"], r"^[A-Z2-9]{4}-[A-Z2-9]{4}$")
        self.assertEqual(c["ttl"], 600)
        rq = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/pair", method="POST",
                                    data=json.dumps({"code": c["code"].lower(), "name": "Ian phone"}).encode())
        with urllib.request.urlopen(rq, timeout=5) as resp:
            r, cookie = json.loads(resp.read()), resp.headers["Set-Cookie"]
        self.assertEqual(r["name"], "Ian phone")
        self.assertNotIn("token", r)  # the secret only travels in the HttpOnly cookie
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": c["code"], "name": "again"}, anon=True), 401)  # single use
        tok = cookie.split(";")[0].split("=", 1)[1]
        self.assertGreaterEqual(len(tok), 32)
        self.assertEqual(self.hreq("GET", "/api/device", device=tok)["name"], "Ian phone")
        # stored hashed, mode 600, no plaintext token
        raw = (self.dir / "devices.json").read_text()
        self.assertNotIn(tok, raw)
        self.assertEqual(os.stat(self.dir / "devices.json").st_mode & 0o777, 0o600)
        self.assertEqual(self.hstatus("GET", "/api/device", anon=True), 401)
        self.assertEqual(self.hstatus("GET", "/api/device", device="nope"), 401)
        # a duplicate device name gets a suffix
        self.assertEqual(self.pair("Ian phone") and True, True)
        names = [d["name"] for d in self.req("GET", "/api/devices")["devices"]]
        self.assertEqual(names, ["Ian phone", "Ian phone-2"])
        self.assertEqual(self.status_of("GET", "/api/devices", auth=False), 401)
        # survives a restart
        self.stop()
        self.start()
        self.assertEqual(self.hreq("GET", "/api/device", device=tok)["name"], "Ian phone")
        # revoke
        self.assertEqual(self.status_of("DELETE", "/api/devices/Ian%20phone", auth=False), 401)
        self.req("DELETE", "/api/devices/Ian%20phone")
        self.assertEqual(self.hstatus("GET", "/api/device", device=tok), 401)
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "coordinator", "text": "x"}, device=tok), 401)
        self.assertEqual(self.status_of("DELETE", "/api/devices/Ian%20phone"), 404)

    def test_pairing_code_expires_and_brute_force_locks(self):
        self.stop()
        env = dict(os.environ)
        # expiry: patch the TTL through a tiny wrapper process
        wrapper = self.dir / "short.py"
        wrapper.write_text("import sys, runpy\nsys.path.insert(0, %r)\nimport server\nserver.PAIR_TTL = 1\nserver.PAIR_IP_FREE = 1000\n"
                           "sys.argv = ['server.py'] + sys.argv[1:]\nserver.main()\n" % str(HERE))
        self.proc = subprocess.Popen(
            [sys.executable, str(wrapper), "--bind", "127.0.0.1", "--port", str(self.port), "--state", str(self.dir / "state.json"),
             "--token", str(self.dir / "token"), "--seed", str(self.dir / "seed"), "--media", str(self.dir / "media")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        for _ in range(100):
            try:
                self.req("GET", "/healthz", auth=False)
                break
            except (urllib.error.URLError, ConnectionError):
                time.sleep(0.05)
        code = self.req("POST", "/api/pair/code", {})["code"]
        time.sleep(1.3)
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code, "name": "late"}, anon=True), 401)
        # five wrong guesses discard every pending code
        code = self.req("POST", "/api/pair/code", {})["code"]
        for _ in range(5):
            self.assertEqual(self.hstatus("POST", "/api/pair", {"code": "AAAA-AAAA"}, anon=True), 401)
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code}, anon=True), 401)

    def test_messages_post_and_read_with_both_auth_types(self):
        tok = self.pair()
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "coordinator", "text": "hi"}, anon=True), 401)  # no token
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "coordinator", "text": "hi"}, device="bad"), 401)
        m1 = self.hreq("POST", "/api/messages", {"thread": "coordinator", "text": "hello", "from": "spoof"}, device=tok)
        self.assertEqual(m1["row"]["from"], "ian")  # a device always posts as ian
        self.assertRegex(m1["id"], r"^m\d{9}$")
        self.assertRegex(m1["row"]["at"], r"^\d{4}-.*Z$")
        m2 = self.hreq("POST", "/api/messages", {"thread": "ian", "from": "agent-1", "text": "ready?"}, bearer=self.token)
        # legacy `say ian`: stored in the sender's own thread, addressed to ian
        self.assertEqual((m2["row"]["thread"], m2["row"]["from"], m2["row"]["to"]), ("agent-1", "agent-1", "ian"))
        self.assertGreater(m2["id"], m1["id"])
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "ian", "from": "ian", "text": "x"}, bearer=self.token), 403)
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "ian", "text": "x"}, bearer=self.token), 400)
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "coordinator", "from": "c", "to": "bad id", "text": "x"}, bearer=self.token), 400)
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "bad thread", "from": "a", "text": "x"}, bearer=self.token), 400)
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "all", "from": "a", "text": " "}, bearer=self.token), 400)
        # a device token does not authorize other writes
        self.assertEqual(self.hstatus("PUT", "/api/agents/a1", {"name": "x"}, device=tok), 401)
        # reading is open
        got = self.hreq("GET", "/api/messages?thread=agent-1")["messages"]
        self.assertEqual([m["text"] for m in got], ["ready?"])
        self.assertEqual(self.hreq("GET", "/api/messages?thread=ian")["messages"], [])
        self.assertEqual([m["id"] for m in self.hreq("GET", f"/api/messages?since={m1['id']}")["messages"]], [m2["id"]])
        self.assertEqual(len(self.hreq("GET", "/api/messages?unread_by=ian")["messages"]), 1)  # his own are never unread to him
        # read receipts: device marks as ian; agent token marks as an agent
        self.assertEqual(self.hstatus("POST", "/api/messages/read", {"thread": "ian"}, anon=True), 401)
        # regression: acknowledging one message must not mark its whole thread read
        ma = self.hreq("POST", "/api/messages", {"thread": "t-ack", "from": "a", "to": "ian", "text": "one"}, bearer=self.token)
        mb = self.hreq("POST", "/api/messages", {"thread": "t-ack", "from": "a", "to": "ian", "text": "two"}, bearer=self.token)
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "t-ack", "id": ma["id"]}, device=tok)["marked"], 1)
        got = {m["id"]: m.get("readBy") or [] for m in self.hreq("GET", "/api/messages?thread=t-ack")["messages"]}
        self.assertEqual((got[ma["id"]], got[mb["id"]]), (["ian"], []))
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "t-ack", "id": ma["id"]}, device=tok)["marked"], 0)
        self.assertEqual(self.hstatus("POST", "/api/messages/read", {"thread": "t-ack", "id": "bad id"}, device=tok), 400)
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "t-ack"}, device=tok)["marked"], 1)
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "agent-1"}, device=tok)["marked"], 1)
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "agent-1"}, device=tok)["marked"], 0)
        self.assertEqual(self.hreq("GET", "/api/messages?thread=agent-1")["messages"][0]["readBy"], ["ian"])
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "coordinator", "by": "coordinator"}, bearer=self.token)["marked"], 1)
        self.assertEqual(self.hreq("GET", "/api/messages?thread=coordinator&unread_by=coordinator")["messages"], [])
        self.assertIn(m1["id"], self.req("GET", "/api/state")["messages"])

    def test_messages_websocket_delivery(self):
        tok = self.pair()
        ws = WsTestClient(self.port, self.token)
        self.assertEqual(ws.recv()["type"], "state")
        m = self.hreq("POST", "/api/messages", {"thread": "codex", "text": "build it"}, device=tok)
        ev = ws.recv()
        self.assertEqual((ev["type"], ev["collection"], ev["id"]), ("put", "messages", m["id"]))
        self.assertEqual(ev["row"]["text"], "build it")
        self.hreq("POST", "/api/messages/read", {"thread": "codex", "by": "codex"}, bearer=self.token)
        ev = ws.recv()
        self.assertEqual(ev["row"]["readBy"], ["codex"])  # read receipt delta
        ws.close()

    def test_messages_archive_beyond_cap(self):
        rows = {f"m{i:09d}": {"thread": "all", "from": "a", "to": "all", "text": str(i), "at": "2026-01-01T00:00:00.000Z"}
                for i in range(1, 2001)}
        self.req("POST", "/api/import", {"messages": rows})
        self.stop()
        self.start()  # mseq is recovered from the ids
        for i in range(3):
            r = self.hreq("POST", "/api/messages", {"thread": "all", "from": "a", "text": f"new{i}"}, bearer=self.token)
        self.assertEqual(r["id"], "m000002003")
        st = self.req("GET", "/api/messages")["messages"]
        self.assertEqual(len(st), 2000)
        self.assertEqual(st[0]["id"], "m000000004")
        lines = [json.loads(l) for l in (self.dir / "messages-archive.jsonl").read_text().splitlines()]
        self.assertEqual([l["id"] for l in lines], ["m000000001", "m000000002", "m000000003"])
        self.assertEqual(lines[0]["text"], "1")
        self.hreq("POST", "/api/messages", {"thread": "all", "from": "a", "text": "again"}, bearer=self.token)
        self.assertEqual(len((self.dir / "messages-archive.jsonl").read_text().splitlines()), 4)  # append-only

    def test_conversation_is_one_thread_with_from_and_to(self):
        tok = self.pair()
        a = self.hreq("POST", "/api/messages", {"thread": "coordinator", "text": "status?"}, device=tok)["row"]
        self.assertEqual((a["thread"], a["from"], a["to"]), ("coordinator", "ian", "coordinator"))
        # explicit --to ian keeps the reply in the thread
        b = self.hreq("POST", "/api/messages", {"thread": "coordinator", "from": "coordinator", "to": "ian", "text": "fine"}, bearer=self.token)["row"]
        self.assertEqual((b["thread"], b["from"], b["to"]), ("coordinator", "coordinator", "ian"))
        self.assertEqual([m["text"] for m in self.hreq("GET", "/api/messages?thread=coordinator")["messages"]], ["status?", "fine"])
        # only messages to ian are unread for him; marking the thread read clears them
        un = self.hreq("GET", "/api/messages?unread_by=ian")["messages"]
        self.assertEqual([m["text"] for m in un], ["fine"])
        self.assertEqual(self.hreq("POST", "/api/messages/read", {"thread": "coordinator"}, device=tok)["marked"], 1)

    def test_mc_reply_and_say_to(self):
        out, err = self.mc("reply", "coordinator", "on", "it", "--as", "coordinator").communicate(timeout=10)
        self.assertRegex(out.strip(), r"^m\d{9}$", err)
        out, err = self.mc("say", "agent-3", "--to", "ian", "need", "input", "--as", "agent-3").communicate(timeout=10)
        self.assertRegex(out.strip(), r"^m\d{9}$", err)
        out, _ = self.mc("say", "ian", "legacy", "--as", "agent-4").communicate(timeout=10)
        ms = {m["from"]: m for m in self.hreq("GET", "/api/messages")["messages"]}
        for who, thread in (("coordinator", "coordinator"), ("agent-3", "agent-3"), ("agent-4", "agent-4")):
            self.assertEqual((ms[who]["thread"], ms[who]["to"]), (thread, "ian"))
        # default sender of `reply` is the thread itself ($MC_WHO unset)
        self.mc("reply", "agent-5", "hi").communicate(timeout=10)
        self.assertEqual(self.hreq("GET", "/api/messages?thread=agent-5")["messages"][0]["from"], "agent-5")

    def test_migrates_ian_thread_messages_to_sender_threads(self):
        self.stop()
        path = self.dir / "state.json"
        st = json.loads(path.read_text()) if path.exists() else {}
        st["messages"] = {
            "m000000001": {"thread": "ian", "from": "coordinator", "to": "ian", "text": "old reply", "at": "2026-11-01T00:00:00.000Z"},
            "m000000002": {"thread": "coordinator", "from": "ian", "to": "coordinator", "text": "question", "at": "2026-11-01T00:00:01.000Z"},
            "m000000004": {"thread": "ian", "from": "ian", "to": "ian", "text": "typed in To Ian", "at": "2026-11-01T00:00:03.000Z"},
            "m000000003": {"thread": "ian", "from": "agent-9", "to": "ian", "text": "ping", "at": "2026-11-01T00:00:02.000Z", "readBy": ["ian"]},
        }
        st["mseq"] = 4
        path.write_text(json.dumps(st))
        self.start()
        self.assertEqual(self.hreq("GET", "/api/messages?thread=ian")["messages"], [])
        self.assertEqual([m["text"] for m in self.hreq("GET", "/api/messages?thread=coordinator")["messages"]], ["old reply", "question", "typed in To Ian"])
        m = self.hreq("GET", "/api/messages?thread=agent-9")["messages"][0]
        self.assertEqual((m["from"], m["to"], m["readBy"]), ("agent-9", "ian", ["ian"]))
        self.assertEqual(json.loads(path.read_text())["messages"]["m000000001"]["thread"], "coordinator")  # persisted

    def test_mc_say_inbox_read(self):
        out, err = self.mc("say", "coordinator", "hello", "there", "--as", "agent-7").communicate(timeout=10)
        self.assertRegex(out.strip(), r"^m\d{9}$", err)
        out, _ = self.mc("inbox", "coordinator", "--unread", "--as", "coordinator").communicate(timeout=10)
        self.assertIn("agent-7 -> coordinator: hello there", out)
        mid = out.split("]")[0].lstrip("[")
        self.mc("read", "coordinator", "--as", "coordinator").communicate(timeout=10)
        out, _ = self.mc("inbox", "coordinator", "--unread", "--as", "coordinator").communicate(timeout=10)
        self.assertEqual(out, "")
        out, _ = self.mc("inbox", "coordinator", "--since", mid).communicate(timeout=10)
        self.assertEqual(out, "")
        out, _ = self.mc("inbox", "coordinator", "--json").communicate(timeout=10)
        self.assertEqual(json.loads(out)["readBy"], ["coordinator"])

    def test_mc_wait_msg_returns_on_new_message_and_times_out(self):
        tok = self.pair()
        self.hreq("POST", "/api/messages", {"thread": "agent-1", "text": "old"}, device=tok)
        p = self.mc("wait-msg", "agent-1", "--timeout", "15", "--from", "ian")
        time.sleep(1.0)
        self.assertIsNone(p.poll())  # the old message does not release it
        self.hreq("POST", "/api/messages", {"thread": "agent-1", "from": "codex", "text": "wrong sender"}, bearer=self.token)
        self.hreq("POST", "/api/messages", {"thread": "other", "text": "wrong thread"}, device=tok)
        time.sleep(0.5)
        self.assertIsNone(p.poll())
        self.hreq("POST", "/api/messages", {"thread": "agent-1", "text": "go ahead"}, device=tok)
        out, err = p.communicate(timeout=10)
        self.assertEqual(p.returncode, 0, err)
        self.assertIn("ian -> agent-1: go ahead", out)
        t0 = time.monotonic()
        p = self.mc("wait-msg", "agent-1", "--timeout", "1")
        p.communicate(timeout=10)
        self.assertEqual(p.returncode, 1)
        self.assertLess(time.monotonic() - t0, 6)

    def test_mc_wait_msg_survives_server_restart(self):
        p = self.mc("wait-msg", "coordinator", "--timeout", "30", "--interval", "0.3")
        time.sleep(0.8)
        self.stop()
        time.sleep(1.0)
        self.start()
        time.sleep(1.5)
        self.assertIsNone(p.poll())
        self.hreq("POST", "/api/messages", {"thread": "coordinator", "from": "agent-2", "text": "after restart"}, bearer=self.token)
        out, err = p.communicate(timeout=15)
        self.assertEqual(p.returncode, 0, err)
        self.assertIn("after restart", out)

    def test_mc_pair_devices_unpair(self):
        out, err = self.mc("pair").communicate(timeout=10)
        self.assertIn("Pairing code: ", out, err)
        code = out.split("Pairing code: ")[1].split()[0]
        tok = self.pair_raw("laptop", code)[1].split(";")[0].split("=", 1)[1]
        out, _ = self.mc("devices").communicate(timeout=10)
        self.assertTrue(out.startswith("laptop\t"))
        self.assertNotIn(tok, out)
        self.mc("unpair", "laptop").communicate(timeout=10)
        self.assertEqual(self.hstatus("GET", "/api/device", device=tok), 401)


    # ---- lock-down: nothing without the agent token or a paired device
    def raw_status(self, path, method="GET", extra=None):
        st, hd, body = self.creq(method, path, csrf=False, extra=extra)
        return st, body

    def test_unauthenticated_requests_are_refused(self):
        self.req("PUT", "/api/agents/a1", {"name": "Secret agent"})
        for path in ("/api/state", "/api/agents", "/api/agents/a1", "/api/messages", "/api/shots", "/api/acks/x:y",
                     "/media/x", "/archive", "/archive?month=2026-01", "/archive/2026-01/x.png", "/api/devices", "/api/device",
                     "/nope"):
            st, body = self.raw_status(path)
            self.assertEqual(st, 401, path)
            self.assertNotIn(b"Secret agent", body)
        for bad in ({"Authorization": "Bearer wrong-token-wrong"}, {"X-MC-Device": "nope"}, {"Cookie": "mc_device=nope"}):
            self.assertEqual(self.raw_status("/api/state", extra=bad)[0], 401)
        # `/` is a minimal pairing page: no board data, no names, no counts
        st, body = self.raw_status("/")
        self.assertEqual(st, 200)
        self.assertIn(b"/api/pair", body)
        for leak in (b"RTX", b"Secret agent", b"/api/state", b"/ws", b"agents"):
            self.assertNotIn(leak, body)
        self.assertIn(b"Brook Mission Control", self.req("GET", "/"))  # the agent token gets the real page
        self.assertEqual(self.raw_status("/healthz")[1].strip(), b'{"ok": true}')  # liveness only
        with self.assertRaises(WsRefused) as cm:
            WsTestClient(self.port)
        self.assertEqual(cm.exception.status, 401)
        with self.assertRaises(WsRefused):
            WsTestClient(self.port, "wrong-token-wrong")
        with self.assertRaises(WsRefused):
            WsTestClient(self.port, cookie="nope")
        # acknowledging is Ian's: a paired device only, not the agent token
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "needs-ian"})
        self.assertEqual(self.status_of("POST", "/api/ack", {"collection": "agents", "id": "a1"}), 403)
        self.assertEqual(self.status_of("POST", "/api/ack", {"collection": "agents", "id": "a1"}, auth=False), 401)

    def test_cookie_flow_and_csrf(self):
        name, cookie = self.pair_raw("Ian phone")
        self.assertEqual(name, "Ian phone")
        attrs = [a.strip() for a in cookie.split(";")]
        tok = attrs[0].split("=", 1)[1]
        self.assertTrue(attrs[0].startswith("mc_device="))
        for want in ("HttpOnly", "SameSite=Strict", "Path=/"):
            self.assertIn(want, attrs)
        self.assertNotIn("Secure", attrs)
        age = [a for a in attrs if a.startswith("Max-Age=")]
        self.assertGreaterEqual(int(age[0].split("=")[1]), 86400 * 300)
        # the cookie alone authenticates the page, API, media, archive and WebSocket
        st, _, body = self.creq("GET", "/", cookie=tok, csrf=False)
        self.assertEqual((st, b"Brook Mission Control" in body), (200, True))
        self.assertEqual(self.creq("GET", "/api/state", cookie=tok, csrf=False)[0], 200)
        self.assertEqual(self.creq("GET", "/media/nope", cookie=tok, csrf=False)[0], 404)
        self.assertEqual(self.creq("GET", "/archive", cookie=tok, csrf=False)[0], 200)
        self.assertEqual(json.loads(self.creq("GET", "/api/device", cookie=tok, csrf=False)[2])["name"], "Ian phone")
        ws = WsTestClient(self.port, cookie=tok)
        self.assertEqual(ws.recv()["type"], "state")
        ws.close()
        # cross-site WebSocket handshakes are refused even with a valid cookie
        with self.assertRaises(WsRefused) as cm:
            WsTestClient(self.port, cookie=tok, extra="Origin: http://evil.example\r\n")
        self.assertEqual(cm.exception.status, 403)
        # CSRF: a cookie-authenticated write needs the custom header
        msg = {"thread": "coordinator", "text": "hi"}
        self.assertEqual(self.creq("POST", "/api/messages", msg, cookie=tok, csrf=False)[0], 403)
        st, _, body = self.creq("POST", "/api/messages", msg, cookie=tok)
        self.assertEqual((st, json.loads(body)["row"]["from"]), (201, "ian"))
        self.assertEqual(self.creq("POST", "/api/messages/read", {"thread": "coordinator"}, cookie=tok, csrf=False)[0], 403)
        self.assertEqual(self.creq("POST", "/api/messages/read", {"thread": "coordinator"}, cookie=tok)[0], 200)
        self.req("PUT", "/api/agents/a1", {"name": "A", "status": "needs-ian"})
        ack = {"collection": "agents", "id": "a1"}
        self.assertEqual(self.creq("POST", "/api/ack", ack, cookie=tok, csrf=False)[0], 403)
        self.assertEqual(self.creq("POST", "/api/ack", ack, cookie=tok)[0], 200)
        # a device never gets agent-only writes, with or without the header
        self.assertEqual(self.creq("PUT", "/api/agents/a2", {"name": "x"}, cookie=tok)[0], 401)
        # the agent token is not subject to the CSRF header
        self.assertEqual(self.status_of("PUT", "/api/agents/a3", {"name": "x"}), 200)
        # a device forgets itself: cookie cleared, token revoked
        st, hd, _ = self.creq("POST", "/api/device/unpair", cookie=tok)
        self.assertEqual(st, 200)
        self.assertIn("Max-Age=0", hd["Set-Cookie"])
        self.assertEqual(self.creq("GET", "/api/state", cookie=tok, csrf=False)[0], 401)

    def test_header_token_migrates_to_cookie(self):
        tok = self.pair("Old browser")  # a browser paired before cookies holds this in localStorage
        self.assertEqual(self.creq("GET", "/api/state", cookie=tok, csrf=False)[0], 200)
        self.assertEqual(self.creq("GET", "/api/state", csrf=False, extra={"X-MC-Device": tok})[0], 200)  # header still accepted
        self.assertEqual(self.creq("POST", "/api/pair/cookie", extra={"X-MC-Device": "nope"})[0], 401)
        self.assertEqual(self.creq("POST", "/api/pair/cookie")[0], 401)
        self.assertEqual(self.creq("POST", "/api/pair/cookie", cookie=tok)[0], 401)  # the header is what authenticates it
        st, hd, body = self.creq("POST", "/api/pair/cookie", extra={"X-MC-Device": tok})
        self.assertEqual((st, json.loads(body)["name"]), (200, "Old browser"))
        self.assertIn(f"mc_device={tok}", hd["Set-Cookie"])
        for want in ("HttpOnly", "SameSite=Strict", "Path=/"):
            self.assertIn(want, hd["Set-Cookie"])
        # survives a restart: devices.json is unchanged, so already-paired browsers keep working
        self.stop()
        self.start()
        self.assertEqual(self.creq("GET", "/api/state", cookie=tok, csrf=False)[0], 200)

    def test_revoking_a_device_closes_its_websocket(self):
        _, tok = self.pair_raw("Ian phone")
        tok = tok.split(";")[0].split("=", 1)[1]
        other = self.pair("Other")
        ws, ws2, agent = WsTestClient(self.port, cookie=tok), WsTestClient(self.port, device=other), WsTestClient(self.port, self.token)
        for c in (ws, ws2, agent):
            self.assertEqual(c.recv()["type"], "state")
        self.req("DELETE", "/api/devices/Ian%20phone")
        ws.sock.settimeout(3)
        with self.assertRaises((ConnectionError, OSError)):
            ws.recv()
        self.assertEqual(self.creq("GET", "/api/state", cookie=tok, csrf=False)[0], 401)
        with self.assertRaises(WsRefused):
            WsTestClient(self.port, cookie=tok)
        self.req("POST", "/api/events", {"who": "t", "text": "still here"})  # other sockets are untouched
        for c in (ws2, agent):
            self.assertEqual(c.recv()["row"]["text"], "still here")
            c.close()

    def test_pairing_backs_off_per_ip(self):
        code = self.req("POST", "/api/pair/code", {})["code"]
        for _ in range(3):
            self.assertEqual(self.hstatus("POST", "/api/pair", {"code": "AAAA-AAAA"}, anon=True), 401)
        # the third failure starts a back-off: even the right code is refused for now
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code}, anon=True), 429)
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code}, anon=True), 429)
        time.sleep(2.2)
        self.assertEqual(self.hreq("POST", "/api/pair", {"code": code}, anon=True)["name"], "browser")  # back-off over, code intact

    def test_mc_get_and_wait_msg_authenticate(self):
        out, err = self.mc("get", "agents").communicate(timeout=10)
        self.assertEqual(out.strip(), "{}", err)
        env = dict(os.environ, MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN="wrong-token-wrong")
        p = subprocess.Popen([sys.executable, str(HERE / "mc"), "get", "agents"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertNotEqual(p.wait(10), 0)
        # wait-msg re-reads the token file: a wrong/stale token just retries until the file is fixed
        tokfile = self.dir / "mc-token"
        tokfile.write_text("wrong-token-wrong\n")
        env = {k: v for k, v in os.environ.items() if k != "MC_TOKEN"}
        env.update(MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN_FILE=str(tokfile))
        p = subprocess.Popen([sys.executable, str(HERE / "mc"), "wait-msg", "coordinator", "--timeout", "20", "--from", "ian", "--interval", "0.3"],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(1.0)
        self.assertIsNone(p.poll())
        tokfile.write_text(self.token + "\n")
        time.sleep(1.0)
        tok = self.pair()
        self.hreq("POST", "/api/messages", {"thread": "coordinator", "text": "auth works"}, device=tok)
        out, err = p.communicate(timeout=25)
        self.assertEqual(p.returncode, 0, err)
        self.assertIn("ian -> coordinator: auth works", out)

    def test_mc_wait_msg_survives_restart_with_auth(self):
        # the websocket must reconnect with the Bearer token after the server restarts
        p = self.mc("wait-msg", "coordinator", "--timeout", "30", "--interval", "0.3", "--from", "ian")
        time.sleep(0.8)
        self.stop()
        time.sleep(0.5)
        self.start()
        time.sleep(2.5)
        self.assertIsNone(p.poll())
        self.hreq("POST", "/api/messages", {"thread": "coordinator", "text": "post-restart"}, device=self.pair())
        out, err = p.communicate(timeout=20)
        self.assertEqual(p.returncode, 0, err)
        self.assertIn("post-restart", out)


class AppBase(unittest.IsolatedAsyncioTestCase):
    """An in-process App with a fake clock and a recording broadcast (no sockets)."""

    async def asyncSetUp(self):
        sys.path.insert(0, str(HERE))
        import server
        self.server = server
        self.tmp = tempfile.TemporaryDirectory()
        d = Path(self.tmp.name)
        self.app = server.App(server.Store(d / "state.json"), "t" * 20, HERE / "index.html", d / "media", d)
        self.t = 1_800_000_000.0
        self.app.clock = lambda: self.t
        self.sent = []

        async def bc(msg):
            self.sent.append(msg)
        self.app.broadcast = bc

    async def asyncTearDown(self):
        for rid in list(self.app.job_meta):
            self.app.cancel_flush(rid)
        self.tmp.cleanup()

    def puts(self):
        return [m for m in self.sent if m.get("collection") == "jobs" and m["type"] == "put"]


class JobsAppTest(AppBase):
    """The jobs collection: validation, rate, throttling, stale, expiry."""

    async def test_create_defaults_validation_and_pct(self):
        r = await self.app.put_job("j1", {"kind": "bogus", "title": "Build", "done": 5, "total": 20, "unit": "steps", "junk": 1})
        row = r["row"]
        self.assertEqual((row["state"], row["kind"], row["pct"], row["title"]), ("running", "other", 25.0, "Build"))
        self.assertNotIn("junk", row)
        self.assertTrue(row["started"].endswith("Z"))
        for bad in ({"pct": -1}, {"done": "x"}, {"state": "weird"}, {"unit": "parsecs"}, {"pct": True}):
            with self.assertRaises(self.server.HttpError):
                await self.app.put_job("j1", bad)
        r = await self.app.put_job("j1", {"log": "a\nb"})
        self.assertEqual(r["row"]["log_tail"], ["b"])
        for i in range(8):
            self.t += 1
            r = await self.app.put_job("j1", {"log": f"line {i}"})
        self.assertEqual(r["row"]["log_tail"], [f"line {i}" for i in range(3, 8)])

    async def test_rate_and_eta_from_recent_updates(self):
        await self.app.put_job("c", {"kind": "copy", "unit": "bytes", "total": 4_000_000_000, "done": 0})
        for i in range(1, 6):
            self.t += 1
            r = await self.app.put_job("c", {"done": i * 100_000_000})
        row = r["row"]
        self.assertAlmostEqual(row["rate"], 100_000_000, delta=1)
        self.assertEqual(row["eta"], 35)  # 3.5e9 left at 1e8/s
        self.t += 1
        r = await self.app.put_job("c", {"state": "done"})
        self.assertEqual((r["row"]["pct"], r["row"]["done"]), (100, 4_000_000_000))
        self.assertNotIn("rate", r["row"])
        self.assertIn("finished", r["row"])

    async def test_failed_keeps_error_and_restart_resets(self):
        await self.app.put_job("f", {"title": "Deploy"})
        r = await self.app.put_job("f", {"state": "failed", "error": "ssh refused"})
        self.assertEqual((r["row"]["state"], r["row"]["error"]), ("failed", "ssh refused"))
        self.t += 5
        r = await self.app.put_job("f", {"title": "Deploy again", "kind": "deploy"}, replace=True)
        self.assertEqual(r["row"]["state"], "running")
        self.assertNotIn("error", r["row"])
        self.assertNotIn("finished", r["row"])

    async def test_updates_are_coalesced_and_pushes_limited_to_2hz(self):
        await self.app.put_job("p", {"total": 1000, "unit": "bytes"})
        self.sent.clear()
        throttled = 0
        for i in range(1, 41):  # 40 updates inside one second of fake time
            self.t += 0.025
            r = await self.app.put_job("p", {"done": i})
            throttled += bool(r.get("throttled"))
        self.assertGreaterEqual(throttled, 30)  # only a few per second are processed individually
        self.assertEqual(self.app.store.data["jobs"]["p"]["done"], 40)  # but nothing is lost
        self.assertLessEqual(len(self.puts()), 3)  # first push, then at most one per 0.5 s
        await asyncio.sleep(JOB_FLUSH_WAIT)  # the pending flush delivers the latest values
        self.assertEqual(self.puts()[-1]["row"]["done"], 40)

    async def test_stale_after_120s_and_cleared_by_update(self):
        await self.app.put_job("s", {"title": "Slow"})
        self.t += 100
        self.assertEqual(await self.app.sweep_jobs(), ([], []))
        self.t += 30
        self.sent.clear()
        self.assertEqual((await self.app.sweep_jobs())[0], ["s"])
        self.assertTrue(self.app.store.data["jobs"]["s"]["stale"])
        self.assertTrue(self.puts()[-1]["row"]["stale"])
        self.assertEqual((await self.app.sweep_jobs())[0], [])  # reported once
        r = await self.app.put_job("s", {"stage": "alive"})
        self.assertNotIn("stale", r["row"])

    async def test_finished_jobs_expire_to_history_keeping_200(self):
        await self.app.put_job("d", {"title": "Done one", "state": "done"})
        await self.app.put_job("r", {"title": "Still running"})
        self.t += 599
        self.assertEqual((await self.app.sweep_jobs())[1], [])
        self.t += 2
        self.sent.clear()
        self.assertEqual((await self.app.sweep_jobs())[1], ["d"])
        self.assertIn("r", self.app.store.data["jobs"])
        self.assertNotIn("d", self.app.store.data["jobs"])
        self.assertIn({"type": "delete", "collection": "jobs", "id": "d"}, [{k: m[k] for k in ("type", "collection", "id")} for m in self.sent if m["type"] == "delete"])
        self.assertEqual([h["id"] for h in self.app.history_rows()], ["d"])
        for i in range(210):
            self.app.add_history([{"id": f"h{i}"}])
        hist = self.app.history_rows()
        self.assertEqual((len(hist), hist[-1]["id"]), (200, "h209"))

    async def test_state_survives_restart(self):
        await self.app.put_job("k", {"title": "Keep", "done": 1, "total": 2})
        self.app.store.save()
        again = self.server.Store(self.app.store.path)
        self.assertEqual(again.data["jobs"]["k"]["title"], "Keep")


JOB_FLUSH_WAIT = 0.7


class JobsCliTest(MissionControlTest):
    """mc job ... against a live throwaway server."""

    def mcj(self, *args, stdin=None, check=True):
        env = dict(os.environ, MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN=self.token)
        p = subprocess.run([sys.executable, str(HERE / "mc"), "job", *args], env=env, input=stdin, capture_output=True, timeout=60)
        return p

    def job(self, rid):
        return self.req("GET", f"/api/jobs/{rid}")

    def test_start_update_done_fail(self):
        self.assertEqual(self.mcj("start", "a", "--kind", "copy", "--title", "Copy", "--total", "100", "--unit", "bytes", "--agent", "x", "--machine", "rtx").returncode, 0)
        self.assertEqual(self.mcj("update", "a", "--done", "40", "--stage", "half", "--log", "hello").returncode, 0)
        j = self.job("a")
        self.assertEqual((j["pct"], j["stage"], j["log_tail"], j["machine"], j["state"]), (40.0, "half", ["hello"], "rtx", "running"))
        self.mcj("done", "a", "--detail", "ok")
        self.assertEqual((self.job("a")["state"], self.job("a")["pct"]), ("done", 100))
        self.mcj("start", "b", "--title", "B")
        self.mcj("fail", "b", "--error", "boom")
        self.assertEqual((self.job("b")["state"], self.job("b")["error"]), ("failed", "boom"))

    def test_run_parses_progress_and_propagates_exit_code(self):
        script = 'echo "[3/10] CC a.o"; echo "[10/10] Linking" >&2; echo "plain"; exit 7'
        p = self.mcj("run", "r1", "--kind", "build", "--title", "Run", "--", "bash", "-c", script)
        self.assertEqual(p.returncode, 7)
        self.assertEqual(p.stdout.decode(), "[3/10] CC a.o\nplain\n")  # streams stay separate and unchanged
        self.assertEqual(p.stderr.decode(), "[10/10] Linking\n")
        j = self.job("r1")
        self.assertEqual((j["state"], j["kind"]), ("failed", "build"))
        self.assertIn("exit code 7", j["error"])
        p = self.mcj("run", "r2", "--", "bash", "-c", "echo ok")
        self.assertEqual((p.returncode, self.job("r2")["state"]), (0, "done"))
        p = self.mcj("run", "r3", "--", "/nonexistent-command")
        self.assertEqual((p.returncode, self.job("r3")["state"]), (127, "failed"))

    def test_run_posts_stage_and_progress_while_running(self):
        script = 'echo "[4/8] midway"; sleep 2.5; echo "[8/8] end"'
        env = dict(os.environ, MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN=self.token)
        p = subprocess.Popen([sys.executable, str(HERE / "mc"), "job", "run", "live", "--", "bash", "-c", script], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        seen = None
        for _ in range(20):
            time.sleep(0.2)
            try:
                j = self.job("live")
            except urllib.error.HTTPError:
                continue
            if j.get("done") == 4:
                seen = j
                break
        p.communicate(timeout=20)
        self.assertIsNotNone(seen)
        self.assertEqual((seen["state"], seen["total"], seen["unit"], seen["stage"], seen["pct"]), ("running", 8, "steps", "[4/8] midway", 50.0))
        self.assertEqual(self.job("live")["state"], "done")

    def test_run_survives_unreachable_server(self):
        env = dict(os.environ, MC_URL="http://127.0.0.1:1", MC_TOKEN=self.token)
        p = subprocess.run([sys.executable, str(HERE / "mc"), "job", "run", "x", "--", "bash", "-c", "echo hi; exit 3"], env=env, capture_output=True, timeout=60)
        self.assertEqual((p.returncode, p.stdout), (3, b"hi\n"))

    def test_pipe_counts_bytes_and_passes_data_through(self):
        data = os.urandom(3_000_000)
        p = self.mcj("pipe", "pp", "--total", str(len(data)), "--title", "Pipe", stdin=data)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout, data)
        j = self.job("pp")
        self.assertEqual((j["state"], j["done"], j["total"], j["unit"], j["kind"]), ("done", len(data), len(data), "bytes", "copy"))

    def test_copy_counts_bytes_for_files_and_directories(self):
        src = self.dir / "srcdir"
        (src / "sub").mkdir(parents=True)
        (src / "a.bin").write_bytes(os.urandom(1_500_000))
        (src / "sub" / "b.bin").write_bytes(os.urandom(700_000))
        dst = self.dir / "out"
        dst.mkdir()
        p = self.mcj("copy", "cp1", "--title", "Copy dir", str(src), str(dst))
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual((dst / "srcdir" / "sub" / "b.bin").read_bytes(), (src / "sub" / "b.bin").read_bytes())
        j = self.job("cp1")
        self.assertEqual((j["state"], j["total"], j["done"], j["unit"]), ("done", 2_200_000, 2_200_000, "bytes"))
        f = self.dir / "one.bin"
        f.write_bytes(b"x" * 1234)
        self.assertEqual(self.mcj("copy", "cp2", str(f), str(self.dir / "two.bin")).returncode, 0)
        self.assertEqual((self.dir / "two.bin").read_bytes(), b"x" * 1234)
        self.assertEqual(self.job("cp2")["total"], 1234)

for _n in dir(MissionControlTest):  # JobsCliTest reuses the server fixture only; do not rerun the inherited tests
    if _n.startswith("test_") and _n not in JobsCliTest.__dict__:
        setattr(JobsCliTest, _n, None)


class ActivityAppTest(AppBase):
    """Agent steps, machine activity and the bridge activity ring (in-process, fake clock)."""

    async def asyncSetUp(self):
        await super().asyncSetUp()
        self.app.store.data["machines"]["rtx"] = {"name": "RTX desktop", "state": "up", "updated": "2026-01-01T00:00:00Z"}

    async def test_step_updates_agent_and_stamps_machine(self):
        r = await self.app.post_step({"agent": "a1", "text": "launching BG3", "machine": "rtx", "task": "§7 games", "goal": "Trial int29b"})
        row = r["row"]
        self.assertEqual((row["step"], row["task"], row["goal"], row["machine"]), ("launching BG3", "§7 games", "Trial int29b", "rtx"))
        self.assertTrue(row["step_at"].endswith("Z"))
        m = self.app.store.data["machines"]["rtx"]
        self.assertEqual((m["active_agent"], m["active_step"]), ("a1", "launching BG3"))
        self.assertTrue(m["last_activity"].endswith("Z"))
        self.assertEqual(m["updated"], "2026-01-01T00:00:00Z")  # the machine's own update time is untouched
        for bad in ({"agent": "a1", "text": " "}, {"agent": "bad id", "text": "x"}, {"text": "x"}):
            with self.assertRaises(self.server.HttpError):
                await self.app.post_step(bad)

    async def test_steps_push_at_most_2hz_latest_wins(self):
        await self.app.post_step({"agent": "a1", "text": "s0", "machine": "rtx"})
        self.sent.clear()
        for i in range(1, 30):
            self.t += 0.02
            await self.app.post_step({"agent": "a1", "text": f"s{i}", "machine": "rtx"})
        self.assertLessEqual(len([m for m in self.sent if m["collection"] == "agents"]), 2)
        self.assertEqual(self.app.store.data["agents"]["a1"]["step"], "s29")
        await asyncio.sleep(JOB_FLUSH_WAIT)
        last = [m for m in self.sent if m["collection"] == "agents"][-1]
        self.assertEqual(last["row"]["step"], "s29")
        for k in list(self.app.push_meta.values()):
            if k.get("timer"):
                k["timer"].cancel()

    async def test_patch_agent_step_sets_step_at(self):
        await self.app.put("agents", "a2", {"name": "A2", "machine": "rtx", "step": "doing x"}, replace=False)
        row = self.app.store.data["agents"]["a2"]
        self.assertTrue(row["step_at"].endswith("Z"))
        self.assertEqual(self.app.store.data["machines"]["rtx"]["active_step"], "doing x")

    async def test_job_from_agent_stamps_machine(self):
        await self.app.put_job("j", {"title": "Deploy", "agent": "a3", "machine": "RTX desktop", "stage": "staging"})
        m = self.app.store.data["machines"]["rtx"]
        self.assertEqual((m["active_agent"], m["active_step"]), ("a3", "Deploy: staging"))

    async def test_activity_updates_step_ring_and_validates(self):
        await self.app.put("agents", "a4", {"name": "A4"}, replace=False)
        r = await self.app.post_activity({"agent": "a4", "machine": "rtx", "op": "hw_launch", "summary": "launched BG3", "ok": False, "ms": 420})
        self.assertEqual((r["row"]["op"], r["row"]["ok"], r["row"]["ms"]), ("hw_launch", False, 420))
        a = self.app.store.data["agents"]["a4"]
        self.assertEqual(a["step"], "launched BG3 (failed)")
        self.assertEqual(self.app.store.data["machines"]["rtx"]["active_agent"], "a4")
        self.assertEqual(self.sent[-1]["type"], "activity")
        self.assertNotIn("events", {m.get("collection") for m in self.sent})  # not in the main feed
        for bad in ({"machine": "rtx", "op": "x", "summary": "s"}, {"agent": "a", "op": "x", "summary": "s"},
                    {"agent": "a", "machine": "rtx", "op": "bad op!", "summary": "s"}, {"agent": "a", "machine": "rtx", "op": "x", "summary": ""},
                    {"agent": "a", "machine": "rtx", "op": "x", "summary": "s", "ok": "yes"}, {"agent": "a", "machine": "rtx", "op": "x", "summary": "s", "ms": -1}):
            with self.assertRaises(self.server.HttpError):
                await self.app.post_activity(bad)
        # unknown agents do not get a row from the bridge hook, but the machine ring still records the action
        await self.app.post_activity({"agent": "bridge", "machine": "rtx", "op": "hw_screenshot", "summary": "screenshot head 0"})
        self.assertNotIn("bridge", self.app.store.data["agents"])

    async def test_activity_ring_keeps_200_per_machine_and_persists(self):
        for i in range(230):
            self.t += 1
            await self.app.post_activity({"agent": "bridge", "machine": "rtx", "op": "hw_command", "summary": f"cmd {i}"})
        ring = self.app.activity["rtx"]
        self.assertEqual((len(ring), ring[0]["summary"], ring[-1]["summary"]), (200, "cmd 30", "cmd 229"))
        page = self.app.activity_page({"limit": ["10"]})
        self.assertEqual([r["summary"] for r in page["rtx"]][:2], ["cmd 229", "cmd 228"])
        self.assertEqual(len(page["rtx"]), 10)
        self.app.save_activity()
        self.assertEqual(len(self.app.load_activity()["rtx"]), 200)


class ActivityCliTest(MissionControlTest):
    def test_step_and_activity_commands(self):
        env = dict(os.environ, MC_URL=f"http://127.0.0.1:{self.port}", MC_TOKEN=self.token, MC_AGENT="")
        run = lambda *a, **k: subprocess.run([sys.executable, str(HERE / "mc"), *a], env=dict(env, **k), capture_output=True, timeout=30)
        self.assertEqual(run("step", "ag", "profiling", "10", "s", "--machine", "rtx", "--task", "§7").returncode, 0)
        a = self.req("GET", "/api/agents/ag")
        self.assertEqual((a["step"], a["task"], a["machine"]), ("profiling 10 s", "§7", "rtx"))
        self.assertEqual(run("agent", "ag", "--goal", "Trial int29b").returncode, 0)
        self.assertEqual(self.req("GET", "/api/agents/ag")["goal"], "Trial int29b")
        self.assertEqual(run("activity", "ag", "--machine", "rtx", "--op", "hw_launch", "--summary", "launched").returncode, 0)
        self.assertEqual(run("activity", "--machine", "rtx", "--op", "hw_command", "--summary", "ls", "--fail", "--ms", "12", MC_AGENT="mcagent").returncode, 0)
        ring = self.req("GET", "/api/activity?machine=rtx")["rtx"]
        self.assertEqual([(r["agent"], r["op"], r["ok"]) for r in ring], [("mcagent", "hw_command", False), ("ag", "hw_launch", True)])
        self.assertEqual(self.req("GET", "/api/machines/rtx")["active_agent"], "mcagent")
        # fire and forget: an unreachable server never fails the caller
        p = subprocess.run([sys.executable, str(HERE / "mc"), "step", "ag", "x"], env=dict(env, MC_URL="http://127.0.0.1:1"), capture_output=True, timeout=30)
        self.assertEqual((p.returncode, p.stderr), (0, b""))
        self.assertEqual(self.status_of("POST", "/api/activity", {"agent": "a", "machine": "rtx", "op": "x"}, auth=False), 401)
        self.assertEqual(self.status_of("POST", "/api/activity", {"agent": "a", "machine": "rtx", "op": "x"}), 400)


for _n in dir(MissionControlTest):
    if _n.startswith("test_") and _n not in ActivityCliTest.__dict__:
        setattr(ActivityCliTest, _n, None)

class DropTest(MissionControlTest):
    """Ian-only ephemeral drops between paired devices."""

    def setUp(self):
        super().setUp()
        self.phone, self.laptop, self.tv = self.pair("phone"), self.pair("laptop"), self.pair("tv")

    def drop(self, tok, body):
        return self.hreq("POST", "/api/drops", body, device=tok)

    def ws_msgs(self, c, n=1, wait=3):
        c.sock.settimeout(wait)
        out = []
        try:
            for _ in range(n):
                out.append(c.recv())
        except (socket.timeout, TimeoutError):
            pass
        return out

    def test_agent_token_gets_403_on_every_drop_route_and_unauth_401(self):
        d = self.drop(self.phone, {"text": "hunter2"})
        for m, p, b in (("GET", "/api/drops", None), ("POST", "/api/drops", {"text": "x"}), ("GET", f"/api/drops/{d['id']}", None),
                        ("DELETE", f"/api/drops/{d['id']}", None), ("GET", "/api/drops/devices", None)):
            self.assertEqual(self.hstatus(m, p, b), 403, (m, p))
            self.assertEqual(self.hstatus(m, p, b, anon=True), 401, (m, p))
        self.assertEqual(self.hreq("GET", "/api/drops", device=self.phone)["drops"][0]["id"], d["id"])  # still there

    def test_drops_never_in_state_files_archive_or_log(self):
        secret = "S3CRET-drop-text-9f2"
        d = self.drop(self.phone, {"text": secret, "to": "laptop"})
        self.assertNotIn("text", d)  # create returns metadata only
        self.assertNotIn(secret, json.dumps(self.req("GET", "/api/state")))
        self.assertNotIn(secret, self.req("GET", "/api/events").__str__())
        self.req("POST", "/api/events", {"who": "t", "text": "force a state write"})
        for f in self.dir.rglob("*"):
            if f.is_file():
                self.assertNotIn(secret.encode(), f.read_bytes(), str(f))
        self.assertNotIn(secret.encode(), self.req("GET", "/archive"))
        self.stop()
        self.start()  # restart wipes drops
        self.assertEqual(self.hreq("GET", "/api/drops", device=self.laptop)["drops"], [])
        self.stop()  # the server prints nothing but start-up lines, so the captured output cannot hold a body
        self.assertNotIn(secret, self.proc.stdout.read() if not self.proc.stdout.closed else "")
        self.start()

    def test_content_only_on_reveal_and_responses_are_no_store(self):
        d = self.drop(self.phone, {"text": "p@ss"})
        lst = self.hreq("GET", "/api/drops", device=self.laptop)["drops"]
        self.assertNotIn("text", lst[0])
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/drops/{d['id']}", headers={"X-MC-Device": self.laptop})
        with urllib.request.urlopen(r, timeout=5) as resp:
            self.assertIn("no-store", resp.headers["Cache-Control"])
            self.assertEqual(json.loads(resp.read())["text"], "p@ss")

    def test_validation_and_size_cap(self):
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": "x" * 4097}, device=self.phone), 413)
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": "é" * 2049}, device=self.phone), 413)
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": "x" * 4096}, device=self.phone), 200)
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": ""}, device=self.phone), 400)
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": "a", "to": "nobody"}, device=self.phone), 400)
        self.assertEqual(self.hstatus("POST", "/api/drops", {"text": "a", "ttl": -1}, device=self.phone), 400)
        long = self.drop(self.phone, {"text": "a", "ttl": 10 ** 9})
        import calendar
        left = calendar.timegm(time.strptime(long["expires"][:19], "%Y-%m-%dT%H:%M:%S")) - time.time()
        self.assertLessEqual(left, 24 * 3600 + 5)  # capped at 24 h

    def test_ttl_expiry(self):
        d = self.drop(self.phone, {"text": "short", "ttl": 0.6})
        self.assertEqual(len(self.hreq("GET", "/api/drops", device=self.laptop)["drops"]), 1)
        time.sleep(1.0)
        self.assertEqual(self.hreq("GET", "/api/drops", device=self.laptop)["drops"], [])
        self.assertEqual(self.hstatus("GET", f"/api/drops/{d['id']}", device=self.laptop), 404)

    def test_targeting_over_websocket_and_agent_sockets_get_nothing(self):
        ph, lp, tv, ag = (WsTestClient(self.port, cookie=self.phone), WsTestClient(self.port, cookie=self.laptop),
                          WsTestClient(self.port, cookie=self.tv), WsTestClient(self.port, self.token))
        try:
            for c in (ph, lp, tv, ag):
                self.assertEqual(c.recv()["type"], "state")
            d = self.drop(self.phone, {"text": "only laptop", "to": "laptop"})
            self.assertEqual(self.ws_msgs(lp)[0]["type"], "drop")
            self.assertEqual(self.ws_msgs(ph)[0]["row"]["id"], d["id"])  # the sender sees its own
            self.assertEqual(self.ws_msgs(tv, wait=1), [])
            self.assertEqual(self.ws_msgs(ag, wait=1), [])
            self.assertEqual(self.hreq("GET", "/api/drops", device=self.tv)["drops"], [])
            self.assertEqual(self.hstatus("GET", f"/api/drops/{d['id']}", device=self.tv), 404)
            self.assertEqual(self.hstatus("DELETE", f"/api/drops/{d['id']}", device=self.tv), 404)
            self.drop(self.phone, {"text": "everyone"})
            for c in (ph, lp, tv):
                m = self.ws_msgs(c)[0]
                self.assertEqual((m["type"], m["row"]["to"]), ("drop", "all"))
                self.assertNotIn("text", json.dumps(m))
            self.assertEqual(self.ws_msgs(ag, wait=1), [])
        finally:
            for c in (ph, lp, tv, ag):
                c.close()

    def test_burn_after_reading(self):
        d = self.drop(self.phone, {"text": "once", "burn": True})
        self.assertEqual(self.hreq("GET", f"/api/drops/{d['id']}", device=self.phone)["text"], "once")  # the sender peeking does not burn
        lp, tv = WsTestClient(self.port, cookie=self.laptop), WsTestClient(self.port, cookie=self.tv)
        try:
            lp.recv(), tv.recv()
            self.assertEqual(self.hreq("GET", f"/api/drops/{d['id']}", device=self.laptop)["text"], "once")
            for c in (lp, tv):
                m = self.ws_msgs(c)[0]
                self.assertEqual((m["type"], m["id"], m["why"]), ("drop-delete", d["id"], "burned"))
        finally:
            lp.close(), tv.close()
        self.assertEqual(self.hstatus("GET", f"/api/drops/{d['id']}", device=self.tv), 404)

    def test_delete_propagates_and_recipient_can_delete(self):
        d = self.drop(self.phone, {"text": "x"})
        ph, lp = WsTestClient(self.port, cookie=self.phone), WsTestClient(self.port, cookie=self.laptop)
        try:
            ph.recv(), lp.recv()
            self.hreq("DELETE", f"/api/drops/{d['id']}", device=self.laptop)  # a recipient may delete
            for c in (ph, lp):
                self.assertEqual(self.ws_msgs(c)[0], {"type": "drop-delete", "id": d["id"], "why": "deleted"})
        finally:
            ph.close(), lp.close()
        self.assertEqual(self.hreq("GET", "/api/drops", device=self.phone)["drops"], [])

    def test_cookie_writes_need_csrf_and_unpair_removes_drops(self):
        self.assertEqual(self.creq("POST", "/api/drops", {"text": "x"}, cookie=self.phone, csrf=False)[0], 403)
        self.drop(self.phone, {"text": "x", "to": "laptop"})
        self.req("DELETE", "/api/devices/phone")
        self.assertEqual(self.hreq("GET", "/api/drops", device=self.laptop)["drops"], [])


for _n in dir(MissionControlTest):
    if _n.startswith("test_") and _n not in DropTest.__dict__:
        setattr(DropTest, _n, None)


class ProgressParseTest(unittest.TestCase):
    def setUp(self):
        import importlib.machinery
        import importlib.util
        loader = importlib.machinery.SourceFileLoader("mc_cli", str(HERE / "mc"))
        spec = importlib.util.spec_from_loader("mc_cli", loader)
        self.mc = importlib.util.module_from_spec(spec)
        loader.exec_module(self.mc)

    def test_patterns(self):
        p = self.mc.parse_progress
        self.assertEqual(p("[57/240] Building CXX object x.o"), {"done": 57, "total": 240, "unit": "steps"})
        self.assertEqual(p("[ 7/240] Linking"), {"done": 7, "total": 240, "unit": "steps"})
        self.assertEqual(p("      Start  5: foo"), {})
        self.assertEqual(p("12/48 Test #12: vm_boot ......   Passed  1.2 sec"), {"done": 12, "total": 48, "unit": "tests"})
        self.assertEqual(p("  1,234,567  50%  10.00MB/s    0:00:01"), {"done": 1234567, "unit": "bytes", "pct": 50, "total": 2469134})
        self.assertEqual(p("Downloading... 43%"), {"pct": 43.0})
        self.assertEqual(p("\x1b[32m[ 61%]\x1b[0m Built target x"), {"pct": 61.0})
        self.assertEqual(p("error: 250% over budget"), {})
        self.assertEqual(p("nothing here"), {})


if __name__ == "__main__":
    unittest.main(verbosity=2)
