#!/usr/bin/env python3
"""Brook Mission Control: a small push-model status board.

Agents, scripts and machines push rows into collections (agents,
machines, tasks, events, shots, jobs, plus acks and summons for summoning Ian) over a JSON HTTP API; browsers watch the board on
`/` and receive every change live over a WebSocket at `/ws`.

Standard library only (asyncio HTTP/1.1 plus a minimal RFC 6455 server), so it
runs on any Python 3.9+ without a nix shell.

Nothing is readable or writable without credentials. Every route needs either the agent token
(`Authorization: Bearer <token>`, from a mode-600 file generated on first run; used by mc and agents) or a paired device.
`mc pair` prints a single-use code; the pairing page (the only thing an unauthenticated browser gets, at `/`) exchanges it
for a device token, which the server sets as an HttpOnly SameSite=Strict cookie (kept hashed in devices.json). The
X-MC-Device header is still accepted for compatibility. Writes made with the cookie also need an `X-MC-CSRF` header.
The agent write token is never given to a page. Only POST /api/pair (rate-limited), POST /api/pair/cookie (header
migration) and a bare /healthz are open.
"""

import argparse
import asyncio
import base64
import datetime as dt
import hashlib
import hmac
import json
import os
import re
import secrets
import ssl
import struct
import sys
import tempfile
import time
import urllib.parse
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from bridge_relay import CLASSES, Relay, display_text, transfer

COLLECTIONS = ("agents", "machines", "tasks", "events", "shots", "acks", "summons", "messages", "jobs", "marks", "decisions")
STAMPED = ("agents", "machines")  # server sets `updated` on every write
MAX_EVENTS = 500
MAX_BODY = 256 * 1024
MAX_SHOTS = 300
MAX_ACKS = 500
MAX_SUMMONS = 100
MAX_MESSAGES = 2000  # newest kept in state; older rows are appended to messages-archive.jsonl
MAX_TEXT = 4000
MAX_MARKS = 1000
MARK_MACHINES = ("rtx", "dell", "host")
HOST_DISK_PATH = "/data"
HOST_DISK_INTERVAL = 60
HOST_DISK_LOW_BYTES = 50 * 1024**3
MAX_MARK_NOTE = 300
JOB_KINDS = ("copy", "deploy", "build", "test", "download", "other")
JOB_STATES = ("running", "done", "failed", "cancelled")
JOB_UNITS = ("bytes", "files", "steps", "tests")
JOB_TEXT = ("title", "agent", "machine", "task", "stage", "detail", "error")
JOB_NUMS = ("pct", "done", "total")
JOB_ACCEPT_PER_S = 4  # updates per job per second that are processed individually; the rest are coalesced
JOB_PUSH_GAP = 0.5  # seconds between WebSocket pushes of one job's progress (2 Hz)
JOB_STALE = 120  # seconds without an update before a running job shows as stale
JOB_KEEP = 600  # seconds a finished job stays on the board before moving to history
JOB_HISTORY = 200
DROP_MAX_BYTES = 4096
DROP_DEFAULT_TTL = 600  # seconds
DROP_MAX_TTL = 24 * 3600
DROP_MAX = 100
ACTIVITY_RING = 200  # recent bridge/step actions kept per machine
BRIDGE_MAX_ACTIVE = 512
BRIDGE_COMMAND_TTL = 3600
BRIDGE_SESSION_TTL = 12 * 3600
ACTIVITY_OPS = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,47}$")
JOB_RATE_WINDOW = 10.0  # seconds of progress samples used for the rate
PAIR_TTL = 600  # seconds a pairing code stays valid
PAIR_MAX_FAILS = 5  # wrong codes before all pending codes are discarded
PAIR_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
DEVICE_HEADER = "x-mc-device"
CSRF_HEADER = "x-mc-csrf"
COOKIE_NAME = "mc_device"
COOKIE_SECURE = False  # set by main() when serving TLS: the device cookie then carries the Secure attribute
COOKIE_MAX_AGE = 400 * 24 * 3600  # browsers cap cookie lifetime at about 400 days
PAIR_IP_FREE = 3  # wrong codes from one address before it starts to back off
PAIR_BACKOFF_MAX = 300  # seconds
PAIR_IP_RESET = 900  # seconds of quiet that forget an address's failures
ACKABLE = ("agents", "tasks", "summons")  # collections a row can be acknowledged in
MAX_MEDIA = 8 * 1024 * 1024
MEDIA_TYPES = {"png": "image/png", "jpg": "image/jpeg", "webp": "image/webp"}
MONTH_RE = re.compile(r"^\d{4}-\d{2}$")
FILE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,120}$")
MAX_ROWS = 2000  # per non-event collection; a runaway script guard
ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,95}$")
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
HERE = Path(__file__).resolve().parent
DEFAULT_DIR = Path("/data/Programming/Brook/notes/mission-control")


