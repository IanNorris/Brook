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

    # ---- pairing and chat
    def hreq(self, method, path, body=None, device=None, bearer=None):
        data = None if body is None else json.dumps(body).encode()
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if device:
            r.add_header("X-MC-Device", device)
        if bearer:
            r.add_header("Authorization", "Bearer " + bearer)
        with urllib.request.urlopen(r, timeout=5) as resp:
            return json.loads(resp.read())

    def hstatus(self, *a, **kw):
        try:
            self.hreq(*a, **kw)
            return 200
        except urllib.error.HTTPError as e:
            return e.code

    def pair(self, name="phone"):
        code = self.req("POST", "/api/pair/code", {})["code"]
        return self.hreq("POST", "/api/pair", {"code": code, "name": name})["token"]

    def test_pairing_code_single_use_and_device_token(self):
        self.assertEqual(self.status_of("POST", "/api/pair/code", {}, auth=False), 401)  # code needs the agent token
        c = self.req("POST", "/api/pair/code", {})
        self.assertRegex(c["code"], r"^[A-Z2-9]{4}-[A-Z2-9]{4}$")
        self.assertEqual(c["ttl"], 600)
        r = self.hreq("POST", "/api/pair", {"code": c["code"].lower(), "name": "Ian phone"})
        self.assertEqual(r["name"], "Ian phone")
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": c["code"], "name": "again"}), 401)  # single use
        tok = r["token"]
        self.assertGreaterEqual(len(tok), 32)
        self.assertEqual(self.hreq("GET", "/api/device", device=tok)["name"], "Ian phone")
        # stored hashed, mode 600, no plaintext token
        raw = (self.dir / "devices.json").read_text()
        self.assertNotIn(tok, raw)
        self.assertEqual(os.stat(self.dir / "devices.json").st_mode & 0o777, 0o600)
        self.assertEqual(self.hstatus("GET", "/api/device"), 401)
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
        wrapper.write_text("import sys, runpy\nsys.path.insert(0, %r)\nimport server\nserver.PAIR_TTL = 1\n"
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
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code, "name": "late"}), 401)
        # five wrong guesses discard every pending code
        code = self.req("POST", "/api/pair/code", {})["code"]
        for _ in range(5):
            self.assertEqual(self.hstatus("POST", "/api/pair", {"code": "AAAA-AAAA"}), 401)
        self.assertEqual(self.hstatus("POST", "/api/pair", {"code": code}), 401)

    def test_messages_post_and_read_with_both_auth_types(self):
        tok = self.pair()
        self.assertEqual(self.hstatus("POST", "/api/messages", {"thread": "coordinator", "text": "hi"}), 401)  # no token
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
        self.assertEqual(self.hstatus("POST", "/api/messages/read", {"thread": "ian"}), 401)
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
        self.assertIn(m1["id"], self.req("GET", "/api/state", auth=False)["messages"])

    def test_messages_websocket_delivery(self):
        tok = self.pair()
        ws = WsTestClient(self.port)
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
        st = self.req("GET", "/api/messages", auth=False)["messages"]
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
        tok = self.hreq("POST", "/api/pair", {"code": code, "name": "laptop"})["token"]
        out, _ = self.mc("devices").communicate(timeout=10)
        self.assertTrue(out.startswith("laptop\t"))
        self.assertNotIn(tok, out)
        self.mc("unpair", "laptop").communicate(timeout=10)
        self.assertEqual(self.hstatus("GET", "/api/device", device=tok), 401)


if __name__ == "__main__":
    unittest.main(verbosity=2)
