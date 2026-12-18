#include "fido_hidraw.h"
// syscall_epoll.cpp -- epoll instances and epoll_create/ctl/wait.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "signal_fd.h"
#include "sync_file.h"
#include "memory/object_cache.h"
#include "epoll_diagnostics.h"
#include "net.h"
#include "smp.h"
#include "syscall_internal.h"
#include "syscall_signal.h"
#include "syscall_eventfd.h"
#include "syscall_timerfd.h"
#include "syscall_dsp.h"
#include "syscall_pipe.h"
#include "syscall_unix_socket.h"
#include "syscall_time.h"
#include "timeout_value.h"
#include "syscall_poll.h"
#include "syscall_epoll.h"
#include "syscall_netlink.h"
#include "inotify.h"
#include "pidfd.h"
#include "syscall_handlers.h"
#include "wait_stats.h"

namespace brook {

struct EpollEvent {
    uint32_t events;
    union {
        int      fd;
        uint64_t u64;
        uint32_t u32;
        void*    ptr;
    } data;
} __attribute__((packed)); // Linux x86_64 ABI: packed to 12 bytes
void EpollFdHandleRef(void* handle) { EpollFdRef(static_cast<EpollInstance*>(handle)); }

// ---------------------------------------------------------------------------
// epoll — Linux epoll_create / epoll_ctl / epoll_wait
// ---------------------------------------------------------------------------
//
// Wayland compositors (weston, etc.) use epoll as their primary event loop.
// We implement a simple but correct epoll supporting EPOLLIN/EPOLLOUT on
// pipes, sockets, eventfds, timerfds, and other fd types.
//
// Data structures:
//   EpollInstance  — the epoll fd's state (interest list + ready list)
//   EpollEntry     — one registered fd (interest list entry)

static constexpr uint32_t EPOLLIN      = 0x001;
static constexpr uint32_t EPOLLOUT     = 0x004;
[[maybe_unused]] static constexpr uint32_t EPOLLRDHUP   = 0x2000;
[[maybe_unused]] static constexpr uint32_t EPOLLPRI     = 0x002;
static constexpr uint32_t EPOLLERR     = 0x008;
static constexpr uint32_t EPOLLHUP     = 0x010;
// Edge-triggered and one-shot semantics: see epoll_edge.h. Every source with
// generation counters (EpollLeafSnapshot) is edge-capable; the rest (nested
// epoll fds, signalfd, hidraw) remain level-triggered under EPOLLET.
static constexpr uint32_t EPOLLET      = epoll_bits::Edge;
static constexpr uint32_t EPOLLONESHOT = epoll_bits::OneShot;

[[maybe_unused]] static constexpr int EPOLL_CTL_ADD = 1;
static constexpr int EPOLL_CTL_DEL = 2;
static constexpr int EPOLL_CTL_MOD = 3;

// Locking
// -------
// EpollInstance::lock (per instance) protects that instance's entries[],
// count and ctlGeneration. It is a leaf lock: while it is held the code only
// copies or updates entries. It is never held together with another epoll
// instance's lock, across a readiness check (watchReady/EpollLeafReady), a
// pin (FdGetRef/FdPut), CopyToUser/CopyFromUser, an allocation or a sleep.
//
// Traversals (scan, nested readiness, waiter collection, graph validation)
// copy an instance's entries in small chunks under its lock, drop the lock,
// and evaluate the copies. Readiness is evaluated with no epoll lock held:
// the walk pins every fd it dereferences (including nested epoll fds, whose
// pin keeps the child EpollInstance alive), so ctl DEL, close or replacement
// cannot free what the walk is looking at. A chunked view is not an atomic
// snapshot of the whole interest list; readiness is inherently a racing
// observation, and the one thing that needs a stable view, the edge-trigger
// / oneshot commit after copyout, is guarded by ctlGeneration: any ctl on
// the instance between the scan's first chunk and the commit skips the
// commit (a possible spurious re-report, never a lost edge).
//
// g_epollGraphLock serialises only epoll_ctl(ADD) of an epoll fd, i.e. the
// operations that create epoll-to-epoll edges, so that cycle/depth
// validation of one new edge cannot race another new edge. It is taken
// before any instance lock (order: g_epollGraphLock -> EpollInstance::lock),
// and validation itself takes instance locks one at a time. DEL and MOD
// never add edges, and scans/waits never take it, so unrelated epoll
// instances never contend (the Dell gen 433 Xwayland/Steam convoy).
// Edges that appear through fd-number reuse are not validated (as before);
// walks tolerate cycles through their active/depth guards.
static KMutex g_epollGraphLock{};
struct EpollInstanceGuard {
    EpollInstance* ep;
    explicit EpollInstanceGuard(EpollInstance* instance) : ep(instance) { KMutexLock(&ep->lock); }
    ~EpollInstanceGuard() { KMutexUnlock(&ep->lock); }
};
static constexpr int EPOLL_MAX_DEPTH = 5; // four epoll-to-epoll edges
static constexpr int EPOLL_SNAPSHOT_CHUNK = 32; // entries copied per lock hold

// Copy entries [start, start+capacity) (bounded by count) under the
// instance lock. Returns the number copied, 0 past the end.
static int EpollCopyEntries(EpollInstance* ep, int start, EpollEntry* out,
                            int capacity, uint64_t* generation)
{
    EpollInstanceGuard guard(ep);
    *generation = ep->ctlGeneration;
    int end = ep->count < EPOLL_MAX_FDS ? ep->count : EPOLL_MAX_FDS;
    int n = 0;
    for (int i = start; i < end && n < capacity; ++i) out[n++] = ep->entries[i];
    return n;
}

// Lazily drop an entry whose fd no longer exists, unless an epoll_ctl
// touched the instance since the entry was copied (it may now name a
// reopened fd that userspace re-registered with MOD).
static void EpollForgetClosed(EpollInstance* ep, int index, int fd, uint64_t generation)
{
    EpollInstanceGuard guard(ep);
    if (ep->ctlGeneration == generation && ep->entries[index].fd == fd)
        ep->entries[index].fd = -1;
}

// Check if a single fd is ready given the requested events mask.
// Returns the set of events that are actually ready.
static uint32_t EpollLeafReady(FdEntry* fde, uint32_t events)
{
    // A closed watch is not an fd producing a hangup event. In particular,
    // do not feed libuv orphan ERR|HUP notifications forever after close.
    if (!fde) return 0;

    if(fde->type==FdType::NetlinkSocket)return NetlinkReady(static_cast<NetlinkSocket*>(fde->handle),events);
    if(fde->type==FdType::Inotify)return fde->handle?InotifyReady(static_cast<InotifyHandle*>(fde->handle),events):0;
    if(fde->type==FdType::Pidfd)return PidfdReady(static_cast<PidfdHandle*>(fde->handle),events);
    if(FdNamedFifo(fde))return NamedFifoReady(fde,events);
    if (fde->type == FdType::Pipe && fde->handle)
        return PipeEndpointReady(*static_cast<PipeBuffer*>(fde->handle), fde->flags & 1, events);
    if (fde->type == FdType::DevHidraw) return HidrawReady(static_cast<HidrawFile*>(fde->handle), events, HidrawObserve::Epoll);
    if(fde->type==FdType::SyncFile && fde->handle)return SyncFileReady(*static_cast<SyncFileData*>(fde->handle),events);
    if(fde->type==FdType::SignalFd && fde->handle)
        return SignalFdReady(ProcessCurrent(),static_cast<SignalFd*>(fde->handle),events);

    if (fde->type == FdType::EventFd && fde->handle)
        return EventFdReady(static_cast<EventFdData*>(fde->handle), events).ready;

    uint32_t ready = 0;
    if (fde->type == FdType::Socket && fde->handle) {
        int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
        if (brook::SockPollHangup(si))
            ready |= EPOLLHUP | EPOLLRDHUP;
    }
    if (fde->type == FdType::UnixSocket && fde->handle)
        return UnixSocketReady(static_cast<UnixSocketData*>(fde->handle),events);
    if (fde->type == FdType::DevDsp) {
        // Walks pin the open description; scan only cached mixer state here.
        auto* dsp = static_cast<DspState*>(fde->handle);
        AudioStreamProgress progress{};
        if (!dsp || !AudioMixerGetProgress(dsp->mixerStreamId, &progress))
            return EPOLLERR;
        // Recovery occurs in write/query under ioLock, never in this scan.
        return (events & EPOLLOUT) && (progress.discontinuity || AudioStreamWritable(progress))
            ? EPOLLOUT : 0;
    }

    if (events & EPOLLIN) {
        bool readable = false;
        if (fde->type == FdType::Socket && fde->handle) {
            int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
            readable = brook::SockPollReady(si, true, false);
        } else if (fde->type == FdType::TimerFd && fde->handle) {
            readable = TimerFdReady(static_cast<TimerFdData*>(fde->handle));
        } else if (fde->type == FdType::Vnode) {
            readable = true; // files always readable
        } else if (fde->type == FdType::DevTty && fde->handle) {
            auto* pair = static_cast<TtyDevicePair*>(fde->handle);
            auto* rp = static_cast<PipeBuffer*>(pair->readPipe);
            readable = (rp->count() > 0 || rp->writers == 0);
        }
        if (readable) ready |= EPOLLIN;
    }

    if (events & EPOLLOUT) {
        bool writable = false;
        if (fde->type == FdType::Socket && fde->handle) {
            int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
            writable = brook::SockPollReady(si, false, true);
        } else if (fde->type == FdType::Vnode || fde->type == FdType::DebugConsole) {
            writable = true;
        } else if (fde->type == FdType::DevTty) {
            writable = true;
        } else if (fde->type == FdType::MemFd) {
            writable = true;
        }
        if (writable) ready |= EPOLLOUT;
    }

    return ready;
}

static uint64_t EpollGen(const volatile uint64_t& generation)
{
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

// Readiness plus the source's edge generations (epoll_edge.h). Generations
// are loaded before the readiness state is evaluated: a snapshot never claims
// a transition whose resulting state it did not observe, so committing it can
// cause at most a spurious later report, never a lost edge.
static EpollSourceSnapshot EpollLeafSnapshot(FdEntry* fde, uint32_t events)
{
    EpollSourceSnapshot s{};
    if (!fde || !fde->handle) {
        s.ready = EpollLeafReady(fde, events);
        return s;
    }
    if (FdNamedFifo(fde)) {
        if (PipeBuffer* pipe = FdPipe(fde)) {
            s.identity = reinterpret_cast<uintptr_t>(pipe);
            s.inGeneration = EpollGen(pipe->inGeneration);
            s.outGeneration = EpollGen(pipe->outGeneration);
            s.edge = true;
        }
        s.ready = EpollLeafReady(fde, events);
        return s;
    }
    switch (fde->type) {
    case FdType::EventFd: {
        const auto e = EventFdReady(static_cast<EventFdData*>(fde->handle), events);
        return {e.identity, e.inGeneration, e.outGeneration, e.ready, true};
    }
    case FdType::SyncFile: {
        // A fence signals once: its identity is the only edge.
        auto* fence = static_cast<SyncFileData*>(fde->handle);
        return {fence->identity, 1, 0, SyncFileReady(*fence, events), true};
    }
    case FdType::TimerFd: {
        auto* timer = static_cast<TimerFdData*>(fde->handle);
        uint64_t fired = 0;
        const bool readable = TimerFdReadyGeneration(timer, &fired);
        return {reinterpret_cast<uintptr_t>(timer), fired, 0,
                (events & EPOLLIN) && readable ? EPOLLIN : 0u, true};
    }
    case FdType::DevDsp: {
        auto* dsp = static_cast<DspState*>(fde->handle);
        AudioStreamProgress progress{};
        if (!AudioMixerGetProgress(dsp->mixerStreamId, &progress))
            return {reinterpret_cast<uintptr_t>(dsp), 0, 0, EPOLLERR, true};
        // Space appears as frames complete; a new epoch or discontinuity is a change too.
        const uint64_t out = progress.completedFrames + progress.epoch + (progress.discontinuity ? 1 : 0);
        const bool writable = progress.discontinuity || AudioStreamWritable(progress);
        return {reinterpret_cast<uintptr_t>(dsp), 0, out, (events & EPOLLOUT) && writable ? EPOLLOUT : 0u, true};
    }
    case FdType::Pipe: {
        auto* pipe = static_cast<PipeBuffer*>(fde->handle);
        s.identity = reinterpret_cast<uintptr_t>(pipe);
        s.inGeneration = EpollGen(pipe->inGeneration);
        s.outGeneration = EpollGen(pipe->outGeneration);
        s.edge = true;
        break;
    }
    case FdType::DevTty: {
        // Input is the read pipe; output is always writable (one report).
        auto* pair = static_cast<TtyDevicePair*>(fde->handle);
        auto* input = static_cast<PipeBuffer*>(pair->readPipe);
        s.identity = reinterpret_cast<uintptr_t>(pair);
        s.inGeneration = input ? EpollGen(input->inGeneration) : 0;
        s.edge = true;
        break;
    }
    case FdType::DebugConsole:
        s.identity = reinterpret_cast<uintptr_t>(fde->handle);
        s.edge = true;
        break;
    case FdType::UnixSocket: {
        auto* usd = static_cast<UnixSocketData*>(fde->handle);
        const auto state = static_cast<UnixSocketData::State>(
            __atomic_load_n(reinterpret_cast<const volatile uint8_t*>(&usd->state), __ATOMIC_ACQUIRE));
        PipeBuffer* rx = usd->rxPipe;
        PipeBuffer* tx = usd->txPipe;
        if (state == UnixSocketData::State::Listening) {
            s.identity = reinterpret_cast<uintptr_t>(usd) | 1;
            s.inGeneration = EpollGen(usd->listenGeneration);
        } else if (state == UnixSocketData::State::Connected && rx && tx) {
            // A new identity on connect reports the fresh connection once.
            s.identity = reinterpret_cast<uintptr_t>(rx);
            s.inGeneration = EpollGen(rx->inGeneration);
            s.outGeneration = EpollGen(tx->outGeneration);
        } else {
            s.identity = reinterpret_cast<uintptr_t>(usd) | 2;
        }
        s.edge = true;
        break;
    }
    case FdType::Socket: {
        const int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
        s.identity = static_cast<uint64_t>(si) + 1;
        brook::SockPollGenerations(si, &s.inGeneration, &s.outGeneration);
        s.edge = true;
        break;
    }
    case FdType::Inotify: {
        auto* inotify = static_cast<InotifyHandle*>(fde->handle);
        s.identity = reinterpret_cast<uintptr_t>(inotify);
        s.inGeneration = InotifyGeneration(inotify);
        s.edge = true;
        break;
    }
    case FdType::NetlinkSocket: {
        auto* netlink = static_cast<NetlinkSocket*>(fde->handle);
        s.identity = reinterpret_cast<uintptr_t>(netlink);
        s.inGeneration = EpollGen(netlink->inGeneration);
        s.edge = true; // always writable: one report
        break;
    }
    default:
        break; // level-triggered (signalfd, hidraw, ...)
    }
    s.ready = EpollLeafReady(fde, events);
    return s;
}

// Heap-backed walk state: recursive kernel stacks must not contain MAX_FDS
// arrays. Pins survive registration/sleep/cleanup, even if ctl DEL or close
// changes the graph. Entries still use Brook's existing numeric-fd identity.
struct EpollWalk {
    Process* proc;
    // Per-descriptor scratch, keyed by fd number. The first MAX_FDS live inline;
    // numbers above that (esync: wineserver's sockets and pipes sit above
    // thousands of eventfds) get 1024-entry chunks allocated on first use, so a
    // process that never leaves the first chunk pays nothing.
    struct FdScratch { FdEntry* pin; uint32_t mask; bool attempted; };
    FdScratch first[MAX_FDS];
    FdScratch* high[FD_OVERFLOW_CHUNKS];
    int highWater; // one past the largest fd number pinned so far
    FdScratch* scratch(int fd, bool create) {
        if (fd < 0 || static_cast<uint32_t>(fd) >= FD_TABLE_MAX) return nullptr;
        if (static_cast<uint32_t>(fd) < FD_CHUNK) return &first[fd];
        const uint32_t block = static_cast<uint32_t>(fd) / FD_CHUNK - 1;
        if (!high[block]) {
            if (!create) return nullptr;
            high[block] = static_cast<FdScratch*>(kmalloc(sizeof(FdScratch) * FD_CHUNK));
            if (!high[block]) return nullptr;
            __builtin_memset(high[block], 0, sizeof(FdScratch) * FD_CHUNK);
        }
        return &high[block][static_cast<uint32_t>(fd) % FD_CHUNK];
    }
    FdEntry* pinOf(int fd) { auto* e = scratch(fd, false); return e ? e->pin : nullptr; }
    uint32_t maskOf(int fd) { auto* e = scratch(fd, false); return e ? e->mask : 0; }
    void addMask(int fd, uint32_t bits) { if (auto* e = scratch(fd, false)) e->mask |= bits; }
    // Drop every pin and free the overflow chunks (the walk object is reused).
    void releasePins() {
        for (int fd = 0; fd < highWater; fd++) if (pinOf(fd)) FdPut(proc, fd);
        for (auto*& block : high) if (block) { kfree(block); block = nullptr; }
        highWater = 0;
    }
    // Selected events with the registration and mark they were evaluated
    // against. Edge/one-shot reports are claimed under the instance lock
    // before copyout (EpollScanReady); peeking never changes a watch.
    struct Delivery {
        int index, fd;
        uint32_t events;
        uint64_t armSeq;
        EpollEdgeMark previous; // the entry's mark when evaluated
        EpollEdgeMark next;     // the mark this report records
    } deliveries[MAX_FDS];
    struct Node {
        EpollInstance* ep;
        uint8_t ready[EPOLL_MAX_DEPTH]; // 0 unknown, 1 false, 2 true
        bool active;
        uint8_t collectedDepth;
        int height;
    } nodes[EPOLL_MAX_FDS + 1];
    int count;
    // Per-depth entry copies: forEach at depth d only uses chunk[d], so a
    // nested visit (depth d+1) never overwrites the chunk its caller is
    // iterating. Written before read; never needs zeroing.
    EpollEntry chunk[EPOLL_MAX_DEPTH][EPOLL_SNAPSHOT_CHUNK];
    // epoll_ctl(ADD) validates the edge it is about to insert before
    // publishing it: height() treats it as an extra entry of edgeParent.
    EpollInstance* edgeParent;
    EpollInstance* edgeChild;
    FdEntry* pin(int fd) {
        FdScratch* entry = scratch(fd, true);
        if (!entry) return nullptr;
        if (!entry->attempted) {
            entry->attempted = true;
            entry->pin = FdGetRef(proc, fd);
            if (fd >= highWater) highWater = fd + 1;
        }
        return entry->pin;
    }
    Node* node(EpollInstance* ep) {
        for (int i = 0; i < count; i++) if (nodes[i].ep == ep) return &nodes[i];
        if (count >= EPOLL_MAX_FDS + 1) return nullptr;
        auto* n = &nodes[count++]; *n = Node{}; n->ep = ep; return n;
    }
    // Visit each live, pinnable entry of ep with no epoll lock held (see
    // Locking). visit(entry, slot) returns true to stop; forEach returns
    // whether it stopped early. *firstGeneration, if given, is the
    // ctlGeneration observed with the first chunk.
    template <typename Visit>
    bool forEach(EpollInstance* ep, int depth, Visit&& visit, uint64_t* firstGeneration = nullptr) {
        EpollEntry* buffer = chunk[depth];
        for (int base = 0;; base += EPOLL_SNAPSHOT_CHUNK) {
            uint64_t generation = 0;
            const int n = EpollCopyEntries(ep, base, buffer, EPOLL_SNAPSHOT_CHUNK, &generation);
            if (firstGeneration && base == 0) *firstGeneration = generation;
            for (int k = 0; k < n; ++k) {
                const EpollEntry& e = buffer[k];
                if (e.fd < 0) continue;
                // Linux keys a registration by (fd number, open file description) and drops it
                // when the description's last fd closes; an entry whose fd number now names
                // another description is stale (Steam: epoll_ctl ADD got EEXIST after close).
                FdEntry* pinned = pin(e.fd);
                if (!pinned || (e.file && pinned->file && OpenFileIdentity(pinned->file) != e.file)) {
                    EpollForgetClosed(ep, base + k, e.fd, generation); continue;
                }
                if (visit(e, base + k)) return true;
            }
            if (n < EPOLL_SNAPSHOT_CHUNK) return false;
        }
    }
    bool any(EpollInstance* ep, int depth = 0) {
        if (depth >= EPOLL_MAX_DEPTH) return false;
        auto* n = node(ep);
        if (!n || n->active) return false; // guard fd-reuse-created cycles too
        if (n->ready[depth]) return n->ready[depth] == 2;
        n->active = true;
        const bool result = forEach(ep, depth, [&](const EpollEntry& e, int) {
            return watchReady(e, depth) != 0;
        });
        n->active = false; n->ready[depth] = result ? 2 : 1;
        return result;
    }
    uint32_t ready(int fd, uint32_t events, int depth) {
        auto* fde = pin(fd);
        if (fde && fde->type == FdType::EpollFd && fde->handle)
            return (events & EPOLLIN) && any(static_cast<EpollInstance*>(fde->handle), depth + 1) ? EPOLLIN : 0;
        return EpollLeafReady(fde, events);
    }
    // Events this entry reports now: level, edge (generation moved since
    // the entry's mark) or nothing once a one-shot entry fired.
    uint32_t watchReady(const EpollEntry& entry, int depth, EpollSourceSnapshot* captured = nullptr) {
        if (entry.disabled) return 0;
        auto* fde = pin(entry.fd);
        EpollSourceSnapshot snapshot{};
        if (fde && fde->type == FdType::EpollFd && fde->handle)
            snapshot.ready = ready(entry.fd, entry.events, depth); // nested: level only
        else if (!EpollEdgeNeedsCommit(entry.events))
            snapshot.ready = EpollLeafReady(fde, entry.events);    // plain LT: no generations
        else
            snapshot = EpollLeafSnapshot(fde, entry.events);
        if (captured) *captured = snapshot;
        return EpollEdgeReport(entry.events, entry.disabled, entry.mark, snapshot);
    }
    void collect(EpollInstance* ep, int depth = 0) {
        if (depth >= EPOLL_MAX_DEPTH) return;
        auto* n = node(ep);
        if (!n || n->collectedDepth >= EPOLL_MAX_DEPTH - depth) return;
        n->collectedDepth = EPOLL_MAX_DEPTH - depth;
        forEach(ep, depth, [&](const EpollEntry& e, int) {
            auto* fde = pinOf(e.fd);
            if (!fde->handle) return false;
            if (fde->type == FdType::EpollFd) {
                if (e.events & EPOLLIN) collect(static_cast<EpollInstance*>(fde->handle), depth + 1);
            } else addMask(e.fd, e.events | EPOLLERR | EPOLLHUP);
            return false;
        });
    }
    // All edges participate in cycle/depth validation, regardless of masks.
    int height(EpollInstance* ep, int depth = 0) {
        if (depth >= EPOLL_MAX_DEPTH) return EPOLL_MAX_DEPTH + 1;
        auto* n = node(ep);
        if (!n || n->active) return EPOLL_MAX_DEPTH + 1;
        if (n->height) return n->height;
        n->active = true;
        int h = 1;
        auto edge = [&](EpollInstance* child) {
            const int candidate = height(child, depth + 1) + 1;
            if (candidate > h) h = candidate;
            return h > EPOLL_MAX_DEPTH;
        };
        const bool exceeded = forEach(ep, depth, [&](const EpollEntry& e, int) {
            auto* fde = pinOf(e.fd);
            if (fde->type != FdType::EpollFd || !fde->handle) return false;
            return edge(static_cast<EpollInstance*>(fde->handle));
        });
        if (!exceeded && ep == edgeParent && edgeChild) edge(edgeChild);
        n->active = false; n->height = h; return h;
    }
    // node() initialises each node it hands out, so forgetting the memo is
    // O(1). Clearing all EPOLL_MAX_FDS+1 nodes (about 24 KiB) here and the
    // whole walk (about 78 KiB) in EpollWalkOwner ran on every epoll_wait
    // iteration and was the 9% memset in the Dell gen 423 Torchlight II
    // profile (a busy epoll_wait caller), not GPU buffer zero-fill.
    void clearMemo() { count = 0; }
    // Fields that must start zeroed: pins/attempted (pin()), masks (OR-ed by
    // collect(), scanned by the waiter registration) and the memo. Delivery
    // records are written before they are read (EpollScanReady) and nodes
    // are initialised by node().
    void reset(Process* owner) {
        proc = owner;
        __builtin_memset(first, 0, sizeof(first));
        __builtin_memset(high, 0, sizeof(high));
        highWater = 0;
        count = 0;
        edgeParent = edgeChild = nullptr;
    }
};
// Reuse free scratch objects on hot epoll paths. Sleepers retain their own
// objects but do not occupy cache slots; any completed fallback can refill it.
// At most 32 free objects remain cached; concurrent waits retain heap fallback.
static ObjectCache<EpollWalk, 32> g_epollWalkCache{};
struct EpollWalkOwner {
    KernelOperationGuard operation; // unwind pins/storage before fatal cancellation
    EpollWalk* walk;
    explicit EpollWalkOwner(Process* proc) : operation(proc), walk(g_epollWalkCache.TryAcquire()) {
        if (!walk) walk = static_cast<EpollWalk*>(kmalloc(sizeof(EpollWalk)));
        if (walk) walk->reset(proc);
    }
    ~EpollWalkOwner() {
        if (!walk) return;
        walk->releasePins();
        if (!g_epollWalkCache.Release(walk)) kfree(walk);
    }
};
static bool g_epollDiagEnabled = false;
static EpollDiagSnapshot g_epollDiag[MAX_PROCESSES]{};
void EpollDiagEnable(bool enabled) { __atomic_store_n(&g_epollDiagEnabled, enabled, __ATOMIC_RELEASE); }
bool EpollDiagEnabled() { return __atomic_load_n(&g_epollDiagEnabled, __ATOMIC_ACQUIRE); }
bool EpollDiagTargetAvailable() {
#if defined(BROOK_EPOLL_TARGET_DIAGNOSTICS)
    return true;
#else
    return false;
#endif
}
bool EpollDiagRead(unsigned pid, EpollDiagSnapshot* output) {
    if (pid >= MAX_PROCESSES || !output) return false;
    const auto& row = g_epollDiag[pid];
    const uint64_t incarnation = __atomic_load_n(&row.incarnation, __ATOMIC_ACQUIRE);
    if (!incarnation) return false;
    for (unsigned i = 0; i < EpDiagCount; ++i)
        output->counters[i] = __atomic_load_n(&row.counters[i], __ATOMIC_RELAXED);
    output->incarnation = incarnation;
    return incarnation == __atomic_load_n(&row.incarnation, __ATOMIC_ACQUIRE);
}
static EpollDiagSnapshot* EpollDiagFor(Process* proc) {
    if (!EpollDiagEnabled() || proc->pid >= MAX_PROCESSES) return nullptr;
    auto* row = &g_epollDiag[proc->pid];
    // One live task owns a PID. Invalidate before reusing its diagnostic row.
    if (__atomic_load_n(&row->incarnation, __ATOMIC_RELAXED) != proc->incarnation) {
        __atomic_store_n(&row->incarnation, 0, __ATOMIC_RELEASE);
        for (auto& counter : row->counters) __atomic_store_n(&counter, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&row->incarnation, proc->incarnation, __ATOMIC_RELEASE);
    }
    return row;
}
static void EpollDiagAdd(EpollDiagSnapshot* row, EpollDiagCounter metric) {
    if (row) __atomic_fetch_add(&row->counters[metric], 1, __ATOMIC_RELAXED);
}
static int EpollScanReady(EpollWalk* walk, EpollInstance* ep,
                          EpollEvent* events, int maxevents, EpollDiagSnapshot* diag,
                          uint64_t eventsAddr) {
    int n = 0;
    bool claims = false;
    walk->clearMemo();
    // No epoll lock is held while readiness is evaluated (see Locking).
    walk->forEach(ep, 0, [&](const EpollEntry& e, int i) {
        EpollSourceSnapshot captured{};
        uint32_t ready = walk->watchReady(e, 0, &captured);
        if (ready) {
            walk->deliveries[n] = {i, e.fd, e.events, e.armSeq, e.mark, EpollEdgeMarkFor(captured)};
            claims |= EpollEdgeNeedsCommit(e.events);
            events[n].events = ready; events[n++].data.u64 = e.data;
            if (diag) {
                if (ready & EPOLLIN) EpollDiagAdd(diag, EpScanRead);
                if (ready & EPOLLOUT) EpollDiagAdd(diag, EpScanWrite);
                if (ready & EPOLLHUP) EpollDiagAdd(diag, EpScanHup);
                if (ready & EPOLLERR) EpollDiagAdd(diag, EpScanError);
                if (e.events & EPOLLET) EpollDiagAdd(diag, EpScanEdge);
                if (e.events & EPOLLONESHOT) EpollDiagAdd(diag, EpScanOneShot);
                __atomic_store_n(&diag->counters[EpLastFd], e.fd, __ATOMIC_RELAXED);
                __atomic_store_n(&diag->counters[EpLastType], static_cast<uint64_t>(walk->pinOf(e.fd)->type), __ATOMIC_RELAXED);
                __atomic_store_n(&diag->counters[EpLastRequested], e.events, __ATOMIC_RELAXED);
                __atomic_store_n(&diag->counters[EpLastReturned], ready, __ATOMIC_RELAXED);
            }
        }
        return n >= maxevents;
    });
    // Claim edge and one-shot reports before copyout, under the instance
    // lock, so concurrent waiters on one instance deliver each edge once:
    // a report evaluated against a mark another waiter has since replaced
    // (or a one-shot latch it has since set) is dropped. A registration
    // replaced by epoll_ctl meanwhile keeps its report but is not marked
    // (the new registration reports for itself; at worst a spurious event).
    if (claims) {
        EpollInstanceGuard guard(ep);
        int kept = 0;
        for (int i = 0; i < n; ++i) {
            const auto& d = walk->deliveries[i];
            bool keep = true;
            if (EpollEdgeNeedsCommit(d.events)) {
                auto& entry = ep->entries[d.index];
                if (entry.fd == d.fd && entry.armSeq == d.armSeq) {
                    if (entry.disabled || entry.mark != d.previous) keep = false;
                    else {
                        entry.mark = d.next;
                        if (d.events & EPOLLONESHOT) entry.disabled = true;
                    }
                }
            }
            if (!keep) continue;
            if (kept != i) { events[kept] = events[i]; walk->deliveries[kept] = d; }
            ++kept;
        }
        n = kept;
    }
    // Copy out with no epoll lock. CopyToUser takes the caller's
    // address-space mutation lock per page and may fault (Dell gen 427:
    // holding the old global graph lock across it convoyed waylandd).
    // The walk keeps the watched fds pinned.
    if (n && !CopyToUser(eventsAddr, events, sizeof(EpollEvent) * n)) {
        // Undelivered: give the claimed edges back (unless re-marked since).
        if (claims) {
            EpollInstanceGuard guard(ep);
            for (int i = 0; i < n; ++i) {
                const auto& d = walk->deliveries[i];
                if (!EpollEdgeNeedsCommit(d.events)) continue;
                auto& entry = ep->entries[d.index];
                if (entry.fd != d.fd || entry.armSeq != d.armSeq ||
                    entry.mark != d.next) continue;
                entry.mark = d.previous;
                entry.disabled = false;
            }
        }
        return -EFAULT;
    }
    return n;
}
int EpollPollReady(Process* proc, EpollInstance* ep) {
    EpollWalkOwner state(proc);
    if (!state.walk) return -ENOMEM;
    return state.walk->any(ep) ? 1 : 0;
}

static int64_t epoll_create_impl(uint64_t flagsVal)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -EMFILE;

    auto* ep = static_cast<EpollInstance*>(kmalloc(sizeof(EpollInstance)));
    if (!ep) return -ENOMEM;
    KMutexInit(&ep->lock);
    for (int i = 0; i < EPOLL_MAX_FDS; i++) ep->entries[i] = {-1, 0, 0};
    ep->count = 0;
    ep->refCount = 1;
    ep->waiter = nullptr;
    ep->ctlGeneration = 0;

    // Published complete with EPOLL_CLOEXEC (L-57).
    int fd = FdAlloc(proc, FdType::EpollFd, ep, 2, 0, (flagsVal & 0x80000) ? 1 : 0);
    if (fd < 0) { kfree(ep); return fd; }

    DbgPrintf("EPOLL: create fd=%d pid=%u tgid=%u flags=0x%lx ep=0x%lx\n",
              fd, proc->pid, proc->tgid, flagsVal,
              reinterpret_cast<uint64_t>(ep));
    return fd;
}

int64_t sys_epoll_create(uint64_t size, uint64_t, uint64_t,
                           uint64_t, uint64_t, uint64_t)
{
    (void)size; // size hint ignored since Linux 2.6.8
    return epoll_create_impl(0);
}

int64_t sys_epoll_create1(uint64_t flags, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t)
{
    return epoll_create_impl(flags);
}

int64_t sys_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t watchfd,
                        uint64_t eventAddr, uint64_t, uint64_t)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -EBADF;
    FdRef epref(proc, static_cast<int>(epfd));
    FdRef watchref(proc, static_cast<int>(watchfd));
    if (!epref || !watchref || epref->type==FdType::Path || watchref->type==FdType::Path) return -EBADF;
    if (epref->type != FdType::EpollFd || !epref->handle) return -EINVAL;
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD && op != EPOLL_CTL_DEL) return -EINVAL;
    auto* ep = static_cast<EpollInstance*>(epref->handle);
    if (watchref->type == FdType::EpollFd && watchref->handle == ep) return -EINVAL;
    EpollEvent ev{};
    if (op != EPOLL_CTL_DEL) {
        if (!CopyFromUser(&ev, eventAddr, sizeof(ev))) return -EFAULT;
    }
    // Regular files have poll() readiness but cannot be watched by epoll.
    // Accepting them produces perpetual readiness and prevents async runtimes
    // from selecting their EPERM fallback. Named FIFOs use real pipe readiness.
    if ((watchref->type == FdType::Vnode && !FdNamedFifo(watchref.get())) ||
        watchref->type == FdType::MemFd || watchref->type == FdType::SyntheticMem)
        return -EPERM;
    // Only a new epoll-to-epoll edge needs the graph lock and a walk: it is
    // validated (with the edge treated as present) before it is published,
    // so scans never observe an invalid edge and nothing has to be undone.
    // Edges are only ever added here, under g_epollGraphLock, so the graph
    // cannot grow between this validation and the insertion below.
    const bool newEdge = op == EPOLL_CTL_ADD && watchref->type == FdType::EpollFd;
    struct OptionalGraphGuard {
        bool held;
        explicit OptionalGraphGuard(bool take) : held(take) { if (held) KMutexLock(&g_epollGraphLock); }
        ~OptionalGraphGuard() { if (held) KMutexUnlock(&g_epollGraphLock); }
    } graph(newEdge);
    if (newEdge) {
        bool exists = false;
        {
            EpollInstanceGuard guard(ep);
            const uint64_t id = OpenFileIdentity(watchref->file);
            for (int i = 0; i < EPOLL_MAX_FDS && !exists; i++)
                exists = ep->entries[i].fd == static_cast<int>(watchfd) &&
                         (!ep->entries[i].file || !id || ep->entries[i].file == id);
        }
        if (!exists) { // EEXIST takes precedence; it is reported below.
            EpollWalkOwner state(proc);
            if (!state.walk) return -ENOMEM;
            auto* walk = state.walk;
            walk->edgeParent = ep;
            walk->edgeChild = static_cast<EpollInstance*>(watchref->handle);
            // Include ancestors: adding at the bottom can also exceed the limit.
            bool valid = walk->height(ep) <= EPOLL_MAX_DEPTH;
            for (int fd = 0, fdCount = static_cast<int>(ProcessFdCapacity(proc)); fd < fdCount && valid; fd++) {
                auto* fde = walk->pin(fd);
                if (fde && fde->type == FdType::EpollFd && fde->handle)
                    valid = walk->height(static_cast<EpollInstance*>(fde->handle)) <= EPOLL_MAX_DEPTH;
            }
            if (!valid) return -ELOOP;
        }
    }
    EpollInstanceGuard guard(ep);
    ++ep->ctlGeneration;
    // A registration is (fd number, description). An entry for this fd number but another
    // description was left by a close (the description's last fd) and is replaced.
    const uint64_t fileId = OpenFileIdentity(watchref->file);
    int existing = -1, free = -1, stale = -1;
    for (int i = 0; i < EPOLL_MAX_FDS; i++) {
        const auto& e = ep->entries[i];
        if (e.fd == static_cast<int>(watchfd)) {
            if (!e.file || !fileId || e.file == fileId) existing = i;
            else stale = i;
        }
        if (e.fd < 0 && free < 0) free = i;
    }
    if (stale >= 0 && op != EPOLL_CTL_ADD) ep->entries[stale].fd = -1;
    if (op == EPOLL_CTL_DEL) {
        if (existing < 0) return -ENOENT;
        ep->entries[existing].fd = -1;
        return 0;
    }
    if (op == EPOLL_CTL_MOD && existing < 0) return -ENOENT;
    if (int error = EpollCtlFlagsError(static_cast<int>(op), ev.events,
                                       existing >= 0 ? ep->entries[existing].events : 0))
        return error;
    if (op == EPOLL_CTL_ADD && existing >= 0) {
        auto* diag=EpollDiagFor(proc);
        EpollDiagAdd(diag,EpCtlAddExists);
#if defined(BROOK_EPOLL_TARGET_DIAGNOSTICS)
        const auto& previous=ep->entries[existing];
        if(diag && previous.diagTargetValid &&
           (previous.diagHandle!=watchref->handle || previous.diagType!=watchref->type))
            EpollDiagAdd(diag,EpCtlAddChangedTarget);
#endif
        return -EEXIST;
    }
    int slot = op == EPOLL_CTL_MOD ? existing : (stale >= 0 ? stale : free);
    if (slot < 0) return -ENOMEM;
    ep->entries[slot] = {static_cast<int>(watchfd), ev.events, ev.data.u64};
    ep->entries[slot].file = fileId;
    ep->entries[slot].armSeq = ep->ctlGeneration; // a fresh mark: ET/one-shot re-armed