PAIR_PAGE = b"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="light dark"><title>Pair this browser</title>
<style>
body{font:16px/1.45 system-ui,sans-serif;max-width:420px;margin:12vh auto;padding:0 16px}
h1{font-size:20px}form{display:grid;gap:10px}
input,button{font:inherit;padding:8px 10px;border:1px solid #8888;border-radius:8px;min-width:0}
button{cursor:pointer}.err{color:#b3261e;min-height:1.4em}.muted{opacity:.7;font-size:14px}
</style></head><body>
<h1>Pair this browser</h1>
<p class="muted">Run <code>mc pair</code> on the host, then enter the code (10 minutes, single use).</p>
<form id="f" hidden>
<input id="code" autocomplete="off" autocapitalize="characters" spellcheck="false" placeholder="Code, e.g. ABCD-2345" aria-label="Pairing code">
<input id="name" autocomplete="off" maxlength="40" placeholder="Device name" aria-label="Device name">
<button type="submit" id="go">Pair</button>
<div class="err" id="err" role="alert"></div>
</form>
<script>
(async () => {
  const f = document.getElementById('f'), err = document.getElementById('err');
  const KEY = 'mc-device';
  const authed = async () => { try { return (await fetch('/api/device', { cache: 'no-store' })).ok; } catch (e) { return false; } };
  let old = ''; try { old = localStorage.getItem(KEY) || ''; } catch (e) { /* storage unavailable */ }
  if (old) {  // a browser paired before cookies: trade its stored token for the cookie once, then forget it
    try {
      const r = await fetch('/api/pair/cookie', { method: 'POST', headers: { 'X-MC-Device': old, 'X-MC-CSRF': '1' } });
      if (r.ok || r.status === 401) { try { localStorage.removeItem(KEY); } catch (e) { /* ignore */ } }
      if (r.ok && await authed()) { location.reload(); return; }
      if (r.ok) err.textContent = 'This browser is paired but is blocking cookies.';
    } catch (e) { /* offline: fall through to the form */ }
  }
  f.hidden = false;
  f.addEventListener('submit', async (e) => {
    e.preventDefault(); err.textContent = '';
    try {
      const r = await fetch('/api/pair', { method: 'POST', headers: { 'Content-Type': 'application/json', 'X-MC-CSRF': '1' },
        body: JSON.stringify({ code: document.getElementById('code').value, name: document.getElementById('name').value || 'browser' }) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) throw new Error(j.error || 'HTTP ' + r.status);
      if (await authed()) location.reload(); else err.textContent = 'Paired, but this browser is blocking cookies.';
    } catch (x) { err.textContent = String(x.message || x); }
  });
})();
</script></body></html>
"""


def now_iso():
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def now_iso_ms():
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


def iso_at(ts):
    return dt.datetime.fromtimestamp(ts, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


def parse_iso(s):
    for fmt in ("%Y-%m-%dT%H:%M:%S.%fZ", "%Y-%m-%dT%H:%M:%SZ"):
        try:
            return dt.datetime.strptime(s, fmt).replace(tzinfo=dt.timezone.utc).timestamp()
        except (ValueError, TypeError):
            pass
    return None


def clean_job(body):
    """Validate a job patch: known fields only, bounded text and numbers. null passes through (deletes the field)."""
    out = {}
    for k, v in body.items():
        if k in JOB_TEXT:
            if v is not None and not isinstance(v, (str, int, float)):
                raise HttpError(400, f"{k} must be text")
            out[k] = None if v is None else str(v)[:300]
        elif k in JOB_NUMS:
            if v is not None:
                if isinstance(v, bool) or not isinstance(v, (int, float)) or v != v or v in (float("inf"), float("-inf")) or v < 0:
                    raise HttpError(400, f"{k} must be a non-negative number or null")
                v = min(v, 1e18)
            out[k] = v
        elif k == "kind":
            out[k] = v if v in JOB_KINDS else "other"
        elif k == "unit":
            if v is not None and v not in JOB_UNITS:
                raise HttpError(400, f"unit must be one of {', '.join(JOB_UNITS)}")
            out[k] = v
        elif k == "state":
            if v not in JOB_STATES:
                raise HttpError(400, f"state must be one of {', '.join(JOB_STATES)}")
            out[k] = v
        elif k == "log":
            if v is not None:
                out[k] = str(v).replace("\r", "").splitlines()[-1][:200] if str(v).strip() else None
        elif k == "log_tail":
            if v is not None and not isinstance(v, list):
                raise HttpError(400, "log_tail must be a list of lines")
            out[k] = None if v is None else [str(x)[:200] for x in v][-5:]
    return out


class HttpError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status
        self.message = message


# --------------------------------------------------------------------------
# State


class Store:
    def __init__(self, path: Path):
        self.path = path
        self.data = {c: {} for c in COLLECTIONS}
        self.seq = 0
        self.mseq = 0
        self.kseq = 0
        self.migrations = {}
        if path.exists():
            raw = json.loads(path.read_text())
            for c in COLLECTIONS:
                rows = raw.get(c, {})
                if isinstance(rows, dict):
                    self.data[c] = {k: v for k, v in rows.items() if isinstance(v, dict)}
            self.seq = int(raw.get("seq", 0))
            self.mseq = int(raw.get("mseq", 0))
            self.kseq = int(raw.get("kseq", 0))
            if isinstance(raw.get("migrations"), dict):
                self.migrations = dict(raw["migrations"])
            for k in self.data["marks"]:
                if k[1:].isdigit():
                    self.kseq = max(self.kseq, int(k[1:]))
            for k in self.data["messages"]:
                if k[1:].isdigit():
                    self.mseq = max(self.mseq, int(k[1:]))
        self.migrated = self.migrate_messages()
        self.needs_save = path.exists() and "ian_read_v1" not in self.migrations
        self.read_migrated = self.migrate_ian_read() if path.exists() else self.mark_migrated()

    def migrate_messages(self):
        """A conversation is the thread between Ian and one party. Old replies sat in a separate
        'ian' thread; move each one from sender X into thread X (to=ian). Returns the count moved."""
        n = 0
        for m in self.data["messages"].values():
            frm = m.get("from")
            if m.get("thread") != "ian":
                continue
            if isinstance(frm, str) and frm not in ("", "ian"):
                m["thread"], m["to"] = frm, "ian"
                n += 1
            elif frm == "ian":  # Ian typed into the old "To Ian" tab: it was a reply to the coordinator
                m["thread"], m["to"] = "coordinator", "coordinator"
                n += 1
        return n

    def mark_migrated(self):
        self.migrations["ian_read_v1"] = now_iso()
        return 0

    def migrate_ian_read(self, max_age_hours=12):
        """One time: read state for Ian is per user (readBy contains 'ian'), and before that fix a
        re-paired browser could show a backlog as unread. Everything addressed to Ian and older than
        max_age_hours counts as read. Returns the count marked. Runs once (recorded in 'migrations')."""
        if "ian_read_v1" in self.migrations:
            return 0
        cutoff = time.time() - max_age_hours * 3600
        n = 0
        for m in self.data["messages"].values():
            if m.get("from") == "ian" or "ian" in (m.get("readBy") or []):
                continue
            if m.get("to") != "ian" and m.get("thread") != "ian":
                continue
            try:
                at = dt.datetime.fromisoformat(str(m.get("at")).replace("Z", "+00:00")).timestamp()
            except ValueError:
                at = 0  # no usable timestamp: treat as old
            if at < cutoff:
                m["readBy"] = list(m.get("readBy") or []) + ["ian"]
                n += 1
        self.mark_migrated()
        return n

    def snapshot(self):
        return {"seq": self.seq, "mseq": self.mseq, "kseq": self.kseq, "migrations": self.migrations, **self.data}

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix=".state-", suffix=".tmp", dir=self.path.parent)
        try:
            with os.fdopen(fd, "w") as f:
                json.dump(self.snapshot(), f, indent=1, sort_keys=True)
                f.write("\n")
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, self.path)
        except BaseException:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
            raise

    def trim_events(self):
        """Keep the newest MAX_EVENTS events; return the ids dropped."""
        ev = self.data["events"]
        if len(ev) <= MAX_EVENTS:
            return []
        order = sorted(ev, key=lambda k: (str(ev[k].get("at", "")), k))
        drop = order[: len(ev) - MAX_EVENTS]
        for k in drop:
            del ev[k]
        return drop


class Raw:
    """A non-JSON response body with its own type and extra headers."""

    def __init__(self, data, ctype, extra=""):
        self.data, self.ctype, self.extra = data, ctype, extra


def sniff_image(b):
    """Return (ext, width, height) from magic bytes, or None. Dimensions may be None."""
    if b[:8] == b"\x89PNG\r\n\x1a\n":
        w = h = None
        if len(b) >= 24 and b[12:16] == b"IHDR":
            w, h = struct.unpack(">II", b[16:24])
        return "png", w, h
    if b[:3] == b"\xff\xd8\xff":
        w = h = None
        i = 2
        try:
            while i + 9 < len(b):
                if b[i] != 0xFF:
                    i += 1
                    continue
                m = b[i + 1]
                if m == 0xFF:
                    i += 1
                    continue
                if m in (0xD8, 0x01) or 0xD0 <= m <= 0xD7:
                    i += 2
                    continue
                (n,) = struct.unpack(">H", b[i + 2:i + 4])
                if 0xC0 <= m <= 0xCF and m not in (0xC4, 0xC8, 0xCC):
                    h, w = struct.unpack(">HH", b[i + 5:i + 9])
                    break
                i += 2 + n
        except struct.error:
            pass
        return "jpg", w, h
    if b[:4] == b"RIFF" and b[8:12] == b"WEBP":
        w = h = None
        try:
            kind = b[12:16]
            if kind == b"VP8X":
                w = 1 + int.from_bytes(b[24:27], "little")
                h = 1 + int.from_bytes(b[27:30], "little")
            elif kind == b"VP8L" and b[20] == 0x2F:
                v = int.from_bytes(b[21:25], "little")
                w, h = (v & 0x3FFF) + 1, ((v >> 14) & 0x3FFF) + 1
            elif kind == b"VP8 " and b[23:26] == b"\x9d\x01\x2a":
                w = int.from_bytes(b[26:28], "little") & 0x3FFF
                h = int.from_bytes(b[28:30], "little") & 0x3FFF
        except (IndexError, ValueError):
            pass
        return "webp", w, h
    return None


def check_collection(c):
    if c not in COLLECTIONS:
        raise HttpError(404, f"unknown collection {c!r}; use one of {', '.join(COLLECTIONS)}")


def check_id(i):
    if not ID_RE.match(i):
        raise HttpError(400, "id must be 1-96 chars of letters, digits, . _ : - (starting alnum)")


def merge(row, patch):
    """Shallow JSON merge patch: keys replace, null deletes."""
    out = dict(row)
    for k, v in patch.items():
        if v is None:
            out.pop(k, None)
        else:
            out[k] = v
    return out


def slug(s):
    s = re.sub(r"[^a-z0-9]+", "-", str(s).lower()).strip("-")
    return (s or "event")[:40]


# --------------------------------------------------------------------------
# WebSocket (server side, text frames only)


class WsClient:
    def __init__(self, reader, writer):
        self.reader = reader
        self.writer = writer
        self.closed = False
        self.device = None  # paired device this socket authenticated as (None for the agent token)
        self.lock = asyncio.Lock()

    async def send_frame(self, opcode, payload: bytes):
        n = len(payload)
        if n < 126:
            head = struct.pack("!BB", 0x80 | opcode, n)
        elif n < 65536:
            head = struct.pack("!BBH", 0x80 | opcode, 126, n)
        else:
            head = struct.pack("!BBQ", 0x80 | opcode, 127, n)
        async with self.lock:
            self.writer.write(head + payload)
            await self.writer.drain()

    async def send_json(self, obj):
        await self.send_frame(0x1, json.dumps(obj, separators=(",", ":")).encode())

    async def read_frame(self):
        b1, b2 = await self.reader.readexactly(2)
        opcode = b1 & 0x0F
        masked = b2 & 0x80
        n = b2 & 0x7F
        if n == 126:
            (n,) = struct.unpack("!H", await self.reader.readexactly(2))
        elif n == 127:
            (n,) = struct.unpack("!Q", await self.reader.readexactly(8))
        if n > 65536:
            raise ConnectionError("frame too large")
        mask = await self.reader.readexactly(4) if masked else b"\0\0\0\0"
        data = bytearray(await self.reader.readexactly(n))
        for i in range(n):
            data[i] ^= mask[i & 3]
        return opcode, bytes(data)


# --------------------------------------------------------------------------
# Server


class App:
    def __init__(self, store: Store, token: str, page: Path, media: Path, data_dir: Path = None):
        self.store = store
        self.data_dir = Path(data_dir) if data_dir else store.path.parent
        self.devices_path = self.data_dir / "devices.json"
        self.devices = self.load_devices()
        self.pair_codes = {}  # code -> expiry (monotonic)
        self.pair_fails = 0
        self.pair_ips = {}  # ip -> [consecutive fails, blocked until (monotonic), last fail (monotonic)]
        self.media = media
        self.token = token
        self.page = page
        self.clients = set()
        self.clock = time.time  # tests substitute a fake clock
        self.host_disk = None
        self.job_meta = {}  # id -> {"accepted": [ts], "samples": [(ts, done)], "pushed": ts, "timer": handle}
        self.jobs_history_path = self.data_dir / "jobs-history.json"
        self.state_dirty = False
        self.push_meta = {}  # (coll, id) -> {"pushed": ts, "timer": handle}: 2 Hz cap for agent steps and machine activity
        self.activity_path = self.data_dir / "activity.json"
        self.activity = self.load_activity()  # machine id -> [rows], oldest first
        self.activity_dirty = False
        self.bridge_commands = {}
        self.bridge_sessions = {}
        self.relay = None
        self.relay_snapshot = {}
        self.decision_changed = asyncio.Condition()
        self.drops = {}  # id -> drop; MEMORY ONLY, never saved, never in state/events/archive/logs; restart wipes them

    def snapshot(self):
        return {**self.store.snapshot(), "host_disk": self.host_disk, "bridge_status": self.bridge_status()}

    async def refresh_host_disk(self):
        try:
            info = await asyncio.to_thread(os.statvfs, HOST_DISK_PATH)
            free_bytes = info.f_bavail * (info.f_frsize or info.f_bsize)
        except OSError:
            free_bytes = None
        self.host_disk = {
            "at": iso_at(self.clock()),
            "free_bytes": free_bytes,
            "low": free_bytes is not None and free_bytes < HOST_DISK_LOW_BYTES,
        }
        await self.broadcast({"type": "host_disk", "disk": self.host_disk})

    async def host_disk_loop(self):
        while True:
            await asyncio.sleep(HOST_DISK_INTERVAL)
            await self.refresh_host_disk()

    # ---- broadcasting
    async def broadcast(self, msg):
        dead = []
        for c in list(self.clients):
            try:
                await asyncio.wait_for(c.send_json(msg), 5)
            except Exception:
                dead.append(c)
        for c in dead:
            self.drop(c)

    def drop(self, c):
        self.clients.discard(c)
        c.closed = True
        try:
            c.writer.close()
        except Exception:
            pass

    async def commit(self, changes, save=True):
        """changes: list of ("put", coll, id, row) / ("delete", coll, id). save=False defers the disk write
        (job progress ticks); the job loop writes the state out within a few seconds."""
        self.store.seq += 1
        if save:
            self.store.save()
            self.state_dirty = False
        else:
            self.state_dirty = True
        seq = self.store.seq
        for ch in changes:
            if ch[0] == "put":
                await self.broadcast({"type": "put", "seq": seq, "collection": ch[1], "id": ch[2], "row": ch[3]})
            else:
                await self.broadcast({"type": "delete", "seq": seq, "collection": ch[1], "id": ch[2]})


    # ---- pairing and devices
    def load_devices(self):
        try:
            d = json.loads(self.devices_path.read_text())
            return {k: v for k, v in d.items() if isinstance(v, dict) and isinstance(v.get("hash"), str)}
        except (OSError, ValueError, AttributeError):
            return {}

    def save_devices(self):
        self.data_dir.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix=".devices-", suffix=".tmp", dir=self.data_dir)
        try:
            os.fchmod(fd, 0o600)
            with os.fdopen(fd, "w") as f:
                json.dump(self.devices, f, indent=1, sort_keys=True)
                f.write("\n")
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, self.devices_path)
        except BaseException:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
            raise

    def lookup_device(self, tok):
        tok = (tok or "").strip()
        if not tok:
            return None
        h = hashlib.sha256(tok.encode()).hexdigest()
        found = None
        for name, d in self.devices.items():  # no early exit: constant-ish time
            if hmac.compare_digest(d["hash"], h):
                found = name
        return found

    @staticmethod
    def cookie_token(headers):
        for part in headers.get("cookie", "").split(";"):
            k, _, v = part.strip().partition("=")
            if k == COOKIE_NAME:
                return v.strip()
        return ""

    def device_via(self, headers):
        """(name, via) of the paired device in the X-MC-Device header or the cookie, else (None, None)."""
        name = self.lookup_device(headers.get(DEVICE_HEADER, ""))
        if name is not None:
            return name, "header"
        name = self.lookup_device(self.cookie_token(headers))
        return (name, "cookie") if name is not None else (None, None)

    def device_name(self, headers):
        return self.device_via(headers)[0]

    def identify(self, headers):
        """('agent', None, None) for the Bearer token, ('device', name, 'header'|'cookie'), or None."""
        if self.is_agent(headers):
            return ("agent", None, None)
        name, via = self.device_via(headers)
        return ("device", name, via) if name is not None else None

    @staticmethod
    def cookie_header(tok, max_age=COOKIE_MAX_AGE):
        return f"Set-Cookie: {COOKIE_NAME}={tok}; HttpOnly; SameSite=Strict; Path=/; Max-Age={max_age}{'; Secure' if COOKIE_SECURE else ''}\r\n"

    def is_agent(self, headers):
        got = headers.get("authorization", "")
        return got.startswith("Bearer ") and hmac.compare_digest(got[7:].strip().encode(), self.token.encode())

    def new_pair_code(self):
        now = time.monotonic()
        self.pair_codes = {c: t for c, t in self.pair_codes.items() if t > now}
        raw = "".join(secrets.choice(PAIR_ALPHABET) for _ in range(8))
        code = raw[:4] + "-" + raw[4:]
        self.pair_codes[code] = now + PAIR_TTL
        expires = (dt.datetime.now(dt.timezone.utc) + dt.timedelta(seconds=PAIR_TTL)).strftime("%Y-%m-%dT%H:%M:%SZ")
        self.pair_fails = 0
        return {"code": code, "expires": expires, "ttl": PAIR_TTL}

    def pair_ip_gate(self, ip):
        now = time.monotonic()
        if len(self.pair_ips) > 1000:
            self.pair_ips = {k: v for k, v in self.pair_ips.items() if now - v[2] < PAIR_IP_RESET}
        e = self.pair_ips.get(ip)
        if e and now - e[2] > PAIR_IP_RESET:
            del self.pair_ips[ip]
        elif e and e[1] > now:
            raise HttpError(429, f"too many wrong codes from this address; wait {int(e[1] - now) + 1}s")

    def pair_ip_fail(self, ip):
        now = time.monotonic()
        e = self.pair_ips.setdefault(ip, [0, 0.0, now])
        e[0] += 1
        e[2] = now
        if e[0] >= PAIR_IP_FREE:
            e[1] = now + min(PAIR_BACKOFF_MAX, 2 ** (e[0] - PAIR_IP_FREE + 1))

    def pair(self, body, ip=""):
        self.pair_ip_gate(ip)
        code = str(body.get("code", "")).strip().upper().replace(" ", "")
        if len(code) == 8:
            code = code[:4] + "-" + code[4:]
        name = re.sub(r"\s+", " ", str(body.get("name", "")).strip())[:40] or "browser"
        now = time.monotonic()
        self.pair_codes = {c: t for c, t in self.pair_codes.items() if t > now}
        ok = None
        for c in self.pair_codes:  # compare against every code
            if hmac.compare_digest(c.encode(), code.encode()):
                ok = c
        if ok is None:
            self.pair_ip_fail(ip)
            self.pair_fails += 1
            if self.pair_fails >= PAIR_MAX_FAILS:
                self.pair_codes.clear()
                self.pair_fails = 0
            raise HttpError(401, "pairing code is wrong, expired or already used")
        self.pair_ips.pop(ip, None)
        del self.pair_codes[ok]  # single use
        base, n = name, 1
        while name in self.devices:
            n += 1
            name = f"{base[:36]}-{n}"
        tok = secrets.token_urlsafe(32)
        self.devices[name] = {"hash": hashlib.sha256(tok.encode()).hexdigest(), "created": now_iso()}
        self.save_devices()
        return {"token": tok, "name": name}

    def unpair(self, name):
        if name not in self.devices:
            raise HttpError(404, "no such device")
        del self.devices[name]
        self.save_devices()
        for k in [k for k, d in self.drops.items() if name in d["cts"]]:
            del self.drops[k]
        for c in list(self.clients):  # a revoked device's live sockets die with its token
            if c.device == name:
                self.drop(c)
        return {"deleted": name}

    # ---- messages
    def message_filter(self, query):
        thread = query.get("thread", [""])[0]
        since = query.get("since", [""])[0]
        frm = query.get("from", [""])[0]
        unread_by = query.get("unread_by", [""])[0]
        out = []
        for mid, m in self.store.data["messages"].items():
            if thread and m.get("thread") != thread:
                continue
            if since and not mid > since:
                continue
            if frm and m.get("from") != frm:
                continue
            if unread_by and (m.get("from") == unread_by or unread_by in (m.get("readBy") or [])):
                continue
            out.append(dict(m, id=mid))
        out.sort(key=lambda m: m["id"])
        try:
            limit = int(query.get("limit", ["0"])[0])
        except ValueError:
            limit = 0
        if limit > 0:
            out = out[-limit:]
        return {"messages": out}

    async def post_message(self, headers, body):
        dev = self.device_name(headers)
        if dev is not None:
            who = "ian"
        elif self.is_agent(headers):
            who = body.get("from")
            if not isinstance(who, str) or not ID_RE.match(who):
                raise HttpError(400, "'from' must be an agent id")
            if who == "ian":
                raise HttpError(403, "'ian' is reserved for paired browsers")
        else:
            raise HttpError(401, "sending needs a paired browser (X-MC-Device) or Authorization: Bearer <token>")
        thread, text, to = body.get("thread"), body.get("text"), body.get("to")
        if not isinstance(thread, str) or not ID_RE.match(thread):
            raise HttpError(400, "'thread' must be coordinator, an agent id, codex or all")
        if dev is not None:
            to = thread
        else:
            if to is not None and (not isinstance(to, str) or not ID_RE.match(to)):
                raise HttpError(400, "'to' must be an id such as ian")
            if thread == "ian":  # legacy: `say ian` replies in the sender's own thread
                thread, to = who, "ian"
            to = to or thread
        if not isinstance(text, str) or not text.strip():
            raise HttpError(400, "message needs non-empty 'text'")
        if len(text) > MAX_TEXT:
            raise HttpError(400, f"text too long (max {MAX_TEXT} chars)")
        self.store.mseq += 1
        mid = f"m{self.store.mseq:09d}"
        row = {"thread": thread, "from": who, "to": to, "text": text, "at": now_iso_ms()}
        if dev is not None:
            row["device"] = dev
        self.store.data["messages"][mid] = row
        changes = [("put", "messages", mid, row)]
        dropped = self.trim_messages()
        changes += [("delete", "messages", d) for d in dropped]
        await self.commit(changes)
        return {"id": mid, "row": row}

    async def post_mark(self, headers, body):
        """POST /api/marks {client_at?, note?, machine?, thread?}: Ian's "now". Paired devices only.
        The server stamps `at` (ms) the instant the request is handled; `client_at` is the device's own clock."""
        at_ms = time.time()
        dev = self.device_name(headers)
        if dev is None:
            raise HttpError(403, "only a paired device can mark")
        note = body.get("note", "")
        if note is None:
            note = ""
        if not isinstance(note, str) or len(note) > MAX_MARK_NOTE:
            raise HttpError(400, f"'note' must be a one-line string (max {MAX_MARK_NOTE} chars)")
        note = " ".join(note.split())
        machine, thread, cat = body.get("machine"), body.get("thread"), body.get("client_at")
        if machine is not None and (not isinstance(machine, str) or not ID_RE.match(machine)):
            raise HttpError(400, "'machine' must be a machine id (rtx, dell, host)")
        if thread is not None and (not isinstance(thread, str) or not ID_RE.match(thread)):
            raise HttpError(400, "'thread' must be a thread id")
        if isinstance(cat, (int, float)) and not isinstance(cat, bool):
            cat = iso_at(cat / 1000.0) if 0 < cat < 4e12 else None  # epoch ms from Date.now()
        elif isinstance(cat, str):
            cat = cat[:40] if parse_iso(cat) is not None else None
        else:
            cat = None
        self.store.kseq += 1
        mid = f"k{self.store.kseq:09d}"
        row = {"at": iso_at(at_ms), "device": dev}
        if cat:
            row["client_at"] = cat
        if note:
            row["note"] = note
        if machine:
            row["machine"] = machine.lower()
        if thread:
            row["thread"] = thread
        self.store.data["marks"][mid] = row
        changes = [("put", "marks", mid, row)]
        changes += [("delete", "marks", d) for d in self.trim_by_at("marks", MAX_MARKS)]
        await self.commit(changes)
        return {"id": mid, "row": row}

    async def update_mark(self, headers, body):
        """POST /api/marks/update {id, note?, machine?}: the quick note box that pops up after a press.
        Only the pressing device, and never the timestamps."""
        dev = self.device_name(headers)
        mid, row = body.get("id"), None
        if dev is None:
            raise HttpError(403, "only a paired device can edit a mark")
        if isinstance(mid, str):
            row = self.store.data["marks"].get(mid)
        if row is None:
            raise HttpError(404, "no such mark")
        if row.get("device") != dev:
            raise HttpError(403, "a mark can only be edited by the device that made it")
        if "note" in body:
            note = body["note"] or ""
            if not isinstance(note, str) or len(note) > MAX_MARK_NOTE:
                raise HttpError(400, f"'note' must be a one-line string (max {MAX_MARK_NOTE} chars)")
            note = " ".join(note.split())
            row.pop("note", None)
            if note:
                row["note"] = note
        if "machine" in body:
            machine = body["machine"]
            if machine in (None, ""):
                row.pop("machine", None)
            elif isinstance(machine, str) and ID_RE.match(machine):
                row["machine"] = machine.lower()
            else:
                raise HttpError(400, "'machine' must be a machine id (rtx, dell, host)")
        await self.commit([("put", "marks", mid, row)])
        return {"id": mid, "row": row}

    def trim_messages(self):
        rows = self.store.data["messages"]
        if len(rows) <= MAX_MESSAGES:
            return []
        drop = sorted(rows)[: len(rows) - MAX_MESSAGES]
        self.data_dir.mkdir(parents=True, exist_ok=True)
        with open(self.data_dir / "messages-archive.jsonl", "a") as out:
            for k in drop:
                out.write(json.dumps({"id": k, **rows.pop(k)}, sort_keys=True) + "\n")
            out.flush()
            os.fsync(out.fileno())
        return drop

    async def read_messages(self, headers, body):
        dev = self.device_name(headers)
        if dev is not None:
            by = "ian"
        elif self.is_agent(headers):
            by = body.get("by")
            if not isinstance(by, str) or not ID_RE.match(by):
                raise HttpError(400, "'by' must be an agent id")
        else:
            raise HttpError(401, "marking read needs a paired browser or the agent token")
        thread = body.get("thread")
        every = body.get("all") is True  # mark every thread read ("Mark all read")
        if not every and (not isinstance(thread, str) or not ID_RE.match(thread)):
            raise HttpError(400, "'thread' is required (or all: true)")
        only = body.get("id")  # optional: mark just this one message, not the whole thread
        if only is not None and (not isinstance(only, str) or not ID_RE.match(only)):
            raise HttpError(400, "'id' must be a message id")
        changes = []
        for mid, m in self.store.data["messages"].items():
            if (only is not None and mid != only) or (not every and m.get("thread") != thread) or m.get("from") == by or by in (m.get("readBy") or []):
                continue
            m["readBy"] = list(m.get("readBy") or []) + [by]
            m["readAt"] = dict(m.get("readAt") or {}, **{by: now_iso_ms()})  # lets the chat rank threads by when Ian last read in them
            changes.append(("put", "messages", mid, m))
        if changes:
            await self.commit(changes)
        return {"marked": len(changes), "by": by}

    # ---- mutations
    def authorize(self, headers):
        got = headers.get("authorization", "")
        if not got.startswith("Bearer ") or not hmac.compare_digest(got[7:].strip().encode(), self.token.encode()):
            raise HttpError(401, "writes need Authorization: Bearer <token>")

    def stamp(self, coll, row):
        if coll in STAMPED:
            row["updated"] = now_iso()
        if coll == "events" and "at" not in row:
            row["at"] = now_iso()
        return row

    def room_for(self, coll, rid):
        rows = self.store.data[coll]
        if coll != "events" and rid not in rows and len(rows) >= MAX_ROWS:
            raise HttpError(507, f"{coll} is full ({MAX_ROWS} rows)")

    async def put(self, coll, rid, body, replace):
        if coll == "jobs":
            return await self.put_job(rid, body, replace)
        rows = self.store.data[coll]
        self.room_for(coll, rid)
        base = {} if replace else rows.get(rid, {})
        row = merge(base, body) if not replace else {k: v for k, v in body.items() if v is not None}
        row = self.stamp(coll, row)
        if coll == "agents" and "archived" not in body:
            row.pop("archived", None)  # reporting again brings an archived agent back
        if coll == "tasks" and row.get("status") == "done" and rows.get(rid, {}).get("status") != "done" and "closedAt" not in body:
            row["closedAt"], row["closedBy"] = now_iso(), "agent"
        if coll == "agents" and isinstance(body.get("step"), str) and body["step"]:
            row["step_at"] = now_iso()
        rows[rid] = row
        changes = [("put", coll, rid, row)]
        if coll == "agents" and row.get("machine") and row.get("step_at") and "step" in body:
            changes += self.touch_machine(row["machine"], rid, row.get("step"), self.clock())
        if coll == "events":
            changes += [("delete", "events", d) for d in self.store.trim_events()]
        await self.commit(changes)
        return {"id": rid, "row": row}

    # ---- drops: Ian-only ephemeral notes between his own paired devices (devices only, memory only, end-to-end encrypted)
    # The browsers encrypt: an ephemeral ECDH P-256 key per recipient, HKDF-SHA256, AES-256-GCM. The server only ever holds
    # ciphertext and each device's PUBLIC key, so it cannot read a drop. Nothing here is saved or logged.
    @staticmethod
    def key_fp(pub_b64):
        h = hashlib.sha256(base64.b64decode(pub_b64)).hexdigest()
        return "-".join(h[i:i + 4] for i in range(0, 16, 4))

    @staticmethod
    def check_b64(v, what, lo, hi):
        if not isinstance(v, str) or not re.fullmatch(r"[A-Za-z0-9+/]+={0,2}", v):
            raise HttpError(400, f"{what} must be base64")
        try:
            n = len(base64.b64decode(v, validate=True))
        except ValueError:
            raise HttpError(400, f"{what} must be base64")
        if not lo <= n <= hi:
            raise HttpError(400, f"{what} has a bad length")
        return v

    def device_pub(self, name):
        return (self.devices.get(name) or {}).get("pub")

    def drop_meta(self, d):
        """What may be pushed or listed: no content, only who/when."""
        return {"id": d["id"], "from": d["from"], "from_fp": d["from_fp"], "to": d["to"], "created": iso_at(d["created"]),
                "expires": iso_at(d["expires"]), "burn": d["burn"]}

    def drop_names(self, d):
        """Devices that may see this drop: exactly those it was encrypted for."""
        return set(d["cts"])

    async def send_devices(self, names, msg):
        """Deliver to the WebSockets of the named paired devices only (never to agent-token sockets)."""
        for c in list(self.clients):
            if c.device is not None and c.device in names:
                try:
                    await asyncio.wait_for(c.send_json(msg), 5)
                except Exception:
                    self.drop(c)

    def purge_expired_drops(self):
        now = self.clock()
        gone = [d for d in self.drops.values() if d["expires"] <= now]
        for d in gone:
            del self.drops[d["id"]]
        return gone

    async def sweep_drops(self):
        for d in self.purge_expired_drops():
            await self.send_devices(self.drop_names(d), {"type": "drop-delete", "id": d["id"], "why": "expired"})

    async def drops_route(self, method, who, parts, body):
        if who[0] != "device":
            raise HttpError(403, "drops are for paired devices only")
        me = who[1]
        await self.sweep_drops()
        nostore = "Cache-Control: no-store\r\n"

        def out(status, obj):
            return status, Raw(json.dumps(obj).encode() + b"\n", "application/json", nostore)
        if parts[2:] == ["key"] and method == "POST":  # register this device's public key
            if not isinstance(body, dict):
                raise HttpError(400, "body must be a JSON object")
            pub = self.check_b64(body.get("pub"), "pub", 65, 65)
            if base64.b64decode(pub)[0] != 4:
                raise HttpError(400, "pub must be an uncompressed P-256 point")
            self.devices[me]["pub"] = pub
            self.save_devices()
            return out(200, {"fp": self.key_fp(pub)})
        if len(parts) == 2:
            if method == "GET":
                mine = [self.drop_meta(d) for d in self.drops.values() if me in d["cts"]]
                return out(200, {"drops": sorted(mine, key=lambda m: m["created"])})
            if method == "POST":
                if not isinstance(body, dict):
                    raise HttpError(400, "body must be a JSON object")
                if "text" in body:
                    raise HttpError(400, "drops are end-to-end encrypted: send 'ciphertexts', never plaintext")
                to = body.get("to", "all")
                if to != "all" and to not in self.devices:
                    raise HttpError(400, "'to' must be 'all' or a paired device name")
                if not self.device_pub(me):
                    raise HttpError(409, "this device has no Drop key yet: set up this device for Drop")
                want = {n for n, dv in self.devices.items() if dv.get("pub")} if to == "all" else {to}
                if to != "all" and not self.device_pub(to):
                    raise HttpError(409, f"{to} has no Drop key yet: set up that device for Drop")
                want.add(me)
                cts = body.get("ciphertexts")
                if not isinstance(cts, dict) or set(cts) != want:
                    raise HttpError(400, "'ciphertexts' must hold exactly one entry per recipient device: " + ", ".join(sorted(want)))
                clean = {}
                for n, c in cts.items():
                    if not isinstance(c, dict):
                        raise HttpError(400, "each ciphertext must be an object {epk, iv, ct}")
                    clean[n] = {"epk": self.check_b64(c.get("epk"), "epk", 65, 65), "iv": self.check_b64(c.get("iv"), "iv", 12, 12),
                                "ct": self.check_b64(c.get("ct"), "ct", 17, DROP_MAX_BYTES + 16)}
                ttl = body.get("ttl", DROP_DEFAULT_TTL)
                if isinstance(ttl, bool) or not isinstance(ttl, (int, float)) or ttl <= 0:
                    raise HttpError(400, "'ttl' must be a positive number of seconds")
                ttl = min(float(ttl), DROP_MAX_TTL)
                burn = body.get("burn", False)
                if not isinstance(burn, bool):
                    raise HttpError(400, "'burn' must be true or false")
                if len(self.drops) >= DROP_MAX:
                    raise HttpError(507, "too many drops waiting")
                now = self.clock()
                d = {"id": secrets.token_urlsafe(9), "from": me, "from_fp": self.key_fp(self.device_pub(me)), "to": to, "cts": clean,
                     "created": now, "expires": now + ttl, "burn": burn}
                self.drops[d["id"]] = d
                meta = self.drop_meta(d)
                await self.send_devices(self.drop_names(d), {"type": "drop", "row": meta})
                return out(201, meta)
        if len(parts) == 3 and parts[2] == "devices" and method == "GET":  # who can receive, with public keys and fingerprints
            devs = [{"name": n, "fp": self.key_fp(dv["pub"]) if dv.get("pub") else None, "pub": dv.get("pub")}
                    for n, dv in sorted(self.devices.items())]
            return out(200, {"me": me, "devices": devs})
        if len(parts) == 3:
            d = self.drops.get(parts[2])
            if d is None or me not in d["cts"]:
                raise HttpError(404, "no such drop")
            if method == "GET":  # reveal: the caller's own ciphertext (still encrypted) leaves the server
                res = dict(self.drop_meta(d), ciphertext=d["cts"][me])
                if d["burn"] and me != d["from"]:
                    del self.drops[d["id"]]
                    await self.send_devices(self.drop_names(d), {"type": "drop-delete", "id": d["id"], "why": "burned"})
                return out(200, res)
            if method == "DELETE":
                del self.drops[d["id"]]
                await self.send_devices(self.drop_names(d), {"type": "drop-delete", "id": d["id"], "why": "deleted"})
                return out(200, {"deleted": d["id"]})
        raise HttpError(405 if len(parts) in (2, 3) else 404, "method not allowed")

    # ---- agent steps and machine activity
    def load_activity(self):
        try:
            d = json.loads(self.activity_path.read_text())
            return {k: [r for r in v if isinstance(r, dict)][-ACTIVITY_RING:] for k, v in d.items() if isinstance(v, list)}
        except (OSError, ValueError, AttributeError):
            return {}

    def save_activity(self):
        fd, tmp = tempfile.mkstemp(prefix=".activity-", suffix=".tmp", dir=self.data_dir)
        try:
            with os.fdopen(fd, "w") as f:
                json.dump(self.activity, f, separators=(",", ":"))
            os.replace(tmp, self.activity_path)
        except BaseException:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
            raise
        self.activity_dirty = False

    def find_machine(self, name):
        rows = self.store.data["machines"]
        if name in rows:
            return name
        low = str(name).lower()
        for k, m in rows.items():
            if k.lower() == low or str(m.get("name", "")).lower() == low:
                return k
        return None

    def touch_machine(self, machine, agent, text, now):
        """Stamp a machine row with the latest agent activity; returns the changes to broadcast (not yet sent)."""
        mid = self.find_machine(machine)
        if mid is None:
            return []
        row = self.store.data["machines"][mid]
        row["last_activity"] = iso_at(now)
        row["active_agent"] = agent
        if text:
            row["active_step"] = str(text)[:200]
        return [("put", "machines", mid, row)]

    async def commit_throttled(self, changes):
        """Commit changes, but push each (coll, id) at most every JOB_PUSH_GAP seconds; the newest row wins."""
        now = self.clock()
        send = []
        for ch in changes:
            if ch[0] != "put":
                send.append(ch)
                continue
            meta = self.push_meta.setdefault((ch[1], ch[2]), {})
            if now - meta.get("pushed", 0) >= JOB_PUSH_GAP:
                t = meta.pop("timer", None)
                if t:
                    t.cancel()
                meta["pushed"] = now
                send.append(ch)
            elif "timer" not in meta:
                key = (ch[1], ch[2])
                meta["timer"] = asyncio.get_running_loop().call_later(
                    JOB_PUSH_GAP - (now - meta["pushed"]), lambda k=key: asyncio.ensure_future(self.flush_row(*k)))
        self.state_dirty = True
        if send:
            await self.commit(send, save=False)
        else:
            self.store.seq += 1

    async def flush_row(self, coll, rid):
        meta = self.push_meta.get((coll, rid), {})
        meta.pop("timer", None)
        row = self.store.data[coll].get(rid)
        if row is not None:
            meta["pushed"] = self.clock()
            await self.commit([("put", coll, rid, row)], save=False)

    def agent_row(self, agent, machine=None, create=False):
        rows = self.store.data["agents"]
        if agent not in rows:
            if not create:
                return None
            self.room_for("agents", agent)
            rows[agent] = {"name": agent, "status": "running"}
        row = rows[agent]
        if machine and not row.get("machine"):
            row["machine"] = machine
        return row

    def check_agent_id(self, v, what="agent"):
        if not isinstance(v, str) or not ID_RE.match(v):
            raise HttpError(400, f"'{what}' must be an agent id")
        return v

    async def post_step(self, body):
        """POST /api/step {agent, text, machine?, task?, goal?}: the cheap 'what I am doing now' update."""
        agent = self.check_agent_id(body.get("agent"))
        text = body.get("text")
        if not isinstance(text, str) or not text.strip():
            raise HttpError(400, "step needs non-empty 'text'")
        machine = body.get("machine")
        if machine is not None and (not isinstance(machine, str) or len(machine) > 96):
            raise HttpError(400, "'machine' must be a machine id")
        now = self.clock()
        row = self.agent_row(agent, machine, create=True)
        row["step"], row["step_at"], row["updated"] = text.strip()[:300], iso_at(now), now_iso()
        row.pop("archived", None)
        for k in ("task", "goal"):
            if isinstance(body.get(k), str) and body[k].strip():
                row[k] = body[k].strip()[:300]
        if machine:
            row["machine"] = machine
        changes = [("put", "agents", agent, row)]
        if row.get("machine"):
            changes += self.touch_machine(row["machine"], agent, row["step"], now)
        await self.commit_throttled(changes)
        return {"id": agent, "row": row}

    def bridge_status(self, machine=None):
        status = {}
        for field, source in (("commands", self.bridge_commands), ("sessions", self.bridge_sessions)):
            for rid, row in reversed(source.items()):
                mid = row["machine"]
                if machine is not None and mid != machine:
                    continue
                target = status.setdefault(mid, {"commands": [], "sessions": []})
                target[field].append({k: v for k, v in dict(row, id=rid).items() if k != "_expires"})
        if self.relay:
            for mid, leases in self.relay.leases.snapshot().items():
                if machine is None or mid == machine:
                    status.setdefault(mid, {"commands": [], "sessions": []})["leases"] = leases
        return status

    async def push_bridge_status(self, mid):
        await self.broadcast({"type": "bridge_status", "machine": mid,
                              "status": self.bridge_status(mid).get(mid)})

    async def sweep_bridge_status(self):
        dirty = set()
        now = self.clock()
        for source in (self.bridge_commands, self.bridge_sessions):
            for rid, row in list(source.items()):
                if row["_expires"] <= now:
                    dirty.add(row["machine"])
                    del source[rid]
        if self.relay:
            snapshot = self.relay.leases.snapshot()
            dirty.update(mid for mid in snapshot if snapshot[mid] != self.relay_snapshot.get(mid))
            self.relay_snapshot = snapshot
        for mid in sorted(dirty):
            await self.push_bridge_status(mid)

    async def post_activity(self, body):
        """POST /api/activity {agent, machine, op, summary, ok, ms}: one debug-bridge action."""
        agent = self.check_agent_id(body.get("agent"))
        machine, op, summary = body.get("machine"), body.get("op"), body.get("summary")
        if not isinstance(machine, str) or not machine or len(machine) > 96:
            raise HttpError(400, "'machine' must be a machine id")
        if not isinstance(op, str) or not ACTIVITY_OPS.match(op):
            raise HttpError(400, "'op' must be a short name such as hw_launch")
        if not isinstance(summary, str) or not summary.strip():
            raise HttpError(400, "'summary' must be non-empty text")
        ok = body.get("ok", True)
        ms = body.get("ms")
        if not isinstance(ok, bool):
            raise HttpError(400, "'ok' must be true or false")
        if ms is not None and (isinstance(ms, bool) or not isinstance(ms, (int, float)) or ms < 0):
            raise HttpError(400, "'ms' must be a non-negative number")
        now = self.clock()
        mid = self.find_machine(machine) or machine
        phase, rid = body.get("phase"), body.get("command_id")
        if phase is not None and (phase not in ("begin", "end") or
                                  not isinstance(rid, str) or not re.fullmatch(r"[a-f0-9]{32}", rid)):
            raise HttpError(400, "command updates need begin/end and a 32-digit command id")
        session, label, boot = body.get("session"), body.get("session_name"), body.get("guest_boot_id")
        if label is not None and (not isinstance(label, str) or not label.strip() or len(label) > 100):
            raise HttpError(400, "session needs a descriptive name")
        if session is not None and (not isinstance(session, str) or not re.fullmatch(r"[a-f0-9]{32}", session) or not label):
            raise HttpError(400, "session needs an id and descriptive name")
        if boot is not None and (not isinstance(boot, str) or not re.fullmatch(r"[a-f0-9]{32}", boot)):
            raise HttpError(400, "invalid guest boot id")
        entry = {"at": iso_at(now), "agent": agent, "machine": mid, "op": op, "summary": summary.strip()[:300], "ok": ok}
        entry["source"] = "unmanaged"
        if session is not None:
            entry["session"] = session
        if label is not None:
            entry["session_name"] = label.strip()
        if phase is not None:
            started = self.bridge_commands.get(rid)
            if started and any(started[k] != entry[k] for k in ("agent", "machine", "op")):
                raise HttpError(409, "command belongs to another operation")
            if phase == "begin":
                if not started and len(self.bridge_commands) >= BRIDGE_MAX_ACTIVE:
                    raise HttpError(429, "bridge command tracking is full")
                self.bridge_commands[rid] = dict(entry, _expires=now + BRIDGE_COMMAND_TTL)
                await self.push_bridge_status(mid)
                return {"machine": mid, "command_id": rid}
            if started:
                del self.bridge_commands[rid]
                entry["started_at"] = started["at"]
            entry["command_id"] = rid
            if session is not None:
                if op == "hw_detach" and ok:
                    self.bridge_sessions.pop(session, None)
                elif ok:
                    if op == "hw_attach" and boot is not None:
                        self.bridge_sessions = {k: v for k, v in self.bridge_sessions.items()
                                                if v["machine"] != mid or v.get("guest_boot_id") == boot}
                    if len(self.bridge_sessions) >= BRIDGE_MAX_ACTIVE and session not in self.bridge_sessions:
                        self.bridge_sessions.pop(next(iter(self.bridge_sessions)))
                    # Refresh the most-recent ordering when a known session is used.
                    self.bridge_sessions.pop(session, None)
                    self.bridge_sessions[session] = {
                        "machine": mid, "agent": agent, "session_name": label.strip(), "guest_boot_id": boot,
                        "at": iso_at(now), "_expires": now + BRIDGE_SESSION_TTL,
                    }
            await self.push_bridge_status(mid)
        if ms is not None:
            entry["ms"] = int(ms)
        ring = self.activity.setdefault(mid, [])
        ring.append(entry)
        del ring[:-ACTIVITY_RING]
        self.activity_dirty = True
        changes = []
        row = self.agent_row(agent, machine)
        text = entry["summary"] + ("" if ok else " (failed)")
        if row is not None:
            row["step"], row["step_at"], row["updated"] = text[:300], entry["at"], now_iso()
            changes.append(("put", "agents", agent, row))
        changes += self.touch_machine(machine, agent, text, now)
        if changes:
            await self.commit_throttled(changes)
        await self.broadcast({"type": "activity", "machine": mid, "row": entry})
        return {"machine": mid, "row": entry}

    async def post_bridge_activity(self, body):
        machine = body.get("machine")
        if set(body) != {"machine"} or not isinstance(machine, str) or not machine.strip() or len(machine) > 96:
            raise HttpError(400, "bridge activity needs only a machine id")
        mid = self.find_machine(machine)
        if mid is None:
            raise HttpError(404, "unknown machine")
        row = self.store.data["machines"][mid]
        stamp = iso_at(self.clock())
        previous = row.get("last_bridge_activity")
        if not isinstance(previous, str) or previous < stamp:
            row["last_bridge_activity"] = stamp
            await self.commit_throttled([("put", "machines", mid, row)])
        return {"machine": mid, "last_bridge_activity": row["last_bridge_activity"]}

    def activity_page(self, query):
        try:
            limit = max(1, min(ACTIVITY_RING, int(query.get("limit", ["10"])[0])))
        except ValueError:
            limit = 10
        want = query.get("machine", [""])[0]
        return {m: list(reversed(r[-limit:])) for m, r in self.activity.items() if not want or m == want}

    # ---- jobs: live progress of long-running operations
    def job_rate(self, rid, row, now):
        """Rate (units/s) over the last JOB_RATE_WINDOW seconds of `done` samples, and the ETA from it."""
        meta = self.job_meta.setdefault(rid, {})
        samples = meta.setdefault("samples", [])
        d = row.get("done")
        if not isinstance(d, (int, float)):
            row.pop("rate", None)
            row.pop("eta", None)
            return
        if samples and d < samples[-1][1]:
            samples.clear()  # the counter restarted
        samples.append((now, d))
        while len(samples) > 2 and now - samples[0][0] > JOB_RATE_WINDOW:
            samples.pop(0)
        t0, d0 = samples[0]
        if now - t0 >= 0.4 and d > d0:
            rate = (d - d0) / (now - t0)
            row["rate"] = round(rate, 3)
            total = row.get("total")
            if isinstance(total, (int, float)) and total > d:
                row["eta"] = int((total - d) / rate)
            else:
                row.pop("eta", None)
        elif d <= d0 and now - t0 >= JOB_RATE_WINDOW / 2:
            row.pop("rate", None)  # no progress lately
            row.pop("eta", None)

    async def put_job(self, rid, body, replace=False):
        now = self.clock()
        patch = clean_job(body)
        rows = self.store.data["jobs"]
        old = rows.get(rid)
        if old is None or replace:
            self.room_for("jobs", rid)
            self.job_meta.pop(rid, None)
            row = {"state": "running", "kind": "other", "title": rid, "started": iso_at(now)}
        else:
            row = dict(old)
        line = patch.pop("log", None)
        row = merge(row, patch)
        if line:
            row["log_tail"] = (row.get("log_tail") or [])[-4:] + [line]
        state = row.get("state", "running")
        was_running = old is None or old.get("state", "running") == "running"
        done, total = row.get("done"), row.get("total")
        if "pct" not in patch and isinstance(done, (int, float)) and isinstance(total, (int, float)) and total > 0:
            row["pct"] = round(min(100.0, done * 100.0 / total), 1)
        if isinstance(row.get("pct"), (int, float)):
            row["pct"] = min(100, row["pct"])
        row["updated"] = iso_at(now)
        row.pop("stale", None)
        if state == "running":
            row.pop("finished", None)
            self.job_rate(rid, row, now)
        else:
            row.setdefault("finished", iso_at(now))
            for k in ("rate", "eta"):
                row.pop(k, None)
            if state == "done":
                row["pct"] = 100
                if isinstance(total, (int, float)):
                    row["done"] = total
        rows[rid] = row
        meta = self.job_meta.setdefault(rid, {})
        acc = meta.setdefault("accepted", [])
        acc[:] = [t for t in acc if now - t < 1.0]
        important = old is None or replace or state != "running" or not was_running
        throttled = not important and len(acc) >= JOB_ACCEPT_PER_S
        if not throttled:
            acc.append(now)
        if row.get("machine") and row.get("agent"):
            for ch in self.touch_machine(row["machine"], row["agent"], f"{row.get('title', rid)}" + (f": {row['stage']}" if row.get("stage") else ""), now):
                await self.commit_throttled([ch])
        if important:
            self.cancel_flush(rid)
            meta["pushed"] = now
            await self.commit([("put", "jobs", rid, row)], save=True)
        else:
            await self.push_job(rid, now)
        res = {"id": rid, "row": row}
        if throttled:
            res["throttled"] = True
        return res

    def cancel_flush(self, rid):
        t = self.job_meta.get(rid, {}).pop("timer", None)
        if t:
            t.cancel()

    async def push_job(self, rid, now):
        """Broadcast a progress tick now if the last push was JOB_PUSH_GAP ago, else schedule one for then."""
        meta = self.job_meta.setdefault(rid, {})
        if now - meta.get("pushed", 0) >= JOB_PUSH_GAP:
            self.cancel_flush(rid)
            meta["pushed"] = now
            await self.commit([("put", "jobs", rid, self.store.data["jobs"][rid])], save=False)
        elif "timer" not in meta:
            wait = JOB_PUSH_GAP - (now - meta["pushed"])
            meta["timer"] = asyncio.get_running_loop().call_later(wait, lambda: asyncio.ensure_future(self.flush_job(rid)))

    async def flush_job(self, rid):
        meta = self.job_meta.get(rid, {})
        meta.pop("timer", None)
        row = self.store.data["jobs"].get(rid)
        if row is not None and row.get("state") == "running":
            meta["pushed"] = self.clock()
            await self.commit([("put", "jobs", rid, row)], save=False)

    def history_rows(self):
        try:
            rows = json.loads(self.jobs_history_path.read_text())
            return [r for r in rows if isinstance(r, dict)] if isinstance(rows, list) else []
        except (OSError, ValueError):
            return []

    def add_history(self, rows_):
        hist = (self.history_rows() + rows_)[-JOB_HISTORY:]
        fd, tmp = tempfile.mkstemp(prefix=".jobs-history-", suffix=".tmp", dir=self.data_dir)
        try:
            with os.fdopen(fd, "w") as f:
                json.dump(hist, f, separators=(",", ":"))
            os.replace(tmp, self.jobs_history_path)
        except BaseException:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
            raise

    async def sweep_jobs(self):
        """Mark running jobs with no update for JOB_STALE seconds as stale; move finished jobs older than
        JOB_KEEP to the history file. Returns (stale ids, expired ids)."""
        now = self.clock()
        stale, expired, changes = [], [], []
        rows = self.store.data["jobs"]
        for rid, row in list(rows.items()):
            if row.get("state", "running") == "running":
                t = parse_iso(row.get("updated"))
                if t is not None and now - t > JOB_STALE and not row.get("stale"):
                    row["stale"] = True
                    stale.append(rid)
                    changes.append(("put", "jobs", rid, row))
            else:
                t = parse_iso(row.get("finished"))
                if t is None or now - t > JOB_KEEP:
                    expired.append(rid)
        if expired:
            self.add_history([dict(rows[r], id=r) for r in expired])
            for rid in expired:
                del rows[rid]
                self.cancel_flush(rid)
                self.job_meta.pop(rid, None)
                changes.append(("delete", "jobs", rid))
        if changes:
            await self.commit(changes)
        elif self.state_dirty:
            self.store.save()
            self.state_dirty = False
        return stale, expired

    async def job_loop(self):
        while True:
            await asyncio.sleep(5)
            try:
                if self.activity_dirty:
                    self.save_activity()
                await self.sweep_jobs()
                await self.sweep_bridge_status()
                await self.sweep_drops()
            except Exception as e:  # keep sweeping whatever went wrong once
                print(f"mission-control: job sweep failed: {e!r}", flush=True)

    async def delete(self, coll, rid, purge=False):
        if rid not in self.store.data[coll]:
            raise HttpError(404, "no such row")
        row = self.store.data[coll].pop(rid)
        if coll == "jobs":
            self.cancel_flush(rid)
            self.job_meta.pop(rid, None)
        if coll == "shots":
            if purge:
                self.unlink_shot(row)
            else:
                self.archive_shot(rid, row)
        await self.commit([("delete", coll, rid)])
        return {"deleted": rid}

    def trim_by_at(self, coll, limit):
        """Keep the newest `limit` rows of coll (by `at`); return the ids dropped."""
        rows = self.store.data[coll]
        if len(rows) <= limit:
            return []
        drop = sorted(rows, key=lambda k: (str(rows[k].get("at", "")), k))[: len(rows) - limit]
        for k in drop:
            del rows[k]
        return drop

    async def post_decision(self, body):
        agent = self.check_agent_id(body.get("agent"))
        question, context = body.get("question"), body.get("context", "")
        options, recommended = body.get("options"), body.get("recommended")
        blocked = body.get("blocked", [agent])
        if not isinstance(question, str) or not question.strip() or len(question) > 400:
            raise HttpError(400, "question must be 1–400 characters")
        if not isinstance(context, str) or len(context) > 3000:
            raise HttpError(400, "context must be at most 3000 characters")
        if not isinstance(options, list) or not 2 <= len(options) <= 8 or any(
                not isinstance(text, str) or not text.strip() or len(text) > 200 for text in options):
            raise HttpError(400, "provide 2–8 non-empty options of at most 200 characters each")
        options = [text.strip() for text in options]
        if len({text.casefold() for text in options}) != len(options):
            raise HttpError(400, "options must be distinct")
        if type(recommended) is not int or not 0 <= recommended < len(options):
            raise HttpError(400, "recommended must be an option index")
        if not isinstance(blocked, list) or len(blocked) > 16:
            raise HttpError(400, "blocked must contain up to 16 agent ids")
        blocked = list(dict.fromkeys(self.check_agent_id(value, "blocked agent") for value in blocked))
        rid = "d" + secrets.token_hex(12)
        self.room_for("decisions", rid)
        row = {"agent": agent, "question": question.strip(), "context": context.strip(),
               "options": options, "recommended": recommended, "blocked": blocked,
               "at": iso_at(self.clock())}
        rows = self.store.data["decisions"]
        rows[rid] = row
        try:
            await self.commit([("put", "decisions", rid, row)])
        except OSError:
            del rows[rid]
            raise
        return {"id": rid, "row": row}

    def decision_row(self, rid):
        check_id(rid)
        row = self.store.data["decisions"].get(rid)
        if row is None:
            raise HttpError(404, "no such decision")
        return row

    async def answer_decision(self, rid, device, body):
        row = self.decision_row(rid)
        option = body.get("option")
        if type(option) is not int or not 0 <= option < len(row["options"]):
            raise HttpError(400, "answer must be an option index")
        if "answer" in row:
            if row["answer"]["option"] == option:
                return {"id": rid, "row": row}
            raise HttpError(409, "this decision already has an answer")
        answered = dict(row, answer={"option": option, "device": device, "at": iso_at(self.clock())})
        self.store.data["decisions"][rid] = answered
        try:
            await self.commit([("put", "decisions", rid, answered)])
        except OSError:
            self.store.data["decisions"][rid] = row
            raise
        async with self.decision_changed:
            self.decision_changed.notify_all()
        return {"id": rid, "row": answered}

    async def wait_decision(self, rid, query):
        self.decision_row(rid)
        try:
            timeout = float(query.get("timeout", ["8"])[0])
        except ValueError:
            raise HttpError(400, "invalid wait timeout")
        if not 0 <= timeout <= 8:
            raise HttpError(400, "wait timeout must be 0–8 seconds")
        async with self.decision_changed:
            if timeout and "answer" not in self.decision_row(rid):
                try:
                    await asyncio.wait_for(self.decision_changed.wait_for(
                        lambda: "answer" in self.decision_row(rid)), timeout)
                except asyncio.TimeoutError:
                    pass
        return {"id": rid, "row": self.decision_row(rid)}

    async def post_ack(self, body):
        """Ian acknowledges a needs-ian row or a summons: paired devices only."""
        coll, rid, detail = body.get("collection"), body.get("id"), body.get("detail", "")
        if coll not in ACKABLE:
            raise HttpError(400, f"'collection' must be one of {', '.join(ACKABLE)}")
        if not isinstance(rid, str) or not ID_RE.match(rid):
            raise HttpError(400, "'id' must be a row id")
        if rid not in self.store.data[coll]:
            raise HttpError(404, "no such row")
        if not isinstance(detail, str):
            raise HttpError(400, "'detail' must be a string")
        key = f"{coll}:{rid}"
        row = {"id": rid, "collection": coll, "at": now_iso_ms(), "detail": detail[:500]}
        self.store.data["acks"][key] = row
        changes = [("put", "acks", key, row)] + [("delete", "acks", d) for d in self.trim_by_at("acks", MAX_ACKS)]
        await self.commit(changes)
        return {"id": key, "row": row}

    async def post_summon(self, body):
        msg, who = body.get("message"), body.get("who", "")
        if not isinstance(msg, str) or not msg.strip():
            raise HttpError(400, "summon needs a non-empty 'message'")
        if not isinstance(who, str):
            raise HttpError(400, "'who' must be a string")
        at = now_iso_ms()
        rid = "s" + at.replace("-", "").replace(":", "").replace(".", "")[:-1] + secrets.token_hex(2)
        row = {"at": at, "who": who[:96], "message": msg[:500]}
        self.store.data["summons"][rid] = row
        changes = [("put", "summons", rid, row)]
        for d in self.trim_by_at("summons", MAX_SUMMONS):
            changes.append(("delete", "summons", d))
            if self.store.data["acks"].pop(f"summons:{d}", None) is not None:
                changes.append(("delete", "acks", f"summons:{d}"))
        await self.commit(changes)
        return {"id": rid, "row": row}

    CLOSE_TASK = {"done": "done", "ready": "ready", "queued": "queued", "in-progress": "in-progress", "reopen": "in-progress"}
    CLOSE_LABEL = {"done": "closed {t}", "ready": "moved {t} to Ready", "queued": "moved {t} to Backlog",
                   "in-progress": "moved {t} to In progress", "reopen": "reopened {t}",
                   "archive": "archived {t}", "unarchive": "restored {t}"}

    async def post_close(self, who, body):
        """POST /api/close {collection: tasks|agents, id, action}: close a task or tidy an agent row (paired device or agent token)."""
        coll, rid, action = body.get("collection"), body.get("id"), body.get("action")
        if coll not in ("tasks", "agents"):
            raise HttpError(400, "'collection' must be tasks or agents")
        if not isinstance(rid, str) or not ID_RE.match(rid):
            raise HttpError(400, "'id' must be a row id")
        ok = ("archive", "unarchive") if coll == "agents" else tuple(self.CLOSE_TASK) + ("archive", "unarchive")
        if action not in ok:
            raise HttpError(400, f"'action' must be one of {', '.join(ok)}")
        row = self.store.data[coll].get(rid)
        if row is None:
            raise HttpError(404, "no such row")
        row = dict(row)
        by = who[1] if who[0] == "device" else "agent"
        row["closedAt"], row["closedBy"] = now_iso(), by
        if action == "archive":
            row["archived"] = True
        elif action == "unarchive":
            row.pop("archived", None)
        else:
            row["status"] = self.CLOSE_TASK[action]
            row.pop("archived", None)
        if coll == "agents":
            row["updated"] = now_iso()
        self.store.data[coll][rid] = row
        await self.commit([("put", coll, rid, row)])
        title = str(row.get("title") or row.get("name") or rid)[:120]
        await self.post_event({"who": by, "text": self.CLOSE_LABEL[action].format(t=title)})
        return {"id": rid, "row": row}

    async def post_event(self, body):
        who, text = body.get("who"), body.get("text")
        if not isinstance(text, str) or not text.strip():
            raise HttpError(400, "event needs a non-empty 'text'")
        at = now_iso()
        base = at.replace("-", "").replace(":", "") + "-" + slug(who or "event")
        rid, n = base, 1
        while rid in self.store.data["events"]:
            n += 1
            rid = f"{base}-{n}"
        row = {"at": at, "who": str(who or ""), "text": text}
        shot = body.get("shot")
        if shot is not None:
            if not isinstance(shot, str) or not ID_RE.match(shot):
                raise HttpError(400, "'shot' must be a shot id")
            row["shot"] = shot
        return await self.put("events", rid, row, replace=True)

    def unlink_shot(self, row):
        f = row.get("file")
        if isinstance(f, str) and FILE_RE.match(f):
            try:
                (self.media / f).unlink()
            except OSError:
                pass

    def archive_shot(self, rid, row):
        """Move a shot's file to archive/YYYY-MM/ and append its row to archive.jsonl (never deleted)."""
        f = row.get("file")
        month = str(row.get("at", ""))[:7]
        if not MONTH_RE.match(month):
            month = "unknown"
        if isinstance(f, str) and FILE_RE.match(f) and (self.media / f).exists():
            d = self.media / "archive" / month
            d.mkdir(parents=True, exist_ok=True)
            os.replace(self.media / f, d / f)
        with open(self.media / "archive.jsonl", "a") as out:
            out.write(json.dumps({"id": rid, "month": month, **row}, sort_keys=True) + "\n")
            out.flush()
            os.fsync(out.fileno())

    def archive_rows(self):
        out = []
        try:
            for line in (self.media / "archive.jsonl").read_text().splitlines():
                try:
                    r = json.loads(line)
                    if isinstance(r, dict):
                        out.append(r)
                except ValueError:
                    pass
        except OSError:
            pass
        return out

    def archive_page(self, query):
        import html as H
        rows = self.archive_rows()
        month = query.get("month", [""])[0]
        head = ("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
                "<meta name=color-scheme content='light dark'><title>Screenshot archive</title>"
                "<style>body{font:15px/1.45 system-ui,sans-serif;max-width:1000px;margin:0 auto;padding:16px}"
                "figure{display:inline-block;margin:6px;width:200px;vertical-align:top;font-size:12.5px}"
                "img{width:200px;height:130px;object-fit:cover}</style>"
                "<h1>Screenshot archive</h1><p><a href=/>Mission Control</a> &middot; <a href=/archive>months</a></p>")
        if not MONTH_RE.match(month) and month != "unknown":
            counts = {}
            for r in rows:
                counts[r.get("month", "unknown")] = counts.get(r.get("month", "unknown"), 0) + 1
            items = "".join(f"<li><a href='/archive?month={H.escape(m)}'>{H.escape(m)}</a> ({n})</li>"
                            for m, n in sorted(counts.items(), reverse=True))
            return Raw((head + (f"<ul>{items}</ul>" if items else "<p>Nothing archived yet.</p>")).encode(),
                       "text/html; charset=utf-8")
        mine = [r for r in rows if r.get("month") == month]
        mine.sort(key=lambda r: str(r.get("at", "")), reverse=True)
        try:
            page = max(0, int(query.get("page", ["0"])[0]))
        except ValueError:
            page = 0
        per = 60
        figs = []
        for r in mine[page * per:(page + 1) * per]:
            f = str(r.get("file", ""))
            if not FILE_RE.match(f):
                continue
            url = f"/archive/{month}/{f}"
            cap = H.escape(f"{r.get('caption', '')} | {r.get('at', '')} {r.get('agent', '')} {r.get('task', '')}")
            figs.append(f"<figure><a href='{url}'><img src='{url}' loading=lazy alt=''></a><figcaption>{cap}</figcaption></figure>")
        nav = f"<p>{H.escape(month)}: {len(mine)} shots"
        if (page + 1) * per < len(mine):
            nav += f" &middot; <a href='/archive?month={H.escape(month)}&page={page + 1}'>older</a>"
        return Raw((head + nav + "</p>" + "".join(figs)).encode(), "text/html; charset=utf-8")

    def serve_archived(self, month, f):
        if not (MONTH_RE.match(month) or month == "unknown") or not FILE_RE.match(f):
            raise HttpError(404, "not found")
        try:
            data = (self.media / "archive" / month / f).read_bytes()
        except OSError:
            raise HttpError(404, "not found")
        ctype = MEDIA_TYPES.get(f.rsplit(".", 1)[-1], "application/octet-stream")
        return Raw(data, ctype, "Cache-Control: public, max-age=31536000, immutable\r\n")

    async def upload_media(self, raw, query, headers):
        info = sniff_image(raw)
        if info is None:
            raise HttpError(415, "body is not a PNG, JPEG or WebP image")
        ext, w, h = info

        def field(name, limit):
            v = query.get(name, [None])[0]
            if v is None:
                v = headers.get("x-mc-" + name)
                if v is not None:
                    v = urllib.parse.unquote(v)
            v = (v or "").strip()
            return v[:limit]

        task, agent, caption = field("task", 96), field("agent", 96), field("caption", 500)
        if task and not ID_RE.match(task):
            raise HttpError(400, "task must be a task id")
        at = now_iso()
        base = at.replace("-", "").replace(":", "") + "-" + secrets.token_hex(3)
        rid, fname = base, f"{base}.{ext}"
        self.media.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix=".up-", suffix=".tmp", dir=self.media)
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(raw)
                f.flush()
                os.fsync(f.fileno())
            os.chmod(tmp, 0o644)
            os.replace(tmp, self.media / fname)
        except BaseException:
            try:
                os.unlink(tmp)
            except FileNotFoundError:
                pass
            raise
        row = {"at": at, "caption": caption, "file": fname}
        if task:
            row["task"] = task
        if agent:
            row["agent"] = agent
        if w and h:
            row["w"], row["h"] = w, h
        shots = self.store.data["shots"]
        shots[rid] = row
        changes = [("put", "shots", rid, row)]
        order = sorted(shots, key=lambda k: (str(shots[k].get("at", "")), k))
        for k in order[: max(0, len(shots) - MAX_SHOTS)]:
            self.archive_shot(k, shots.pop(k))
            changes.append(("delete", "shots", k))
        await self.commit(changes)
        return {"id": rid, "row": row}

    def serve_media(self, rid):
        row = self.store.data["shots"].get(rid)
        f = row.get("file") if row else None
        if not isinstance(f, str) or not FILE_RE.match(f):
            raise HttpError(404, "no such shot")
        try:
            data = (self.media / f).read_bytes()
        except OSError:
            raise HttpError(404, "shot file is gone")
        ctype = MEDIA_TYPES.get(f.rsplit(".", 1)[-1], "application/octet-stream")
        return Raw(data, ctype, "Cache-Control: public, max-age=31536000, immutable\r\n")

    async def import_rows(self, body):
        """Bulk load {collection: {id: row}} verbatim (keeps given timestamps)."""
        count = 0
        for coll, rows in body.items():
            check_collection(coll)
            if coll == "decisions":
                raise HttpError(403, "decisions use the question and answer endpoints")
            if not isinstance(rows, dict):
                raise HttpError(400, f"{coll} must be an object of id -> row")
            for rid, row in rows.items():
                check_id(rid)
                if not isinstance(row, dict):
                    raise HttpError(400, f"{coll}/{rid} must be an object")
        for coll, rows in body.items():
            for rid, row in rows.items():
                self.room_for(coll, rid)
                self.store.data[coll][rid] = row
                count += 1
        self.store.trim_events()
        self.store.seq += 1
        self.store.save()
        await self.broadcast({"type": "state", "state": self.snapshot()})
        return {"imported": count}

    async def relay_control(self, path, headers, body):
        parts = path.split("/")
        if len(parts) != 6 or parts[1:4] != ["api", "relay", "lease"] or not isinstance(body, dict):
            raise HttpError(400, "invalid relay lease request")
        _, _, _, _, machine, cls = parts
        relay = self.relay
        if machine not in relay.routes or cls not in CLASSES:
            raise HttpError(404, "unknown relay lease slot")
        try:
            agent = relay.authenticate(headers.get("authorization", ""))
            action = body.get("action")
            lease_id = body.get("lease_id")
            if action in ("request", "takeover"):
                label = display_text(body.get("session"))
                estimate = body.get("estimate_seconds", 0)
                if type(estimate) is not int or not 0 <= estimate <= 4 * 3600:
                    raise ValueError("invalid duration estimate")
                if action == "takeover":
                    reason = display_text(body.get("reason"))
                    lease = relay.leases.takeover(machine, cls, agent, label, estimate)
                    await self.post_event({"who": "Mission Control",
                                           "text": f"{agent.id} requested {machine} {cls} takeover: {reason}"})
                else:
                    lease = relay.leases.request(machine, cls, agent, label, estimate)
            elif action == "renew":
                relay.leases.renew(machine, cls, agent, lease_id)
                lease = None
            elif action == "release":
                relay.leases.release(machine, cls, agent, lease_id)
                lease = None
            else:
                raise ValueError("unknown lease action")
        except PermissionError as e:
            raise HttpError(403, str(e)) from e
        except OverflowError as e:
            raise HttpError(429, str(e)) from e
        except ValueError as e:
            raise HttpError(400, str(e)) from e
        await self.push_bridge_status(machine)
        if lease is None:
            return 200, {"ok": True}
        active = relay.leases.holders.get((machine, cls)) is lease and not lease.retiring
        return 200, {"lease_id": lease.id, "active": active}

    async def relay_vm(self, path, headers, request):
        from bridge_vm_operations import PORTABLE_OPERATIONS, VM_RESULT_LIMIT, VM_TIMEOUT, operation_class

        parts = path.split("/")
        if len(parts) != 6 or not isinstance(request, dict) or set(request) != {"name", "arguments"}:
            raise HttpError(400, "invalid typed VM request")
        _, _, _, _, machine, cls = parts
        relay = self.relay
        registry = relay.vm_registries.get(machine)
        descriptor = relay.portable_descriptors.get(machine)
        if (registry is None and descriptor is None) or cls not in CLASSES:
            raise HttpError(404, "unknown VM relay slot")
        name, arguments = request["name"], request["arguments"]
        try:
            agent = relay.authenticate(headers.get("authorization", ""))
            required = operation_class(name, arguments)
            if (descriptor is not None) != (name in PORTABLE_OPERATIONS):
                raise ValueError("VM operation does not match the machine provider")
            if cls == "ro" and required != "ro":
                raise PermissionError("VM operation requires a mutating lease")
            if len(self.bridge_commands) >= BRIDGE_MAX_ACTIVE:
                raise HttpError(429, "bridge command tracking is full")
            lease = relay.leases.begin(machine, cls, agent, headers.get("x-mc-relay-lease"))
        except PermissionError as error:
            raise HttpError(403, str(error)) from error
        except OverflowError as error:
            raise HttpError(429, str(error)) from error
        except ValueError as error:
            raise HttpError(400, str(error)) from error

        rid = secrets.token_hex(16)
        started = self.clock()
        entry = {"at": iso_at(started), "agent": agent.id, "display_name": agent.display_name,
                 "machine": machine, "op": name, "summary": name, "session_name": lease.session,
                 "source": "relay", "command_id": rid}
        self.bridge_commands[rid] = dict(entry, _expires=started + VM_TIMEOUT + 5)
        process = None
        outcome = "unknown"
        try:
            row = self.store.data["machines"].get(machine)
            if row is not None:
                row["last_bridge_activity"] = entry["at"]
                await self.commit_throttled([("put", "machines", machine, row)])
            await self.push_bridge_status(machine)
            tools = Path(__file__).resolve().parent.parent
            env = {k: v for k, v in os.environ.items() if not k.startswith(("BROOK_MC_", "MC_", "BROOK_VM_"))}
            env.pop("BROOK_ROOT", None)
            if descriptor is not None:
                command = [str(tools / "portable_qemu" / "mcp.py"), "--relay-worker", str(descriptor)]
            else:
                command = [str(tools / "vm_bridge" / "relay_worker.py")]
                # This is the broker's loopback VM adapter, not a managed client.
                env.update(BROOK_VM_REGISTRY=str(registry), XDG_CONFIG_HOME=str(registry / "broker-config"))
            process = await asyncio.create_subprocess_exec(
                sys.executable, *command, env=env, stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL,
            )
            data, _ = await asyncio.wait_for(process.communicate(json.dumps(request).encode()), VM_TIMEOUT)
            if process.returncode or len(data) > VM_RESULT_LIMIT:
                raise HttpError(502, "VM worker failed; inspect status before retry")
            result = json.loads(data)
            outcome = "failed" if result["isError"] else "completed"
            return 200, result
        except (OSError, asyncio.TimeoutError, ValueError, KeyError) as error:
            raise HttpError(502, "VM worker did not confirm the operation") from error
        finally:
            if process is not None and process.returncode is None:
                try:
                    process.kill()
                except ProcessLookupError:
                    pass
                await process.wait()
            relay.leases.end(machine, cls, lease)
            self.bridge_commands.pop(rid, None)
            entry.update(guest_outcome=outcome, ms=max(0, int((self.clock() - started) * 1000)))
            ring = self.activity.setdefault(machine, [])
            ring.append(entry)
            del ring[:-ACTIVITY_RING]
            self.activity_dirty = True
            await self.broadcast({"type": "activity", "machine": machine, "row": entry})
            await self.push_bridge_status(machine)

    async def relay_robot(self, machine, headers):
        relay = self.relay
        device = self.device_name(headers)
        if device is None or relay.robot_devices.get(device) != machine:
            try:
                relay.authenticate(headers.get("authorization", ""))
            except PermissionError as error:
                raise HttpError(403, str(error)) from error
        if machine not in relay.routes:
            raise HttpError(404, "unknown relay machine")
        status = self.bridge_status(machine).get(machine, {})
        fields = ("at", "agent", "display_name", "op", "session_name", "guest_outcome",
                  "transport", "ms", "to_guest", "from_guest")
        history = [
            {key: row[key] for key in fields if key in row}
            for row in self.activity.get(machine, []) if row.get("source") == "relay"
        ][-10:]
        return 200, {"machine": machine, "leases": status.get("leases", {}),
                     "commands": [{key: row[key] for key in fields if key in row}
                                  for row in status.get("commands", []) if row.get("source") == "relay"],
                     "recent": history}

    async def relay_stream(self, parts, headers, reader, writer):
        _, _, _, _, machine, cls = parts
        relay = self.relay
        op = headers.get("x-mc-relay-op", "")
        boot = headers.get("x-mc-relay-boot")
        if boot is not None and not re.fullmatch(r"[a-f0-9]{32}", boot):
            return await self.respond(writer, 400, {"error": "invalid boot identity"})
        try:
            agent = relay.authenticate(headers.get("authorization", ""))
            target = relay.target(machine, cls, op)
            lease = relay.leases.begin(machine, cls, agent, headers.get("x-mc-relay-lease"))
        except PermissionError as e:
            return await self.respond(writer, 403, {"error": str(e)})
        except OverflowError as e:
            return await self.respond(writer, 429, {"error": str(e)})
        except ValueError as e:
            return await self.respond(writer, 400, {"error": str(e)})
        rid = secrets.token_hex(16)
        started = self.clock()
        counts = {"to_guest": 0, "from_guest": 0}
        entry = {"at": iso_at(started), "agent": agent.id, "display_name": agent.display_name,
                 "machine": machine, "op": op, "summary": f"Relay {op}",
                 "session_name": lease.session, "source": "relay",
                 "declared_boot_id": boot, "guest_outcome": "unknown"}
        guest_writer = None
        status = "connect_failed"
        try:
            try:
                guest_reader, guest_writer = await asyncio.wait_for(asyncio.open_connection(*target), 4)
            except (OSError, asyncio.TimeoutError):
                return await self.respond(writer, 502, {"error": "guest relay endpoint unavailable"})
            status = "transport_error"
            if len(self.bridge_commands) >= BRIDGE_MAX_ACTIVE:
                return await self.respond(writer, 429, {"error": "bridge command tracking is full"})
            self.bridge_commands[rid] = dict(entry, _expires=started + 4 * 3600)
            row = self.store.data["machines"].get(machine)
            if row is not None:
                row["last_bridge_activity"] = entry["at"]
                await self.commit_throttled([("put", "machines", machine, row)])
            await self.push_bridge_status(machine)
            writer.write(b"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
                         b"Upgrade: brook-relay/1\r\n\r\n")
            await writer.drain()
            async def publish_progress(wire):
                if rid in self.bridge_commands:
                    self.bridge_commands[rid].update(wire)
                    await self.push_bridge_status(machine)

            status = await transfer(reader, writer, guest_reader, guest_writer, counts,
                                    lambda: relay.leases.retired(machine, cls, lease),
                                    progress=publish_progress)
        finally:
            if guest_writer is not None:
                guest_writer.close()
                try:
                    await asyncio.wait_for(guest_writer.wait_closed(), 1)
                except (OSError, asyncio.TimeoutError):
                    pass
            relay.leases.end(machine, cls, lease)
            self.bridge_commands.pop(rid, None)
            entry.update(counts, transport=status, command_id=rid, ms=max(0, int((self.clock() - started) * 1000)))
            ring = self.activity.setdefault(machine, [])
            ring.append(entry)
            del ring[:-ACTIVITY_RING]
            self.activity_dirty = True
            await self.broadcast({"type": "activity", "machine": machine, "row": entry})
            await self.push_bridge_status(machine)

    # ---- HTTP
    async def handle(self, reader, writer):
        try:
            await self._handle(reader, writer)
        except (asyncio.IncompleteReadError, ConnectionError, asyncio.TimeoutError):
            pass
        except Exception as e:  # keep serving; report the failure
            print(f"mission-control: handler error: {e!r}", file=sys.stderr, flush=True)
        finally:
            try:
                writer.close()
            except Exception:
                pass

    async def _handle(self, reader, writer):
        line = await asyncio.wait_for(reader.readline(), 30)
        if not line:
            return
        try:
            method, target, _ = line.decode("latin-1").split(" ", 2)
        except ValueError:
            return await self.respond(writer, 400, {"error": "bad request line"})
        headers = {}
        while True:
            h = await asyncio.wait_for(reader.readline(), 30)
            if h in (b"\r\n", b"\n", b""):
                break
            if len(headers) > 100:
                return await self.respond(writer, 431, {"error": "too many headers"})
            k, _, v = h.decode("latin-1").partition(":")
            headers[k.strip().lower()] = v.strip()
        path = target.split("?", 1)[0]

        if path == "/ws" and headers.get("upgrade", "").lower() == "websocket":
            return await self.websocket(reader, writer, headers)

        body = None
        try:
            length = int(headers.get("content-length", "0") or 0)
        except ValueError:
            return await self.respond(writer, 400, {"error": "bad content-length"})
        head = method == "HEAD"
        if path.startswith("/api/relay/"):
            if self.relay is None:
                return await self.respond(writer, 404, {"error": "relay unavailable"})
            if writer.get_extra_info("ssl_object") is None:
                return await self.respond(writer, 403, {"error": "relay requires TLS"})
            if headers.get("transfer-encoding") or length < 0:
                return await self.respond(writer, 400, {"error": "invalid relay request framing"})
            parts = path.split("/")
            if len(parts) == 6 and parts[1:4] == ["api", "relay", "stream"]:
                if method != "POST" or length != 0 or headers.get("upgrade") != "brook-relay/1":
                    return await self.respond(writer, 400, {"error": "invalid relay upgrade"})
                return await self.relay_stream(parts, headers, reader, writer)
        if method == "POST" and path == "/api/media":
            query = urllib.parse.parse_qs(target.partition("?")[2])
            try:
                self.authorize(headers)
                if length > MAX_MEDIA:
                    raise HttpError(413, f"image too large (max {MAX_MEDIA} bytes)")
                if length <= 0:
                    raise HttpError(400, "send the image as the request body")
            except HttpError as e:
                await self.drain(reader, length)
                return await self.respond(writer, e.status, {"error": e.message})
            raw = await asyncio.wait_for(reader.readexactly(length), 60)
            try:
                status, result = 201, await self.upload_media(raw, query, headers)
            except HttpError as e:
                status, result = e.status, {"error": e.message}
            return await self.respond(writer, status, result)
        if length > MAX_BODY:
            return await self.respond(writer, 413, {"error": "body too large"})
        if length:
            raw = await asyncio.wait_for(reader.readexactly(length), 30)
            try:
                body = json.loads(raw)
            except ValueError:
                return await self.respond(writer, 400, {"error": "body is not JSON"})
        try:
            peer = writer.get_extra_info("peername")
            status, result = await self.route(method, path, headers, body, urllib.parse.parse_qs(target.partition("?")[2]),
                                              ip=str(peer[0]) if peer else "")
        except HttpError as e:
            status, result = e.status, {"error": e.message}
        if isinstance(result, Raw):
            await self.respond(writer, status, result.data, ctype=result.ctype, head=head, extra=result.extra)
        elif isinstance(result, bytes):
            await self.respond(writer, status, result, ctype="text/html; charset=utf-8", head=method == "HEAD")
        else:
            await self.respond(writer, status, result, head=method == "HEAD")

    async def route(self, method, path, headers, body, query=None, ip=""):
        query = query or {}
        if method == "POST" and path.startswith("/api/relay/lease/") and self.relay:
            return await self.relay_control(path, headers, body)
        if method == "POST" and path.startswith("/api/relay/vm/") and self.relay:
            return await self.relay_vm(path, headers, body)
        if method == "GET" and path.startswith("/api/relay/robot/") and self.relay:
            return await self.relay_robot(path.removeprefix("/api/relay/robot/"), headers)
        parts = [p for p in path.split("/") if p]
        who = self.identify(headers)
        reading = method in ("GET", "HEAD")
        if method == "POST" and path == "/api/pair/cookie":  # migrate a header-paired browser to the cookie
            name = self.lookup_device(headers.get(DEVICE_HEADER, ""))
            if name is None:
                raise HttpError(401, "not a paired device")
            return 200, Raw(b'{"name": %s}\n' % json.dumps(name).encode(), "application/json",
                            "Cache-Control: no-store\r\n" + self.cookie_header(headers[DEVICE_HEADER].strip()))
        if who is None:
            if reading and path in ("/", "/index.html"):
                return 200, PAIR_PAGE  # the only thing an unpaired browser gets
            if reading and path == "/healthz":
                return 200, {"ok": True}
            if method == "POST" and path == "/api/pair":  # open, but needs a live single-use code
                if not isinstance(body, dict):
                    raise HttpError(400, "body must be a JSON object")
                res = self.pair(body, ip)
                tok = res.pop("token")
                return 201, Raw(json.dumps(res).encode() + b"\n", "application/json",
                                "Cache-Control: no-store\r\n" + self.cookie_header(tok))
            raise HttpError(401, "pairing required: pair this browser or send Authorization: Bearer <token>")
        if not reading and who[2] == "cookie" and headers.get(CSRF_HEADER, "") == "":
            raise HttpError(403, "cookie-authenticated writes need an X-MC-CSRF header")
        if parts[:2] == ["api", "drops"]:
            return await self.drops_route(method, who, parts, body)
        if reading:
            if method == "GET" and len(parts) == 4 and parts[:2] == ["api", "decisions"] and parts[3] == "wait":
                return 200, await self.wait_decision(parts[2], query)
            if path in ("/", "/index.html"):
                return 200, self.page.read_bytes()
            if path == "/archive":
                return 200, self.archive_page(query)
            if len(parts) == 3 and parts[0] == "archive":
                return 200, self.serve_archived(parts[1], parts[2])
            if len(parts) == 2 and parts[0] == "media":
                return 200, self.serve_media(parts[1])
            if path == "/healthz":
                return 200, {"ok": True, "seq": self.store.seq, "clients": len(self.clients)}  # authenticated: full detail
            if path == "/api/state":
                return 200, self.snapshot()
            if path == "/api/messages":
                return 200, self.message_filter(query)
            if path == "/api/activity":
                return 200, self.activity_page(query)
            if path == "/api/bridge-status":
                return 200, self.bridge_status(query.get("machine", [None])[0])
            if path == "/api/jobs-history":
                return 200, {"jobs": list(reversed(self.history_rows()))}
            if path == "/api/device":
                name = self.device_name(headers)
                if name is None:
                    raise HttpError(401, "not a paired device")
                return 200, {"name": name}
            if path == "/api/devices":
                self.authorize(headers)
                return 200, {"devices": [{"name": n, "created": d.get("created", ""), "drop_key": self.key_fp(d["pub"]) if d.get("pub") else None}
                                         for n, d in sorted(self.devices.items())]}
            if len(parts) == 2 and parts[0] == "api":
                check_collection(parts[1])
                return 200, self.store.data[parts[1]]
            if len(parts) == 3 and parts[0] == "api":
                check_collection(parts[1])
                row = self.store.data[parts[1]].get(parts[2])
                if row is None:
                    raise HttpError(404, "no such row")
                return 200, row
            raise HttpError(404, "not found")

        if method not in ("PUT", "PATCH", "DELETE", "POST"):
            raise HttpError(405, "method not allowed")
        if method == "POST" and path == "/api/ack":  # Ian's acknowledgement: paired devices only
            if not isinstance(body, dict):
                raise HttpError(400, "body must be a JSON object")
            if who[0] != "device":
                raise HttpError(403, "only a paired device can acknowledge")
            return 200, await self.post_ack(body)
        if method == "POST" and path == "/api/close":  # paired devices and the agent token
            if not isinstance(body, dict):
                raise HttpError(400, "body must be a JSON object")
            return 200, await self.post_close(who, body)
        if method == "POST" and path == "/api/device/unpair":  # a paired browser forgets itself
            if who[0] != "device":
                raise HttpError(403, "only a paired device can unpair itself")
            res = self.unpair(who[1])
            return 200, Raw(json.dumps(res).encode() + b"\n", "application/json",
                            "Cache-Control: no-store\r\n" + self.cookie_header("", 0))
        if method in ("PUT", "PATCH", "POST") and not isinstance(body, dict):
            raise HttpError(400, "body must be a JSON object")
        if method == "POST" and path == "/api/pair":  # already authenticated: pairing again just adds a device
            res = self.pair(body, ip)
            tok = res.pop("token")
            return 201, Raw(json.dumps(res).encode() + b"\n", "application/json",
                            "Cache-Control: no-store\r\n" + self.cookie_header(tok))
        if method == "POST" and path == "/api/messages":  # paired device or agent token
            return 201, await self.post_message(headers, body)
        if method == "POST" and path == "/api/marks/update":
            return 200, await self.update_mark(headers, body)
        if method == "POST" and path == "/api/marks":  # paired devices only
            return 201, await self.post_mark(headers, body)
        if method == "POST" and path == "/api/messages/read":
            return 200, await self.read_messages(headers, body)
        if method == "POST" and len(parts) == 4 and parts[:2] == ["api", "decisions"] and parts[3] == "answer":
            if who[0] != "device":
                raise HttpError(403, "only a paired operator can answer a decision")
            return 200, await self.answer_decision(parts[2], who[1], body)
        self.authorize(headers)
        if method == "POST" and path == "/api/decisions":
            return 201, await self.post_decision(body)
        if method == "POST" and path == "/api/pair/code":
            return 201, self.new_pair_code()
        if method == "DELETE" and len(parts) == 3 and parts[:2] == ["api", "devices"]:
            return 200, self.unpair(urllib.parse.unquote(parts[2]))
        if method == "POST" and path == "/api/summon":
            return 201, await self.post_summon(body)
        if method == "POST" and path == "/api/step":
            return 200, await self.post_step(body)
        if method == "POST" and path == "/api/activity":
            return 201, await self.post_activity(body)
        if method == "POST" and path == "/api/bridge-activity":
            if who[0] != "agent":
                raise HttpError(403, "bridge activity needs the agent token")
            return 200, await self.post_bridge_activity(body)
        if method == "POST" and path == "/api/events":
            return 201, await self.post_event(body)
        if method == "POST" and path == "/api/import":
            return 200, await self.import_rows(body)
        if len(parts) == 3 and parts[0] == "api" and method in ("PUT", "PATCH", "DELETE"):
            coll, rid = parts[1], parts[2]
            check_collection(coll)
            check_id(rid)
            if coll == "decisions":
                raise HttpError(403, "decisions use the question and answer endpoints")
            if method == "DELETE":
                return 200, await self.delete(coll, rid, purge=query.get("purge") == ["1"])
            return 200, await self.put(coll, rid, body, replace=method == "PUT")
        raise HttpError(404, "not found")

    async def drain(self, reader, length):
        """Discard an unwanted request body so the client sees our status, not a reset."""
        left = min(length, 2 * MAX_MEDIA)
        try:
            while left > 0:
                chunk = await asyncio.wait_for(reader.read(min(left, 65536)), 5)
                if not chunk:
                    break
                left -= len(chunk)
        except (asyncio.TimeoutError, ConnectionError):
            pass

    async def respond(self, writer, status, payload, ctype="application/json", head=False, extra=""):
        if not isinstance(payload, bytes):
            payload = (json.dumps(payload, indent=None) + "\n").encode()
        reason = {200: "OK", 201: "Created", 400: "Bad Request", 401: "Unauthorized", 404: "Not Found",
                  405: "Method Not Allowed", 413: "Payload Too Large", 415: "Unsupported Media Type", 431: "Headers Too Large",
                  403: "Forbidden", 409: "Conflict", 429: "Too Many Requests", 502: "Bad Gateway", 507: "Insufficient Storage"}.get(status, "OK")
        hdr = (f"HTTP/1.1 {status} {reason}\r\nContent-Type: {ctype}\r\nContent-Length: {len(payload)}\r\n"
               "{cache}X-Content-Type-Options: nosniff\r\n"
               "Content-Security-Policy: default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
               "connect-src 'self' ws: wss:; img-src 'self' data:\r\n"
               "Connection: close\r\n\r\n").replace("{cache}", extra or "Cache-Control: no-store\r\n")
        writer.write(hdr.encode() + (b"" if head else payload))
        await writer.drain()

    async def websocket(self, reader, writer, headers):
        who = self.identify(headers)
        if who is None:
            return await self.respond(writer, 401, {"error": "pairing required"})
        origin = headers.get("origin")
        if origin and urllib.parse.urlparse(origin).netloc != headers.get("host", ""):
            return await self.respond(writer, 403, {"error": "cross-origin WebSocket refused"})
        key = headers.get("sec-websocket-key")
        if not key:
            return await self.respond(writer, 400, {"error": "missing Sec-WebSocket-Key"})
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        writer.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
        await writer.drain()
        client = WsClient(reader, writer)
        client.device = who[1]
        await client.send_json({"type": "state", "state": self.snapshot()})
        self.clients.add(client)
        pinger = asyncio.create_task(self.ping_loop(client))
        try:
            while not client.closed:
                opcode, data = await client.read_frame()
                if opcode == 0x8:  # close
                    try:
                        await client.send_frame(0x8, data[:2])
                    except Exception:
                        pass
                    break
                if opcode == 0x9:  # ping
                    await client.send_frame(0xA, data)
                # text/binary/pong from the page are ignored
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            pinger.cancel()
            self.drop(client)

    async def ping_loop(self, client):
        try:
            while not client.closed:
                await asyncio.sleep(25)
                await asyncio.wait_for(client.send_frame(0x9, b"mc"), 10)
        except asyncio.CancelledError:
            pass
        except Exception:
            self.drop(client)


# --------------------------------------------------------------------------
# Startup


def load_token(path: Path):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(secrets.token_urlsafe(32) + "\n")
        print(f"mission-control: generated a new write token in {path}", flush=True)
    os.chmod(path, 0o600)
    token = path.read_text().strip()
    if len(token) < 16:
        raise SystemExit(f"{path}: token too short")
    return token


def read_seed_dir(root: Path):
    """Read <root>/[data/mc/]<collection>/<id>.json into {collection: {id: row}}."""
    base = root / "data" / "mc" if (root / "data" / "mc").is_dir() else root
    out = {}
    for c in COLLECTIONS:
        d = base / c
        if not d.is_dir():
            continue
        for f in sorted(d.glob("*.json")):
            if f.name.startswith("."):
                continue
            row = json.loads(f.read_text())
            if isinstance(row, dict):
                out.setdefault(c, {})[f.stem] = row
    return out

CA_PAGE = """<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="light dark"><title>Install the Brook CA</title>
<style>body{font:16px/1.5 system-ui,sans-serif;max-width:640px;margin:6vh auto;padding:0 16px}code{overflow-wrap:anywhere}
h1{font-size:22px}h2{font-size:17px;margin:1.4em 0 .3em}.fp{font:15px/1.5 ui-monospace,monospace;background:#8882;padding:8px 10px;border-radius:8px;overflow-wrap:anywhere}
a.btn{display:inline-block;border:1px solid #8888;border-radius:8px;padding:8px 14px;text-decoration:none}</style></head><body>
<h1>Brook Mission Control: install the CA once</h1>
<p>Mission Control serves HTTPS with a certificate from a private Brook CA. This CA is constrained to this board only: it is limited by a critical name constraint to the board's own address and names, so devices will not accept it for any other website. Install the CA on each of your devices, check the
fingerprint matches, then open the board over https.</p>
<p><a class="btn" href="/ca.crt">Download ca.crt</a></p>
<h2>SHA-256 fingerprint</h2><div class="fp">@FP@</div>
<p>Compare it with the one you were given before trusting the CA.</p>
<h2>Android</h2><p>Settings, Security, Encryption and credentials, Install a certificate, CA certificate, pick ca.crt (accept the warning).</p>
<h2>iPhone / iPad</h2><p>Open ca.crt, Settings shows "Profile Downloaded", install it, then Settings, General, About, Certificate Trust Settings and enable it.</p>
<h2>Chromium / Chrome (desktop)</h2><p>Settings, Privacy and security, Security, Manage certificates, Authorities (Linux: Settings, Manage certificates, Authorities), Import ca.crt, trust for websites.</p>
<h2>Firefox</h2><p>Settings, Privacy &amp; Security, Certificates, View Certificates, Authorities, Import, tick "Trust this CA to identify websites".</p>
<p><a href="@HTTPS@">Open Mission Control over https</a></p>
</body></html>
"""


def ca_fingerprint(crt_path):
    der = ssl.PEM_cert_to_DER_cert(Path(crt_path).read_text())
    h = hashlib.sha256(der).hexdigest().upper()
    return ":".join(h[i:i + 2] for i in range(0, len(h), 2))


async def serve_plain(reader, writer, ca_path, https_port):
    """The plain-HTTP side door: the CA download and its fingerprint page; everything else redirects to https."""
    try:
        head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), 10)
        lines = head.decode("latin-1").split("\r\n")
        method, target = (lines[0].split(" ") + ["", ""])[:2]
        host = next((ln.split(":", 1)[1].strip() for ln in lines[1:] if ln.lower().startswith("host:")), "")
        hostname = host.rsplit(":", 1)[0] if not host.startswith("[") else host.split("]")[0] + "]"
        path = target.split("?", 1)[0]
        https = f"https://{hostname or 'localhost'}:{https_port}"
        if method not in ("GET", "HEAD"):
            status, ctype, extra, body = "405 Method Not Allowed", "text/plain", "", b"use https\n"
        elif path == "/ca.crt":
            status, ctype, extra, body = "200 OK", "application/x-x509-ca-cert", 'Content-Disposition: attachment; filename="brook-mission-control-ca.crt"\r\n', Path(ca_path).read_bytes()
        elif path in ("/ca", "/ca/"):
            page = CA_PAGE.replace("@FP@", ca_fingerprint(ca_path)).replace("@HTTPS@", https + "/")
            status, ctype, extra, body = "200 OK", "text/html; charset=utf-8", "", page.encode()
        else:
            status, ctype, extra, body = "301 Moved Permanently", "text/plain", f"Location: {https}{target}\r\n", b"moved to https\n"
        writer.write((f"HTTP/1.1 {status}\r\nContent-Type: {ctype}\r\nContent-Length: {len(body)}\r\n{extra}"
                      "X-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n").encode()
                     + (b"" if method == "HEAD" else body))
        await writer.drain()
    except (asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError, ConnectionError, OSError):
        pass
    finally:
        try:
            writer.close()
        except Exception:
            pass


