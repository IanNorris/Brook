"""Brook user-session client for the paired Mission Control desktop role."""

import argparse
import ctypes
from datetime import datetime
import errno
import json
import os
from pathlib import Path
import re
import ssl
import stat
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import quote, urlsplit


ROLE = "coordinator-desktop"
REQUEST_ID = re.compile(r"[0-9a-f]{32}\Z")
MAX_TEXT = 4000
MAX_REPLY = 16384
ROBOT_MAX_REPLY = 64 * 1024
MESSAGE_ID = re.compile(r"m[0-9]{9,20}\Z")
MACHINE_ID = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,95}\Z")


class ChatError(Exception):
    def __init__(self, message, status=None):
        super().__init__(message)
        self.status = status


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
            raise ChatError(reason, error.code) from None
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

    def thread(self):
        result = self.request("/api/coordinator-chat/thread")
        rows, unread = result.get("messages"), result.get("unread")
        if (not isinstance(rows, list) or len(rows) > 12 or type(unread) is not int or unread < 0):
            raise ChatError("Coordinator thread is unavailable.")
        self.validate(result, None)
        for row in rows:
            if (not isinstance(row, dict) or row.get("from") not in ("ian", "coordinator")
                    or not isinstance(row.get("id"), str) or not MESSAGE_ID.fullmatch(row["id"])
                    or not isinstance(row.get("text"), str) or not isinstance(row.get("at"), str)
                    or type(row.get("read")) is not bool or type(row.get("clipped")) is not bool):
                raise ChatError("Invalid Coordinator thread message.")
        return result

    def mark_thread_read(self, shown):
        ids = shown.split(",")
        if not 1 <= len(ids) <= 12 or not all(MESSAGE_ID.fullmatch(mid) for mid in ids):
            raise ChatError("Invalid Coordinator reply.")
        self.request("/api/coordinator-chat/thread", {"shown": ids})

    def open_decision(self, decision):
        if not MACHINE_ID.fullmatch(decision):
            raise ChatError("Invalid decision link.")
        self.open_board("decision-" + quote(decision, safe=""))

    def open_board(self, anchor="tasks"):
        try:
            subprocess.run(["/nix/profile/bin/xdg-open", self.url + "/#" + anchor],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5, check=False)
        except (OSError, subprocess.TimeoutExpired):
            pass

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


class RobotMessage(ctypes.Structure):
    _fields_ = [("text", ctypes.c_char * 513), ("clock", ctypes.c_char * 7), ("id", ctypes.c_char * 22),
                ("incoming", ctypes.c_uint8), ("read", ctypes.c_uint8),
                ("clipped", ctypes.c_uint8), ("reserved", ctypes.c_uint8 * 3)]


class RobotBlocker(ctypes.Structure):
    _fields_ = [("reason", ctypes.c_char * 97), ("decision", ctypes.c_char * 97),
                ("kind", ctypes.c_uint8), ("reserved", ctypes.c_uint8)]


class WorkerView(ctypes.Structure):
    _fields_ = [("attempt", ctypes.c_uint64), ("action", ctypes.c_uint64),
                ("holders", Activity * 2), ("queue", Activity * 4), ("recent", Activity * 4), ("active", Activity * 4), ("ready", Activity * 3),
                ("messages", RobotMessage * 12), ("blockers", RobotBlocker * 3),
                ("machine", ctypes.c_char * 49),
                ("queue_count", ctypes.c_uint8), ("queue_total", ctypes.c_uint8),
                ("recent_count", ctypes.c_uint8), ("message_count", ctypes.c_uint8),
                ("blocker_count", ctypes.c_uint8), ("unread", ctypes.c_uint8),
                ("active_count", ctypes.c_uint8), ("active_total", ctypes.c_uint8),
                ("ready_count", ctypes.c_uint8), ("ready_total", ctypes.c_uint8),
                ("paired", ctypes.c_uint8), ("observed", ctypes.c_uint8), ("thread_available", ctypes.c_uint8),
                ("listener", ctypes.c_uint8), ("receipt", ctypes.c_uint8), ("state", ctypes.c_uint8),
                ("reserved", ctypes.c_uint8 * 5)]


