"""Agent-presence heartbeats behind the guest taskbar agent indicator.

VM sessions use a long-lived MCP presence tracker. Hardware operations,
including one-shot CLI calls, hold a scoped lease while their request runs.

The guest sees only its debug listener. It shows the agent icon while beats
are fresh, a warning variant once they have been silent for 3x the interval
(minimum 30 s), and nothing after an explicit detach or 10 minutes of
silence. A clean server exit sends detach so the guest can tell a deliberate
disconnect from a lost one; a killed server and a host/network outage remain
indistinguishable to the guest.

Beats deliberately do not take the per-session operation lock. They are one
short idempotent framed line on their own connection, so they may interleave
between an operation's connections (as any separate client can) and keep the
indicator fresh during long transfers. BROOK_BRIDGE_HEARTBEAT=0 disables them
(for example when measuring idle network behaviour).
"""
import os
import threading
import time
import uuid
from functools import wraps

INTERVAL_S = 10
# Stop (and detach) a session the agent has not used for this long, so an
# abandoned chat's server does not claim a connected agent indefinitely.
IDLE_DETACH_S = 30 * 60
BEAT_TIMEOUT_S = 3
# Presence is advisory. An overloaded bridge should still serve the user's
# requested operation within its own timeout budget.
OPERATION_BEAT_TIMEOUT_S = 0.75


class PresenceGone(Exception):
    """The session can no longer be heartbeated (stopped, rebooted, detached, unsupported)."""


def enabled():
    return os.environ.get('BROOK_BRIDGE_HEARTBEAT', '1') != '0'


def operation(label):
    """Keep one passive status row across all RPCs in a Hardware operation."""
    def decorate(method):
        @wraps(method)
        def invoke(self, session, *args, **kwargs):
            with self.presence_operation(session, label) as lease:
                result = method(self, session, *args, **kwargs)
                if lease is not None:
                    lease.observe(result)
                return result
        return invoke
    return decorate


def _field(value, limit):
    # The guest UI consumes printable ASCII. Encoding encloses each field,
    # including spaces, without admitting a control character to the parser.
    value = value if isinstance(value, str) else ''
    text = ''.join(c if 32 <= ord(c) <= 126 else '?' for c in value[:limit + 1])
    if len(text) > limit:
        text = text[:limit - 3] + '...'
    return text.encode('ascii').hex() or '-'


class OperationPresence:
    """Best-effort status attached to an otherwise unchanged guest operation."""

    def __init__(self, session, label, send, interval=INTERVAL_S):
        self.session = session
        self.label = label
        self.send = send
        self.interval = interval
        self.id = uuid.uuid4().hex
        self.thread = None
        self.stop = threading.Event()
        self.started = False
        self.announced = False
        self.failed = False

    def start(self, data, named):
        if self.started:
            return
        self.started, self.named = True, named
        if named:
            display = os.environ.get('BROOK_BRIDGE_AGENT_NAME') or data.get('agent') or os.environ.get('MC_AGENT') or 'Brook agent'
            machine = data.get('machine')
            fields = [_field(display, 20), _field(machine if machine != data.get('host') else None, 8),
                      _field(data.get('session_name'), 18), _field(self.label, 16)]
            # The four encoded fields plus two UUIDs fit the 220-byte
            # command line. v3 already pins the boot in its handshake.
            self.command = f'bridge presence active {self.interval} {self.session} {self.id} ' + ' '.join(fields)
        else:
            self.command = f'bridge presence beat {self.interval}'
        try:
            if not self.beat():
                return
        except (PresenceGone, OSError):
            # The main command owns delivery and its error reporting.
            return
        self.announced = True
        thread = threading.Thread(target=self.refresh, name='hardware-presence', daemon=True)
        try:
            thread.start()
        except RuntimeError:
            return
        self.thread = thread

    def beat(self):
        reply = self.send(self.command, self.named)
        version = 'presence_named_api' if self.named else 'presence_api'
        return isinstance(reply, dict) and reply.get(version) == 1 and not reply.get('presence_error')

    def refresh(self):
        while not self.stop.wait(self.interval):
            try:
                if not self.beat():
                    return
            except PresenceGone:
                return
            except OSError:
                continue

    def observe(self, result):
        if not isinstance(result, dict):
            return
        exit_code = result['exit'].get('code') if isinstance(result.get('exit'), dict) else None
        self.failed |= bool(result.get('ok') is False or result.get('error') or result.get('errno')
                            or exit_code or result.get('state') in ('failed', 'refused', 'cancelled', 'needs_inspection')
                            or (type(result.get('requested')) is int and result.get('completed') != result['requested']))

    def close(self):
        self.stop.set()
        if self.thread is not None:
            # The send has its own bounded timeout. Join it before finish so a
            # heartbeat cannot be queued locally after the finish request.
            self.thread.join(timeout=OPERATION_BEAT_TIMEOUT_S + 0.25)
        if not self.announced or not self.named:
            return
        outcome = 'failed' if self.failed else 'ok'
        try:
            self.send(f'bridge presence finish {self.session} {self.id} {outcome}', True)
        except (PresenceGone, OSError):
            pass