async def main_async(args):
    state_path = Path(args.state)
    store = Store(state_path)
    if not state_path.exists():
        seed = Path(args.seed) if args.seed else None
        if seed and seed.is_dir():
            rows = read_seed_dir(seed)
            for c, r in rows.items():
                store.data[c].update(r)
            store.trim_events()
            print(f"mission-control: seeded {sum(len(r) for r in rows.values())} rows from {seed}", flush=True)
        store.save()
    elif store.migrated or store.needs_save:
        store.save()
        if store.read_migrated:
            print(f"mission-control: marked {store.read_migrated} old messages to Ian as read", flush=True)
        if store.migrated:
            print(f"mission-control: moved {store.migrated} 'ian'-thread messages into their senders' threads", flush=True)
    app = App(store, load_token(Path(args.token)), Path(args.page), Path(args.media), state_path.parent)
    if args.relay_config:
        app.relay = Relay.load(Path(args.relay_config))
    await app.refresh_host_disk()
    hosts = [h.strip() for h in args.bind.split(",") if h.strip()]
    tls_dir = Path(args.tls_dir) if args.tls_dir else state_path.parent / "tls"
    crt, key, ca = tls_dir / "server.crt", tls_dir / "server.key", tls_dir / "ca.crt"
    ctx = plain = None
    if not args.no_tls and crt.exists() and key.exists() and ca.exists():
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(str(crt), str(key))
        global COOKIE_SECURE
        COOKIE_SECURE = True
    server = await asyncio.start_server(app.handle, hosts, args.port, reuse_address=True, ssl=ctx)
    names = ", ".join(f"{s.getsockname()[0]}:{s.getsockname()[1]}" for s in server.sockets)
    print(f"mission-control: listening on {names}" + (" (https)" if ctx else " (plain http: no TLS certificate in " + str(tls_dir) + ")"), flush=True)
    if ctx and args.http_port:
        plain = await asyncio.start_server(lambda r, w: serve_plain(r, w, ca, args.port), hosts, args.http_port, reuse_address=True)
        print("mission-control: CA download and https redirect on port " + str(args.http_port), flush=True)
    sweeper = asyncio.create_task(app.job_loop())
    disk_sampler = asyncio.create_task(app.host_disk_loop())
    try:
        async with server:
            await server.serve_forever()
    finally:
        sweeper.cancel()
        disk_sampler.cancel()


