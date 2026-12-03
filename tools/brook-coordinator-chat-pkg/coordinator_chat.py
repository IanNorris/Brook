"""Brook user-session client for the paired Mission Control desktop role."""

import argparse
import ctypes
import errno
import json
import os
from pathlib import Path
import re
import ssl
import stat
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import urlsplit


ROLE = "coordinator-desktop"
REQUEST_ID = re.compile(r"[0-9a-f]{32}\Z")
MAX_TEXT = 4000
MAX_REPLY = 16384
ROBOT_MAX_REPLY = 64 * 1024
MACHINE_ID = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,95}\Z")


class ChatError(Exception):
    pass


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        # A redirection must never forward the pairing code or device token.
        return None


def endpoint(url):
    parts = urlsplit(url)
    if (
        parts.scheme != "https" or not parts.hostname or parts.username is not None
        or parts.password is not None or parts.path not in ("", "/")
        or parts.query or parts.fragment
    ):
        raise ChatError("Use the paired Mission Control HTTPS origin.")
    return f"{parts.scheme}://{parts.netloc}"


def config_path():
    config_root = os.environ.get("XDG_CONFIG_HOME") or (Path.home() / ".config")
    return Path(config_root) / "brook" / "coordinator-chat.json"


def load_credentials(path):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ChatError("The chat pairing file must be private to this desktop user.")
        raw = stream.read(MAX_REPLY + 1)
    if len(raw) > MAX_REPLY:
        raise ChatError("The chat pairing file is too large.")
    data = json.loads(raw)
    token = data.get("token") if isinstance(data, dict) else None
    if (not isinstance(token, str) or not token or len(token) > 512
            or not all(33 <= ord(char) <= 126 for char in token)
            or data.get("role") != ROLE):
        raise ChatError("This device is not paired for desktop chat.")
    return data


def save_credentials(path, data):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent,
                                     prefix=".coordinator-chat-", delete=False) as stream:
        temporary = Path(stream.name)
        try:
            json.dump(data, stream)
            stream.flush()
            os.fsync(stream.fileno())
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


class CoordinatorChat:
    def __init__(self, url, ca, token=None):
        self.url = endpoint(url)
        self.ca = str(ca)
        self.token = token
        trust = ssl.create_default_context(cafile=self.ca)
        self.opener = urllib.request.build_opener(
            urllib.request.ProxyHandler({}), urllib.request.HTTPSHandler(context=trust), NoRedirect())

    def request(self, route, data=None, *, max_reply=MAX_REPLY):
        headers = {"Accept": "application/json"}
        if self.token:
            headers["X-MC-Device"] = self.token
        if data is not None:
            data = json.dumps(data, ensure_ascii=False).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(self.url + route, data=data, headers=headers)
        try:
            with self.opener.open(req, timeout=8) as reply:
                raw = reply.read(max_reply + 1)
        except urllib.error.HTTPError as error:
            if error.code in (401, 403):
                reason = "Mission Control refused this desktop pairing."
            elif error.code == 409:
                reason = "This request ID already belongs to a different message."
            elif error.code == 404:
                reason = "Mission Control has no receipt for this message."
            else:
                reason = f"Mission Control returned HTTP {error.code}."
            raise ChatError(reason) from None
        except (OSError, urllib.error.URLError):
            raise ChatError("Unable to reach Mission Control securely. Delivery is unconfirmed.") from None
        if len(raw) > max_reply:
            raise ChatError("Mission Control sent an oversized response.")
        try:
            result = json.loads(raw)
        except (UnicodeError, ValueError):
            raise ChatError("Mission Control sent an invalid response.") from None
        if not isinstance(result, dict):
            raise ChatError("Mission Control sent an invalid response.")
        return result

    def pair(self, code, name):
        if not code or len(code) > 128 or not name or len(name) > 80:
            raise ChatError("A pairing code and a desktop device name are required.")
        reply = self.request("/api/pair", {"code": code, "name": name})
        if reply.get("role") != ROLE or not isinstance(reply.get("token"), str) or not reply["token"]:
            raise ChatError("Use a coordinator-desktop pairing code.")
        return {"origin": self.url, "ca": self.ca, "token": reply["token"], "role": ROLE}

    def robot(self, machine=None):
        if machine is not None and (not isinstance(machine, str) or not MACHINE_ID.fullmatch(machine)):
            raise ChatError("Use the machine ID paired with this desktop.")
        route = "/api/relay/robot"
        result = self.request(route + ("/" + machine if machine else ""), max_reply=ROBOT_MAX_REPLY)
        resolved = result.get("machine")
        if (not isinstance(resolved, str) or not MACHINE_ID.fullmatch(resolved)
                or (machine is not None and resolved != machine) or not isinstance(result.get("leases"), dict)
                or not isinstance(result.get("commands"), list) or not isinstance(result.get("recent"), list)
                or len(result["recent"]) > 10):
            raise ChatError("Mission Control sent invalid machine activity.")
        return result

    def receipt(self, request_id=None):
        query = ""
        if request_id is not None:
            require_id(request_id)
            query = "?request_id=" + request_id
        return self.validate(self.request("/api/coordinator-chat" + query), request_id)

    def send(self, request_id, text):
        require_id(request_id)
        if not isinstance(text, str) or not text.strip() or len(text) > MAX_TEXT:
            raise ChatError("Enter a message of 1–4,000 characters.")
        data = {"request_id": request_id, "text": text}
        return self.validate(self.request("/api/coordinator-chat", data), request_id)

    @staticmethod
    def validate(reply, request_id):
        listener = reply.get("listener")
        if (not isinstance(listener, dict) or not isinstance(listener.get("online"), bool)
                or not isinstance(listener.get("last_seen_at"), (str, type(None)))):
            raise ChatError("Coordinator listener state is unavailable.")
        if request_id is not None and (
            reply.get("request_id") != request_id or not isinstance(reply.get("message_id"), str)
            or not reply["message_id"] or not isinstance(reply.get("delivered_at"), str)
            or not isinstance(reply.get("read_at"), (str, type(None)))
        ):
            raise ChatError("Mission Control did not confirm delivery of this message.")
        return reply