class Request(ctypes.Structure):
    _fields_ = [("attempt", ctypes.c_uint64), ("action", ctypes.c_uint64),
                ("id", ctypes.c_char * 33), ("draft", ctypes.c_char * 257),
                ("argument", ctypes.c_char * 265), ("kind", ctypes.c_uint8),
                ("reserved", ctypes.c_uint8 * 4)]


assert ctypes.sizeof(RobotMessage) == 548 and ctypes.sizeof(RobotBlocker) == 196
assert ctypes.sizeof(WorkerView) == 10584 and ctypes.sizeof(Request) == 576
SHELL_SYSCALL = 0xB24
PUBLISH, GET_REQUEST = 19, 20
UNCERTAIN, DELIVERED, READ = 1, 2, 3
OFFLINE, ONLINE = 1, 2
MARK_READ, OPEN_DECISION, OPEN_BOARD = 1, 2, 3
MACHINE_STATES = {"free": 1, "busy": 2, "down": 3, "limit": 4, "decision": 5}
BLOCKER_KINDS = {"limit": 1, "decision": 2}


def bounded(value, limit):
    if not isinstance(value, str):
        return b""
    clean = "".join(char if char.isprintable() else " " for char in value)
    return clean.encode("utf-8", "replace")[:limit].decode("utf-8", "ignore").encode("utf-8")


def activity(row, *, operation=None, status=""):
    return Activity(bounded(row.get("display_name") or row.get("agent"), 48),
                    bounded(row.get("session_name") or row.get("session"), 48),
                    bounded(operation or row.get("op"), 64), bounded(status, 32))


def relative_time(stamp, now):
    try:
        seconds = max(0, int(now - datetime.fromisoformat(stamp).timestamp()))
    except (TypeError, ValueError, OverflowError, OSError):
        return ""
    if seconds < 60:
        return "Now"
    if seconds < 3600:
        return f"{seconds // 60} min ago"
    return f"{seconds // 3600} h ago"


def lease_time(holder, now):
    try:
        minutes = max(0, int(now - holder["granted_unix"])) // 60
        estimate = int(holder.get("estimate_seconds") or 0)
    except (KeyError, TypeError, ValueError, OverflowError):
        return ""
    return f"{minutes} of ~{max(1, (estimate + 59) // 60)} min" if estimate > 0 else f"{minutes} min"


