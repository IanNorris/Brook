#!/usr/bin/env python3
"""Brook Mission Control: a small push-model status board.

Agents, scripts and machines push rows into four collections (agents,
machines, tasks, events) over a JSON HTTP API; browsers watch the board on
`/` and receive every change live over a WebSocket at `/ws`.

Standard library only (asyncio HTTP/1.1 plus a minimal RFC 6455 server), so it
runs on any Python 3.9+ without a nix shell.

Reads are open; writes need `Authorization: Bearer <token>`, where the token
lives in a mode-600 file generated on first run.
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
import struct
import sys
import tempfile
from pathlib import Path

COLLECTIONS = ("agents", "machines", "tasks", "events")
STAMPED = ("agents", "machines")  # server sets `updated` on every write
MAX_EVENTS = 500
MAX_BODY = 256 * 1024
MAX_ROWS = 2000  # per non-event collection; a runaway script guard
ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,95}$")
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
HERE = Path(__file__).resolve().parent
DEFAULT_DIR = Path("/data/Programming/Brook/notes/mission-control")


def now_iso():
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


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
        if path.exists():
            raw = json.loads(path.read_text())
            for c in COLLECTIONS:
                rows = raw.get(c, {})
                if isinstance(rows, dict):
                    self.data[c] = {k: v for k, v in rows.items() if isinstance(v, dict)}
            self.seq = int(raw.get("seq", 0))

    def snapshot(self):
        return {"seq": self.seq, **self.data}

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
    def __init__(self, store: Store, token: str, page: Path):
        self.store = store
        self.token = token
        self.page = page
        self.clients = set()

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

    async def commit(self, changes):
        """changes: list of ("put", coll, id, row) / ("delete", coll, id)."""
        self.store.seq += 1
        self.store.save()
        seq = self.store.seq
        for ch in changes:
            if ch[0] == "put":
                await self.broadcast({"type": "put", "seq": seq, "collection": ch[1], "id": ch[2], "row": ch[3]})
            else:
                await self.broadcast({"type": "delete", "seq": seq, "collection": ch[1], "id": ch[2]})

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
        rows = self.store.data[coll]
        self.room_for(coll, rid)
        base = {} if replace else rows.get(rid, {})
        row = merge(base, body) if not replace else {k: v for k, v in body.items() if v is not None}
        row = self.stamp(coll, row)
        rows[rid] = row
        changes = [("put", coll, rid, row)]
        if coll == "events":
            changes += [("delete", "events", d) for d in self.store.trim_events()]
        await self.commit(changes)
        return {"id": rid, "row": row}

    async def delete(self, coll, rid):
        if rid not in self.store.data[coll]:
            raise HttpError(404, "no such row")
        del self.store.data[coll][rid]
        await self.commit([("delete", coll, rid)])
        return {"deleted": rid}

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
        return await self.put("events", rid, row, replace=True)

    async def import_rows(self, body):
        """Bulk load {collection: {id: row}} verbatim (keeps given timestamps)."""
        count = 0
        for coll, rows in body.items():
            check_collection(coll)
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
        await self.broadcast({"type": "state", "state": self.store.snapshot()})
        return {"imported": count}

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
        length = int(headers.get("content-length", "0") or 0)
        if length > MAX_BODY:
            return await self.respond(writer, 413, {"error": "body too large"})
        if length:
            raw = await asyncio.wait_for(reader.readexactly(length), 30)
            try:
                body = json.loads(raw)
            except ValueError:
                return await self.respond(writer, 400, {"error": "body is not JSON"})
        try:
            status, result = await self.route(method, path, headers, body)
        except HttpError as e:
            status, result = e.status, {"error": e.message}
        if isinstance(result, bytes):
            await self.respond(writer, status, result, ctype="text/html; charset=utf-8", head=method == "HEAD")
        else:
            await self.respond(writer, status, result, head=method == "HEAD")

    async def route(self, method, path, headers, body):
        parts = [p for p in path.split("/") if p]
        if method in ("GET", "HEAD"):
            if path in ("/", "/index.html"):
                return 200, self.page.read_bytes()
            if path == "/healthz":
                return 200, {"ok": True, "seq": self.store.seq, "clients": len(self.clients)}
            if path == "/api/state":
                return 200, self.store.snapshot()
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
        self.authorize(headers)
        if method in ("PUT", "PATCH", "POST") and not isinstance(body, dict):
            raise HttpError(400, "body must be a JSON object")
        if method == "POST" and path == "/api/events":
            return 201, await self.post_event(body)
        if method == "POST" and path == "/api/import":
            return 200, await self.import_rows(body)
        if len(parts) == 3 and parts[0] == "api" and method in ("PUT", "PATCH", "DELETE"):
            coll, rid = parts[1], parts[2]
            check_collection(coll)
            check_id(rid)
            if method == "DELETE":
                return 200, await self.delete(coll, rid)
            return 200, await self.put(coll, rid, body, replace=method == "PUT")
        raise HttpError(404, "not found")

    async def respond(self, writer, status, payload, ctype="application/json", head=False):
        if not isinstance(payload, bytes):
            payload = (json.dumps(payload, indent=None) + "\n").encode()
        reason = {200: "OK", 201: "Created", 400: "Bad Request", 401: "Unauthorized", 404: "Not Found",
                  405: "Method Not Allowed", 413: "Payload Too Large", 431: "Headers Too Large",
                  507: "Insufficient Storage"}.get(status, "OK")
        hdr = (f"HTTP/1.1 {status} {reason}\r\nContent-Type: {ctype}\r\nContent-Length: {len(payload)}\r\n"
               "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
               "Content-Security-Policy: default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
               "connect-src 'self' ws: wss:; img-src 'self' data:\r\n"
               "Connection: close\r\n\r\n")
        writer.write(hdr.encode() + (b"" if head else payload))
        await writer.drain()

    async def websocket(self, reader, writer, headers):
        key = headers.get("sec-websocket-key")
        if not key:
            return await self.respond(writer, 400, {"error": "missing Sec-WebSocket-Key"})
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        writer.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
        await writer.drain()
        client = WsClient(reader, writer)
        await client.send_json({"type": "state", "state": self.store.snapshot()})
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
    app = App(store, load_token(Path(args.token)), Path(args.page))
    hosts = [h.strip() for h in args.bind.split(",") if h.strip()]
    server = await asyncio.start_server(app.handle, hosts, args.port, reuse_address=True)
    names = ", ".join(f"{s.getsockname()[0]}:{s.getsockname()[1]}" for s in server.sockets)
    print(f"mission-control: listening on {names}", flush=True)
    async with server:
        await server.serve_forever()


def main():
    env = os.environ.get
    data_dir = Path(env("MC_DATA_DIR", str(DEFAULT_DIR)))
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--bind", default=env("MC_BIND", "0.0.0.0"),
                   help="comma-separated addresses to listen on (default 0.0.0.0 = LAN and localhost; "
                        "127.0.0.1 for local only)")
    p.add_argument("--port", type=int, default=int(env("MC_PORT", "9150")))
    p.add_argument("--state", default=str(data_dir / "state.json"))
    p.add_argument("--token", default=str(data_dir / "token"))
    p.add_argument("--seed", default=str(data_dir / "seed"),
                   help="directory of <collection>/<id>.json rows imported when no state file exists yet")
    p.add_argument("--page", default=str(HERE / "index.html"))
    args = p.parse_args()
    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