#if defined(BROOK_EPOLL_TARGET_DIAGNOSTICS)
    if(EpollDiagEnabled()) {
        ep->entries[slot].diagHandle=watchref->handle;
        ep->entries[slot].diagType=watchref->type;
        ep->entries[slot].diagTargetValid=true;
    }
#endif
    if (slot >= ep->count) ep->count = slot + 1;
    return 0;
}

static int64_t epoll_wait_impl(Process* proc, EpollInstance* ep,
                                EpollEvent* kEvents, int maxevents,
                                uint64_t timeoutNs, EpollDiagSnapshot* diag, uint64_t eventsAddr)
{
    const bool infinite = timeoutNs == ~0ULL;
    const uint64_t deadline = infinite ? ~0ULL : TimeoutAddSafe(ClockNowNs(1), timeoutNs);
    bool firstScan = true;
    for (;;) {
        EpollDiagAdd(diag, EpIterations);
        EpollWalkOwner state(proc);
        auto* walk = state.walk;
        if (!walk) return -ENOMEM;
        int n = EpollScanReady(walk, ep, kEvents, maxevents, diag, eventsAddr);
        if (n < 0) return n;
        if (n > 0) { EpollDiagAdd(diag, firstScan ? EpInitialReady : EpLaterReady); return n; }
        if (timeoutNs == 0) { EpollDiagAdd(diag, EpTimeouts); return 0; }
        firstScan = false;
        walk->clearMemo();
        walk->collect(ep);
        NetlinkWaitGroup netlinkWaiters;
        InotifyWaitGroup inotifyWaiters;
        TimerWaitGroup timerWaiters;
        PipePollGroup namedWaiters;bool namedWaitFailed=false;
        // Pipes, AF_UNIX streams and eventfds use per-object waiter lists, so
        // several epoll_wait/poll/read callers each get their wake. Without
        // a registration (allocation failure) the wait polls every 5 ms.
        PipePollGroup pipeWaiters;
        EventFdWaitGroup eventWaiters;
        SyncFileWait syncWait;
        bool fallbackTick=false;
        uint64_t tcpPoolWaitToken=0;
        auto registerWaiters = [&]() {
            for (int wfd = 0; wfd < walk->highWater; wfd++) {
                FdEntry* fde = walk->pinOf(wfd);
                if (!walk->maskOf(wfd)) continue;
                if (!fde || !fde->handle) continue;
                if(fde->type==FdType::NetlinkSocket) {
                    if(!netlinkWaiters.add(static_cast<NetlinkSocket*>(fde->handle),proc))namedWaitFailed=true;
                } else if(fde->type==FdType::Inotify) {
                    if(!inotifyWaiters.add(static_cast<InotifyHandle*>(fde->handle),proc))namedWaitFailed=true;
                } else if(FdNamedFifo(fde)) {
                    if(!namedWaiters.add(FdPipe(fde),proc,walk->maskOf(wfd)|16|8))namedWaitFailed=true;
                } else if (fde->type == FdType::Pipe) {
                    if(!pipeWaiters.add(static_cast<PipeBuffer*>(fde->handle),proc,walk->maskOf(wfd)|EPOLLHUP|EPOLLERR))fallbackTick=true;
                } else if (fde->type == FdType::EventFd) {
                    if(!eventWaiters.add(static_cast<EventFdData*>(fde->handle),proc))fallbackTick=true;
                } else if (fde->type == FdType::DevHidraw) {
                    fallbackTick = true;
                    HidrawTraceFallback(static_cast<HidrawFile*>(fde->handle), walk->maskOf(wfd), HidrawObserve::Epoll);
                } else if (fde->type == FdType::SyncFile) {
                    if (walk->maskOf(wfd) & EPOLLIN) syncWait.Want(*static_cast<SyncFileData*>(fde->handle));
                } else if (fde->type == FdType::TimerFd) {
                    if (walk->maskOf(wfd) & EPOLLIN)
                        timerWaiters.add(static_cast<TimerFdData*>(fde->handle), proc);
                } else if (fde->type == FdType::Socket) {
                    int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
                    brook::SockSetPollWaiter(si, proc);
                    if((walk->maskOf(wfd) & EPOLLOUT) && !tcpPoolWaitToken)
                        tcpPoolWaitToken=brook::NetTcpPoolWaitRegister(proc);
                } else if (fde->type == FdType::UnixSocket) {
                    auto* usd = static_cast<UnixSocketData*>(fde->handle);
                    uint32_t events = walk->maskOf(wfd);
                    if ((events & EPOLLIN) && usd->state == UnixSocketData::State::Listening) {
                        usd->epollWaiter = proc;
                    } else if ((events & (EPOLLIN | EPOLLRDHUP)) &&
                               usd->state == UnixSocketData::State::Connected && usd->rxPipe) {
                        if(!pipeWaiters.add(usd->rxPipe,proc,EPOLLIN))fallbackTick=true;
                    }
                    if ((events & EPOLLOUT) &&
                        usd->state == UnixSocketData::State::Connected && usd->txPipe)
                        if(!pipeWaiters.add(usd->txPipe,proc,EPOLLOUT))fallbackTick=true;
                }
            }
        };
        auto unregisterWaiters = [&]() {
            brook::NetTcpPoolWaitUnregister(tcpPoolWaitToken);tcpPoolWaitToken=0;
            for (int wfd = 0; wfd < walk->highWater; wfd++) {
                FdEntry* fde = walk->pinOf(wfd);
                if (!walk->maskOf(wfd)) continue;
                if (!fde || !fde->handle) continue;
                if (fde->type == FdType::Socket) {
                    int si = static_cast<int>(reinterpret_cast<uintptr_t>(fde->handle)) - 1;
                    brook::SockClearPollWaiter(si, proc);
                } else if (fde->type == FdType::UnixSocket) {
                    auto* usd = static_cast<UnixSocketData*>(fde->handle);
                    if (usd->epollWaiter == proc) usd->epollWaiter = nullptr;
                }
            }
        };

        registerWaiters();
        if(namedWaitFailed) {unregisterWaiters();return -ENOMEM;}
        // A fence retired since the snapshot: rescan without sleeping.
        const bool fenceRetired = syncWait.Arm();
        // The instance mutex can sleep. Arm the timeout only after this scan:
        // SchedulerUnblock clears wakeupTick when granting a contended mutex.
        n = EpollScanReady(walk, ep, kEvents, maxevents, diag, eventsAddr);
        if (!n && !fenceRetired && !HasReadInterruptSignal() && (infinite || ClockNowNs(1) < deadline)) {
            uint64_t safetyMs = (timerWaiters.allocationFailed || fallbackTick) ? 5 : 100;
            for (int fd = 0; fd < walk->highWater; fd++) {
                auto* fde = walk->pinOf(fd);
                if (!walk->maskOf(fd) || !fde) continue;
                if (fde->type == FdType::DevDsp) {
                    safetyMs = 5;
                    continue;
                }
                // Signals aimed at another thread have no wake source yet.
                // Pidfds are rescanned too: task exit has no wake source.
                if ((fde->type == FdType::SignalFd || fde->type == FdType::Pidfd) && safetyMs > 10) safetyMs = 10;
            }
            safetyMs = syncWait.SafetyMs(safetyMs);
            const uint64_t timerDeadline = timerWaiters.deadline(deadline);
            EpollDiagAdd(diag, EpBlocks);
#if !defined(BROOK_HOST_TEST)
            if (syncWait.wanted) ProfilerTraceClientWait(proc, FrameWaitBegin, FrameWaitSyncFileEpoll,
                                                       static_cast<uint64_t>(syncWait.arm));
#endif
            WaitBlockUntil(proc, timerDeadline, safetyMs);
#if !defined(BROOK_HOST_TEST)
            if (syncWait.wanted) ProfilerTraceClientWait(proc, FrameWaitEnd, FrameWaitSyncFileEpoll);
#endif
        }
        unregisterWaiters();
        if (n < 0) return n;
        if (n > 0) { EpollDiagAdd(diag, EpLaterReady); return n; }
        if (HasReadInterruptSignal()) { EpollDiagAdd(diag, EpInterrupts); return -EINTR; }
        n = EpollScanReady(walk, ep, kEvents, maxevents, diag, eventsAddr);
        if (n < 0) return n;
        if (n > 0) { EpollDiagAdd(diag, EpLaterReady); return n; }
        if (!infinite && ClockNowNs(1) >= deadline) {
            EpollDiagAdd(diag, EpTimeouts); return 0;
        }
        // Release pins only after unregistering the exact flattened leaves.
    }
}

