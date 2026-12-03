"""Mission Control relay admission state, owned by the server event loop.

P1 leases govern MC relay streams. An existing guest can still accept
independent direct connections, and encrypted operations are client-declared.
"""

import asyncio
from dataclasses import dataclass, field
import hashlib
import ipaddress
from pathlib import Path
import json
import re
from secrets import token_urlsafe
from time import monotonic


CLASSES = ("rwx", "ro")
IDLE_LEASE_SECONDS = 600
MAX_LEASE_SECONDS = 4 * 3600
AGING_SECONDS = 15 * 60
MAX_WAITERS = 64
MAX_STREAMS = 8


@dataclass(frozen=True)
class RelayAgent:
    id: str
    display_name: str
    priority: int


@dataclass
class Lease:
    agent: RelayAgent
    session: str
    estimate_seconds: int
    queued_at: float
    id: str = field(default_factory=lambda: token_urlsafe(24))
    granted_at: float = -1
    touched_at: float = -1
    streams: int = 0
    retiring: bool = False
    takeover: bool = False

    def public(self):
        return {
            "agent": self.agent.id,
            "display_name": self.agent.display_name,
            "session": self.session,
            "estimate_seconds": self.estimate_seconds,
            "streams": self.streams,
            "retiring": self.retiring,
        }


class RelayLeases:
    def __init__(self, machines, clock=monotonic):
        self.clock = clock
        self.holders = {}
        self.waiters = {(machine, cls): [] for machine in machines for cls in CLASSES}

    def _rank(self, lease, now):
        age = int((now - lease.queued_at) / AGING_SECONDS)
        return (not lease.takeover, -min(3, lease.agent.priority + age), lease.queued_at)

    def _advance(self, slot, now):
        queue = self.waiters[slot]
        holder = self.holders.get(slot)
        if holder:
            expired = (now - holder.granted_at >= MAX_LEASE_SECONDS or
                       (holder.streams == 0 and now - holder.touched_at >= IDLE_LEASE_SECONDS))
            holder.retiring |= expired
            if not holder.retiring or holder.streams:
                return
            del self.holders[slot]
        if queue:
            next_lease = min(queue, key=lambda entry: self._rank(entry, now))
            queue.remove(next_lease)
            next_lease.granted_at = next_lease.touched_at = now
            self.holders[slot] = next_lease

    def request(self, machine, cls, agent, session, estimate_seconds=0):
        slot = (machine, cls)
        now = self.clock()
        self._advance(slot, now)
        holder = self.holders.get(slot)
        queue = self.waiters[slot]
        same = next((entry for entry in queue if entry.agent.id == agent.id), None)
        if holder and not holder.retiring and holder.agent.id == agent.id:
            return holder
        if same:
            return same
        if len(queue) >= MAX_WAITERS:
            raise OverflowError("relay lease queue is full")
        lease = Lease(agent, session, estimate_seconds, now)
        queue.append(lease)
        self._advance(slot, now)
        return lease

    def _owned(self, slot, agent, lease_id):
        now = self.clock()
        self._advance(slot, now)
        lease = self.holders.get(slot)
        if not lease or lease.id != lease_id or lease.agent.id != agent.id or lease.retiring:
            raise PermissionError("an active relay lease is required")
        return lease, now

    def retired(self, machine, cls, lease):
        slot = (machine, cls)
        self._advance(slot, self.clock())
        return self.holders.get(slot) is not lease or lease.retiring

    def renew(self, machine, cls, agent, lease_id):
        lease, now = self._owned((machine, cls), agent, lease_id)
        lease.touched_at = now

    def begin(self, machine, cls, agent, lease_id):
        lease, now = self._owned((machine, cls), agent, lease_id)
        if lease.streams >= MAX_STREAMS:
            raise OverflowError("relay stream capacity exceeded")
        lease.streams += 1
        lease.touched_at = now
        return lease

    def end(self, machine, cls, lease):
        slot = (machine, cls)
        if self.holders.get(slot) is not lease or lease.streams == 0:
            raise RuntimeError("relay stream released twice")
        lease.streams -= 1
        lease.touched_at = self.clock()
        self._advance(slot, lease.touched_at)

    def release(self, machine, cls, agent, lease_id):
        slot = (machine, cls)
        now = self.clock()
        self._advance(slot, now)
        holder = self.holders.get(slot)
        if holder and holder.id == lease_id and holder.agent.id == agent.id:
            holder.retiring = True
        else:
            queue = self.waiters[slot]
            queued = next((entry for entry in queue if entry.id == lease_id and entry.agent.id == agent.id), None)
            if queued is None:
                raise PermissionError("no owned relay lease")
            queue.remove(queued)
        self._advance(slot, now)

    def takeover(self, machine, cls, agent, session, estimate_seconds):
        if agent.priority < 2:
            raise PermissionError("takeover requires the coordinator or operator")
        slot = (machine, cls)
        now = self.clock()
        self._advance(slot, now)
        holder = self.holders.get(slot)
        if holder and not holder.retiring and holder.agent.id == agent.id:
            return holder
        queue = self.waiters[slot]
        previous = next((item for item in queue if item.agent.id == agent.id), None)
        if previous:
            queue.remove(previous)
        if len(queue) >= MAX_WAITERS:
            raise OverflowError("relay lease queue is full")
        lease = Lease(agent, session, estimate_seconds, now, takeover=True)
        # An explicit takeover ranks first while the retiring holder drains.
        queue.insert(0, lease)
        if holder:
            holder.retiring = True
        self._advance(slot, now)
        return lease

    def snapshot(self):
        now = self.clock()
        result = {}
        for slot, queue in self.waiters.items():
            self._advance(slot, now)
            holder = self.holders.get(slot)
            machine, cls = slot
            result.setdefault(machine, {})[cls] = {
                "holder": holder.public() if holder else None,
                "queue": [entry.public() for entry in sorted(queue, key=lambda entry: self._rank(entry, now))],
            }
        return result