def require_id(request_id):
    if not isinstance(request_id, str) or not REQUEST_ID.fullmatch(request_id):
        raise ChatError("A 32-character hexadecimal message request ID is required.")

# Matched Clearwater kernel wire layouts from chrome_robot.h. The session
# receives only explicit Send/Retry requests. Neither pairing credentials nor
# arbitrary Mission Control JSON cross into the kernel.
class Activity(ctypes.Structure):
    _fields_ = [("agent", ctypes.c_char * 49), ("session", ctypes.c_char * 49),
                ("step", ctypes.c_char * 65), ("status", ctypes.c_char * 33)]


class WorkerView(ctypes.Structure):
    _fields_ = [("attempt", ctypes.c_uint64), ("holders", Activity * 2),
                ("queue", Activity * 4), ("recent", Activity * 4),
                ("machine", ctypes.c_char * 49), ("last_seen", ctypes.c_char * 33),
                ("queue_count", ctypes.c_uint8), ("recent_count", ctypes.c_uint8),
                ("paired", ctypes.c_uint8), ("observed", ctypes.c_uint8),
                ("listener", ctypes.c_uint8), ("receipt", ctypes.c_uint8),
                ("reserved", ctypes.c_uint8 * 4)]


class Request(ctypes.Structure):
    _fields_ = [("attempt", ctypes.c_uint64), ("id", ctypes.c_char * 33),
                ("draft", ctypes.c_char * 257), ("reserved", ctypes.c_uint8 * 6)]


assert ctypes.sizeof(WorkerView) == 2064 and ctypes.sizeof(Request) == 304
SHELL_SYSCALL = 0xB24
PUBLISH, GET_REQUEST = 19, 20
UNCERTAIN, DELIVERED, READ = 1, 2, 3
OFFLINE, ONLINE = 1, 2


def bounded(value, limit):
    if not isinstance(value, str):
        return b""
    clean = "".join(char if char.isprintable() else " " for char in value)
    return clean.encode("utf-8", "replace")[:limit].decode("utf-8", "ignore").encode("utf-8")


def activity(row, *, operation=None, status=""):
    return Activity(bounded(row.get("display_name") or row.get("agent"), 48),
                    bounded(row.get("session_name") or row.get("session"), 48),
                    bounded(operation or row.get("op"), 64), bounded(status, 32))


def observed(view, feed):
    if feed is None:
        return
    view.observed = 1
    view.machine = bounded(feed["machine"], 48)
    commands = [row for row in feed["commands"] if isinstance(row, dict)]
    for index, key in enumerate(("rwx", "ro")):
        slot = feed["leases"].get(key)
        if not isinstance(slot, dict):
            continue
        holder = slot.get("holder")
        if isinstance(holder, dict):
            command = next((row for row in commands if row.get("agent") == holder.get("agent")
                            and row.get("session_name") == holder.get("session")), {})
            state = "Releasing" if holder.get("retiring") else ("RW" if index == 0 else "RO")
            view.holders[index] = activity(holder, operation=command.get("op"), status=state)
        queue = slot.get("queue")
        if not isinstance(queue, list):
            continue
        for row in queue:
            if view.queue_count == len(view.queue):
                break
            if isinstance(row, dict):
                view.queue[view.queue_count] = activity(row, status="RW" if index == 0 else "RO")
                view.queue_count += 1
    for row in reversed(feed["recent"]):
        if view.recent_count == len(view.recent):
            break
        if not isinstance(row, dict):
            continue
        outcome = row.get("guest_outcome")
        if outcome == "unknown":
            outcome = row.get("transport")
        view.recent[view.recent_count] = activity(row, status=outcome if isinstance(outcome, str) else "Recorded")
        view.recent_count += 1