static int64_t EpollWaitUser(uint64_t epfd, uint64_t eventsAddr, uint64_t maxevents, uint64_t timeoutNs)
{
    Process* proc = ProcessCurrent();
    if (!proc) return -EBADF;

    // BRO-156: pin epfd for the whole wait — epoll_wait_impl dereferences `ep`
    // (= epfde->handle) across SchedulerBlock, so a sibling close() of epfd must
    // not free the EpollInstance mid-wait.
    FdRef epfde_ref(proc, static_cast<int>(epfd));
    FdEntry* epfde = epfde_ref.get();
    if (!epfde || epfde->type != FdType::EpollFd || !epfde->handle) {
        // BRO-005 diagnostic: cross-check ProcessCurrent() against the pid
        // the scheduler stamped into cpuEnv->currentPid (gs:40) at the most
        // recent context switch. If these disagree, ProcessCurrent() is
        // returning a stale per-CPU pointer and the bug is in the scheduler,
        // not the fd table.
        uint32_t curPidGs = 0;
        __asm__ volatile("movl %%gs:40, %0" : "=r"(curPidGs));
        Process* proc2 = ProcessCurrent();
        SerialPrintf("sys_epoll_wait: EBADF epfd=%lu pid=%u tgid=%u "
                     "fde=%p type=%d handle=%p | cpu=%u gs:currentPid=%u "
                     "proc=%p proc2=%p proc2pid=%u\n",
                     epfd, proc->pid, proc->tgid, epfde,
                     epfde ? static_cast<int>(epfde->type) : -1,
                     epfde ? epfde->handle : nullptr,
                     SmpCurrentCpuIndex(), curPidGs,
                     proc, proc2, proc2 ? proc2->pid : 0);
        return -EBADF;
    }
    auto* ep = static_cast<EpollInstance*>(epfde->handle);

    if (maxevents <= 0 || maxevents > 1024) return -EINVAL;

    // Small event batches do not need to visit the global heap. Keep the stack
    // budget fixed (192 bytes), with the existing heap path for larger batches.
    EpollEvent localEvents[16];
    auto* kEvents = maxevents <= 16 ? localEvents : static_cast<EpollEvent*>(
        kmalloc(sizeof(EpollEvent) * static_cast<uint32_t>(maxevents)));
    if (!kEvents) return -ENOMEM;

    auto* diag = EpollDiagFor(proc);
    EpollDiagAdd(diag, EpCalls);
    if (timeoutNs == 0) EpollDiagAdd(diag, EpZeroTimeout);
    int64_t n = epoll_wait_impl(proc, ep, kEvents, static_cast<int>(maxevents), timeoutNs, diag, eventsAddr);

    if (kEvents != localEvents) kfree(kEvents);
    return n;
}

