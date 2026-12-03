"""Brook user-session client for the paired Mission Control desktop role."""

import argparse
import json
import os
from pathlib import Path
import re
import ssl
import stat
import sys
import tempfile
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

    def robot(self, machine):
        if not isinstance(machine, str) or not MACHINE_ID.fullmatch(machine):
            raise ChatError("Use the machine ID paired with this desktop.")
        result = self.request("/api/relay/robot/" + machine, max_reply=ROBOT_MAX_REPLY)
        if (result.get("machine") != machine or not isinstance(result.get("leases"), dict)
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
    args = parser.parse_args(argv)
    path = config_path()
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