# P1 uses the declared class for admission. A guest validates the operation
# itself in P2. Free-form commands and mutation never qualify as read-only.
OPERATIONS = {
    "status": ("ro", "command"),
    "logs": ("ro", "command"),
    "stats": ("ro", "command"),
    "windows": ("ro", "command"),
    "capture": ("ro", "command"),
    "fetch": ("ro", "bulk"),
    "command": ("rwx", "command"),
    "job": ("rwx", "command"),
    "input": ("rwx", "command"),
    "launch": ("rwx", "command"),
    "power": ("rwx", "command"),
    "upload": ("rwx", "bulk"),
    "bulk": ("rwx", "bulk"),
    "update": ("rwx", "update"),
    "store": ("rwx", "store"),
}
_ID = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,95}\Z")
_DIGEST = re.compile(r"[a-f0-9]{64}\Z")
ROUTE_CHANNELS = frozenset(("command", "bulk", "update", "store"))
CHUNK_BYTES = 64 * 1024


class Relay:
    def __init__(self, config, clock=monotonic):
        self.agents = {}
        for name, row in config["agents"].items():
            digest = row["bearer_sha256"]
            priority = row["priority"]
            if (not _ID.fullmatch(name) or not _DIGEST.fullmatch(digest) or digest in self.agents
                    or type(priority) is not int or not 0 <= priority <= 3):
                raise ValueError("invalid relay agent entry")
            self.agents[digest] = RelayAgent(name, display_text(row["display_name"]), priority)
        self.routes = {}
        for name, channels in config["machines"].items():
            if not _ID.fullmatch(name) or "command" not in channels or not channels.keys() <= ROUTE_CHANNELS:
                raise ValueError("invalid relay machine entry")
            routes = {}
            for channel, endpoint in channels.items():
                host, port = endpoint
                addr = ipaddress.ip_address(host)
                if addr.is_unspecified or addr.is_multicast or type(port) is not int or not 1 <= port <= 65535:
                    raise ValueError("invalid relay endpoint")
                routes[channel] = (str(addr), port)
            self.routes[name] = routes
        self.vm_registries = {}
        for name, value in config.get("vm_registries", {}).items():
            registry = Path(value)
            if not _ID.fullmatch(name) or name in self.routes or not registry.is_absolute():
                raise ValueError("invalid relay VM registry")
            self.vm_registries[name] = registry.resolve()
            self.routes[name] = {}
        self.portable_descriptors = {}
        for name, value in config.get("portable_descriptors", {}).items():
            descriptor = Path(value)
            if not _ID.fullmatch(name) or name in self.routes or not descriptor.is_absolute():
                raise ValueError("invalid portable VM descriptor")
            self.portable_descriptors[name] = descriptor.resolve()
            self.routes[name] = {}
        self.robot_devices = {}
        for device, machine in config.get("robot_devices", {}).items():
            if not display_text(device) == device or machine not in self.routes:
                raise ValueError("invalid robot-device binding")
            self.robot_devices[device] = machine
        self.leases = RelayLeases(self.routes, clock)

    @classmethod
    def load(cls, path):
        return cls(json.loads(path.read_text(encoding="utf-8")))

    def authenticate(self, authorization):
        if not authorization.startswith("Bearer ") or len(authorization) > 512:
            raise PermissionError("relay credential required")
        token = authorization[7:]
        digest = hashlib.sha256(token.encode("utf-8")).hexdigest()
        agent = self.agents.get(digest)
        if agent is None:
            raise PermissionError("relay credential rejected")
        return agent

    def target(self, machine, cls, op):
        if machine not in self.routes or cls not in CLASSES or op not in OPERATIONS:
            raise ValueError("unknown relay route or operation")
        required, channel = OPERATIONS[op]
        if cls == "ro" and required != "ro":
            raise PermissionError("operation requires a mutating lease")
        if channel not in self.routes[machine]:
            raise ValueError("channel is unavailable for this machine")
        return self.routes[machine][channel]


def display_text(value):
    if (not isinstance(value, str) or not value.strip() or len(value) > 100
            or not value.isprintable()):
        raise ValueError("a short display label is required")
    return value.strip()


async def transfer(client_reader, client_writer, guest_reader, guest_writer, counts, revoked,
                   idle_seconds=120, clock=monotonic, progress=None):
    """Forward bounded chunks. Counts represent flushed wire bytes, never content."""
    last = clock()

    async def pump(reader, writer, key):
        nonlocal last
        while chunk := await reader.read(CHUNK_BYTES):
            writer.write(chunk)
            await writer.drain()
            counts[key] += len(chunk)
            last = clock()

    async def watchdog():
        published = dict(counts)
        while True:
            if revoked():
                return "lease_retired"
            if clock() - last >= idle_seconds:
                return "idle_timeout"
            if progress and published != counts:
                published = dict(counts)
                await progress(published)
            await asyncio.sleep(min(1, idle_seconds))

    tasks = [asyncio.create_task(pump(client_reader, guest_writer, "to_guest")),
             asyncio.create_task(pump(guest_reader, client_writer, "from_guest")),
             asyncio.create_task(watchdog())]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        if any(task.exception() is not None for task in done):
            return "transport_error"
        return tasks[2].result() if tasks[2] in done else "transport_closed"
    finally:
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