int64_t sys_epoll_wait(uint64_t epfd, uint64_t eventsAddr, uint64_t maxevents,
                       uint64_t timeoutMs, uint64_t, uint64_t)
{
    WaitStatsCall stat(WaitFamily::Epoll);
    const auto milliseconds = static_cast<int32_t>(timeoutMs);
    stat.Milliseconds(milliseconds);
    const uint64_t timeoutNs = milliseconds < 0 ? ~0ULL : static_cast<uint64_t>(milliseconds) * 1000000ULL;
    return stat.Finish(EpollWaitUser(epfd, eventsAddr, maxevents, timeoutNs));
}

int64_t sys_epoll_pwait(uint64_t epfd, uint64_t eventsAddr,
                         uint64_t maxevents, uint64_t timeout_ms,
                         uint64_t sigmaskAddr, uint64_t sigsetsize)
{
    WaitStatsCall stat(WaitFamily::Epoll);
    const int32_t ms = static_cast<int32_t>(timeout_ms);
    stat.Milliseconds(ms);
    int error = InstallWaitSignalMask(sigmaskAddr, sigsetsize);
    const uint64_t timeoutNs = ms < 0 ? ~0ULL : static_cast<uint64_t>(ms) * 1000000ULL;
    return stat.Finish(error ? error : EpollWaitUser(epfd, eventsAddr, maxevents, timeoutNs));
}

int64_t sys_epoll_pwait2(uint64_t epfd, uint64_t eventsAddr, uint64_t maxevents,
                         uint64_t timeoutAddr, uint64_t sigmaskAddr, uint64_t sigsetsize)
{
    WaitStatsCall stat(WaitFamily::Epoll);
    uint64_t timeoutNs = ~0ULL;
    if (timeoutAddr) {
        timespec requested{};
        if (!CopyFromUser(&requested, timeoutAddr, sizeof(requested))) return stat.Finish(-EFAULT);
        if (!TimeoutNanoseconds(requested.tv_sec, requested.tv_nsec, &timeoutNs))
            return stat.Finish(-EINVAL);
        stat.Relative(timeoutNs);
    } else {
        stat.Indefinite();
    }
    const int error = InstallWaitSignalMask(sigmaskAddr, sigsetsize);
    return stat.Finish(error ? error : EpollWaitUser(epfd, eventsAddr, maxevents, timeoutNs));
}

} // namespace brook