class DesktopSession:
    def __init__(self, client_for_update):
        self.client_for_update = client_for_update
        self.last_attempt = 0
        self.receipt = 0

    def update(self, request):
        view = WorkerView()
        attempt = int(request.attempt)
        client = self.client_for_update()
        view.paired = int(client is not None)
        if attempt and attempt != self.last_attempt:
            self.receipt = UNCERTAIN
        view.attempt = attempt
        receipt = None
        if client is not None:
            try:
                if not attempt:
                    receipt = client.receipt()
                elif attempt != self.last_attempt:
                    receipt = client.send(request.id.decode("ascii"), request.draft.decode("ascii"))
                else:
                    receipt = client.receipt(request.id.decode("ascii"))
            except (ChatError, OSError, ValueError):
                pass
            if receipt is not None:
                listener = receipt["listener"]
                view.listener = ONLINE if listener["online"] else OFFLINE
                view.last_seen = bounded(listener["last_seen_at"], 32)
                if attempt:
                    self.receipt = READ if receipt["read_at"] else max(self.receipt, DELIVERED)
            try:
                observed(view, client.robot())
            except (ChatError, OSError, ValueError):
                pass
            self.last_attempt = attempt
        view.receipt = self.receipt if attempt else 0
        return view


def session_client(path):
    cached = None
    client = None

    def load():
        nonlocal cached, client
        try:
            paired = load_credentials(path)
            if paired != cached:
                client = CoordinatorChat(paired["origin"], paired["ca"], paired["token"])
                cached = paired
            return client
        except (ChatError, OSError, ValueError, KeyError):
            cached = None
            client = None
            return None

    return load


def run_session(path):
    parent = os.getppid()
    if parent <= 1:
        return 1
    system_call = ctypes.CDLL(None, use_errno=True).syscall
    system_call.restype = ctypes.c_long

    def exchange(op, value):
        result = system_call(SHELL_SYSCALL, op, 0, ctypes.byref(value), ctypes.sizeof(value), 0, 0)
        if result < 0:
            raise OSError(ctypes.get_errno(), "Clearwater robot exchange failed")

    session = DesktopSession(session_client(path))
    previous = 0
    next_refresh = 0
    while os.getppid() == parent:
        request = Request()
        try:
            exchange(GET_REQUEST, request)
            now = time.monotonic()
            if now >= next_refresh or request.attempt != previous:
                exchange(PUBLISH, session.update(request))
                previous = request.attempt
                next_refresh = time.monotonic() + 4
        except OSError as error:
            if error.errno == errno.EINTR:
                continue
            if error.errno == errno.EPERM:
                # The compositor may still be retiring a stale owner.
                time.sleep(0.25)
                continue
            return 1
        time.sleep(0.25)
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="op", required=True)
    pair = sub.add_parser("pair", help="read the desktop pairing code from standard input")
    pair.add_argument("--origin", required=True)
    pair.add_argument("--ca", required=True, type=Path)
    pair.add_argument("--name", default="Brook desktop")
    send = sub.add_parser("send", help="read the message draft from standard input")
    send.add_argument("request_id")
    status = sub.add_parser("status", help="read listener or message receipt status")
    status.add_argument("request_id", nargs="?")
    robot = sub.add_parser("robot", help="read paired machine activity")
    robot.add_argument("machine")
    sub.add_parser("session", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    path = config_path()
    if args.op == "session":
        return run_session(path)
    try:
        if args.op == "pair":
            client = CoordinatorChat(args.origin, args.ca.resolve(strict=True))
            save_credentials(path, client.pair(sys.stdin.read(130).strip(), args.name))
            reply = {"paired": True}
        else:
            paired = load_credentials(path)
            client = CoordinatorChat(paired["origin"], paired["ca"], paired["token"])
            if args.op == "send":
                reply = client.send(args.request_id, sys.stdin.read(MAX_TEXT + 1))
            elif args.op == "robot":
                reply = client.robot(args.machine)
            else:
                reply = client.receipt(args.request_id)
        print(json.dumps(reply, ensure_ascii=False))
        return 0
    except (ChatError, OSError, UnicodeError, ValueError, KeyError) as error:
        reason = str(error) if isinstance(error, ChatError) else "Unable to use the desktop chat pairing."
        print(json.dumps({"error": reason}))
        return 1


if __name__ == "__main__":
    sys.exit(main())
