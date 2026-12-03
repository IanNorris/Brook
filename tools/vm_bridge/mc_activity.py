"""Best-effort command metadata for Mission Control. Guest data stays local."""

import contextlib
import functools
import json
import os
from pathlib import Path
import ssl
import time
import urllib.request
import uuid


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _post(path, body, timeout):
    root = Path("/data/Programming/Brook/notes/mission-control")
    ca = Path(os.environ.get("MC_CAFILE", root / "tls/ca.crt"))
    url = os.environ.get("MC_URL", "https://127.0.0.1:9150" if ca.is_file() else "http://127.0.0.1:9150").rstrip("/")
    try:
        token = os.environ.get("MC_TOKEN") or Path(os.environ.get("MC_TOKEN_FILE", root / "token")).read_text().strip()
        if not token:
            return
        handlers = [NoRedirect(), urllib.request.ProxyHandler({})]
        if url.startswith("https://"):
            handlers.append(urllib.request.HTTPSHandler(context=ssl.create_default_context(cafile=str(ca))))
        request = urllib.request.Request(url + path, json.dumps(body).encode(),
                                         {"Content-Type": "application/json", "Authorization": "Bearer " + token})
        with urllib.request.build_opener(*handlers).open(request, timeout=timeout):
            pass
    except (OSError, ValueError):
        pass  # An unavailable board must never replay or fail a hardware command.


def post_activity(body):
    _post("/api/activity", body, 0.4)


def post_bridge_activity(machine):
    _post("/api/bridge-activity", {"machine": machine}, 0.15)


class Operation:
    def __init__(self, info, op, summary):
        self.body = {k: info[k] for k in ("agent", "machine", "session", "session_name", "guest_boot_id") if info.get(k)}
        self.body.update(op=op, summary=summary, command_id=uuid.uuid4().hex)
        self.began = time.monotonic()
        self.ok = True

    def observe(self, value):
        if not isinstance(value, dict):
            return
        exit_code = (value.get("exit") or {}).get("code") if isinstance(value.get("exit"), dict) else None
        self.ok = not (value.get("ok") is False or value.get("error") or value.get("errno") or
                       value.get("state") in ("failed", "refused", "cancelled", "needs_inspection") or
                       exit_code or (isinstance(value.get("requested"), int) and
                                     value.get("completed") != value["requested"]))


@contextlib.contextmanager
def report(info, op, summary):
    if os.environ.get("BROOK_MC_RELAY_URL") or not info.get("machine") or not info.get("agent"):
        yield None
        return
    operation = Operation(info, op, summary)
    post_activity(dict(operation.body, phase="begin"))
    try:
        yield operation
    except BaseException:
        operation.ok = False
        raise
    finally:
        ms = int((time.monotonic() - operation.began) * 1000)
        post_activity(dict(operation.body, phase="end", ok=operation.ok, ms=ms))


SAFE_COMMAND_PREFIXES = {
    ("bridge", "features"): "Feature settings",
    ("bridge", "hardware", "nv-gsp"): "NVIDIA diagnostics",
    ("bridge", "hardware", "nv-disp"): "NVIDIA display diagnostics",
    ("bridge", "hardware", "prof"): "Kernel profile",
    ("prof", "start"): "Start kernel profile",
    ("prof", "stop"): "Stop kernel profile",
    ("bridge", "hardware", "sched"): "Scheduler diagnostics",
}
TRANSFER_NAMES = {"put": "Upload a file", "get": "Download a file", "getz": "Download a file",
                  "frame": "Capture screenshot", "framez": "Capture screenshot", "disk": "Export disk"}


def description(op, default, args, kwargs):
    if op == "hw_command":
        words = str(kwargs.get("command", args[0] if args else "")).split(maxsplit=3)
        for prefix, label in SAFE_COMMAND_PREFIXES.items():
            if tuple(words[:len(prefix)]) == prefix:
                return label
    if op == "hw_transfer":
        action = kwargs.get("action", args[1] if len(args) > 1 else None)
        if isinstance(action, str):
            return TRANSFER_NAMES.get(action, default)
    if op == "hw_power":
        action = kwargs.get("operation", args[1] if len(args) > 1 else None)
        if isinstance(action, str):
            return {"restart": "Request restart", "shutdown": "Request shutdown", "commit": "Commit power request",
                    "force_apps": "Force apps closed", "force_restart": "Force restart"}.get(action, default)
    return default


def tracked(label):
    def decorate(func):
        op = "hw_" + func.__name__
        if op == "hw_ui_status":
            op = "hw_ui"
        @functools.wraps(func)
        def invoke(self, session, *args, **kwargs):
            with self.activity(session, op, description(op, label, args, kwargs)) as operation:
                value = func(self, session, *args, **kwargs)
                if operation is not None:
                    operation.observe(value)
                return value
        return invoke
    return decorate