class Presence:
    def __init__(self, send, interval=INTERVAL_S, idle_detach=None, clock=time.monotonic):
        # send(kind, session, command) -> reply dict. It raises PresenceGone
        # for permanent conditions and OSError for transient transport loss.
        self.send = send
        self.interval = interval
        self.idle_detach = idle_detach if idle_detach is not None else float(
            os.environ.get('BROOK_BRIDGE_HEARTBEAT_IDLE_S', IDLE_DETACH_S))
        self.clock = clock
        self.targets = {}
        self.lock = threading.Lock()
        # Held across each send so forget() can wait out an in-flight beat
        # before the caller sends its own detach.
        self.send_lock = threading.Lock()
        self.wake = threading.Event()
        self.stopping = threading.Event()
        self.thread = None

    def start(self):
        self.thread = threading.Thread(target=self.run, name='presence', daemon=True)
        self.thread.start()
        return self

    def touch(self, kind, session):
        if kind not in ('vm', 'hw') or not isinstance(session, str):
            return
        with self.lock:
            entry = self.targets.get((kind, session))
            fresh = entry is None
            if fresh:
                entry = self.targets[(kind, session)] = {'state': 'pending', 'failures': 0, 'last_beat': None}
            entry['last_use'] = self.clock()
        if fresh:
            self.wake.set()

    def forget(self, kind, session):
        with self.lock:
            removed = self.targets.pop((kind, session), None) is not None
        with self.send_lock:
            pass
        return removed

    def entry(self, kind, session):
        with self.lock:
            entry = self.targets.get((kind, session))
            return dict(entry, interval_s=self.interval) if entry else None

    def status(self):
        with self.lock:
            return {f'{k}:{s}': dict(v) for (k, s), v in self.targets.items()}

    def beat_one(self, kind, session, entry):
        now = self.clock()
        if now - entry['last_use'] >= self.idle_detach:
            self.forget(kind, session)
            self.detach(kind, session)
            return 'idle_detached'
        try:
            with self.send_lock:
                with self.lock:
                    if (kind, session) not in self.targets:
                        return 'forgotten'
                reply = self.send(kind, session, f'bridge presence beat {self.interval}')
        except PresenceGone:
            self.forget(kind, session)
            return 'gone'
        except OSError:
            with self.lock:
                entry['failures'] += 1
                entry['state'] = 'unreachable'
            return 'unreachable'
        if not isinstance(reply, dict) or reply.get('presence_api') != 1:
            # Older guest kernels: nothing to drive, stop sending.
            self.forget(kind, session)
            return 'unsupported'
        with self.lock:
            entry.update(state='beating', failures=0, last_beat=now)
        return 'beating'

    def tick(self):
        with self.lock:
            targets = list(self.targets.items())
        return {f'{k}:{s}': self.beat_one(k, s, entry) for (k, s), entry in targets}

    def detach(self, kind, session):
        try:
            self.send(kind, session, 'bridge presence detach')
            return True
        except (PresenceGone, OSError):
            return False

    def run(self):
        while not self.stopping.is_set():
            self.wake.clear()
            self.tick()
            # A newly touched session beats immediately; otherwise every interval.
            self.wake.wait(self.interval)

    def close(self):
        """Clean server exit: stop beating and tell each guest the agent left."""
        self.stopping.set()
        self.wake.set()
        if self.thread is not None:
            self.thread.join(timeout=BEAT_TIMEOUT_S + 1)
        with self.lock:
            targets = list(self.targets)
            self.targets.clear()
        for kind, session in targets:
            self.detach(kind, session)
