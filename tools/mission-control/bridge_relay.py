"""Mission Control relay admission state, owned by the server event loop.

P1 leases govern MC relay streams. An existing guest can still accept
independent direct connections, and encrypted operations are client-declared.
"""

from dataclasses import dataclass, field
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
        return (-min(3, lease.agent.priority + age), lease.queued_at)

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