def main():
    env = os.environ.get
    data_dir = Path(env("MC_DATA_DIR", str(DEFAULT_DIR)))
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--bind", default=env("MC_BIND", "0.0.0.0"),
                   help="comma-separated addresses to listen on (default 0.0.0.0 = LAN and localhost; "
                        "127.0.0.1 for local only)")
    p.add_argument("--port", type=int, default=int(env("MC_PORT", "9150")))
    p.add_argument("--tls-dir", default=env("MC_TLS_DIR"),
                   help="directory with server.crt, server.key and ca.crt (made by tls-setup; default: tls/ next to the state file); serves https when present")
    p.add_argument("--no-tls", action="store_true", default=env("MC_TLS") == "0")
    p.add_argument("--http-port", type=int, default=int(env("MC_HTTP_PORT", "9151")),
                   help="plain-HTTP port that serves only /ca.crt and /ca and redirects the rest to https (0 = off)")
    p.add_argument("--state", default=str(data_dir / "state.json"))
    p.add_argument("--token", default=str(data_dir / "token"))
    p.add_argument("--seed", default=str(data_dir / "seed"),
                   help="directory of <collection>/<id>.json rows imported when no state file exists yet")
    p.add_argument("--media", default=str(data_dir / "media"), help="directory for uploaded screenshots")
    p.add_argument("--page", default=str(HERE / "index.html"))
    p.add_argument("--relay-config", default=env("MC_RELAY_CONFIG"))
    args = p.parse_args()
    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