def observed(view, feed):
    view.observed = 1
    view.machine = bounded(feed.get("name") or feed["machine"], 48)
    state = feed.get("state")
    if isinstance(state, str):
        view.state = MACHINE_STATES.get(state, 0)
    now = feed.get("now_unix")
    commands = [row for row in feed["commands"] if isinstance(row, dict)]
    for index, key in enumerate(("rwx", "ro")):
        slot = feed["leases"].get(key)
        if not isinstance(slot, dict):
            continue
        lease = "Read/write" if index == 0 else "Read only"
        holder = slot.get("holder")
        if isinstance(holder, dict):
            command = next((row for row in commands if row.get("agent") == holder.get("agent")
                            and row.get("session_name") == holder.get("session")), {})
            state = "Releasing" if holder.get("retiring") else lease_time(holder, now)
            title = command.get("title", "Relay operation") if command else ""
            view.holders[index] = activity(holder, operation=title, status=state)
        queue = slot.get("queue")
        if not isinstance(queue, list):
            continue
        view.queue_total = min(255, view.queue_total + len(queue))
        for row in queue:
            if view.queue_count == len(view.queue):
                break
            if isinstance(row, dict):
                view.queue[view.queue_count] = activity(row, status=lease)
                view.queue_count += 1
    for row in reversed(feed["recent"]):
        if view.recent_count == len(view.recent):
            break
        if not isinstance(row, dict):
            continue
        outcome = row.get("guest_outcome")
        if outcome == "unknown":
            outcome = row.get("transport")
        name = row.get("title", "Relay operation")
        status = outcome.capitalize() if isinstance(outcome, str) else "Recorded"
        when = relative_time(row.get("at"), now)
        status = f"{when} / {status}" if when else status
        view.recent[view.recent_count] = activity(row, operation=name, status=status)
        view.recent_count += 1
    work = feed.get("work")
    if isinstance(work, dict):
        for lane, capacity in (("active", len(view.active)), ("ready", len(view.ready))):
            rows = work.get(lane)
            total = work.get(lane + "_total")
            if not isinstance(rows, list) or type(total) is not int or total < len(rows) or len(rows) > capacity:
                continue
            entries = getattr(view, lane)
            for index, row in enumerate(rows):
                if not isinstance(row, dict):
                    continue
                if lane == "active":
                    elapsed = relative_time(row.get("since"), now).removesuffix(" ago")
                    entries[index] = activity({"display_name": row.get("name")}, operation=row.get("task"),
                                              status=elapsed)
                else:
                    entries[index] = activity({"display_name": row.get("owner")}, operation=row.get("title"))
            setattr(view, lane + "_count", len(rows))
            setattr(view, lane + "_total", min(255, total))
    blockers = feed.get("blockers")
    if not isinstance(blockers, list):
        return
    for row in blockers:
        if view.blocker_count == len(view.blockers):
            break
        if not isinstance(row, dict):
            continue
        kind = row.get("kind")
        if not isinstance(kind, str):
            continue
        view.blockers[view.blocker_count] = RobotBlocker(
            bounded(row.get("reason"), 96), bounded(row.get("decision"), 96), BLOCKER_KINDS.get(kind, 0))
        view.blocker_count += 1


def conversation(view, thread):
    view.thread_available = 1
    view.unread = min(255, thread["unread"])
    for row in thread["messages"]:
        # ISO timestamps coming from the server have a known UTC zone. The
        # popup labels the visible time as UTC without rendering raw dates.
        try:
            clock = datetime.fromisoformat(row["at"]).strftime("%H:%M")
        except (ValueError, TypeError):
            clock = ""
        view.messages[view.message_count] = RobotMessage(
            bounded(row["text"], 512), bounded(clock, 6), bounded(row["id"], 21),
            int(row["from"] == "coordinator"),
            int(row["read"]), int(row["clipped"]))
        view.message_count += 1


class DesktopSession:
    def __init__(self, client_for_update):
        self.client_for_update = client_for_update
        self.last_attempt = 0
        self.action = 0
        self.receipt = 0

    def update(self, request):
        view = WorkerView()
        attempt = int(request.attempt)
        client = self.client_for_update()
        view.paired = int(client is not None)
        if client is not None and request.action and request.action != self.action:
            self.action = request.action
            try:
                argument = request.argument.decode("ascii")
                if request.kind == MARK_READ:
                    client.mark_thread_read(argument)
                elif request.kind == OPEN_DECISION:
                    client.open_decision(argument)
                elif request.kind == OPEN_BOARD:
                    client.open_board()
            except (ChatError, OSError, ValueError):
                pass
        view.action = self.action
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
                if attempt:
                    self.receipt = READ if receipt["read_at"] else max(self.receipt, DELIVERED)
            try:
                thread = client.thread()
                conversation(view, thread)
                view.listener = ONLINE if thread["listener"]["online"] else OFFLINE
            except (ChatError, OSError, ValueError):
                pass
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
    previous = (0, 0)
    next_refresh = 0
    while os.getppid() == parent:
        request = Request()
        try:
            exchange(GET_REQUEST, request)
            now = time.monotonic()
            identity = (request.attempt, request.action)
            if now >= next_refresh or identity != previous:
                exchange(PUBLISH, session.update(request))
                previous = identity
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
