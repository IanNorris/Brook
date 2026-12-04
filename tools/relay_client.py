"""Opt-in Mission Control transport below the existing bridge v3 framing."""

import http.client
import json
import os
from pathlib import Path
import re
import socket
import ssl
import stat
import sys
import time
from urllib.parse import urlsplit

from bridge_vm_operations import VM_RESULT_LIMIT, VM_TIMEOUT, operation_class


class RelayQueued(RuntimeError):
    """The relay accepted a queue request. Repeating it preserves position."""


def enabled():
    return bool(os.environ.get("BROOK_MC_RELAY_URL")) and not os.environ.get(
        "BROOK_MC_DIRECT_OVERRIDE"
    )


def policy_directory():
    return Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config") / "brook"


def require_direct_permission(operation):
    """Check immediately before opening a direct connection or running local VM control."""
    directory = policy_directory()
    reason = os.environ.get("BROOK_MC_DIRECT_OVERRIDE")
    if reason is None or reason == "":
        if (os.environ.get("BROOK_MC_RELAY_URL")
                or os.environ.get("BROOK_MC_RELAY_REQUIRED") == "1"
                or (directory / "relay-required").is_file()):
            raise PermissionError("Mission Control relay required for Brook access")
        return
    if not re.fullmatch(r"[ -~]{1,200}", reason) or not reason.strip():
        raise ValueError("BROOK_MC_DIRECT_OVERRIDE needs a short printable incident reference")
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    entry = json.dumps({"time": int(time.time()), "operation": operation, "reason": reason})
    fd = os.open(directory / "direct-access.jsonl",
                 os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise PermissionError("Brook direct-access audit must be a private regular file")
        line = (entry + "\n").encode("ascii")
        if os.write(fd, line) != len(line):
            raise OSError("Incomplete Brook direct-access audit entry")
        os.fsync(fd)
    finally:
        os.close(fd)
    print(f"Brook direct access override: {operation} (recorded locally)", file=sys.stderr)


def command_operation(command):
    words = command.split()
    if len(words) >= 4 and words[:2] == ["bridge", "guard"]:
        words = words[3:]
    op = " ".join(words)
    if op in ("bridge hardware caps", "bridge job caps", "bridge ui caps", "bridge status",
              "bridge hardware tpm info"):
        return "status"
    if op in ("bridge stats", "audio stats", "thermal status", "thermal history",
              "thermal graph", "thermal power"):
        return "stats"
    if (len(words) == 5 and words[:3] == ["bridge", "hardware", "logs"]
            and all(word.isascii() and word.isdecimal() for word in words[3:])):
        return "logs"
    if words[:2] == ["bridge", "job"]:
        return "job"
    return "command"


def receiver_connection(host, port, key, boot, op, *, machine=None, session=None):
    if not enabled():
        require_direct_permission(op)
        return socket.create_connection((host, port), timeout=30)
    if isinstance(key, str):
        raise ValueError("Mission Control relay requires v3 binary receivers")
    return RelayClient(machine, session).connect(op, 30, boot)


def typed_vm_operation(name, arguments):
    required = operation_class(name, arguments)
    role = os.environ.get("BROOK_MC_RELAY_CLASS") or required
    if role == "ro" and required != "ro":
        raise PermissionError("VM operation requires a mutating lease")
    return RelayClient(role=role).vm_operation(name, arguments)


class RelayClient:
    def __init__(self, machine=None, session=None, role=None):
        url = urlsplit(os.environ["BROOK_MC_RELAY_URL"])
        if (url.scheme != "https" or not url.hostname or url.path not in ("", "/")
                or url.username or url.password or url.query or url.fragment):
            raise ValueError("relay URL must identify an HTTPS server")
        self.host = url.hostname
        self.port = url.port or 443
        self.machine = machine or os.environ.get("MC_MACHINE", "")
        self.role = role or os.environ.get("BROOK_MC_RELAY_CLASS", "rwx")
        self.session = session or os.environ.get("BROOK_MC_RELAY_SESSION", "Brook bridge")
        if (not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,95}", self.machine)
                or self.role not in ("rwx", "ro")):
            raise ValueError("relay needs a configured machine id and lease class")
        key_path = Path(os.environ["BROOK_MC_RELAY_TOKEN_FILE"])
        with key_path.open("r", encoding="ascii") as stream:
            self.token = stream.read(513).strip()
        if not re.fullmatch(r"[a-zA-Z0-9_-]{24,256}", self.token):
            raise ValueError("invalid relay credential format")
        self.context = ssl.create_default_context(cafile=os.environ["BROOK_MC_RELAY_CA"])
        self.context.minimum_version = ssl.TLSVersion.TLSv1_2

    def lease(self, action="request", timeout=4, **values):
        request = {"action": action, **values}
        if action in ("request", "takeover"):
            request.setdefault("session", self.session)
        payload = json.dumps(request, separators=(",", ":")).encode()
        endpoint = f"/api/relay/lease/{self.machine}/{self.role}"
        conn = http.client.HTTPSConnection(self.host, self.port, context=self.context, timeout=timeout)
        try:
            conn.request("POST", endpoint, payload, {"Authorization": f"Bearer {self.token}",
                                                    "Content-Type": "application/json"})
            response = conn.getresponse()
            data = response.read(16 * 1024)
            if response.status != 200:
                raise OSError(f"relay lease rejected (HTTP {response.status})")
            return json.loads(data)
        finally:
            conn.close()

    def robot_status(self):
        conn = http.client.HTTPSConnection(self.host, self.port, context=self.context, timeout=4)
        try:
            conn.request("GET", f"/api/relay/robot/{self.machine}",
                         headers={"Authorization": f"Bearer {self.token}"})
            response = conn.getresponse()
            data = response.read(64 * 1024 + 1)
            if response.status != 200 or len(data) > 64 * 1024:
                raise OSError(f"relay robot feed unavailable (HTTP {response.status})")
            return json.loads(data)
        finally:
            conn.close()

    def vm_operation(self, name, arguments):
        lease = self.lease()
        if not lease["active"]:
            raise RelayQueued("waiting for the Mission Control relay lease")
        conn = http.client.HTTPSConnection(self.host, self.port, context=self.context, timeout=VM_TIMEOUT + 10)
        try:
            payload = json.dumps({"name": name, "arguments": arguments}).encode()
            conn.request("POST", f"/api/relay/vm/{self.machine}/{self.role}", payload, {
                "Authorization": f"Bearer {self.token}", "Content-Type": "application/json",
                "X-MC-Relay-Lease": lease["lease_id"],
            })
            response = conn.getresponse()
            body = response.read(VM_RESULT_LIMIT + 1)
            if response.status != 200:
                raise OSError(f"relay VM operation failed (HTTP {response.status}); inspect status before retry")
            if len(body) > VM_RESULT_LIMIT:
                raise OSError("relay VM result exceeds its limit")
            return json.loads(body)
        finally:
            conn.close()

    def connect(self, op, timeout, boot=None):
        if boot is not None and not re.fullmatch(r"[a-f0-9]{32}", boot):
            raise ValueError("invalid relay boot claim")
        if not re.fullmatch(r"[a-z]{1,24}", op):
            raise ValueError("invalid relay operation name")
        deadline = time.monotonic() + timeout

        def remaining():
            seconds = deadline - time.monotonic()
            if seconds <= 0:
                raise TimeoutError("relay admission deadline expired")
            return seconds

        lease = self.lease(timeout=min(remaining(), 4))
        if not lease["active"]:
            raise RelayQueued("waiting for the Mission Control relay lease")
        lease_id = lease["lease_id"]
        if not re.fullmatch(r"[a-zA-Z0-9_-]{16,128}", lease_id):
            raise ValueError("invalid response to relay lease request")
        raw = socket.create_connection((self.host, self.port), timeout=remaining())
        conn = raw
        try:
            conn = self.context.wrap_socket(raw, server_hostname=self.host)
            host = f"[{self.host}]" if ":" in self.host else self.host
            boot_header = f"X-MC-Relay-Boot: {boot}\r\n" if boot else ""
            request = (
                f"POST /api/relay/stream/{self.machine}/{self.role} HTTP/1.1\r\n"
                f"Host: {host}:{self.port}\r\nAuthorization: Bearer {self.token}\r\n"
                "Connection: Upgrade\r\nUpgrade: brook-relay/1\r\n"
                f"X-MC-Relay-Lease: {lease_id}\r\nX-MC-Relay-Op: {op}\r\n"
                f"{boot_header}Content-Length: 0\r\n\r\n"
            )
            conn.settimeout(remaining())
            conn.sendall(request.encode("ascii"))
            head = bytearray()
            # Keep the v3 preface buffered in TLS when it follows the upgrade.
            while not head.endswith(b"\r\n\r\n"):
                if len(head) == 16 * 1024:
                    raise OSError("relay response headers exceeded their limit")
                conn.settimeout(remaining())
                byte = conn.recv(1)
                if not byte:
                    raise OSError("relay closed during upgrade")
                head.extend(byte)
            lines = head.decode("latin-1").split("\r\n")
            status = lines[0].split()
            if len(status) < 2 or status[1] != "101":
                code = status[1] if len(status) >= 2 and status[1].isdigit() else "invalid"
                raise OSError(f"relay stream rejected (HTTP {code})")
            if "upgrade: brook-relay/1" not in (line.lower() for line in lines[1:]):
                raise OSError("relay returned an unexpected upgrade protocol")
            conn.settimeout(remaining())
            return conn
        except BaseException:
            conn.close()
            raise
