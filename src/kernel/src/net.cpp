#include "last_gasp.h"
#include "session_lock.h"
#include "debug_bridge_ro_policy.h"
#include "kernel_constinit.h"
#include "agent_status.h"
#include "../../shared/brook_debug_frame.h"
#include "core_dump.h"
#include "core_live_dump.h"
#include "core_autodump.h"
#include "desktop_layers_export.h"
#include "intel_bdw_worker_overhead.h"
#include "intel_bdw_refusal.h"
#include "native_tsc_observe.h"
#include "irq_accounting.h"
#include "idle_irq_accounting.h"
#include "sched_lock_owner.h"
#include "sched_lock_stats.h"
#include "sched_watchdog.h"
#include "stall_record.h"
#include "dsp_producer_timing.h"
#include "syscall_timing.h"
#include "wait_stats.h"
#include "sched_decision_trace.h"
#include "intel_bdw_submission_timing.h"
#include "intel_bdw_worker_stats.h"
#include "intel_bdw_prompt_wake.h"
#include "intel_bdw_preparation.h"
#include "intel_bdw_video.h"
#include "intel_bdw_ioctl_trace.h"
#include "intel_bdw_critical.h"
#include "intel_bdw_forcewake_adapter.h"
#include "intel_bdw_oneshot.h"
#include "intel_bdw_exec_tables.h"
#include "intel_bdw_scanout.h"
#include "intel_bdw_node_cache.h"
#if defined(BROOK_BDW_RPS_TRIAL)
#include "intel_bdw_render_clock.h"
#include "intel_bdw_render_clock_runtime.h"
#endif
#include "intel_bdw_wait_queue.h"
#include "cpu_idle.h"
#include "thermal_runtime.h"
#include "intel_bdw_scanout_target.h"
#include "nv_glass_light.h"
#include "desktop_present_policy.h"
#if defined(BROOK_GPU_SUBMISSION_TIMING)
#include "native_tsc_observe.h"
#endif
#include "bridge_reply.h"
#include "bridge_task_stats.h"
#include "procfs.h"
#include "debug_hardware.h"
#if defined(BROOK_SSD_AUTO_RECOVERY)
#include "recovery_debug_policy.h"
#endif
#if defined(BROOK_SSD_GUARDED_DESKTOP)
#include "guard_checker_runner.h"
#endif
// net.cpp — Brook OS network stack.
//
// Ethernet → ARP / IPv4 → ICMP / UDP
// Single-NIC, single-threaded receive path.

#include "net.h"
#include "inject_parse.h"
#include "tcp_info.h"
#include "arp_neighbor.h"
#include "arp_probe_tracker.h"
#include "arp_reply_validation.h"
#include "tcp_send_queue.h"
#include "module.h"
#include "tcp.h"
#include "tcp_receive.h"
#include "epoll_diagnostics.h"
#include "audio.h"
#include "gpu_app.h"
#include "gpu_completion.h"
#include "serial.h"
#include "kprintf.h"
#include "scheduler.h"
#include "syscall.h"
#include "process.h"
#include "posix_timer.h"
#include "sync/kmutex.h"
#include "user_copy.h"
#include "memory/heap.h"
#include "memory/physical_memory.h"
#include "intel_bdw_buffer.h"
#include "memory/oom_recovery.h"
#include "memory/exec_page_cache.h"
#include "memory/address_space.h"
#include "memory/mapping_access_timing.h"
#include "memory/pte_owner_timing.h"
#include "memory/virtual_memory.h"
#include "klog.h"
#include "profiler.h"
#ifdef BROOK_SOCKET_LIFETIME_TEST
#include <cstring>
#include <new>
#else
#include "string.h"
inline void* operator new(__SIZE_TYPE__,void* storage) noexcept { return storage; }
#endif
#include "loopback_queue.h"
#include "ksym_addrs.h"
#include "window.h"
#include "launcher_user_manifest.h"
#include "desktop_telemetry.h"
#include "storage_io_stats.h"
#include "smp.h"
#include "rtc.h"
#include "apic.h"
#include "timer_irq_arrivals.h"
#include "wake_scan_handoff.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "tlb_wait_stats.h"
#include "fault_signal_log.h"
#include "fault_dump_policy.h"
#include "sched_lock_trace.h"
#include "vfs.h"
#include "input.h"
#include "mouse.h"
#include "cursor_timing.h"
#include "synaptics_touchpad.h"
#include "shell.h"
#include "compositor.h"
#include "wm_chrome_key.h"
#include "compositor_scene.h"
#include "debug_jobs.h"
#include "debug_epoch.h"
#include "debug_presence.h"
#include "debug_ui.h"
#include "drm_backing_diagnostics.h"
#include "frame_timing.h"
#include "frame_timing_reply.h"
#include "compat_census_runtime.h"
#include "lastlog.h"
#include "fault_guard.h"
#include "intel_bdw_hang_diag.h"

// External C functions used by debug channel
extern "C" void MouseGetPosition(int32_t*, int32_t*);
extern "C" uint8_t MouseGetButtons();
extern "C" bool MouseIsAvailable();
extern "C" void MouseSetPosition(int32_t x, int32_t y);
extern "C" void MouseSetButtons(uint8_t buttons);
extern "C" void InputWakeWaiters();

// Strace functions (defined in syscall.cpp)
bool StraceEnablePid(uint32_t pid, bool enable, uint32_t filter = 0);
int  StraceEnableName(const char* name, bool enable, uint32_t filter = 0);
void StraceEnableAll(bool enable, uint32_t filter = 0);

namespace brook {

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------

static NetIf* g_netIfs[NET_MAX_IFS] = {};
static uint32_t g_netIfCount = 0;
static IrqSpinLock g_interfaceViewLock;
// Protected by g_interfaceViewLock. Zero permanently disables snapshots if
// the counter exhausts; it must not wrap and validate an old identity.
static uint64_t g_interfaceGeneration = 1;
static void NetInterfaceChangedLocked()
{
    if (g_interfaceGeneration) {
        if (g_interfaceGeneration==~uint64_t(0)) g_interfaceGeneration=0;
        else ++g_interfaceGeneration;
    }
}
struct NetSingleInterfaceSnapshot {
    NetIf* interface=nullptr;uint64_t generation=0;
    uint32_t ip=0,netmask=0,gateway=0;MacAddr mac{};
};
static bool NetReadSingleInterface(NetSingleInterfaceSnapshot* out);
static bool g_arpAsyncProbeEnabled=false;
static IrqSpinLock g_arpAsyncProbeLock;
static ArpProbeTracker<16> g_arpAsyncProbe;
static void ArpAsyncProbeReceive(NetIf* nif,const void* frame,uint32_t length);
// Back-compat alias used by legacy single-NIC code paths below. Points at
// g_netIfs[0] (the primary / default-route interface).
static NetIf* g_netIf = nullptr;

// The background RX poll thread (see NetStartPollThread). NIC drivers wake it
// from their IRQ handler via NetWakePollThread() so packet processing stays in
// process context rather than running inline in the ISR.
static Process* g_netPollThread = nullptr;
static uint32_t g_netPollMsiMask;
static uint64_t g_netPollMsiWakes[NET_MAX_IFS];
static uint64_t g_netPollCycles;
static uint64_t g_netPollLastRx = 0, g_netPollActiveUntil = 0, g_netPollFastWakes = 0; // net_poll 1 ms mode while RX is active

// ARP neighbor table and pending-frame queue (arp_neighbor.h), guarded by
// g_arpLock. Never held across transmit, SchedulerBlock or another lock.
static constexpr uint32_t ARP_CACHE_SIZE = 64;
static constexpr uint32_t ARP_QUEUE_SLOTS = 16;
static constexpr uint32_t ARP_QUEUE_PER_NEIGHBOR = 4;
static constexpr uint64_t ARP_RETRY_MS = 500;
using ArpTable = ArpNeighborTable<ARP_CACHE_SIZE, ARP_QUEUE_SLOTS, ARP_QUEUE_PER_NEIGHBOR, ETH_FRAME_MAX>;
#ifdef __clang__
[[clang::require_constant_initialization]]
#endif
static ArpTable g_arpTable;
static SpinLock g_arpLock;
// Blocking resolvers waiting for a particular neighbor (g_arpLock).
struct ArpWaiter { Process* process; uint32_t ip; };
static constexpr uint32_t ARP_WAITERS = 16;
static ArpWaiter g_arpWaiters[ARP_WAITERS];
static uint64_t g_arpFlushAt; // `bridge net arp flush`: net_poll flushes at this tick

// Aggregate network-stack drop/ARP counters, exposed by `bridge net stats`
// rather than per-event serial lines. Relaxed atomics; diagnostic only.
struct NetStackCounters {
    uint64_t arpRxRequests, arpRxReplies, arpRxIgnored, arpRxForUs, arpRxLearned, arpRxNotLearned;
    uint64_t arpRepliesSent, arpRequestsSent;
    uint64_t resolveBlocking, resolveBlockingFailed, resolveNonBlocking, resolveQueued;
    uint64_t sendNoNeighbor;           // NetSendIpv4 returned -2
    uint64_t rxThreadOverflow;         // NetReceive callers beyond the tracking table
    uint64_t udpRxFull;                // datagrams dropped: receive buffer full
    uint64_t udpRxCorrupt;             // UDP rx rings reset: inconsistent datagram framing
    uint64_t synQueueFull, synNoSocket, synRecvEvicted;
};
static NetStackCounters g_netCounters;
static inline void NetCount(uint64_t& counter) { __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED); }
// Log the 1st, 2nd, 4th, 8th ... occurrence of a repeated condition.
static inline bool NetLogPowerOfTwo(uint64_t count) { return count && !(count & (count - 1)); }

// ---------------------------------------------------------------------------
// Loopback delivery trampoline (BRO-163): never deliver loopback frames by
// calling HandleIpv4() recursively on the sender's stack. A loopback TCP
// transfer is ACK-clocked, so each delivered segment can synchronously emit
// the next one; delivering inline turned that into unbounded recursion (each
// level holds a ~1.5 KiB on-stack frame) and overflowed the kernel stack
// (#DF). Frames are copied into a bounded FIFO and drained iteratively so the
// stack depth stays O(1). See loopback_queue.h / test_loopback.
// ---------------------------------------------------------------------------
static constexpr uint32_t LOOPBACK_QUEUE_SLOTS = 64;
static LoopbackQueueT<LOOPBACK_QUEUE_SLOTS, ETH_FRAME_MAX> g_loopbackQueue;
static SpinLock g_loopbackLock;
static bool     g_loopbackDraining = false;  // guarded by g_loopbackLock


// Socket table
// TODO: Replace with per-process dynamic socket pool to support high socket
// counts. The current global fixed table limits the whole system to
static constexpr uint32_t MAX_SOCKETS = 1024;
BROOK_CONSTINIT static Socket g_sockets[MAX_SOCKETS]{};
// Slot-owned, like Socket::lock: never clear or reinitialise on reuse.
static KMutex g_tcpSendGates[MAX_SOCKETS];
static KMutex g_tcpAsyncProducerGates[MAX_SOCKETS];
struct TcpAsyncJob;
// Protected by the corresponding socket lock. Each live job holds an owner
// reference to that socket until it is detached and destroyed.
static TcpAsyncJob* g_tcpAsyncJobs[MAX_SOCKETS]{};
static uint64_t g_tcpAsyncEpoch[MAX_SOCKETS]{};
static uint32_t g_tcpAsyncWorkers=0;
// Worker identities are valid while the worker runs and are protected by the
// corresponding socket lock. They do not own an additional process ref.
static Process* g_tcpProbeWorker[MAX_SOCKETS]{};
// Dedicated ACK waiter for the experimental asynchronous sender. The slot
// owns a process reference; access and transfer happen under socket.lock.
static Process* g_tcpWorkerWaiter[MAX_SOCKETS]{};
static bool g_tcpSeparateWorkerWaiter=false;
static bool g_tcpProbeWorkerWaiting[MAX_SOCKETS]{};
static bool g_tcpProbeWorkerDisplaced[MAX_SOCKETS]{};
// Optional aggregate diagnostics; per-slot ACK stamps are protected by the
// socket lock and never affect TCP state or the module-visible Socket layout.
static bool g_tcpSendProbe = false;
struct TcpSendProbeAck { uint32_t una; uint64_t tick; };
static TcpSendProbeAck g_tcpSendProbeAck[MAX_SOCKETS]{};
struct TcpSendProbeStats {
    uint64_t calls, bytes, smallCalls, mediumCalls, largeCalls;
    uint64_t submitted, acked, maxOutstanding, retries, busy;
    uint64_t congestionWaits, peerWindowWaits, slotWaits, drainWaits, samples, rttTicks, resumeTicks;
    uint64_t workerWaits, workerDisplacements, ackWhileWorkerDisplaced, workerDeadlineWakeups;
    uint64_t producerGateWaits, producerGateDeadline, producerQueueWaits, producerQueueNoToken, producerQueueDeadline;
    uint64_t producerPoolWaits, producerPoolDeadline;
};
static TcpSendProbeStats g_tcpSendProbeStats{};
static void TcpProbeAdd(uint64_t& value,uint64_t amount=1) {
    __atomic_fetch_add(&value,amount,__ATOMIC_RELAXED);
}
static void TcpProbeMax(uint64_t& value,uint64_t sample) {
    uint64_t previous=__atomic_load_n(&value,__ATOMIC_RELAXED);
    while(previous<sample && !__atomic_compare_exchange_n(&value,&previous,sample,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}
static bool   g_sockUsed[MAX_SOCKETS];
static bool   g_sockReserved[MAX_SOCKETS];
// Slot control survives every payload reset. Callback borrows are independent
// of FD/accept-queue ownership: releasing one must never enter graceful close.
static uint32_t g_sockBorrowers[MAX_SOCKETS];
static uint64_t g_sockGeneration[MAX_SOCKETS];
static bool g_sockClosing[MAX_SOCKETS];
// Only slot reservation/publication/retirement and scalar snapshots. Never
// allocate, transmit, wait, or acquire process/FD locks while held.
static IrqSpinLock g_socketRegistryLock;
static SocketInodeAllocator g_socketInodes;
// Protect listener queue topology/ownership. Never allocate, send, close, or
// dispose while held. Queue -> child.lock is the only nested lock order.
static IrqSpinLock g_acceptQueueLock;

// A published incarnation is pinned before examining any candidate fields.
// No registry guard is held while waiting on a socket or running callbacks.
class SocketBorrow {
    int index_ = -1;
public:
    explicit SocketBorrow(uint32_t index, uint64_t generation = 0) {
        if (index >= MAX_SOCKETS || !__atomic_load_n(&g_sockUsed[index], __ATOMIC_ACQUIRE)) return;
        const uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        if (g_sockUsed[index] && (!generation || generation == g_sockGeneration[index])) {
            ++g_sockBorrowers[index];
            index_ = static_cast<int>(index);
        }
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
    }
    ~SocketBorrow() {
        if (index_ < 0) return;
        const uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        --g_sockBorrowers[index_];
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
    }
    explicit operator bool() const { return index_ >= 0; }
    SocketBorrow(const SocketBorrow&) = delete;
    SocketBorrow& operator=(const SocketBorrow&) = delete;
};

static void ResetSocketPayload(Socket& socket)
{
    // The ticket lock belongs to the slot, not its current incarnation. Even
    // allocation failure must preserve its monotonically advancing counters.
    memset(&socket, 0, __builtin_offsetof(Socket, lock));
}

// Caller holds socket.lock. The stored pointer owns a Process liveness ref;
// replacing/clearing it never frees inline (the process reaper does that).
static void SetSocketWaiterLocked(Socket& socket, Process* waiter)
{
    if (socket.pollWaiter == waiter) return;
    const auto index=static_cast<uint32_t>(&socket-g_sockets);
    if (g_tcpSendProbe && index<MAX_SOCKETS && g_tcpProbeWorkerWaiting[index] &&
        socket.pollWaiter==g_tcpProbeWorker[index] && waiter!=socket.pollWaiter) {
        g_tcpProbeWorkerDisplaced[index]=true;
        TcpProbeAdd(g_tcpSendProbeStats.workerDisplacements);
    }
    ProcessRef(waiter);
    Process* old = socket.pollWaiter;
    socket.pollWaiter = waiter;
    ProcessUnref(old);
}

// A readiness wake point: advance the EPOLLET generation first (the caller
// holds socket.lock), then hand over the registered waiter, if any.
static void SocketEdgeLocked(Socket& socket)
{
    __atomic_fetch_add(&socket.pollGeneration, 1, __ATOMIC_ACQ_REL);
}
static Process* TakeSocketWaiterLocked(Socket& socket)
{
    SocketEdgeLocked(socket);
    Process* waiter = socket.pollWaiter;
    socket.pollWaiter = nullptr;
    return waiter; // transfer the stored liveness ref to the caller
}

static void SetTcpWorkerWaiterLocked(uint32_t index, Process* waiter)
{
    if (g_tcpWorkerWaiter[index]==waiter) return;
    ProcessRef(waiter);
    Process* old=g_tcpWorkerWaiter[index];
    g_tcpWorkerWaiter[index]=waiter;
    ProcessUnref(old);
}

static Process* TakeTcpWorkerWaiterLocked(uint32_t index)
{
    Process* waiter=g_tcpWorkerWaiter[index];
    g_tcpWorkerWaiter[index]=nullptr;
    return waiter;
}

// Each blocking operation removes its own registration on every return path.
// Another waiter may replace it meanwhile; never clear that newer owner.
class SocketWaitRegistration {
    Socket& socket_;
    Process* waiter_;
    bool worker_;
public:
    SocketWaitRegistration(Socket& socket, Process* waiter, bool worker=false) : socket_(socket), waiter_(waiter), worker_(worker) {}
    ~SocketWaitRegistration() {
        if (!waiter_) return;
        SpinLockAcquire(&socket_.lock);
        if (worker_) {
            const auto index=static_cast<uint32_t>(&socket_-g_sockets);
            if(g_tcpWorkerWaiter[index]==waiter_) SetTcpWorkerWaiterLocked(index,nullptr);
        } else if (socket_.pollWaiter == waiter_) SetSocketWaiterLocked(socket_, nullptr);
        SpinLockRelease(&socket_.lock);
    }
    SocketWaitRegistration(const SocketWaitRegistration&) = delete;
    SocketWaitRegistration& operator=(const SocketWaitRegistration&) = delete;
};

// IPv4 identification counter (atomic for SMP safety)
static volatile uint16_t g_ipId = 1;

// Bind claims and reuse options are published under g_socketRegistryLock.
// Keep the receive address separate from the outbound source address.
enum class PortUse : uint8_t { Bound, Listen, Connection };
struct PortBinding {
    uint32_t ip, uid, sourceIp, peerIp;
    uint16_t port, peerPort; // network byte order
    uint8_t options, boundOptions;
    PortUse use;
};
static PortBinding g_bindings[MAX_SOCKETS];
static unsigned g_bindingLimit; // one past the last occupied slot
static constexpr uint16_t FirstEphemeralPort = 49200;
static uint32_t g_nextEphemeralPort = FirstEphemeralPort;

struct TcpTimeWaitPort {
    uint64_t expires, scope;
    PortBinding binding;
};
static constexpr uint64_t TcpTimeWaitMs = 60000;
static TcpTimeWaitPort g_tcpTimeWait[1024][4]; // bounded recent tuples per port bucket

static bool BridgeReservedPort(const Socket& socket, uint16_t port)
{
    return socket.type == SOCK_STREAM && socket.networkScope == 0 &&
           ntohs(port) >= 1234 && ntohs(port) <= 1237;
}

static bool BridgeBindDenied(const Socket& socket, uint16_t port, SocketBindActor actor)
{
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    if (socket.type == SOCK_STREAM && ntohs(port) >= 1234 && ntohs(port) <= 1238)
        return true;
#endif
    return BridgeReservedPort(socket,port) && !actor.initialRoot;
}

static bool BridgeCommandListener(const Socket& listener)
{
    return listener.networkScope == 0 && listener.localPort == htons(1234);
}

static bool BindingReuse(uint8_t options, SocketReuse option)
{
    return (options & static_cast<uint8_t>(option)) != 0;
}

static bool AddressesOverlap(uint32_t first, uint32_t second)
{
    return !first || !second || first == second;
}

// Live TCP listeners require SO_REUSEPORT. Both sides may otherwise use
// SO_REUSEADDR for an overlapping address, including a TCP close in TIME_WAIT.
static bool LivePortConflict(const PortBinding& requested, const PortBinding& existing, bool tcp)
{
    if (requested.port != existing.port || !AddressesOverlap(requested.ip, existing.ip))
        return false;
    if (BindingReuse(requested.boundOptions & existing.boundOptions, SocketReuse::Port) &&
        requested.uid == existing.uid)
        return false;
    return (tcp && existing.use == PortUse::Listen) ||
           !BindingReuse(requested.options & existing.options, SocketReuse::Address);
}

static auto& TimeWaitBucket(uint16_t port)
{
    return g_tcpTimeWait[ntohs(port) % (sizeof(g_tcpTimeWait) / sizeof(g_tcpTimeWait[0]))];
}

static bool PortConflicts(unsigned index, const PortBinding& requested, uint64_t now, bool automatic)
{
    const auto& socket = g_sockets[index];
    const bool tcp = socket.type == SOCK_STREAM;
    for (unsigned i = 0; i < g_bindingLimit; ++i) {
        const auto& other = g_bindings[i];
        if (i == index || other.port != requested.port || g_sockets[i].type != socket.type ||
            g_sockets[i].networkScope != socket.networkScope)
            continue;
        if (automatic ? AddressesOverlap(requested.ip, other.ip)
                      : LivePortConflict(requested, other, tcp))
            return true;
    }
    if (tcp) {
        for (const auto& entry : TimeWaitBucket(requested.port)) {
            if (entry.expires > now && entry.scope == socket.networkScope &&
                requested.port == entry.binding.port &&
                AddressesOverlap(requested.ip, entry.binding.sourceIp) &&
                (automatic || !BindingReuse(requested.options & entry.binding.options, SocketReuse::Address)))
                return true;
        }
    }
    return false;
}

static bool TcpPeerConflicts(unsigned index, const PortBinding& requested, uint64_t now)
{
    const auto scope = g_sockets[index].networkScope;
    const auto samePeer = [&](const PortBinding& binding) {
        return requested.port == binding.port && requested.sourceIp == binding.sourceIp &&
               requested.peerIp == binding.peerIp && requested.peerPort == binding.peerPort;
    };
    for (unsigned i = 0; i < g_bindingLimit; ++i) {
        if (i != index && g_bindings[i].use == PortUse::Connection &&
            g_sockets[i].type == SOCK_STREAM && g_sockets[i].networkScope == scope &&
            samePeer(g_bindings[i]))
            return true;
    }
    for (const auto& entry : TimeWaitBucket(requested.port))
        if (entry.expires > now && entry.scope == scope && samePeer(entry.binding)) return true;
    return false;
}

static void RetainTimeWaitPort(unsigned index, uint64_t now)
{
    const auto& binding = g_bindings[index];
    if (!binding.port) return;
    auto& bucket = TimeWaitBucket(binding.port);
    auto* earliest = &bucket[0];
    for (auto& entry : bucket)
        if (entry.expires < earliest->expires) earliest = &entry;
    *earliest = {now + TcpTimeWaitMs, g_sockets[index].networkScope, binding};
}

// Caller holds socket.lock; do not acquire a socket lock under the registry lock.
static int PublishPort(unsigned index, uint32_t ip, uint16_t port, SocketBindActor actor)
{
    auto& socket = g_sockets[index];
    const auto now = ApicTickCount();
    const auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    auto& current = g_bindings[index];
    PortBinding requested{};
    requested.ip = ip;
    requested.uid = actor.uid;
    requested.options = requested.boundOptions = current.options;
    int error = -98; // EADDRINUSE
    if (port) {
        requested.port = port;
        if (!PortConflicts(index, requested, now, false)) error = 0;
    } else {
        for (unsigned attempt = FirstEphemeralPort; attempt <= 65535; ++attempt) {
            requested.port = htons(static_cast<uint16_t>(g_nextEphemeralPort));
            g_nextEphemeralPort = g_nextEphemeralPort == 65535 ? FirstEphemeralPort : g_nextEphemeralPort + 1;
            if (!PortConflicts(index, requested, now, true)) {
                error = 0;
                break;
            }
        }
    }
    if (!error) {
        current = requested;
        if (index >= g_bindingLimit) g_bindingLimit = index + 1;
        socket.localIp = ip;
        socket.localPort = requested.port;
        socket.bound = true;
    }
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return error;
}

struct InboundSocket {
    unsigned index = MAX_SOCKETS;
    uint64_t generation = 0;
};

static InboundSocket SelectInboundSocket(uint64_t scope, bool tcp, uint32_t localIp,
                                         uint16_t localPort, uint32_t peerIp, uint16_t peerPort)
{
    const auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    InboundSocket result{};
    uint32_t bestScore = 0;
    const uint32_t flow = peerIp ^ localIp ^ (static_cast<uint32_t>(peerPort) << 16) ^ localPort;
    for (unsigned i = 0; i < g_bindingLimit; ++i) {
        const auto& binding = g_bindings[i];
        if (binding.port != localPort || g_sockClosing[i] || g_sockets[i].networkScope != scope ||
            g_sockets[i].type != (tcp ? SOCK_STREAM : SOCK_DGRAM) ||
            (tcp && binding.use != PortUse::Listen) || (binding.ip && binding.ip != localIp))
            continue;
        const auto prior = result.index;
        const bool exact = binding.ip != 0;
        const bool priorExact = prior != MAX_SOCKETS && g_bindings[prior].ip != 0;
        if (!exact && priorExact) continue;
        const bool connected = !tcp && binding.use == PortUse::Connection;
        const bool priorConnected = prior != MAX_SOCKETS && !tcp && g_bindings[prior].use == PortUse::Connection;
        if (connected && (binding.peerIp != peerIp || binding.peerPort != peerPort)) continue;
        if (exact == priorExact && !connected && priorConnected) continue;
        uint32_t score = flow ^ (i * 0x9e3779b9u);
        score = (score ^ (score >> 16)) * 0x7feb352du;
        score = (score ^ (score >> 15)) * 0x846ca68bu;
        score ^= score >> 16;
        const bool sameReuseGroup = prior != MAX_SOCKETS && binding.ip == g_bindings[prior].ip &&
            binding.uid == g_bindings[prior].uid &&
            BindingReuse(binding.boundOptions & g_bindings[prior].boundOptions, SocketReuse::Port);
        if (prior == MAX_SOCKETS || (exact && !priorExact) || (connected && !priorConnected) ||
            (sameReuseGroup && score > bestScore)) {
            result = {i, g_sockGeneration[i]};
            bestScore = score;
        }
    }
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return result;
}

static constexpr uint64_t SocketRxBudget = 256ull * 1024 * 1024;
static uint64_t g_socketRxBytes, g_socketRxDenied, g_tcpRxGrowths;
// Fixed before networking is configured; never change the cap on live flows.
static uint32_t g_tcpReceiveWindowCap=~uint32_t(0);

struct TcpTxSnapshot {
    uint32_t localIp, remoteIp, ack, nextSeq, iss, ownerPid;
    uint16_t localPort, remotePort, window, synWindow;
    uint8_t windowScale;
};
static TcpTxSnapshot CaptureTcpTxLocked(Socket& s)
{
    const uint32_t free = TcpReceiveFree(s);
    const uint16_t window = TcpAdvertisedWindow(free, s.tcpRcvWndScale, 0, g_tcpReceiveWindowCap);
    const uint16_t synWindow = TcpAdvertisedWindow(free, s.tcpRcvWndScale, TCP_SYN, g_tcpReceiveWindowCap);
    TcpNoteReceiveGrant(s, window, synWindow);
    return {s.localIp, s.remoteIp, s.tcpRcvNxt, s.tcpSndNxt, s.tcpSndIss,
            s.ownerPid, s.localPort, s.remotePort,
            window, synWindow, s.tcpRcvWndScale};
}
static int TcpSendSnapshot(Socket& s, const TcpTxSnapshot& snapshot, uint32_t seq,
                            uint8_t flags, const void* data, uint32_t dataLen,
                            const char* why,bool asyncNeighbor=false,bool localOnly=false,
                            uint64_t submissionDeadline=0);

// The caller retains a SocketBorrow across submission and retry scheduling.
// Preserve any newer pending ACK and its earlier timer.
static uint64_t g_tcpAckSubmissionFailures=0;
static TcpReceiveDiagnostics g_tcpReceiveDiagnostics{};
static void TcpRequeueFailedAck(Socket& s)
{
    __atomic_fetch_add(&g_tcpAckSubmissionFailures,1,__ATOMIC_RELAXED);
    SpinLockAcquire(&s.lock);
    if(s.type==SOCK_STREAM && s.tcpState!=TcpState::Closed && !s.tcpUnackedSegs) {
        s.tcpUnackedSegs=1;
        s.tcpLastDataTick=ApicTickCount();
    }
    SpinLockRelease(&s.lock);
}

// Forward declaration for TCP send (defined below)
static int TcpSendSegment(Socket& s, uint8_t flags,
                           const void* data, uint32_t dataLen,
                           const char* why = "?");
static void TcpSendSegmentAtSeq(Socket& s, uint32_t seq, uint8_t flags,
                                const void* data, uint32_t dataLen,
                                const char* why,
                                bool localOnly = false);

// ---------------------------------------------------------------------------
// Checksum helpers
// ---------------------------------------------------------------------------

static uint16_t InetChecksum(const void* data, uint32_t len)
{
    const uint16_t* p = static_cast<const uint16_t*>(data);
    uint32_t sum = 0;
    while (len > 1) {
        sum += *p++;
        len -= 2;
    }
    if (len == 1)
        sum += *reinterpret_cast<const uint8_t*>(p);
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

// ---------------------------------------------------------------------------
// Memory helpers
// ---------------------------------------------------------------------------

// NetMemset / NetMemcpy removed — callers now use standard memset / memcpy
// from string.h (ERMS-accelerated rep stosb / rep movsb).



// ---------------------------------------------------------------------------
// ARP cache
// ---------------------------------------------------------------------------

// Threads currently inside NetReceive. Code running there (or on net_poll)
// must never wait for an ARP reply: only receive processing can deliver it,
// and USB/virtio dispatch is serialized, so the wait always timed out (BRO
// Dell 2026-11-16: SYN-ACKs to the bridge host failed while its replies sat in
// the RX queue). Each slot's depth is changed only by its owning thread.
static constexpr uint32_t NET_RX_THREADS = 32;
static Process* g_netRxThreads[NET_RX_THREADS];
static uint32_t g_netRxDepth[NET_RX_THREADS];
static uint32_t g_netEarlyRxDepth; // pre-scheduler (BSP-only) receive nesting

class NetRxScope {
    int slot_ = -1; bool early_ = false;
public:
    NetRxScope() {
        Process* self = SchedulerCurrentProcess();
        if (!self) { early_ = true; ++g_netEarlyRxDepth; return; }
        for (uint32_t i = 0; i < NET_RX_THREADS; ++i)
            if (__atomic_load_n(&g_netRxThreads[i], __ATOMIC_ACQUIRE) == self) { slot_ = int(i); ++g_netRxDepth[i]; return; }
        for (uint32_t i = 0; i < NET_RX_THREADS; ++i) {
            Process* expected = nullptr;
            if (__atomic_compare_exchange_n(&g_netRxThreads[i], &expected, self, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                slot_ = int(i); g_netRxDepth[i] = 1; return;
            }
        }
        NetCount(g_netCounters.rxThreadOverflow);
    }
    ~NetRxScope() {
        if (early_) { --g_netEarlyRxDepth; return; }
        if (slot_ >= 0 && --g_netRxDepth[slot_] == 0)
            __atomic_store_n(&g_netRxThreads[slot_], static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
    }
    NetRxScope(const NetRxScope&) = delete;
    NetRxScope& operator=(const NetRxScope&) = delete;
};

enum class NeighborWait : uint8_t { Block, Poll, Never };
static NeighborWait NetNeighborWaitMode()
{
    Process* self = SchedulerCurrentProcess();
    if (!self) return g_netEarlyRxDepth ? NeighborWait::Never : NeighborWait::Poll;
    if (self == __atomic_load_n(&g_netPollThread, __ATOMIC_ACQUIRE)) return NeighborWait::Never;
    for (uint32_t i = 0; i < NET_RX_THREADS; ++i)
        if (__atomic_load_n(&g_netRxThreads[i], __ATOMIC_ACQUIRE) == self) return NeighborWait::Never;
    return NeighborWait::Block;
}

// Record a confirmed mapping (boot-time gateway, tests). Always succeeds.
void ArpCacheInsert(uint32_t ip, const MacAddr& mac)
{
    SpinLockAcquire(&g_arpLock);
    (void)g_arpTable.Confirm(ip, mac.b, ApicTickCount(), true);
    SpinLockRelease(&g_arpLock);
}

[[maybe_unused]] static bool ArpCacheLookup(uint32_t ip, MacAddr* out)
{
    SpinLockAcquire(&g_arpLock);
    const auto r = g_arpTable.Resolve(ip, ApicTickCount(), false);
    SpinLockRelease(&g_arpLock);
    if (r.result != ArpTable::Result::Found) return false;
    if (out) memcpy(out->b, r.mac, 6);
    return true;
}

// ---------------------------------------------------------------------------
// ARP send/receive
// ---------------------------------------------------------------------------

// Use the caller's selected interface and report local enqueue failure. The
// legacy resolver below still selects its interface and ignores this result.
static int ArpSendRequestFrom(NetIf* nif, const MacAddr& mac,uint32_t sourceIp,uint32_t targetIp,
                              bool tryOnly=false,uint64_t submissionDeadline=0)
{
    if (!nif) return -1;

    uint8_t frame[42]; // 14 eth + 28 arp
    memset(frame, 0, sizeof(frame));

    auto* eth = reinterpret_cast<EthHeader*>(frame);
    memset(eth->dst.b, 0xFF, 6); // broadcast
    eth->src = mac;
    eth->etherType = htons(ETH_TYPE_ARP);

    auto* arp = reinterpret_cast<ArpPacket*>(frame + sizeof(EthHeader));
    arp->htype = htons(1);
    arp->ptype = htons(0x0800);
    arp->hlen  = 6;
    arp->plen  = 4;
    arp->oper  = htons(ARP_OP_REQUEST);
    arp->sha   = mac;
    arp->spa   = sourceIp;
    memset(arp->tha.b, 0, 6);
    arp->tpa   = targetIp;

    if (submissionDeadline && ApicTickCount() >= submissionDeadline) return -110;
    NetCount(g_netCounters.arpRequestsSent);
    if(tryOnly)return nif->tryTransmit ? nif->tryTransmit(nif,frame,42) : -95;
    return nif->transmit(nif, frame, 42);
}

static int ArpSendRequestOn(NetIf* nif, uint32_t targetIp)
{
    if (!nif) return -1;
    return ArpSendRequestFrom(nif,nif->mac,nif->ipAddr,targetIp);
}

static void ArpSendRequest(uint32_t targetIp)
{
    (void)ArpSendRequestOn(NetIfForDst(targetIp),targetIp);
}

static void ArpSendReply(NetIf* nif, const MacAddr& dstMac, uint32_t dstIp)
{
    if (!nif) return;

    uint8_t frame[42];
    memset(frame, 0, sizeof(frame));

    auto* eth = reinterpret_cast<EthHeader*>(frame);
    eth->dst = dstMac;
    eth->src = nif->mac;
    eth->etherType = htons(ETH_TYPE_ARP);

    auto* arp = reinterpret_cast<ArpPacket*>(frame + sizeof(EthHeader));
    arp->htype = htons(1);
    arp->ptype = htons(0x0800);
    arp->hlen  = 6;
    arp->plen  = 4;
    arp->oper  = htons(ARP_OP_REPLY);
    arp->sha   = nif->mac;
    arp->spa   = nif->ipAddr;
    arp->tha   = dstMac;
    arp->tpa   = dstIp;

    NetCount(g_netCounters.arpRepliesSent);
    nif->transmit(nif, frame, 42);
}

// Transmit queued frames whose neighbor has resolved. Called after every
// confirmation and from the poll loop; the lock is dropped around transmit.
static void ArpReleaseReady()
{
    alignas(16) uint8_t frame[ETH_FRAME_MAX];
    for (uint32_t n = 0; n < ARP_QUEUE_SLOTS; ++n) {
        uint32_t length = 0; void* context = nullptr;
        SpinLockAcquire(&g_arpLock);
        const bool ready = g_arpTable.PopReady(frame, sizeof(frame), &length, &context);
        SpinLockRelease(&g_arpLock);
        if (!ready) return;
        auto* nif = static_cast<NetIf*>(context);
        if (nif && nif->transmit) (void)nif->transmit(nif, frame, length);
    }
}

// Retransmit requests for unresolved neighbors, fail exhausted ones (dropping
// their queued frames) and release anything resolved. net_poll, every wake.
static void ArpService()
{
    const uint64_t now = ApicTickCount();
    uint64_t flushAt = __atomic_load_n(&g_arpFlushAt, __ATOMIC_ACQUIRE);
    if (flushAt && now >= flushAt &&
        __atomic_compare_exchange_n(&g_arpFlushAt, &flushAt, uint64_t(0), false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        SpinLockAcquire(&g_arpLock);
        g_arpTable.Flush();
        SpinLockRelease(&g_arpLock);
    }
    for (uint32_t n = 0; n < 4; ++n) {
        uint32_t ip = 0;
        SpinLockAcquire(&g_arpLock);
        const bool due = g_arpTable.NextProbe(now, &ip);
        SpinLockRelease(&g_arpLock);
        if (!due) break;
        ArpSendRequest(ip);
    }
    ArpReleaseReady();
}

static bool ArpSenderLearnable(const NetIf* nif, const ArpPacket* arp)
{
    const uint32_t spa = arp->spa, host = ntohl(spa);
    const uint8_t* sha = arp->sha.b;
    if (!spa || (sha[0] & 1)) return false; // probe, or multicast/broadcast MAC
    if (!(sha[0] | sha[1] | sha[2] | sha[3] | sha[4] | sha[5])) return false;
    if ((host >> 24) == 127 || (host >> 28) >= 0xE) return false; // loopback, multicast, class E
    if (nif && spa == nif->ipAddr) return false; // address conflict: do not learn our own IP
    if (nif && nif->netmask && (spa | nif->netmask) == 0xFFFFFFFF) return false; // subnet broadcast
    return true;
}

// Linux arp_process() semantics in reduced form: any well-formed ARP updates
// an existing entry for its sender (so gratuitous and late replies always
// land); an entry is created only when the packet is addressed to us.
// Broadcast requests between other hosts no longer fill the table.
static void HandleArp(NetIf* nif, const uint8_t* frame, uint32_t len)
{
    if (len < sizeof(EthHeader) + sizeof(ArpPacket)) return;
    if (g_arpAsyncProbeEnabled) ArpAsyncProbeReceive(nif,frame,len);

    auto* arp = reinterpret_cast<const ArpPacket*>(frame + sizeof(EthHeader));
    uint16_t op = ntohs(arp->oper);
    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != ETH_TYPE_IPV4 || arp->hlen != 6 ||
        arp->plen != 4 || (op != ARP_OP_REQUEST && op != ARP_OP_REPLY)) {
        NetCount(g_netCounters.arpRxIgnored); return;
    }
    NetCount(op == ARP_OP_REQUEST ? g_netCounters.arpRxRequests : g_netCounters.arpRxReplies);
    const bool forUs = nif && nif->ipAddr && arp->tpa == nif->ipAddr;
    if (forUs) NetCount(g_netCounters.arpRxForUs);

    if (ArpSenderLearnable(nif, arp)) {
        Process* wake[ARP_WAITERS]; uint32_t wakeCount = 0;
        bool created = false;
        SpinLockAcquire(&g_arpLock);
        const bool existed = g_arpTable.Has(arp->spa);
        const bool learned = g_arpTable.Confirm(arp->spa, arp->sha.b, ApicTickCount(), forUs);
        created = learned && !existed;
        if (learned) {
            for (auto& w : g_arpWaiters)
                if (w.process && w.ip == arp->spa) { ProcessRef(w.process); wake[wakeCount++] = w.process; }
        }
        SpinLockRelease(&g_arpLock);
        NetCount(learned ? g_netCounters.arpRxLearned : g_netCounters.arpRxNotLearned);
        for (uint32_t i = 0; i < wakeCount; ++i) {
            __atomic_store_n(&wake[i]->pendingWakeup, 1, __ATOMIC_RELEASE);
            SchedulerUnblock(wake[i]);
            ProcessUnref(wake[i]);
        }
        if (created)
            SerialPrintf("arp: RX op=%u spa=%d.%d.%d.%d sha=%02x:%02x:%02x:%02x:%02x:%02x tpa=%d.%d.%d.%d\n",
                         op,
                         arp->spa & 0xFF, (arp->spa >> 8) & 0xFF,
                         (arp->spa >> 16) & 0xFF, (arp->spa >> 24) & 0xFF,
                         arp->sha.b[0], arp->sha.b[1], arp->sha.b[2],
                         arp->sha.b[3], arp->sha.b[4], arp->sha.b[5],
                         arp->tpa & 0xFF, (arp->tpa >> 8) & 0xFF,
                         (arp->tpa >> 16) & 0xFF, (arp->tpa >> 24) & 0xFF);
        if (learned) ArpReleaseReady();
    }

    if (op == ARP_OP_REQUEST && forUs)
        ArpSendReply(nif, arp->sha, arp->spa);
}

static int ArpWaiterRegisterLocked(Process* self, uint32_t ip)
{
    for (uint32_t i = 0; i < ARP_WAITERS; ++i)
        if (!g_arpWaiters[i].process) { g_arpWaiters[i] = {self, ip}; return int(i); }
    return -1; // fall back to short timed sleeps
}

// Resolve ip. Blocks (or polls, before the scheduler) only when the caller is
// not receive processing or net_poll; from those contexts this returns false
// immediately on a miss after starting resolution. NetSendIpv4 instead queues
// the frame there (NetNeighborTransmit).
bool ArpResolve(uint32_t ip, MacAddr* outMac)
{
    if (ip == 0xFFFFFFFF) {
        memset(outMac->b, 0xFF, 6);
        return true;
    }
    const NeighborWait mode = NetNeighborWaitMode();
    Process* self = SchedulerCurrentProcess();
    int slot = -1;
    bool resolved = false;
    if (mode == NeighborWait::Block) NetCount(g_netCounters.resolveBlocking);
    for (;;) {
        const uint64_t now = ApicTickCount();
        SpinLockAcquire(&g_arpLock);
        const auto r = g_arpTable.Resolve(ip, now, true);
        if (r.result == ArpTable::Result::Pending && mode == NeighborWait::Block && slot < 0)
            slot = ArpWaiterRegisterLocked(self, ip);
        SpinLockRelease(&g_arpLock);
        if (r.sendRequest) ArpSendRequest(ip);
        if (r.result == ArpTable::Result::Found) { memcpy(outMac->b, r.mac, 6); resolved = true; break; }
        if (r.result == ArpTable::Result::Failed || mode == NeighborWait::Never) break;
        if (mode == NeighborWait::Poll) {
            // Early boot: no scheduler and no net_poll; drive the NIC here.
            NetIf* nif = NetIfForDst(ip);
            if (nif && nif->poll) nif->poll(nif);
            continue;
        }
        self->wakeupTick = now + (slot >= 0 ? ARP_RETRY_MS : 10);
        SchedulerBlock(self);
    }
    if (slot >= 0) {
        SpinLockAcquire(&g_arpLock);
        g_arpWaiters[slot] = {nullptr, 0};
        SpinLockRelease(&g_arpLock);
    }
    if (!resolved && mode != NeighborWait::Never) {
        NetCount(g_netCounters.resolveBlockingFailed);
        if (NetLogPowerOfTwo(__atomic_load_n(&g_netCounters.resolveBlockingFailed, __ATOMIC_RELAXED)))
            SerialPrintf("net: ARP resolve failed for %d.%d.%d.%d (failures=%lu)\n",
                         ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF,
                         __atomic_load_n(&g_netCounters.resolveBlockingFailed, __ATOMIC_RELAXED));
    }
    return resolved;
}

// Fill the Ethernet destination of a complete frame for nextHop and submit
// it. Contexts that may wait resolve synchronously (returning -2 when the
// neighbor does not answer). Receive processing and net_poll never wait: the
// frame is queued and sent when the reply is processed, or dropped when
// resolution fails; that counts as accepted (0), as in Linux.
static int NetNeighborTransmit(NetIf* nif, uint32_t nextHop, uint8_t* frame, uint32_t frameLength)
{
    auto* eth = reinterpret_cast<EthHeader*>(frame);
    if (nextHop == 0xFFFFFFFF ||
        (nif->netmask && (nextHop | nif->netmask) == 0xFFFFFFFF &&
         (nextHop & nif->netmask) == (nif->ipAddr & nif->netmask))) {
        memset(eth->dst.b, 0xFF, 6);
        return nif->transmit(nif, frame, frameLength);
    }
    if (NetNeighborWaitMode() != NeighborWait::Never) {
        MacAddr mac;
        if (!ArpResolve(nextHop, &mac)) return -2;
        eth->dst = mac;
        return nif->transmit(nif, frame, frameLength);
    }
    NetCount(g_netCounters.resolveNonBlocking);
    SpinLockAcquire(&g_arpLock);
    const auto r = g_arpTable.ResolveOrQueue(nextHop, ApicTickCount(), frame, frameLength, nif);
    SpinLockRelease(&g_arpLock);
    if (r.sendRequest) (void)ArpSendRequestOn(nif, nextHop);
    if (r.result == ArpTable::Result::Found) {
        memcpy(eth->dst.b, r.mac, 6);
        return nif->transmit(nif, frame, frameLength);
    }
    NetCount(g_netCounters.resolveQueued);
    return 0;
}

// ---------------------------------------------------------------------------
// IPv4 send/receive
// ---------------------------------------------------------------------------

static void HandleIpv4(const uint8_t* frame, uint32_t len, bool local=false,uint64_t scope=0, NetIf* receiving=nullptr);
static void TcpStatsMaybeFlush();

// BRO-163 instrument: detect dangerous kernel-stack depth on the egress path.
//
// The speedtest-go #DF is a kernel-stack overflow (CR2 == RSP-8, RSP near the
// guard page). Static reading could not localize the driver, and the crashing
// PIDs are syscall-context app threads — not net_poll — which points at IRQ
// *nesting* onto an already-deep synchronous send rather than self-recursion
// (device IRQs use ist=0, so a NIC interrupt nests on the current kernel
// stack). This watermark check logs stack-used plus a frame-pointer backtrace
// *before* the overflow commits, so the real chain is visible on serial: a
// homogeneous NetSendIpv4/TcpSendSegment chain means recursion; an IRQ-stub
// return address in the chain proves nesting. Kept as a permanent guardrail.
static constexpr uint64_t NET_STACK_WARN_USED = 0x30000; // 192KB of a 256KB stack
static uint32_t g_netStackWarnBudget = 12;               // cap dumps; avoid flooding serial

static void NetSendStackWatermark(uint32_t dstIp, uint8_t proto, uint32_t payloadLen)
{
    Process* cur = SchedulerCurrentProcess();
    if (!cur || !cur->kernelStackTop)
        return;

    uint64_t rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    // RSP outside this proc's kstack (e.g. early boot, or a dedicated stack).
    if (rsp >= cur->kernelStackTop || rsp < cur->kernelStackBase)
        return;

    uint64_t used = cur->kernelStackTop - rsp;
    if (used < NET_STACK_WARN_USED)
        return;

    // Budget the dumps so a sustained overflow doesn't itself flood serial and
    // perturb timing. Atomic so concurrent CPUs don't double-spend.
    uint32_t remaining = __atomic_load_n(&g_netStackWarnBudget, __ATOMIC_RELAXED);
    if (remaining == 0 ||
        !__atomic_compare_exchange_n(&g_netStackWarnBudget, &remaining, remaining - 1,
                                     false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;

    uint64_t total = cur->kernelStackTop - cur->kernelStackBase;
    SerialPrintf("BRO163_STACK: cpu=%u pid=%u used=%lu/%lu rsp=0x%lx dst=%u.%u.%u.%u proto=%u len=%u\n",
                 SmpCurrentCpuIndex(), cur->pid, used, total, rsp,
                 dstIp & 0xFF, (dstIp >> 8) & 0xFF, (dstIp >> 16) & 0xFF, (dstIp >> 24) & 0xFF,
                 proto, payloadLen);

    // Frame-pointer backtrace. RBP chain: [RBP]=saved RBP, [RBP+8]=return RIP.
    // Kernel is built with -fno-omit-frame-pointer, so this is reliable.
    struct StackFrame { StackFrame* rbp; uint64_t rip; };
    auto* fp = reinterpret_cast<StackFrame*>(__builtin_frame_address(0));
    StackFrame* prev = nullptr;
    for (int i = 0; i < 48 && fp; ++i) {
        if (fp == prev || fp->rip == 0)
            break;
        uint64_t a = reinterpret_cast<uint64_t>(fp);
        if (a < 0xFFFF800000000000ULL || a >= cur->kernelStackTop)
            break;
        const char* name = nullptr;
        uint64_t off = 0;
        if (KsymFindByAddr(fp->rip, &name, &off))
            SerialPrintf("BRO163_STACK:   #%d 0x%lx %s+0x%lx\n", i, fp->rip, name, off);
        else
            SerialPrintf("BRO163_STACK:   #%d 0x%lx\n", i, fp->rip);
        prev = fp;
        fp = fp->rbp;
    }
}

static bool NetIpv4PayloadFits(uint32_t payloadLen)
{
    return payloadLen <= ETH_FRAME_MAX - sizeof(EthHeader) - sizeof(Ipv4Header);
}

// Submit to an already selected interface and neighbor. This does not resolve
// addresses or wait for an ARP reply. It retains the existing synchronous
// NetIf::transmit contract; not every driver or loopback path has been audited
// for use by a shared worker.
// Build an Ethernet+IPv4 frame for nif with a zero destination MAC. The
// caller checked NetIpv4PayloadFits; returns the frame length.
static uint32_t NetBuildIpv4Frame(NetIf* nif, uint8_t* frame, uint32_t source, uint32_t dstIp,
                                  uint8_t proto, const void* payload, uint32_t payloadLen)
{
    uint32_t ipLen = sizeof(Ipv4Header) + payloadLen;
    uint32_t frameLen = sizeof(EthHeader) + ipLen;
    memset(frame, 0, frameLen);
    auto* eth = reinterpret_cast<EthHeader*>(frame);
    eth->src = nif->mac;
    eth->etherType = htons(ETH_TYPE_IPV4);

    auto* ip = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthHeader));
    ip->verIhl = 0x45;
    ip->tos = 0;
    ip->totalLen = htons(static_cast<uint16_t>(ipLen));
    ip->id = htons(__atomic_fetch_add(&g_ipId, 1, __ATOMIC_RELAXED));
    ip->flagsFrag = htons(0x4000);
    ip->ttl = 64;
    ip->protocol = proto;
    ip->srcIp = source;
    ip->dstIp = dstIp;
    ip->checksum = 0;
    ip->checksum = InetChecksum(ip, sizeof(Ipv4Header));
    memcpy(frame + sizeof(EthHeader) + sizeof(Ipv4Header), payload, payloadLen);

    nif->txPackets++;
    nif->txBytes += frameLen;
    return frameLen;
}

static int NetSendIpv4Resolved(NetIf* nif, const MacAddr& dstMac,
                               uint32_t source, uint32_t dstIp, uint8_t proto,
                               const void* payload, uint32_t payloadLen,bool tryOnly=false,
                               uint64_t submissionDeadline=0)
{
    if (!NetIpv4PayloadFits(payloadLen)) return -3;
    if (tryOnly && !nif->tryTransmit) return -95;
    alignas(16) uint8_t frame[ETH_FRAME_MAX];
    const uint32_t frameLen = NetBuildIpv4Frame(nif, frame, source, dstIp, proto, payload, payloadLen);
    reinterpret_cast<EthHeader*>(frame)->dst = dstMac;
    if (submissionDeadline && ApicTickCount() >= submissionDeadline) return -110;
    return tryOnly ? nif->tryTransmit(nif,frame,frameLen) : nif->transmit(nif,frame,frameLen);
}
static NetIf* NetFindOwnInterface(uint32_t ip);
// A bound source address leaves through the interface that owns it when that
// interface can reach dstIp (same subnet, or it has a gateway). With two NICs
// on one subnet, replies then follow the address the peer connected to rather
// than whichever NIC registered first. Otherwise: subnet/default routing.
static NetIf* NetIfForSourceDst(uint32_t source, uint32_t dstIp)
{
    NetIf* owner = NetFindOwnInterface(source);
    if (owner && owner->netmask &&
        ((dstIp & owner->netmask) == (owner->ipAddr & owner->netmask) || owner->gateway))
        return owner;
    return NetIfForDst(dstIp);
}
static NetIf* NetFindOwnInterface(uint32_t ip)
{
    if (!ip) return nullptr;
    NetIf* result = nullptr;
    const auto flags = IrqSpinLockAcquire(&g_interfaceViewLock);
    for (uint32_t i = 0; i < g_netIfCount; ++i) {
        NetIf* interface = g_netIfs[i];
        if (interface && interface->ipAddr == ip) { result = interface; break; }
    }
    IrqSpinLockRelease(&g_interfaceViewLock, flags);
    return result;
}

static bool Ipv4DirectedBroadcast(uint32_t ip, const NetIf& network)
{
    // /31 and /32 have no available broadcast addresses.
    return network.ipAddr && network.netmask && (ntohl(network.netmask) & 3) == 0 &&
           (ip | network.netmask) == 0xffffffffu &&
           (ip & network.netmask) == (network.ipAddr & network.netmask);
}

enum class Ipv4AddressAdmission { Rejected, ForUs, OtherDestination };

static Ipv4AddressAdmission NetIpv4AddressAdmission(uint32_t source, uint32_t destination, bool local)
{
    if (!local && (!source || source == 0xffffffffu || Ipv4IsLoopback(source) ||
                   (ntohl(source) >> 28) == 0xe || Ipv4IsLoopback(destination)))
        return Ipv4AddressAdmission::Rejected;
    bool forUs = destination == 0xffffffffu || (local && Ipv4IsLoopback(destination));
    bool invalidSource = false;
    const auto flags = IrqSpinLockAcquire(&g_interfaceViewLock);
    for (uint32_t i = 0; i < g_netIfCount; ++i) {
        const auto* interface = g_netIfs[i];
        if (!interface || !interface->ipAddr) continue;
        forUs |= destination == interface->ipAddr || Ipv4DirectedBroadcast(destination, *interface);
        if (!local)
            invalidSource |= source == interface->ipAddr || Ipv4DirectedBroadcast(source, *interface);
    }
    IrqSpinLockRelease(&g_interfaceViewLock, flags);
    if (invalidSource) return Ipv4AddressAdmission::Rejected;
    return forUs ? Ipv4AddressAdmission::ForUs : Ipv4AddressAdmission::OtherDestination;
}

// One attempt on the ordinary route. Leave unresolved TCP payload with the
// caller so it cannot be transmitted from the ARP queue after the deadline.
static int NetTrySendIpv4(NetIf* nif, uint32_t nextHop, uint32_t source, uint32_t dstIp,
                         uint8_t proto, const void* payload, uint32_t len, uint64_t deadline)
{
    if (!nif->tryTransmit) return -95;
    if (ApicTickCount() >= deadline) return -110;
    SpinLockAcquire(&g_arpLock);
    const auto neighbor = g_arpTable.Resolve(nextHop, ApicTickCount(), true);
    SpinLockRelease(&g_arpLock);
    if (neighbor.sendRequest)
        (void)ArpSendRequestFrom(nif, nif->mac, nif->ipAddr, nextHop, true, deadline);
    if (neighbor.result == ArpTable::Result::Failed) return -113;
    if (neighbor.result != ArpTable::Result::Found) return -11;

    MacAddr mac;
    memcpy(mac.b, neighbor.mac, sizeof(mac.b));
    return NetSendIpv4Resolved(nif, mac, source, dstIp, proto, payload, len, true, deadline);
}

static int NetSendIpv4From(uint32_t source, uint32_t dstIp, uint8_t proto,
                          const void* payload, uint32_t payloadLen,uint64_t scope=0,
                          bool localOnly=false,uint64_t submissionDeadline=0)
{
    if(scope && (!Ipv4IsLoopback(dstIp) || (source && !Ipv4IsLoopback(source))))return -101;
    const bool loopback = Ipv4IsLoopback(dstIp);
    NetIf* own = scope || loopback ? nullptr : NetFindOwnInterface(dstIp);
    if (localOnly && !loopback && !own) return -101;
    if (submissionDeadline && ApicTickCount() >= submissionDeadline) return -110;
#ifdef BROOK_SOCKET_LIFETIME_TEST
    extern int SocketLifetimeTestTransmit(uint32_t, uint32_t, uint8_t, const void*, uint32_t);
    // Exercise the real assigned-interface loopback path in the host fixture.
    if (!own && (!submissionDeadline || loopback))
        return SocketLifetimeTestTransmit(source, dstIp, proto, payload, payloadLen);
#else
    if (!submissionDeadline) NetSendStackWatermark(dstIp, proto, payloadLen);
#endif

    const bool local = loopback || own;
    NetIf* nif = own ? own : scope ? nullptr : NetIfForSourceDst(source, dstIp);
    source = Ipv4Source(source, dstIp, own ? dstIp : nif ? nif->ipAddr : 0);
    if (!source || (!local && (!nif || !nif->ipAddr || Ipv4IsLoopback(source)))) return -1;

    // Every assigned address uses the local input path regardless of which
    // Ethernet interface the subnet routing lookup would have chosen.
    if (local)
    {
        if (!NetIpv4PayloadFits(payloadLen)) return -3;
        uint32_t ipLen = sizeof(Ipv4Header) + payloadLen;
        uint32_t frameLen = sizeof(EthHeader) + ipLen;
        if (frameLen > ETH_FRAME_MAX) return -3;

        alignas(16) uint8_t frame[ETH_FRAME_MAX];
        memset(frame, 0, frameLen);

        auto* eth = reinterpret_cast<EthHeader*>(frame);
        if (nif) eth->src = eth->dst = nif->mac;
        eth->etherType = htons(ETH_TYPE_IPV4);

        auto* ip = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthHeader));
        ip->verIhl   = 0x45;
        ip->totalLen = htons(static_cast<uint16_t>(ipLen));
        ip->id       = htons(__atomic_fetch_add(&g_ipId, 1, __ATOMIC_RELAXED));
        ip->flagsFrag = htons(0x4000);
        ip->ttl      = 64;
        ip->protocol = proto;
        ip->srcIp    = source;
        ip->dstIp    = dstIp;
        ip->checksum = 0;
        ip->checksum = InetChecksum(ip, sizeof(Ipv4Header));

        memcpy(frame + sizeof(EthHeader) + sizeof(Ipv4Header), payload, payloadLen);

        // BRO-163: queue for iterative delivery instead of calling HandleIpv4
        // inline. A loopback ACK can drive the next segment send, which would
        // re-enter NetSendIpv4 -> HandleIpv4 and recurse until the kernel
        // stack overflows. LoopbackSubmit drains the queue iteratively so at
        // most one HandleIpv4 frame is ever live per drainer.
        if (submissionDeadline && ApicTickCount() >= submissionDeadline) return -110;
        LoopbackSubmitScoped(
            g_loopbackQueue, g_loopbackDraining, frame, frameLen, scope,
            []() { SpinLockAcquire(&g_loopbackLock); },
            []() { SpinLockRelease(&g_loopbackLock); },
            [](const uint8_t* f, uint32_t l,uint64_t receiverScope) { HandleIpv4(f,l,true,receiverScope); });
        return 0;
    }

    // Determine next-hop: if same subnet, send direct; else use gateway
    uint32_t nextHop = dstIp;
    if ((dstIp & nif->netmask) != (nif->ipAddr & nif->netmask)) {
        nextHop = nif->gateway;
        if (!nextHop) return -1; // no gateway configured
    }

    if (submissionDeadline)
        return NetTrySendIpv4(nif, nextHop, source, dstIp, proto, payload, payloadLen, submissionDeadline);

    if (!NetIpv4PayloadFits(payloadLen)) return -3;
    alignas(16) uint8_t frame[ETH_FRAME_MAX];
    const uint32_t frameLen = NetBuildIpv4Frame(nif, frame, source, dstIp, proto, payload, payloadLen);
    const int result = NetNeighborTransmit(nif, nextHop, frame, frameLen);
    if (result == -2) NetCount(g_netCounters.sendNoNeighbor); // ARP failed
    return result;
}

int NetSendIpv4(uint32_t dstIp, uint8_t proto, const void* payload, uint32_t payloadLen)
{
    return NetSendIpv4From(0, dstIp, proto, payload, payloadLen);
}

// Datagrams are never fragmented, so one frame bounds the payload.
static constexpr uint32_t UDP_PAYLOAD_MAX = ETH_MTU - sizeof(Ipv4Header) - sizeof(UdpHeader);

static int NetSendUdpFrom(uint32_t source, uint32_t dstIp, uint16_t srcPort, uint16_t dstPort,
                          const void* data, uint32_t dataLen,uint64_t scope=0)
{
    // Compare the payload before adding the header: near 4 GiB the sum wraps
    // to a tiny datagram, and the copy below would run far past buf.
    if (dataLen > UDP_PAYLOAD_MAX) return -3;
    const uint32_t udpLen = sizeof(UdpHeader) + dataLen;

    alignas(16) uint8_t buf[ETH_MTU];
    auto* udp = reinterpret_cast<UdpHeader*>(buf);
    udp->srcPort  = htons(srcPort);
    udp->dstPort  = htons(dstPort);
    udp->length   = htons(static_cast<uint16_t>(udpLen));
    udp->checksum = 0; // optional for UDP over IPv4

    memcpy(buf + sizeof(UdpHeader), data, dataLen);

    return NetSendIpv4From(source,dstIp,IP_PROTO_UDP,buf,udpLen,scope);
}

int NetSendUdp(uint32_t dstIp, uint16_t srcPort, uint16_t dstPort,
               const void* data, uint32_t dataLen)
{
    return NetSendUdpFrom(0, dstIp, srcPort, dstPort, data, dataLen);
}

// ---------------------------------------------------------------------------
// ICMP handling
// ---------------------------------------------------------------------------

static void HandleIcmp(const Ipv4Header* ip, const uint8_t* payload, uint32_t payloadLen,uint64_t scope)
{
    if (payloadLen < sizeof(IcmpHeader)) return;

    auto* icmp = reinterpret_cast<const IcmpHeader*>(payload);

    if (icmp->type == ICMP_ECHO_REQUEST && icmp->code == 0) {
        SerialPrintf("net: ICMP echo request from %d.%d.%d.%d\n",
                     ip->srcIp & 0xFF, (ip->srcIp >> 8) & 0xFF,
                     (ip->srcIp >> 16) & 0xFF, (ip->srcIp >> 24) & 0xFF);

        // Build echo reply — copy entire ICMP payload
        uint8_t reply[ETH_MTU];
        if (payloadLen > sizeof(reply)) return;

        memcpy(reply, payload, payloadLen);
        auto* replyIcmp = reinterpret_cast<IcmpHeader*>(reply);
        replyIcmp->type = ICMP_ECHO_REPLY;
        replyIcmp->checksum = 0;
        replyIcmp->checksum = InetChecksum(reply, payloadLen);

        // Reply from the address the request was sent to, so it leaves via
        // the interface that owns it (as TCP replies do). Broadcast and
        // scoped loopback requests keep normal source selection.
        const uint32_t source = !scope && NetFindOwnInterface(ip->dstIp) ? ip->dstIp : 0;
        NetSendIpv4From(source,ip->srcIp,IP_PROTO_ICMP,reply,payloadLen,scope);
    }
}

// ---------------------------------------------------------------------------
// UDP handling
// ---------------------------------------------------------------------------

// Forward declarations
static void HandleUdpWithDhcp(const Ipv4Header* ip,
                               const uint8_t* payload, uint32_t payloadLen,uint64_t scope);
static bool IsDnsReply(uint16_t dstPort, const void* data, uint32_t len);
static void HandleDhcpAcquisitionUnicast(NetIf* receiving, const Ipv4Header& ip,
                                         const uint8_t* payload, uint32_t payloadLen);

// ---------------------------------------------------------------------------
// IPv4 receive
// ---------------------------------------------------------------------------

static void HandleIpv4(const uint8_t* frame, uint32_t len, bool local,uint64_t scope, NetIf* receiving)
{
    if (len < sizeof(EthHeader) + sizeof(Ipv4Header)) return;

    auto* ip = reinterpret_cast<const Ipv4Header*>(frame + sizeof(EthHeader));
    uint8_t ihl = (ip->verIhl & 0x0F) * 4;
    uint16_t totalLen = ntohs(ip->totalLen);

    if ((ip->verIhl >> 4) != 4 || ihl < sizeof(Ipv4Header) || totalLen < ihl ||
        sizeof(EthHeader) + totalLen > len) return;
    const auto admission = NetIpv4AddressAdmission(ip->srcIp, ip->dstIp, local);
    if (admission == Ipv4AddressAdmission::Rejected) return;

    const uint8_t* payload = frame + sizeof(EthHeader) + ihl;
    uint32_t payloadLen = totalLen - ihl;
    if (admission == Ipv4AddressAdmission::OtherDestination) {
        // Pre-address DHCP is an exception to destination admission only.
        // Never pass such packets to socket demultiplexing.
        if (receiving && !local && !scope && ip->protocol == IP_PROTO_UDP)
            HandleDhcpAcquisitionUnicast(receiving,*ip,payload,payloadLen);
        return;
    }

    switch (ip->protocol) {
    case IP_PROTO_ICMP:
        HandleIcmp(ip,payload,payloadLen,scope);
        break;
    case IP_PROTO_UDP:
        HandleUdpWithDhcp(ip,payload,payloadLen,scope);
        break;
    case IP_PROTO_TCP:
        HandleTcp(ip,payload,payloadLen,scope,local);
        break;
    }
}

// ---------------------------------------------------------------------------
// Frame receive entry point (called by NIC driver)
// ---------------------------------------------------------------------------

void NetReceive(NetIf* nif, const void* frame, uint32_t len)
{
    if (len < sizeof(EthHeader)) return;
    NetRxScope rxScope; // sends from here never wait for ARP

    nif->rxPackets++;
    nif->rxBytes += len;

    auto* eth = reinterpret_cast<const EthHeader*>(frame);
    uint16_t etherType = ntohs(eth->etherType);

    switch (etherType) {
    case ETH_TYPE_ARP:
        HandleArp(nif, static_cast<const uint8_t*>(frame), len);
        break;
    case ETH_TYPE_IPV4:
        HandleIpv4(static_cast<const uint8_t*>(frame),len,false,0,nif);
        break;
    }
}

// ---------------------------------------------------------------------------
// Network interface management
// ---------------------------------------------------------------------------

static uint16_t g_tcpEgressCeiling = 1460;
static bool g_tcpTwoPacketFlight = false;
static bool g_tcpFourPacketFlight = false;
static bool g_tcpAdaptiveFlight = false;
static bool g_tcpAdaptiveFlight16 = false;
static bool g_tcpAsyncNeighbor = false;
static bool g_tcpTryTransmit = false;
static bool g_tcpQueueStage = false;
static bool g_tcpAsyncSend = false;
static bool g_tcpProducerWake = false;
static bool g_tcpAsyncFastLocalRetry = false;
static bool g_irqTryLockProbe = false;
static uint32_t g_irqTryLockProbeState=0,g_irqTryLockProbePassed=0;
static uint32_t DebugIrqTryLockProbe();

void NetConfigureBoot()
{
    if (auto* marker=VfsOpen("/etc/irq-trylock-probe")) {
        VfsClose(marker);g_irqTryLockProbe=true;
    }
    if (auto* marker=VfsOpen("/etc/arp-async-probe")) {
        VfsClose(marker);g_arpAsyncProbeEnabled=true;
        KPuts("net: isolated asynchronous ARP probe enabled\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-async-neighbor")) {
        VfsClose(marker);
        if(g_arpAsyncProbeEnabled){g_tcpAsyncNeighbor=true;KPuts("net: TCP async neighbor experiment enabled\n");}
        else KPuts("net: TCP async neighbor requires ARP probe marker\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-try-transmit")) {
        VfsClose(marker);
        if(g_tcpAsyncNeighbor){g_tcpTryTransmit=true;KPuts("net: TCP try-transmit experiment enabled\n");}
        else KPuts("net: TCP try-transmit requires async neighbor marker\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-queue-stage")) {
        VfsClose(marker);g_tcpQueueStage=true;
        KPuts("net: TCP queue staging experiment enabled\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-async-send")) {
        VfsClose(marker);g_tcpAsyncSend=true;
        KPuts("net: bounded asynchronous TCP sender enabled (experimental)\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-producer-wake")) {
        VfsClose(marker);
        if(g_tcpAsyncSend){g_tcpProducerWake=true;KPuts("net: TCP producer capacity wake enabled (experimental)\n");}
        else KPuts("net: TCP producer capacity wake requires async sender\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-async-retry-1ms")) {
        VfsClose(marker);
        if(g_tcpProducerWake){g_tcpAsyncFastLocalRetry=true;KPuts("net: TCP async 1ms local retry enabled (experimental)\n");}
        else KPuts("net: TCP async fast retry requires producer wake\n");
    }
    if (auto* marker=VfsOpen("/etc/tcp-worker-waiter")) {
        VfsClose(marker);
        if(g_tcpAsyncSend){g_tcpSeparateWorkerWaiter=true;KPuts("net: dedicated TCP worker waiter enabled (experimental)\n");}
        else KPuts("net: TCP worker waiter requires async sender\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-send-probe")) {
        VfsClose(marker);g_tcpSendProbe = true;
        KPuts("net: TCP send probe enabled (aggregate diagnostics)\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-two-packet-flight")) {
        VfsClose(marker);g_tcpTwoPacketFlight = true;
        KPuts("net: two-packet TCP send flight enabled (experimental)\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-four-packet-flight")) {
        VfsClose(marker);
        if (!g_tcpTwoPacketFlight) {
            g_tcpFourPacketFlight = true;
            KPuts("net: four-packet TCP send flight enabled (experimental)\n");
        } else KPuts("net: conflicting flight markers; using two packets\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-adaptive-flight")) {
        VfsClose(marker);
        if (!g_tcpTwoPacketFlight && !g_tcpFourPacketFlight) {
            g_tcpAdaptiveFlight = true;
            KPuts("net: bounded adaptive TCP send flight enabled (experimental)\n");
        } else KPuts("net: conflicting flight markers; fixed mode retained\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-adaptive-flight16")) {
        VfsClose(marker);
        if (!g_tcpTwoPacketFlight && !g_tcpFourPacketFlight && !g_tcpAdaptiveFlight) {
            g_tcpAdaptiveFlight = true;g_tcpAdaptiveFlight16 = true;
            KPuts("net: bounded adaptive 16-slot TCP send flight enabled (experimental)\n");
        } else KPuts("net: conflicting flight markers; existing mode retained\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-recv-window-16k")) {
        VfsClose(marker);g_tcpReceiveWindowCap=16384;
        KPuts("net: TCP receive window cap 16384 (boot configuration)\n");
    }
    if (auto* marker = VfsOpen("/etc/tcp-egress-1200")) {
        VfsClose(marker);
        g_tcpEgressCeiling = 1200;
        KPuts("net: TCP egress ceiling 1200 (boot configuration)\n");
    }
}

void NetInit()
{
    SpinLockAcquire(&g_arpLock);
    g_arpTable.Flush();
    SpinLockRelease(&g_arpLock);
    memset(g_sockets, 0, sizeof(g_sockets));
    memset(g_sockUsed, 0, sizeof(g_sockUsed));
    for (uint32_t i = 0; i < MAX_SOCKETS; ++i) {
        KMutexInit(&g_tcpSendGates[i]);KMutexInit(&g_tcpAsyncProducerGates[i]);
    }
    g_netIf = nullptr;
    for (uint32_t i = 0; i < NET_MAX_IFS; i++) g_netIfs[i] = nullptr;
    g_netIfCount = 0;
    g_interfaceGeneration = 1; // NetInit is a boot-time initialization.
    SerialPuts("net: initialised\n");
}

bool NetRegisterIf(NetIf* nif)
{
    if(!nif || !nif->transmit)return false;
    uintptr_t callbacks[4];uint32_t callbackCount=0;
    callbacks[callbackCount++]=reinterpret_cast<uintptr_t>(nif->transmit);
    if(nif->poll)callbacks[callbackCount++]=reinterpret_cast<uintptr_t>(nif->poll);
    if(nif->snapshot)callbacks[callbackCount++]=reinterpret_cast<uintptr_t>(nif->snapshot);
    if(nif->tryTransmit)callbacks[callbackCount++]=reinterpret_cast<uintptr_t>(nif->tryTransmit);
    const uint64_t viewFlags=IrqSpinLockAcquire(&g_interfaceViewLock);
    if (g_netIfCount >= NET_MAX_IFS) {
        IrqSpinLockRelease(&g_interfaceViewLock,viewFlags);
        SerialPrintf("net: too many interfaces (max %u), ignoring\n", NET_MAX_IFS);
        return false;
    }
    if(!ModuleRetainAddresses(callbacks,callbackCount)){
        IrqSpinLockRelease(&g_interfaceViewLock,viewFlags);
        SerialPuts("net: interface callback provider unavailable\n");
        return false;
    }
    uint32_t idx = g_netIfCount;
    g_netIfs[idx] = nif;
    if (idx == 0) g_netIf = nif;
    __atomic_store_n(&g_netIfCount,idx+1,__ATOMIC_RELEASE);
    NetInterfaceChangedLocked();
    IrqSpinLockRelease(&g_interfaceViewLock,viewFlags);
    SerialPrintf("net: interface %u registered, MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
                 idx,
                 nif->mac.b[0], nif->mac.b[1], nif->mac.b[2],
                 nif->mac.b[3], nif->mac.b[4], nif->mac.b[5]);
    return true;
}

uint32_t NetIfCount() { return __atomic_load_n(&g_netIfCount,__ATOMIC_ACQUIRE); }
NetIf* NetIfAt(uint32_t idx) { return (idx < NetIfCount()) ? g_netIfs[idx] : nullptr; }

// Narrow snapshot for a future single-interface async resolver. The token
// detects configuration changes but does not pin interface/driver lifetime or
// make the existing IP-only ARP cache safe across configuration changes.
static bool NetReadSingleInterface(NetSingleInterfaceSnapshot* out)
{
    if (!out) return false;
    *out={};
    const auto flags=IrqSpinLockAcquire(&g_interfaceViewLock);
    NetIf* nif=g_netIfCount==1 ? g_netIfs[0] : nullptr;
    const bool valid=nif && nif->transmit && nif->ipAddr && nif->netmask && g_interfaceGeneration;
    if (valid) *out={nif,g_interfaceGeneration,nif->ipAddr,nif->netmask,nif->gateway,nif->mac};
    IrqSpinLockRelease(&g_interfaceViewLock,flags);
    return valid;
}

using AsyncArpTracker=ArpProbeTracker<16>;
// A request is bounded, single-interface and on-link. The diagnostic and the
// opt-in synchronous TCP experiment drive Service explicitly; no background
// worker or asynchronous write uses it.
static AsyncArpTracker::Result ArpAsyncProbeQuery(uint32_t target,uint64_t* generation=nullptr)
{
    if(generation)*generation=0;
    if(!g_arpAsyncProbeEnabled)return {AsyncArpTracker::Status::Invalid,-95};
    NetSingleInterfaceSnapshot view{};
    if(!NetReadSingleInterface(&view))return {AsyncArpTracker::Status::Invalid,-95};
    if(generation)*generation=view.generation;
    const uint32_t hostMask=~view.netmask;
    const uint32_t firstOctet=ntohl(target)>>24;
    if(!target || !hostMask || !firstOctet || firstOctet==127 || firstOctet>=224 || target==view.ip ||
       (target&view.netmask)!=(view.ip&view.netmask) ||
       !(target&hostMask) || (target&hostMask)==hostMask)
        return {AsyncArpTracker::Status::Invalid,-22};
    const auto now=ApicTickCount();
    const auto flags=IrqSpinLockAcquire(&g_arpAsyncProbeLock);
    const auto result=g_arpAsyncProbe.Request(view.generation,target,now,2500);
    IrqSpinLockRelease(&g_arpAsyncProbeLock,flags);
    return result;
}

static void ArpAsyncProbeService()
{
    if(!g_arpAsyncProbeEnabled)return;
    NetSingleInterfaceSnapshot view{};
    if(!NetReadSingleInterface(&view))return;
    AsyncArpTracker::Ticket ticket{};
    auto flags=IrqSpinLockAcquire(&g_arpAsyncProbeLock);
    const bool due=g_arpAsyncProbe.Next(ApicTickCount(),&ticket);
    IrqSpinLockRelease(&g_arpAsyncProbeLock,flags);
    if(!due)return;
    NetSingleInterfaceSnapshot current{};
    // Recheck catches earlier changes; configuration can still change after
    // this check and before transmit. The request uses copied addressing.
    int result=-116; // ESTALE
    if(ticket.interfaceId==view.generation && NetReadSingleInterface(&current) &&
       current.interface==view.interface && current.generation==view.generation)
        result=ArpSendRequestFrom(view.interface,view.mac,view.ip,ticket.ip,g_tcpTryTransmit);
    flags=IrqSpinLockAcquire(&g_arpAsyncProbeLock);
    (void)g_arpAsyncProbe.Complete(ticket,result,ApicTickCount());
    IrqSpinLockRelease(&g_arpAsyncProbeLock,flags);
}

static void ArpAsyncProbeReceive(NetIf* nif,const void* frame,uint32_t length)
{
    if(!g_arpAsyncProbeEnabled || length<sizeof(EthHeader)+sizeof(ArpPacket))return;
    NetSingleInterfaceSnapshot view{},current{};
    if(!NetReadSingleInterface(&view) || view.interface!=nif)return;
    const auto* arp=reinterpret_cast<const ArpPacket*>(static_cast<const uint8_t*>(frame)+sizeof(EthHeader));
    uint64_t mac=0;
    if(!ArpReplyMatches(frame,length,view.mac,view.ip,arp->spa,&mac))return;
    if(!NetReadSingleInterface(&current) || current.interface!=nif || current.generation!=view.generation)return;
    const auto now=ApicTickCount();
    const auto flags=IrqSpinLockAcquire(&g_arpAsyncProbeLock);
    (void)g_arpAsyncProbe.Reply(view.generation,arp->spa,mac,now,30000);
    IrqSpinLockRelease(&g_arpAsyncProbeLock,flags);
}

// Opt-in synchronous-flight experiment. Pending neighbor work is returned
// as local busy, retaining the TCP slot for retry; success means the NIC has
// accepted the frame. No shared worker or asynchronous write is enabled.
static int NetSendIpv4AsyncNeighbor(uint32_t source,uint32_t destination,uint8_t protocol,
                                   const void* payload,uint32_t length,uint64_t scope=0)
{
    if(scope || Ipv4IsLoopback(destination) || NetFindOwnInterface(destination))
        return NetSendIpv4From(source,destination,protocol,payload,length,scope,true);
    NetSingleInterfaceSnapshot view{},current{};
    if(!NetReadSingleInterface(&view))return -95;
    if(destination==view.ip)
        return NetSendIpv4From(source,destination,protocol,payload,length,0,true);
    if(source!=view.ip)return -99;
    const uint32_t nextHop=(destination&view.netmask)==(view.ip&view.netmask)?destination:view.gateway;
    if(!nextHop)return -113;
    uint64_t generation=0;
    const auto result=ArpAsyncProbeQuery(nextHop,&generation);
    if(generation!=view.generation)return -11;
    if(result.status==AsyncArpTracker::Status::Pending){ArpAsyncProbeService();return -11;}
    if(result.status==AsyncArpTracker::Status::Full){ArpAsyncProbeService();return -11;}
    if(result.status!=AsyncArpTracker::Status::Resolved)return result.error ? result.error : -113;
    if(!NetReadSingleInterface(&current) || current.interface!=view.interface ||
       current.generation!=view.generation)return -11;
    MacAddr mac{};for(unsigned i=0;i<6;++i)mac.b[i]=static_cast<uint8_t>(result.mac>>(8*i));
    return NetSendIpv4Resolved(view.interface,mac,source,destination,protocol,payload,length,g_tcpTryTransmit);
}

SocketIdentity NetAllocateSocketIdentity(uint32_t uid,uint32_t gid)
{return {g_socketInodes.allocate(),uid,gid};}

static bool NetDhcpBound(uint32_t index);
uint32_t NetInterfaceViews(InterfaceView* out,uint32_t capacity,uint64_t scope)
{
    if(!capacity)return 0;
    uint32_t count=1;
    // lo: UP|LOOPBACK|RUNNING|LOWER_UP, operstate UNKNOWN as on Linux.
    out[0]={1,0x10049,65536,Ipv4Addr(127,0,0,1),Ipv4Addr(255,0,0,0),772,{},"lo"};
    if(scope)return count;
    NetIf* interfaces[NET_MAX_IFS]{};
    const uint64_t flags=IrqSpinLockAcquire(&g_interfaceViewLock);
    for(uint32_t i=0;i<g_netIfCount && count<capacity;++i) {
        auto* nif=g_netIfs[i];interfaces[count-1]=nif;
        InterfaceView v{};v.index=i+2;v.hardwareType=1;v.mtu=ETH_MTU;
        v.flags=0x1003;v.address=nif->ipAddr;v.netmask=nif->netmask; // UP|BROADCAST|MULTICAST
        v.gateway=nif==g_netIf?nif->gateway:0; // NetIfForDst's default route
        memcpy(v.mac,nif->mac.b,6);v.name[0]='e';v.name[1]='t';v.name[2]='h';v.name[3]=static_cast<char>('0'+i);
        out[count++]=v;
    }
    IrqSpinLockRelease(&g_interfaceViewLock,flags);
    // Carrier from the driver's link state (e1000/i219 STATUS.LU, RTL8153
    // interrupt notifications). Drivers without one (virtio-net) report a
    // working link, like Linux without VIRTIO_NET_F_STATUS. Interfaces never
    // unregister, so the driver snapshot runs outside the view lock.
    for(uint32_t i=1;i<count;++i) {
        auto* nif=interfaces[i-1];
        NetDriverSnapshot snapshot{};
        const bool known=nif->snapshot && nif->snapshot(nif,&snapshot) && snapshot.linkKnown;
        const bool carrier=!known || snapshot.linkUp;
        if(carrier)out[i].flags|=0x10040; // RUNNING|LOWER_UP
        out[i].operState=carrier?6:2;     // IF_OPER_UP / IF_OPER_DOWN
        out[i].dynamic=NetDhcpBound(out[i].index-2);
    }
    return count;
}

uint32_t NetMaxSockets() { return MAX_SOCKETS; }

SocketSnapshot NetSnapshotSocket(uint32_t idx)
{
    SocketSnapshot snap = {};
    if (idx >= MAX_SOCKETS) return snap;
    uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    snap.used = g_sockUsed[idx];
    if (!snap.used) { IrqSpinLockRelease(&g_socketRegistryLock, flags); return snap; }
    const Socket& s = g_sockets[idx];
    snap.identity   = s.identity;
    snap.networkScope = s.networkScope;
    snap.type       = s.type;
    snap.localIp    = s.localIp;
    snap.localPort  = s.localPort;
    snap.remoteIp   = s.remoteIp;
    snap.remotePort = s.remotePort;
    snap.tcpState   = s.tcpState;
    snap.rxCount    = s.rxCount;
    snap.txQueued   = (s.tcpSndNxt - s.tcpSndUna);
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return snap;
}

// Pick the interface that should source packets destined for dstIp.
// Prefers subnet match; falls back to NIC 0 (default route).
NetIf* NetIfForDst(uint32_t dstIp)
{
    for (uint32_t i = 0; i < g_netIfCount; i++) {
        NetIf* nif = g_netIfs[i];
        if (!nif || !nif->ipAddr || !nif->netmask) continue;
        if ((dstIp & nif->netmask) == (nif->ipAddr & nif->netmask))
            return nif;
    }
    return g_netIf;
}

static bool g_netEarlyBootPolling = true;
bool NetEarlyBootPolling() { return __atomic_load_n(&g_netEarlyBootPolling, __ATOMIC_ACQUIRE); }

void NetStartPollThread()
{
    // Called on the BSP after the synchronous DHCP/ARP boot phase returns.
    __atomic_store_n(&g_netEarlyBootPolling, false, __ATOMIC_RELEASE);
    // Callers start the thread without an interface only when a later
    // (hotplugged) NIC is expected; the loop handles an empty table.
    if (g_netPollThread) return;
    uint32_t notStarted=0;
    if(g_irqTryLockProbe && __atomic_compare_exchange_n(&g_irqTryLockProbeState,&notStarted,3u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
        Process* test=KernelThreadCreate("irq_try_test",[](void*){
            const auto result=DebugIrqTryLockProbe();
            __atomic_store_n(&g_irqTryLockProbePassed,result,__ATOMIC_RELAXED);
            __atomic_store_n(&g_irqTryLockProbeState,1u,__ATOMIC_RELEASE);
        },nullptr,2);
        if(test)SchedulerAddProcess(test);
        else __atomic_store_n(&g_irqTryLockProbeState,2u,__ATOMIC_RELEASE);
    }

    // Spawn a background thread to continuously drain the NIC receive ring.
    // This is needed because SockRecv/Connect block via SchedulerBlock rather
    // than busy-polling; without this thread no one would call nif->poll() and
    // incoming packets would never be delivered post-scheduler-init.
    //
    // Priority 2 (NORMAL) so it doesn't preempt user processes. The 1ms sleep
    // between drain bursts is enough for good TCP throughput while keeping the
    // scheduler lock free for timer/IRQ handlers (mouse, profiler wakeups etc.).
    //
    // DO NOT use SchedulerYield() here — it spins at high frequency, contends
    // g_readyLock constantly, and delays LAPIC timer handlers that need the
    // lock to check wakeupTick. Use SchedulerBlock with a short timeout instead.
    //
    // IMPORTANT: must be called AFTER SchedulerInit(), not from NetRegisterIf,
    // because SchedulerAddProcess requires the MLFQ to be initialised.
    Process* pollThread = KernelThreadCreate("net_poll", [](void* /*arg*/) {
        while (true) {
            __atomic_add_fetch(&g_netPollCycles, 1, __ATOMIC_RELAXED);
            uint32_t n = NetIfCount();
            for (int burst = 0; burst < 16; burst++) {
                for (uint32_t i = 0; i < n; i++) {
                    NetIf* nif = NetIfAt(i);
                    if (nif && nif->poll) nif->poll(nif);
                }
            }
            // BRO-163: periodic TCP maintenance (delayed-ACK flush, window
            // keepalive, stats roll-up) runs here, on the poll thread, exactly
            // once per ~5ms wake. It used to be piggybacked on the segment-send
            // primitive (TcpSendSegmentAtSeq), but TcpStatsMaybeFlush itself
            // sends ACKs, so send -> flush -> send -> flush recursed once per
            // socket needing service and overflowed the kernel stack under
            // many parallel connections (speedtest-go). Driving it from the
            // poll loop decouples maintenance from the send path entirely.
            TcpStatsMaybeFlush();
            ArpService();
            Process* self = ProcessCurrent();
            if (self) {
                // Wake every ~5ms for responsive networking. TLS page loads
                // require 10+ round trips; at 50ms poll interval each RT
                // added ~25ms average latency. 5ms keeps RT latency under
                // 3ms average while not starving other threads.
                // 27 Nov (desktop i219, polled): while frames arrive, wake every
                // 1 ms so a burst cannot overrun the NIC's RX ring between polls;
                // back to 5 ms after 20 ms without RX.
                uint64_t rx = 0;
                for (uint32_t i = 0; i < n; i++) if (NetIf* nif = NetIfAt(i)) rx += nif->rxPackets;
                const uint64_t tick = ApicTickCount();
                if (rx != g_netPollLastRx) { g_netPollLastRx = rx; g_netPollActiveUntil = tick + 20; ++g_netPollFastWakes; }
                const uint32_t msi = __atomic_load_n(&g_netPollMsiMask, __ATOMIC_ACQUIRE);
                bool irqDriven = n && (msi & ((1u << n) - 1)) == (1u << n) - 1;
                for (uint32_t i = 0; irqDriven && i < n; ++i)
                    irqDriven = __atomic_load_n(&g_netPollMsiWakes[i], __ATOMIC_RELAXED) != 0;
                // Continue servicing TCP and keep a periodic RX safety net.
                // A mixed system with a polled or USB NIC retains its old cadence.
                self->wakeupTick = tick + (irqDriven ? 20 : (tick < g_netPollActiveUntil ? 1 : 5));
                SchedulerBlock(self);
            }
        }
    }, nullptr, 1 /* above user threads (27 Nov): a polled NIC drops frames when net_poll is held off */);
    if (pollThread) {
        __atomic_store_n(&g_netPollThread, pollThread, __ATOMIC_RELEASE);
        SchedulerAddProcess(pollThread);
        SerialPrintf("net: net_poll thread started (pid=%u)\n", pollThread->pid);
    }
}

void NetWakePollThread()
{
    // Called from NIC RX IRQ handlers. SchedulerUnblock is ISR-safe and
    // correctly handles the case where the poll thread is mid-flight between
    // draining and SchedulerBlock (it sets pendingWakeup so the imminent block
    // returns immediately). If the thread isn't blocked yet, the 5ms timed
    // wakeup in the poll loop bounds worst-case latency.
    if (Process* thread = __atomic_load_n(&g_netPollThread, __ATOMIC_ACQUIRE))
        SchedulerUnblock(thread);
}

void NetSetMsiPolling(NetIf* interface, bool enabled)
{
    for (uint32_t i = 0, n = NetIfCount(); i < n; ++i) {
        if (NetIfAt(i) != interface) continue;
        if (enabled) {
            __atomic_store_n(&g_netPollMsiWakes[i], 0, __ATOMIC_RELAXED);
            __atomic_fetch_or(&g_netPollMsiMask, 1u << i, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_and(&g_netPollMsiMask, ~(1u << i), __ATOMIC_RELEASE);
        }
        return;
    }
}

void NetWakeMsiPollThread(NetIf* interface)
{
    for (uint32_t i = 0, n = NetIfCount(); i < n; ++i) {
        if (NetIfAt(i) != interface) continue;
        __atomic_add_fetch(&g_netPollMsiWakes[i], 1, __ATOMIC_RELAXED);
        NetWakePollThread();
        return;
    }
}

NetIf* NetGetIf()
{
    return g_netIf;
}

uint32_t NetPrimaryDns()
{
    const uint64_t flags = IrqSpinLockAcquire(&g_interfaceViewLock);
    const uint32_t dns = g_netIf ? g_netIf->dns : 0;
    IrqSpinLockRelease(&g_interfaceViewLock, flags);
    return dns;
}

// ---------------------------------------------------------------------------
// DHCP boot-time address acquisition
// ---------------------------------------------------------------------------

// DHCP message types
static constexpr uint8_t DHCP_DISCOVER = 1;
static constexpr uint8_t DHCP_OFFER    = 2;
static constexpr uint8_t DHCP_REQUEST  = 3;
static constexpr uint8_t DHCP_ACK      = 5;

struct __attribute__((packed)) DhcpPacket {
    uint8_t  op;          // 1 = request, 2 = reply
    uint8_t  htype;       // 1 = Ethernet
    uint8_t  hlen;        // 6
    uint8_t  hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint32_t ciaddr;
    uint32_t yiaddr;      // "your" IP address
    uint32_t siaddr;      // server IP
    uint32_t giaddr;
    uint8_t  chaddr[16];  // client hardware address
    uint8_t  sname[64];
    uint8_t  file[128];
    uint32_t magic;       // 0x63825363
    uint8_t  options[312]; // variable-length options
};

static constexpr uint32_t DHCP_MAGIC = 0x63538263; // little-endian of 0x63825363
static constexpr uint32_t DHCP_FIXED_BYTES = __builtin_offsetof(DhcpPacket, options);
static constexpr uint16_t DHCP_SERVER_PORT = 67;
static constexpr uint16_t DHCP_CLIENT_PORT = 68;

// One DHCP client per registered interface. The transaction id identifies
// the interface (base + index), so broadcast replies need no receiving NIC.
static constexpr uint32_t DHCP_XID_BASE = 0x42524F4B; // "BROK"
struct DhcpClient {
    volatile uint8_t state;   // 0=idle, 1=discovering, 2=requesting, 3=bound
    volatile bool done;
    uint32_t attempts;        // DISCOVERs sent since the last bound state
    uint64_t nextTick;        // background service: next retry deadline
};
static DhcpClient g_dhcp[NET_MAX_IFS];
static bool NetDhcpBound(uint32_t index){return index<NET_MAX_IFS && __atomic_load_n(&g_dhcp[index].done,__ATOMIC_ACQUIRE);}

static int NetIfIndexOf(const NetIf* nif)
{
    for (uint32_t i = 0; i < NET_MAX_IFS; ++i)
        if (nif && g_netIfs[i] == nif) return static_cast<int>(i);
    return -1;
}

static void DhcpSend(NetIf* nif, uint32_t index, uint8_t msgType, uint32_t serverIp, uint32_t requestedIp)
{
    if (!nif || index >= NET_MAX_IFS) return;

    // Build DHCP over UDP over IP over Ethernet
    alignas(16) uint8_t frame[ETH_FRAME_MAX];
    memset(frame, 0, sizeof(frame));

    auto* eth = reinterpret_cast<EthHeader*>(frame);
    memset(eth->dst.b, 0xFF, 6); // broadcast
    eth->src = nif->mac;
    eth->etherType = htons(ETH_TYPE_IPV4);

    auto* ip = reinterpret_cast<Ipv4Header*>(frame + sizeof(EthHeader));
    uint32_t dhcpLen = sizeof(DhcpPacket);
    uint32_t udpLen  = sizeof(UdpHeader) + dhcpLen;
    uint32_t ipLen   = sizeof(Ipv4Header) + udpLen;

    ip->verIhl    = 0x45;
    ip->totalLen  = htons(static_cast<uint16_t>(ipLen));
    ip->id        = htons(__atomic_fetch_add(&g_ipId, 1, __ATOMIC_RELAXED));
    ip->flagsFrag = htons(0x4000);
    ip->ttl       = 64;
    ip->protocol  = IP_PROTO_UDP;
    ip->srcIp     = 0; // 0.0.0.0
    ip->dstIp     = 0xFFFFFFFF; // 255.255.255.255
    ip->checksum  = 0;
    ip->checksum  = InetChecksum(ip, sizeof(Ipv4Header));

    auto* udp = reinterpret_cast<UdpHeader*>(frame + sizeof(EthHeader) + sizeof(Ipv4Header));
    udp->srcPort  = htons(DHCP_CLIENT_PORT);
    udp->dstPort  = htons(DHCP_SERVER_PORT);
    udp->length   = htons(static_cast<uint16_t>(udpLen));
    udp->checksum = 0;

    auto* dhcp = reinterpret_cast<DhcpPacket*>(frame + sizeof(EthHeader) + sizeof(Ipv4Header) + sizeof(UdpHeader));
    dhcp->op    = 1; // BOOTREQUEST
    dhcp->htype = 1;
    dhcp->hlen  = 6;
    dhcp->xid   = DHCP_XID_BASE + index;
    dhcp->flags = htons(0x8000); // broadcast flag
    memcpy(dhcp->chaddr, nif->mac.b, 6);
    dhcp->magic = DHCP_MAGIC;

    // Options
    uint8_t* opt = dhcp->options;
    // Option 53: DHCP Message Type
    *opt++ = 53; *opt++ = 1; *opt++ = msgType;

    if (msgType == DHCP_REQUEST) {
        // Option 50: Requested IP
        *opt++ = 50; *opt++ = 4;
        memcpy(opt, &requestedIp, 4); opt += 4;
        // Option 54: Server Identifier
        *opt++ = 54; *opt++ = 4;
        memcpy(opt, &serverIp, 4); opt += 4;
    }

    // Option 55: Parameter Request List
    *opt++ = 55; *opt++ = 3;
    *opt++ = 1;   // Subnet Mask
    *opt++ = 3;   // Router
    *opt++ = 6;   // DNS

    // End
    *opt++ = 255;

    uint32_t frameLen = sizeof(EthHeader) + ipLen;
    nif->transmit(nif, frame, frameLen);
}

static bool DhcpAcquiring()
{
    for (uint32_t i = 0; i < NET_MAX_IFS; ++i)
        if (g_dhcp[i].state == 1 || g_dhcp[i].state == 2) return true;
    return false;
}

static const DhcpPacket* DhcpReplyHeader(const uint8_t* data, uint32_t len)
{
    if (len < DHCP_FIXED_BYTES) return nullptr;
    const auto* dhcp = reinterpret_cast<const DhcpPacket*>(data);
    return dhcp->op == 2 && dhcp->xid - DHCP_XID_BASE < NET_MAX_IFS && dhcp->magic == DHCP_MAGIC
        ? dhcp : nullptr;
}

static void HandleDhcpReply(const DhcpPacket& reply, uint32_t len)
{
    const auto* dhcp = &reply;
    const auto* data = reinterpret_cast<const uint8_t*>(dhcp);
    const uint32_t index = dhcp->xid - DHCP_XID_BASE;
    if (index >= NET_MAX_IFS) return;
    NetIf* nif = NetIfAt(index);
    auto& client = g_dhcp[index];
    if (!nif || memcmp(dhcp->chaddr, nif->mac.b, sizeof(nif->mac.b))) return;
    // Parse options
    uint8_t msgType = 0;
    uint32_t subnetMask = 0;
    uint32_t router = 0;
    uint32_t dns = 0;
    uint32_t serverIp = 0;

    const uint8_t* opt = dhcp->options;
    const uint8_t* end = data + len;
    while (opt < end && *opt != 255) {
        uint8_t code = *opt++;
        if (code == 0) continue; // padding
        if (opt >= end) break;
        uint8_t olen = *opt++;
        if (opt + olen > end) break;

        switch (code) {
        case 53: if (olen >= 1) msgType = opt[0]; break;
        case 1:  if (olen >= 4) memcpy(&subnetMask, opt, 4); break;
        case 3:  if (olen >= 4) memcpy(&router, opt, 4); break;
        case 6:  if (olen >= 4) memcpy(&dns, opt, 4); break;
        case 54: if (olen >= 4) memcpy(&serverIp, opt, 4); break;
        }
        opt += olen;
    }

    if (msgType == DHCP_OFFER && client.state == 1) {
        SerialPrintf("net: DHCP offer if%u: %d.%d.%d.%d\n", index,
                     dhcp->yiaddr & 0xFF, (dhcp->yiaddr >> 8) & 0xFF,
                     (dhcp->yiaddr >> 16) & 0xFF, (dhcp->yiaddr >> 24) & 0xFF);
        client.state = 2;
        DhcpSend(nif, index, DHCP_REQUEST, serverIp, dhcp->yiaddr);
    } else if (msgType == DHCP_ACK && client.state == 2) {
        const uint64_t viewFlags=IrqSpinLockAcquire(&g_interfaceViewLock);
        nif->ipAddr  = dhcp->yiaddr;
        nif->netmask = subnetMask;
        nif->gateway = router;
        nif->dns     = dns;
        NetInterfaceChangedLocked();
        IrqSpinLockRelease(&g_interfaceViewLock,viewFlags);

        SerialPrintf("net: DHCP ACK if%u — IP %d.%d.%d.%d mask %d.%d.%d.%d gw %d.%d.%d.%d\n", index,
                     nif->ipAddr & 0xFF, (nif->ipAddr >> 8) & 0xFF,
                     (nif->ipAddr >> 16) & 0xFF, (nif->ipAddr >> 24) & 0xFF,
                     subnetMask & 0xFF, (subnetMask >> 8) & 0xFF,
                     (subnetMask >> 16) & 0xFF, (subnetMask >> 24) & 0xFF,
                     router & 0xFF, (router >> 8) & 0xFF,
                     (router >> 16) & 0xFF, (router >> 24) & 0xFF);

        KPrintf("net: IP %d.%d.%d.%d (DHCP)\n",
                nif->ipAddr & 0xFF, (nif->ipAddr >> 8) & 0xFF,
                (nif->ipAddr >> 16) & 0xFF, (nif->ipAddr >> 24) & 0xFF);

        client.state = 3;
        client.done = true;
    }
}

static void HandleDhcpAcquisitionUnicast(NetIf* receiving, const Ipv4Header& ip,
                                         const uint8_t* payload, uint32_t payloadLen)
{
    // Only an unconfigured interface receiving a physical BOOTP response for
    // its own transaction may claim an otherwise unassigned destination.
    const uint32_t destination = ntohl(ip.dstIp);
    const int index = NetIfIndexOf(receiving);
    if (index < 0 || receiving->ipAddr || !(g_dhcp[index].state == 1 || g_dhcp[index].state == 2) ||
        !destination || (destination >> 28) >= 0xe || (ntohs(ip.flagsFrag) & 0x3fff) ||
        payloadLen < sizeof(UdpHeader)) return;
    const auto* udp = reinterpret_cast<const UdpHeader*>(payload);
    const uint32_t bytes = ntohs(udp->length);
    if (udp->srcPort != htons(DHCP_SERVER_PORT) || udp->dstPort != htons(DHCP_CLIENT_PORT) ||
        bytes < sizeof(UdpHeader) || bytes > payloadLen) return;

    const auto* reply = DhcpReplyHeader(payload + sizeof(UdpHeader),bytes - sizeof(UdpHeader));
    if (!reply || reply->xid != DHCP_XID_BASE + static_cast<uint32_t>(index) ||
        reply->htype != 1 || reply->hlen != sizeof(receiving->mac.b) ||
        memcmp(reply->chaddr,receiving->mac.b,sizeof(receiving->mac.b)) ||
        reply->yiaddr != ip.dstIp) return;
    HandleDhcpReply(*reply,bytes - sizeof(UdpHeader));
}

bool DhcpIfState(uint32_t index, uint8_t* state, uint32_t* attempts)
{
    if (index >= NET_MAX_IFS || !NetIfAt(index)) return false;
    if (state) *state = g_dhcp[index].state;
    if (attempts) *attempts = g_dhcp[index].attempts;
    return true;
}

bool DhcpService()
{
    // Background client: every unaddressed interface keeps retrying with
    // exponential backoff (2 s doubling to a 30 s cap) and never gives up.
    bool changed = false;
    const uint64_t now = ApicTickCount();
    const uint32_t count = NetIfCount();
    for (uint32_t i = 0; i < count && i < NET_MAX_IFS; ++i) {
        NetIf* nif = NetIfAt(i);
        auto& client = g_dhcp[i];
        if (!nif) continue;
        if (nif->ipAddr) {
            if (client.state != 3) { client.state = 3; changed = true; }
            continue;
        }
        if (client.state == 3) { client.state = 0; client.attempts = 0; changed = true; }
        if (client.state != 0 && now < client.nextTick) continue;
        const uint32_t shift = client.attempts < 4 ? client.attempts : 4;
        uint64_t backoff = 2000ull << shift;
        if (backoff > 30000) backoff = 30000;
        client.done = false;
        client.state = 1;
        ++client.attempts;
        client.nextTick = now + backoff;
        if (client.attempts <= 3 || (client.attempts % 10) == 0)
            KPrintf("net: DHCP if%u discover attempt %u (retry in %lu s)\n", i, client.attempts,
                    static_cast<unsigned long>(backoff / 1000));
        else
            SerialPrintf("net: DHCP if%u discover attempt %u\n", i, client.attempts);
        DhcpSend(nif, i, DHCP_DISCOVER, 0, 0);
        changed = true;
    }
    return changed;
}

// ---- Static interface config via /boot/BROOK.CFG -------------------------
//
// Keys parsed (ASCII, one "KEY=value" per line, '#' comments):
//   NET0_MODE    — "static" or "dhcp" (default dhcp)
//   NET0_IP      — dotted-quad
//   NET0_NETMASK — dotted-quad (default 255.255.255.0)
//   NET0_GATEWAY — dotted-quad (optional)
//   NET0_DNS     — dotted-quad (optional)

static bool ParseDottedQuad(const char* s, uint32_t len, uint32_t* out)
{
    uint32_t ip = 0;
    uint32_t octet = 0;
    uint32_t octetCount = 0;
    bool haveDigit = false;
    for (uint32_t i = 0; i <= len; i++) {
        char c = (i < len) ? s[i] : '.';
        if (c >= '0' && c <= '9') {
            octet = octet * 10 + (uint32_t)(c - '0');
            if (octet > 255) return false;
            haveDigit = true;
        } else if (c == '.') {
            if (!haveDigit) return false;
            ip |= (octet & 0xFF) << (8 * octetCount);
            octetCount++;
            octet = 0;
            haveDigit = false;
            if (octetCount == 4) {
                if (i != len) return false;
                *out = ip;
                return true;
            }
        } else {
            return false;
        }
    }
    return false;
}

static bool LineKeyIs(const char* line, uint32_t keyLen,
                      const char* key, uint32_t wantLen)
{
    if (keyLen != wantLen) return false;
    for (uint32_t i = 0; i < wantLen; i++) {
        if (line[i] != key[i]) return false;
    }
    return true;
}

bool NetApplyStaticConfig(NetIf* nif)
{
    if (!nif) return false;

    Vnode* cfg = VfsOpen("/boot/BROOK.CFG");
    if (!cfg) return false;

    char buf[1024] = {};
    uint64_t off = 0;
    int n = VfsRead(cfg, buf, sizeof(buf) - 1, &off);
    VfsClose(cfg);
    if (n <= 0) return false;

    bool isStatic = false;
    uint32_t ip = 0, mask = 0x00FFFFFF, gw = 0, dns = 0;  // mask default /24
    bool haveIp = false;

    uint32_t pos = 0;
    while (pos < (uint32_t)n) {
        uint32_t lineStart = pos;
        while (pos < (uint32_t)n && buf[pos] != '\n' && buf[pos] != '\r') pos++;
        uint32_t lineEnd = pos;
        while (pos < (uint32_t)n && (buf[pos] == '\n' || buf[pos] == '\r')) pos++;

        while (lineStart < lineEnd && (buf[lineStart] == ' ' || buf[lineStart] == '\t'))
            lineStart++;
        if (lineStart >= lineEnd) continue;
        if (buf[lineStart] == '#') continue;

        uint32_t eq = lineStart;
        while (eq < lineEnd && buf[eq] != '=') eq++;
        if (eq >= lineEnd) continue;

        const char* key = &buf[lineStart];
        uint32_t keyLen = eq - lineStart;
        const char* val = &buf[eq + 1];
        uint32_t valLen = lineEnd - (eq + 1);

        while (valLen > 0 && (val[0] == ' ' || val[0] == '\t')) { val++; valLen--; }
        while (valLen > 0 && (val[valLen - 1] == ' ' || val[valLen - 1] == '\t'
                              || val[valLen - 1] == '\r')) { valLen--; }

        if (LineKeyIs(key, keyLen, "NET0_MODE", 9)) {
            if (valLen == 6 && val[0] == 's' && val[1] == 't' && val[2] == 'a'
                            && val[3] == 't' && val[4] == 'i' && val[5] == 'c') {
                isStatic = true;
            }
        } else if (LineKeyIs(key, keyLen, "NET0_IP", 7)) {
            uint32_t v;
            if (ParseDottedQuad(val, valLen, &v)) { ip = v; haveIp = true; }
        } else if (LineKeyIs(key, keyLen, "NET0_NETMASK", 12)) {
            uint32_t v;
            if (ParseDottedQuad(val, valLen, &v)) mask = v;
        } else if (LineKeyIs(key, keyLen, "NET0_GATEWAY", 12)) {
            uint32_t v;
            if (ParseDottedQuad(val, valLen, &v)) gw = v;
        } else if (LineKeyIs(key, keyLen, "NET0_DNS", 8)) {
            uint32_t v;
            if (ParseDottedQuad(val, valLen, &v)) dns = v;
        }
    }

    if (!isStatic || !haveIp) return false;

    const uint64_t viewFlags=IrqSpinLockAcquire(&g_interfaceViewLock);
    nif->ipAddr  = ip;
    nif->netmask = mask;
    nif->gateway = gw;
    nif->dns     = dns;
    NetInterfaceChangedLocked();
    IrqSpinLockRelease(&g_interfaceViewLock,viewFlags);

    SerialPrintf("net: static config %u.%u.%u.%u/%u.%u.%u.%u gw=%u.%u.%u.%u dns=%u.%u.%u.%u\n",
        ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF,
        mask & 0xFF, (mask >> 8) & 0xFF, (mask >> 16) & 0xFF, (mask >> 24) & 0xFF,
        gw & 0xFF, (gw >> 8) & 0xFF, (gw >> 16) & 0xFF, (gw >> 24) & 0xFF,
        dns & 0xFF, (dns >> 8) & 0xFF, (dns >> 16) & 0xFF, (dns >> 24) & 0xFF);
    return true;
}

bool DhcpDiscover(NetIf* nif)
{
    const int found = NetIfIndexOf(nif);
    if (found < 0) return false;
    const uint32_t index = static_cast<uint32_t>(found);
    auto& client = g_dhcp[index];
    client.state = 1;
    client.done = false;

    for (int attempt = 0; attempt < 5; attempt++) {
        SerialPrintf("net: DHCP discover (attempt %d)\n", attempt + 1);
        ++client.attempts;
        DhcpSend(nif, index, DHCP_DISCOVER, 0, 0);

        // A loop count is not elapsed time. USB adapters may still be bringing
        // up the PHY; fast CPUs previously exhausted all retries in <1 second.
        const auto started=ApicTickCount();
        while (ApicTickCount()-started<2000) {
            // Poll the NIC for received packets (IRQ may not work during early boot)
            if (nif->poll) nif->poll(nif);
            __asm__ volatile("pause");
            if (client.done) return true;
        }
        // A REQUEST that went unanswered restarts discovery next attempt.
        if (client.state == 2) client.state = 1;
    }

    client.state = 0;
    SerialPuts("net: DHCP failed\n");
    return false;
}

// Override: check if incoming UDP is DHCP before delivering to sockets
static bool IsDhcpReply(uint16_t dstPort, const void* data, uint32_t len)
{
    if (dstPort == DHCP_CLIENT_PORT && DhcpAcquiring()) {
        if (const auto* reply = DhcpReplyHeader(static_cast<const uint8_t*>(data),len))
            HandleDhcpReply(*reply,len);
        return true;
    }
    return false;
}

// Patched UDP handler that checks DHCP first
static void HandleUdpWithDhcp(const Ipv4Header* ip,
                               const uint8_t* payload, uint32_t payloadLen,uint64_t scope)
{
    if (payloadLen < sizeof(UdpHeader)) return;

    auto* udp = reinterpret_cast<const UdpHeader*>(payload);
    uint16_t srcPort = ntohs(udp->srcPort);
    uint16_t dstPort = ntohs(udp->dstPort);
    uint16_t udpLen  = ntohs(udp->length);

    if (udpLen < sizeof(UdpHeader) || udpLen > payloadLen) return;

    const uint8_t* data = payload + sizeof(UdpHeader);
    uint32_t dataLen = udpLen - sizeof(UdpHeader);

    // Check DHCP first, then DNS
    if (!scope && IsDhcpReply(dstPort, data, dataLen))
        return;
    if (!scope && IsDnsReply(dstPort, data, dataLen))
        return;

    SockDeliverUdp(ip->srcIp,srcPort,ip->dstIp,dstPort,data,dataLen,scope);
}

// ---------------------------------------------------------------------------
// Socket layer
// ---------------------------------------------------------------------------

// DNS resolver
// ---------------------------------------------------------------------------

static constexpr uint16_t DNS_PORT = 53;
static constexpr uint16_t DNS_LOCAL_PORT = 10053;

// DNS header (RFC 1035)
struct __attribute__((packed)) DnsHeader {
    uint16_t id;
    uint16_t flags;
    uint16_t qdCount;
    uint16_t anCount;
    uint16_t nsCount;
    uint16_t arCount;
};

// DNS cache entry
struct DnsCacheEntry {
    char     name[128];
    uint32_t ip;       // big-endian
    uint32_t ttl;      // remaining TTL (not yet decremented)
};

static constexpr int DNS_CACHE_SIZE = 32;
static DnsCacheEntry g_dnsCache[DNS_CACHE_SIZE];
static int g_dnsCacheCount = 0;

// Pending DNS query state
static volatile bool g_dnsGotReply = false;
static volatile uint32_t g_dnsResolvedIp = 0;
static volatile uint16_t g_dnsQueryId = 0;
static Process* g_dnsWaiter = nullptr;

static int NetStrLen(const char* s)
{
    int n = 0;
    while (s[n]) n++;
    return n;
}

static bool NetStrEq(const char* a, const char* b)
{
    while (*a && *b) {
        if (*a != *b) return false;
        a++; b++;
    }
    return *a == *b;
}

// Encode a hostname in DNS wire format: "www.example.com" → 3www7example3com0
static int DnsEncodeName(uint8_t* buf, int maxLen, const char* name)
{
    int pos = 0;
    const char* p = name;

    while (*p) {
        const char* dot = p;
        while (*dot && *dot != '.') dot++;
        int labelLen = dot - p;
        if (labelLen == 0 || labelLen > 63) return -1;
        if (pos + 1 + labelLen >= maxLen) return -1;

        buf[pos++] = static_cast<uint8_t>(labelLen);
        for (int i = 0; i < labelLen; i++)
            buf[pos++] = static_cast<uint8_t>(p[i]);

        p = *dot ? dot + 1 : dot;
    }

    if (pos >= maxLen) return -1;
    buf[pos++] = 0; // root label
    return pos;
}

// Skip a DNS name (handles compression pointers)
static const uint8_t* DnsSkipName(const uint8_t* p, const uint8_t* end)
{
    while (p < end) {
        uint8_t len = *p;
        if (len == 0) return p + 1;
        if ((len & 0xC0) == 0xC0) return (p + 2 <= end) ? p + 2 : nullptr;
        if (p + 1 + len > end) return nullptr;
        p += 1 + len;
    }
    return nullptr;
}

// Parse a DNS response and extract the first A record
static uint32_t DnsParseResponse(const uint8_t* data, uint32_t len, uint16_t expectedId)
{
    if (len < sizeof(DnsHeader)) return 0;

    auto* hdr = reinterpret_cast<const DnsHeader*>(data);
    if (ntohs(hdr->id) != expectedId) return 0;

    uint16_t flags = ntohs(hdr->flags);
    if (!(flags & 0x8000)) return 0; // not a response
    if ((flags & 0x000F) != 0) return 0; // RCODE != 0 (error)

    uint16_t qdCount = ntohs(hdr->qdCount);
    uint16_t anCount = ntohs(hdr->anCount);

    const uint8_t* p = data + sizeof(DnsHeader);
    const uint8_t* end = data + len;

    // Skip question section
    for (uint16_t i = 0; i < qdCount && p < end; i++) {
        p = DnsSkipName(p, end);
        if (!p || p + 4 > end) return 0;
        p += 4; // QTYPE + QCLASS
    }

    // Parse answer section — find first A record
    for (uint16_t i = 0; i < anCount && p < end; i++) {
        p = DnsSkipName(p, end);
        if (!p || p + 10 > end) return 0;

        uint16_t rtype  = (p[0] << 8) | p[1];
        // uint16_t rclass = (p[2] << 8) | p[3];
        // uint32_t ttl = (p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
        uint16_t rdlen  = (p[8] << 8) | p[9];
        p += 10;

        if (p + rdlen > end) return 0;

        if (rtype == 1 && rdlen == 4) { // A record
            uint32_t ip;
            memcpy(&ip, p, 4);
            return ip; // big-endian
        }

        p += rdlen;
    }

    return 0;
}

// Handle incoming DNS response (called from UDP path)
static bool IsDnsReply(uint16_t dstPort, const void* data, uint32_t len)
{
    if (dstPort != DNS_LOCAL_PORT || !g_dnsQueryId) return false;

    uint32_t ip = DnsParseResponse(static_cast<const uint8_t*>(data), len, g_dnsQueryId);
    if (ip) {
        g_dnsResolvedIp = ip;
        g_dnsGotReply = true;
        Process* waiter = g_dnsWaiter;
        if (waiter) {
            g_dnsWaiter = nullptr;
            __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
            SchedulerUnblock(waiter);
        }
    }
    return true;
}

uint32_t DnsCacheLookup(const char* hostname)
{
    for (int i = 0; i < g_dnsCacheCount; i++) {
        if (NetStrEq(g_dnsCache[i].name, hostname))
            return g_dnsCache[i].ip;
    }
    return 0;
}

static void DnsCacheInsert(const char* hostname, uint32_t ip)
{
    // Check if already cached
    for (int i = 0; i < g_dnsCacheCount; i++) {
        if (NetStrEq(g_dnsCache[i].name, hostname)) {
            g_dnsCache[i].ip = ip;
            return;
        }
    }

    // Insert new entry (overwrite oldest if full)
    int idx = g_dnsCacheCount < DNS_CACHE_SIZE ? g_dnsCacheCount++ : 0;
    int nameLen = NetStrLen(hostname);
    if (nameLen >= 127) nameLen = 127;
    memcpy(g_dnsCache[idx].name, hostname, nameLen);
    g_dnsCache[idx].name[nameLen] = 0;
    g_dnsCache[idx].ip = ip;
}

uint32_t DnsResolve(const char* hostname)
{
    if (!g_netIf || !g_netIf->dns) return 0;

    // Check cache first
    uint32_t cached = DnsCacheLookup(hostname);
    if (cached) return cached;

    // Check if hostname is already a dotted-decimal IP
    // (simple check: starts with digit)

    // Build DNS query
    uint8_t pkt[512];
    memset(pkt, 0, sizeof(pkt));

    static uint16_t s_dnsId = 1;
    uint16_t qid = s_dnsId++;

    auto* hdr = reinterpret_cast<DnsHeader*>(pkt);
    hdr->id      = htons(qid);
    hdr->flags   = htons(0x0100); // RD=1 (recursion desired)
    hdr->qdCount = htons(1);

    int nameLen = DnsEncodeName(pkt + sizeof(DnsHeader),
                                 sizeof(pkt) - sizeof(DnsHeader) - 4,
                                 hostname);
    if (nameLen < 0) return 0;

    uint8_t* qEnd = pkt + sizeof(DnsHeader) + nameLen;
    // QTYPE = A (1), QCLASS = IN (1)
    qEnd[0] = 0; qEnd[1] = 1; // A
    qEnd[2] = 0; qEnd[3] = 1; // IN
    uint32_t pktLen = sizeof(DnsHeader) + nameLen + 4;

    g_dnsGotReply = false;
    g_dnsResolvedIp = 0;
    g_dnsQueryId = qid;

    Process* self = SchedulerCurrentProcess();

    for (int attempt = 0; attempt < 3; attempt++) {
        SerialPrintf("net: DNS query '%s' (attempt %d)\n", hostname, attempt + 1);
        NetSendUdp(g_netIf->dns, DNS_LOCAL_PORT, DNS_PORT, pkt, pktLen);

        // Block until DNS reply arrives (500ms timeout per attempt)
        uint64_t deadline = ApicTickCount() + 500;
        while (!g_dnsGotReply && ApicTickCount() < deadline) {
            if (self) {
                g_dnsWaiter = self;
                self->wakeupTick = ApicTickCount() + 50; // check every 50ms
                SchedulerBlock(self);
            } else if (g_netIf->poll) {
                // Early-boot: no scheduler yet, fall back to polling
                g_netIf->poll(g_netIf);
            }
        }

        if (g_dnsGotReply) {
            uint32_t ip = g_dnsResolvedIp;
            g_dnsQueryId = 0;
            DnsCacheInsert(hostname, ip);

            SerialPrintf("net: DNS '%s' → %d.%d.%d.%d\n", hostname,
                         ip & 0xFF, (ip >> 8) & 0xFF,
                         (ip >> 16) & 0xFF, (ip >> 24) & 0xFF);
            return ip;
        }
    }

    SerialPrintf("net: DNS failed for '%s'\n", hostname);
    g_dnsQueryId = 0;
    return 0;
}

// ---------------------------------------------------------------------------

// Immutable identity reads are safe while the caller owns a socket reference.
// In particular proc FD inspection must not take a networking lock under its FD lock.
bool SockGetIdentity(int sockIdx, SocketIdentity* out)
{
    if (!out || sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    *out = g_sockets[sockIdx].identity;
    return out->inode != 0;
}

void SockSetAcceptedOwner(int sockIdx, uint32_t uid, uint32_t gid)
{
    uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    g_sockets[sockIdx].identity.uid = uid;
    g_sockets[sockIdx].identity.gid = gid;
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
}

// Include the TCP reassembly bitmap and both allocations during a resize.
static uint64_t SocketRxCharge(uint32_t capacity, bool stream)
{
    return capacity + (stream ? capacity / 8 : 0);
}
static void FreeSocketRx(SocketRxStorage storage, bool stream)
{
    if (storage.bitmap) kfree(storage.bitmap);
    if (storage.ring) kfree(storage.ring);
    __atomic_fetch_sub(&g_socketRxBytes, SocketRxCharge(storage.capacity, stream), __ATOMIC_RELAXED);
}
static SocketRxStorage AllocateSocketRx(uint32_t limit, bool stream)
{
    uint32_t capacity = 4096;
    while (capacity < limit) capacity *= 2;
    const uint64_t charge = SocketRxCharge(capacity, stream);
    uint64_t used = __atomic_load_n(&g_socketRxBytes, __ATOMIC_RELAXED);
    do {
        if (charge > SocketRxBudget - used) {
            __atomic_fetch_add(&g_socketRxDenied, 1, __ATOMIC_RELAXED);
            return {};
        }
    } while (!__atomic_compare_exchange_n(&g_socketRxBytes, &used, used + charge, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));

    SocketRxStorage storage{static_cast<uint8_t*>(kmalloc(capacity)), nullptr, capacity};
    if (storage.ring && stream) {
        storage.bitmap = static_cast<uint64_t*>(kmalloc(capacity / 8));
        if (storage.bitmap) memset(storage.bitmap, 0, capacity / 8);
    }
    if (!storage.ring || (stream && !storage.bitmap)) {
        FreeSocketRx(storage, stream);
        return {};
    }
    return storage;
}

static int SockCreateOwned(int domain, int type, int protocol, uint32_t pid,
                           uint32_t uid, uint32_t gid,uint64_t scope=0,uint32_t receiveLimit=Socket::RX_DEFAULT,
                           bool receiveLocked=false)
{
    if (domain != AF_INET) return -1;
    if (type != SOCK_DGRAM && type != SOCK_STREAM) return -1;
    for (uint32_t i = 0; i < MAX_SOCKETS; ++i) {
        uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        bool available = !g_sockReserved[i];
        if (available) g_sockReserved[i] = true;
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
        if (!available) continue;
        Socket& socket = g_sockets[i];
        ResetSocketPayload(socket);
        socket.domain = domain;
        socket.networkScope = scope;
        socket.type = type;
        socket.tcpPeerMss = 536;
        socket.protocol = protocol ? protocol : (type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
        socket.identity = {g_socketInodes.allocate(), uid, gid};
        socket.ownerPid = pid;
        const auto storage = socket.identity.inode ? AllocateSocketRx(receiveLimit, type == SOCK_STREAM)
                                                    : SocketRxStorage{};
        if (!storage.ring) {
            flags = IrqSpinLockAcquire(&g_socketRegistryLock);
            ResetSocketPayload(socket);
            g_sockReserved[i] = false;
            IrqSpinLockRelease(&g_socketRegistryLock, flags);
            return -1;
        }
        socket.rxBuf = storage.ring;
        socket.tcpOooMap = storage.bitmap;
        socket.rxCapacity = storage.capacity;
        socket.rxLimit = receiveLimit;
        socket.rxUserLimit = receiveLocked;
        socket.refCount = 1;
        flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        ++g_sockGeneration[i];
        if (!g_sockGeneration[i]) ++g_sockGeneration[i];
        g_sockClosing[i] = false;
        __atomic_store_n(&g_sockUsed[i], true, __ATOMIC_RELEASE);
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
        return static_cast<int>(i);
    }
    // Diagnostic: count sockets by state to identify leaks
    uint32_t nEstab = 0, nCloseWait = 0, nFinWait = 0, nSynSent = 0, nOther = 0;
    uint32_t nUdp = 0;
    for (uint32_t i = 0; i < MAX_SOCKETS; i++) {
        SocketBorrow borrow(i);
        if (!borrow) continue;
        if (g_sockets[i].type == SOCK_DGRAM) { nUdp++; continue; }
        switch (g_sockets[i].tcpState) {
        case TcpState::Established: nEstab++; break;
        case TcpState::CloseWait:   nCloseWait++; break;
        case TcpState::FinWait1:
        case TcpState::FinWait2:    nFinWait++; break;
        case TcpState::SynSent:     nSynSent++; break;
        default:                    nOther++; break;
        }
    }
    SerialPrintf("net: socket table full (MAX_SOCKETS=%u) — "
                 "ESTAB=%u CLOSE_WAIT=%u FIN_WAIT=%u SYN_SENT=%u UDP=%u other=%u\n",
                 MAX_SOCKETS, nEstab, nCloseWait, nFinWait, nSynSent, nUdp, nOther);

    // A peer FIN does not abandon the application's FD or unread bytes.
    // Never recover capacity by freeing live/refcounted CLOSE_WAIT sockets.
    return -1;

}

int SockCreate(int domain, int type, int protocol,uint64_t networkScope)
{
    Process* self = ProcessCurrent();
    const auto credentials = ProcessFileActorAcquire(self, nullptr);
    const uint32_t uid = credentials.uid, gid = credentials.gid;
    ProcessGroupsRelease(credentials.groups);
    return SockCreateOwned(domain, type, protocol, self ? self->tgid : 0,uid,gid,networkScope);
}

uint64_t SockNetworkScope(int sockIdx)
{
    SocketBorrow borrow(sockIdx);
    return borrow ? g_sockets[sockIdx].networkScope : 0;
}

int SockSetReuse(int sockIdx, SocketReuse option, bool enabled)
{
    SocketBorrow borrow(sockIdx);
    if (!borrow) return -9;
    const auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    auto& binding = g_bindings[sockIdx];
    const auto bit = static_cast<uint8_t>(option);
    if (enabled) {
        binding.options |= bit;
    } else {
        binding.options &= ~bit;
        binding.boundOptions &= ~bit;
    }
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return 0;
}

int SockGetReuse(int sockIdx, SocketReuse option)
{
    SocketBorrow borrow(sockIdx);
    if (!borrow) return -9;
    const auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    const bool enabled = BindingReuse(g_bindings[sockIdx].options, option);
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return enabled ? 1 : 0;
}

int SockBind(int sockIdx, const SockAddrIn* addr, SocketBindActor actor)
{
    SocketBorrow borrow(sockIdx);
    if (!borrow) return -9;
    if (addr->sin_family != AF_INET) return -97; // EAFNOSUPPORT
    auto& socket = g_sockets[sockIdx];
    if (BridgeBindDenied(socket,addr->sin_port,actor)) return -13;
    if (addr->sin_addr && !Ipv4IsLoopback(addr->sin_addr) &&
        (socket.networkScope || (!actor.initialRoot && !NetFindOwnInterface(addr->sin_addr))))
        return -99; // EADDRNOTAVAIL
    SpinLockAcquire(&socket.lock);
    const int result = socket.bound ? -22 : PublishPort(sockIdx, addr->sin_addr, addr->sin_port, actor);
    SpinLockRelease(&socket.lock);
    return result;
}

// A datagram that meets a full device transmit ring (-11) is retried for at
// most UDP_TX_BUSY_RETRY_MS, then dropped and reported as sent. That is what
// Linux does when its queue drops a datagram and the socket has no IP_RECVERR:
// datagram senders already expect loss. Returning an error instead made
// Chromium's QUIC writer treat EIO as fatal and close the connection, so every
// in-flight YouTube segment failed ("Something went wrong") on the Dell's
// eight-slot USB Ethernet ring.
static constexpr uint64_t UDP_TX_BUSY_RETRY_MS = 2;
static constexpr uint32_t UDP_TX_BUSY_RETRY_LIMIT = 64; // bound even if the tick stalls
static uint64_t g_udpTxBusyRetries, g_udpTxBusyDrops;

// Map internal transmit results to the errno a datagram sender expects.
static int UdpSendErrno(int result)
{
    switch (result) {
    case -1: return -101;  // ENETUNREACH: no interface, source or gateway
    case -2: return -113;  // EHOSTUNREACH: neighbour resolution failed
    case -3: return -90;   // EMSGSIZE: larger than one unfragmented frame
    case -5: return -100;  // ENETDOWN: the interface has failed
    default: return result; // already an errno (EPIPE, EADDRINUSE, ...)
    }
}

int SockSendTo(int sockIdx, const void* buf, uint32_t len,
               const SockAddrIn* dest)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -9; // EBADF
    if (!g_sockUsed[sockIdx]) return -9;

    Socket& s = g_sockets[sockIdx];

    uint32_t dstIp;
    uint16_t dstPort;

    SpinLockAcquire(&s.lock);
    if (s.txShutdown) { SpinLockRelease(&s.lock); return -32; } // EPIPE after SHUT_WR
    if (dest) {
        dstIp   = dest->sin_addr;
        dstPort = ntohs(dest->sin_port);
    } else if (s.connected) {
        dstIp   = s.remoteIp;
        dstPort = ntohs(s.remotePort);
    } else {
        SpinLockRelease(&s.lock);
        return -89; // EDESTADDRREQ: unconnected and no destination
    }

    const int bindError = s.bound ? 0 : PublishPort(sockIdx, 0, 0, {s.identity.uid, false});
    const uint32_t source = s.localIp;
    const uint16_t sourcePort = s.localPort;
    SpinLockRelease(&s.lock);
    if (bindError) return bindError;

    // Profile DNS sends (port 53)
    if (dstPort == 53) {
        SerialPrintf("[PROFILE] dns_query t=%lums -> %u.%u.%u.%u\n",
                     ApicTickCount(),
                     (ntohl(dstIp) >> 24) & 0xFF,
                     (ntohl(dstIp) >> 16) & 0xFF,
                     (ntohl(dstIp) >> 8) & 0xFF,
                     ntohl(dstIp) & 0xFF);
    }

    const uint64_t deadline = ApicTickCount() + UDP_TX_BUSY_RETRY_MS;
    int result = NetSendUdpFrom(source,dstIp,ntohs(sourcePort),dstPort,buf,len,s.networkScope);
    for (uint32_t attempt = 0; result == -11 && attempt < UDP_TX_BUSY_RETRY_LIMIT &&
                               ApicTickCount() < deadline; ++attempt) {
        __atomic_fetch_add(&g_udpTxBusyRetries, 1, __ATOMIC_RELAXED);
        SchedulerYield(); // no lock is held: the socket lock was released above
        result = NetSendUdpFrom(source,dstIp,ntohs(sourcePort),dstPort,buf,len,s.networkScope);
    }
    if (result == -11) {
        __atomic_fetch_add(&g_udpTxBusyDrops, 1, __ATOMIC_RELAXED);
        return 0;
    }
    return UdpSendErrno(result);
}

// Allocate outside the socket lock. A concurrent setter or reader can change
// the desired limit while allocation is in progress, so recheck before swap.
static int SetSocketRxLimit(Socket& s, uint32_t limit, bool user)
{
    const bool stream = s.type == SOCK_STREAM;
    SocketRxStorage staging{};
    for (;;) {
        SpinLockAcquire(&s.lock);
        if (!user && (s.rxUserLimit || s.rxLimit >= limit || s.tcpState != TcpState::Established)) {
            SpinLockRelease(&s.lock);
            FreeSocketRx(staging, stream);
            return 0;
        }
        if (limit <= s.rxCapacity || staging.capacity >= limit) {
            if (limit > s.rxCapacity) staging = InstallSocketRxLocked(s, staging);
            if (stream && limit > s.rxLimit && s.tcpState == TcpState::Established && !s.tcpUnackedSegs) {
                s.tcpUnackedSegs = 1;
                s.tcpLastDataTick = ApicTickCount();
            }
            s.rxLimit = limit;
            s.rxUserLimit |= user;
            if (!user) __atomic_fetch_add(&g_tcpRxGrowths, 1, __ATOMIC_RELAXED);
            SpinLockRelease(&s.lock);
            FreeSocketRx(staging, stream);
            return 0;
        }
        SpinLockRelease(&s.lock);

        staging = AllocateSocketRx(limit, stream);
        if (!staging.ring) return -105; // ENOBUFS
    }
}

int SockSetReceiveBuffer(int sockIdx, int32_t requested)
{
    if (sockIdx < 0) return -9;
    SocketBorrow borrow(static_cast<uint32_t>(sockIdx));
    if (!borrow) return -9;
    const uint32_t capped = static_cast<uint32_t>(requested) < Socket::RX_MAX / 2 ?
                            static_cast<uint32_t>(requested) : Socket::RX_MAX / 2;
    const uint32_t doubled = capped * 2;
    const uint32_t limit = doubled < Socket::RX_MIN ? Socket::RX_MIN : doubled;
    return SetSocketRxLimit(g_sockets[sockIdx], limit, true);
}

int SockGetReceiveBuffer(int sockIdx)
{
    if (sockIdx < 0) return -9;
    SocketBorrow borrow(static_cast<uint32_t>(sockIdx));
    if (!borrow) return -9;
    auto& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    const int limit = static_cast<int>(s.rxLimit);
    SpinLockRelease(&s.lock);
    return limit;
}

int SockRecvFrom(int sockIdx, void* buf, uint32_t len,
                 SockAddrIn* src, bool peek, uint32_t* fullLength)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;

    Socket& s = g_sockets[sockIdx];
    if (s.type != SOCK_DGRAM) return -95;

    // One-shot poll: give the NIC a chance to deliver any already-DMA'd
    // packets, but don't spin. Caller uses non-blocking semantics (returns
    // -EAGAIN below); the prior 100k-iteration pause-spin was burning ~6ms
    // per empty call and caused per-frame stalls (Q2 loopback polling).
    // Outside s.lock: delivery takes it.
    if (__atomic_load_n(&s.rxCount, __ATOMIC_ACQUIRE) == 0 && g_netIf && g_netIf->poll) {
        g_netIf->poll(g_netIf);
    }

    // The ring is shared with the delivery path, which appends under s.lock;
    // dequeue under the same lock. Without it (gen 441, YouTube over QUIC)
    // the two rxCount updates raced, a lost update made the reader parse
    // payload bytes as a datagram length, and the byte-wise skip loop ran for
    // seconds in ring 0 on CPU 0, starving the GPU submission worker.
    SpinLockAcquire(&s.lock);
    const uint32_t count = s.rxCount;
    if (count == 0) { SpinLockRelease(&s.lock); return -11; } // EAGAIN

    // Datagram layout: [len:4][srcIp:4][srcPort:2][data:len].
    uint8_t header[10];
    if (count < sizeof(header)) {
        s.rxHead = s.rxTail = 0; s.rxCount = 0;
        SpinLockRelease(&s.lock);
        NetCount(g_netCounters.udpRxCorrupt);
        return -11;
    }
    SockRingRead(s, s.rxTail, header, sizeof(header));
    const uint32_t dgLen = uint32_t(header[0]) | uint32_t(header[1]) << 8 |
                           uint32_t(header[2]) << 16 | uint32_t(header[3]) << 24;
    if (dgLen > 65535 || dgLen > count - sizeof(header)) {
        // Never trust an inconsistent length: drop the whole ring.
        s.rxHead = s.rxTail = 0; s.rxCount = 0;
        SpinLockRelease(&s.lock);
        NetCount(g_netCounters.udpRxCorrupt);
        return -11;
    }
    const uint32_t srcIp = uint32_t(header[4]) | uint32_t(header[5]) << 8 |
                           uint32_t(header[6]) << 16 | uint32_t(header[7]) << 24;
    const uint16_t srcPort = static_cast<uint16_t>(header[8] | header[9] << 8);
    const uint32_t dataTail = (s.rxTail + sizeof(header)) & (s.rxCapacity - 1);
    const uint32_t copyLen = dgLen < len ? dgLen : len;
    SockRingRead(s, dataTail, buf, copyLen);
    if (!peek) { // MSG_PEEK leaves the whole datagram at the head of the queue
        s.rxTail = (dataTail + dgLen) & (s.rxCapacity - 1); // skips any truncated remainder
        s.rxCount = count - (sizeof(header) + dgLen);
    }
    SpinLockRelease(&s.lock);
    if (fullLength) *fullLength = dgLen;

    if (src) {
        src->sin_family = AF_INET;
        src->sin_addr = srcIp;
        src->sin_port = htons(srcPort);
        memset(src->sin_zero, 0, 8);
    }

    return static_cast<int>(copyLen);
}

static void SockFinalize(int sockIdx, uint64_t closeDeadline, bool remoteBounded)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;

    Socket& s = g_sockets[sockIdx];

    // Detach queue ownership under its guard, then close children outside it.
    int queued[Socket::ACCEPT_QUEUE_MAX];
    int queuedCount = 0;
    uint64_t queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
    if (s.listening) {
        s.listening = false;
        queuedCount = s.acceptQueueCount;
        for (int i = 0; i < queuedCount; ++i) {
            queued[i] = s.acceptQueue[i];
            if (queued[i] >= 0 && queued[i] < static_cast<int>(MAX_SOCKETS)) {
                Socket& child = g_sockets[queued[i]];
                SpinLockAcquire(&child.lock);
                child.listenSockIdx = -1;
                SpinLockRelease(&child.lock);
            }
        }
        s.acceptQueueCount = 0;
    }
    IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
    for (int i = 0; i < queuedCount; ++i)
        if (queued[i] >= 0 && queued[i] < static_cast<int>(MAX_SOCKETS))
            SockUnref(queued[i]); // transfer/drop the queue's original reference

    // TCP: graceful close — send FIN and wait for the peer to acknowledge.
    //
    // We handle two states:
    //   Established: we initiate close (active close, FIN_WAIT1 path)
    //   CloseWait:   peer already sent FIN; we must send our own FIN to
    //                complete the 4-way handshake (passive close, LAST_ACK path).
    //
    // If we skip sending FIN in CloseWait, the peer stays in FIN_WAIT2 forever.
    // When the same local port is reused for a new connection to the same peer,
    // the peer sees a new SYN on a 4-tuple it thinks is still open and responds
    // with FIN/RST — killing the new connection immediately.
    SpinLockAcquire(&s.lock);
    const bool sendFin = s.type == SOCK_STREAM &&
        (s.tcpState == TcpState::Established || s.tcpState == TcpState::CloseWait);
    if (sendFin) {
        // Active close (Established): wait for FIN-ACK (FinWait1 → FinWait2 → done)
        // Passive close (CloseWait):  wait for ACK of our FIN (LastAck → Closed)
        const uint32_t seq = s.tcpSndNxt++;
        s.tcpState = (s.tcpState == TcpState::Established)
                         ? TcpState::FinWait1
                         : TcpState::LastAck;
        // Local delivery may synchronously process the peer's ACK/FIN.
        // Publish the closing state first, and never overwrite its response.
        const auto snapshot = CaptureTcpTxLocked(s);
        SpinLockRelease(&s.lock);
        TcpSendSnapshot(s, snapshot, seq, TCP_FIN | TCP_ACK, nullptr, 0, "close", false,
                        closeDeadline && !remoteBounded, remoteBounded ? closeDeadline : 0);

        // Wait up to 500ms for the peer to acknowledge our FIN.
        // We must use SchedulerBlock (not SchedulerYield) because SchedulerYield
        // returns immediately when no other thread is ready, so the FIN-ACK can
        // arrive via IRQ but we've already zeroed the socket. SchedulerBlock
        // suspends us and lets the IRQ handler wake us when the FIN-ACK arrives.
        Process* self = ProcessCurrent();
        if (self) {
            uint64_t deadline = ApicTickCount() + 500;
            if (closeDeadline && closeDeadline < deadline) deadline = closeDeadline;
            for (;;) {
                SpinLockAcquire(&s.lock);
                const bool waiting = s.tcpState == TcpState::FinWait1 ||
                    s.tcpState == TcpState::FinWait2 || s.tcpState == TcpState::LastAck;
                if (!waiting || ApicTickCount() >= deadline) {
                    SpinLockRelease(&s.lock);
                    break;
                }
                SetSocketWaiterLocked(s, self);
                const uint64_t next = ApicTickCount() + 50;
                self->wakeupTick = next < deadline ? next : deadline;
                SpinLockRelease(&s.lock);
                SchedulerBlock(self);
            }
        }
    } else {
        SpinLockRelease(&s.lock);
    }

    // Stop new callbacks, then let existing RX/TX/wakeup tails finish. Keep
    // the reservation until both buffers and payload have been retired.
    SpinLockAcquire(&s.lock);
    uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    if (s.tcpState == TcpState::TimeWait) RetainTimeWaitPort(sockIdx, ApicTickCount());
    g_bindings[sockIdx] = {};
    while (g_bindingLimit && !g_bindings[g_bindingLimit - 1].port) --g_bindingLimit;
    __atomic_store_n(&g_sockUsed[sockIdx], false, __ATOMIC_RELEASE);
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    SpinLockRelease(&s.lock);
    for (;;) {
        flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        const bool drained = g_sockBorrowers[sockIdx] == 0;
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
        if (drained) break;
        SchedulerYield();
    }
    SpinLockAcquire(&s.lock);
    SetSocketWaiterLocked(s, nullptr);
    SpinLockRelease(&s.lock);
    FreeSocketRx({s.rxBuf, s.tcpOooMap, s.rxCapacity}, s.type == SOCK_STREAM);
    ResetSocketPayload(s);
    flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    g_sockReserved[sockIdx] = false;
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
}

// Unlike callback borrows, an owner reference prevents final close itself.
// A sender will need to know whether it acquired that guarantee before it
// waits for exclusive send ownership.
static bool SockTryRef(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    const uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    const bool acquired = g_sockUsed[sockIdx] && !g_sockClosing[sockIdx];
    if (acquired)
        ++g_sockets[sockIdx].refCount;
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    return acquired;
}

void SockRef(int sockIdx)
{
    (void)SockTryRef(sockIdx);
}

static void SockDropReference(int sockIdx, uint64_t closeDeadline, bool remoteBounded)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    const uint64_t flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    bool finalize = false;
    if (g_sockUsed[sockIdx] && !g_sockClosing[sockIdx] && g_sockets[sockIdx].refCount) {
        if (--g_sockets[sockIdx].refCount == 0) {
            g_sockClosing[sockIdx] = true;
            finalize = true;
        }
    }
    IrqSpinLockRelease(&g_socketRegistryLock, flags);
    if (finalize) SockFinalize(sockIdx, closeDeadline, remoteBounded);
}

void SockUnrefUntil(int sockIdx, uint64_t deadline) { SockDropReference(sockIdx, deadline, false); }
void SockUnrefBefore(int sockIdx, uint64_t deadline) { SockDropReference(sockIdx, deadline, true); }
void SockUnref(int sockIdx) { SockDropReference(sockIdx, 0, false); }

// Direct close callers own exactly one reference, just like FD/queue teardown.
void SockClose(int sockIdx) { SockUnref(sockIdx); }

void SockSetPollWaiter(int sockIdx, Process* waiter)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;
    Socket& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    SetSocketWaiterLocked(s, waiter);
    SpinLockRelease(&s.lock);
}

void SockClearPollWaiter(int sockIdx, Process* waiter)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;
    Socket& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    if (s.pollWaiter == waiter) SetSocketWaiterLocked(s, nullptr);
    SpinLockRelease(&s.lock);
}

void SockSetNonblock(int sockIdx, bool nonblock)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;
    __atomic_store_n(&g_sockets[sockIdx].nonblock, nonblock, __ATOMIC_RELEASE);
}

bool SockIsNonblock(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    if (!g_sockUsed[sockIdx]) return false;
    return __atomic_load_n(&g_sockets[sockIdx].nonblock, __ATOMIC_ACQUIRE);
}

int SockGetConnectError(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return 0;
    if (!g_sockUsed[sockIdx]) return 0;
    Socket& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    int err = s.connectError;
    s.connectError = 0; // consumed
    SpinLockRelease(&s.lock);
    return err;
}

bool SockGetTcpInfo(int sockIdx, TcpInfoSource* out)
{
    if (!out || sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    if (!g_sockUsed[sockIdx]) return false;
    Socket& s = g_sockets[sockIdx];
    if (s.type != 1) return false; // SOCK_STREAM
    *out = {};
    SpinLockAcquire(&s.lock);
    out->brookState = static_cast<uint8_t>(s.tcpState);
    out->sndWscale = s.tcpSndWndScale;
    out->rcvWscale = s.tcpRcvWndScale;
    out->peerMss = s.tcpPeerMss;
    out->sndIss = s.tcpSndIss;
    out->sndUna = s.tcpSndUna;
    out->sndNxt = s.tcpSndNxt;
    out->cwndBytes = s.tcpFlightControl.cwnd;
    out->ssthreshBytes = s.tcpFlightControl.threshold;
    out->peerWindow = s.tcpSndWnd;
    const uint64_t held = static_cast<uint64_t>(s.rxCount) + s.tcpOooBytes;
    out->receiveFree = held < s.rxLimit ? static_cast<uint32_t>(s.rxLimit - held) : 0;
    out->segmentsIn = s.rxPktCount;
    out->segmentsOut = s.txPktCount;
    out->lastReceiveMs = s.tcpLastRxTick;
    SpinLockRelease(&s.lock);
    out->advertisedMss = 1460;
    out->mtu = ETH_MTU;
    out->delayedAckUs = 40000; // delayed ACK timer (40 ms)
    out->nowMs = ApicTickCount();
    return true;
}

void SockDeliverUdp(uint32_t srcIp, uint16_t srcPort,
                    uint32_t dstIp, uint16_t dstPort,
                    const void* data, uint32_t len,uint64_t scope)
{
    // Profile DNS responses (from port 53)
    if (srcPort == 53) {
        SerialPrintf("[PROFILE] dns_response t=%lums from %u.%u.%u.%u\n",
                     ApicTickCount(),
                     (ntohl(srcIp) >> 24) & 0xFF,
                     (ntohl(srcIp) >> 16) & 0xFF,
                     (ntohl(srcIp) >> 8) & 0xFF,
                     ntohl(srcIp) & 0xFF);
    }
    const auto selected = SelectInboundSocket(scope, false, dstIp, htons(dstPort), srcIp, htons(srcPort));
    const unsigned i = selected.index;
    SocketBorrow borrow(i, selected.generation);
    if (borrow) {
        Socket& s = g_sockets[i];
        SpinLockAcquire(&s.lock);
        if (s.connected && (s.remoteIp != srcIp || s.remotePort != htons(srcPort))) {
            SpinLockRelease(&s.lock);
            return;
        }
        // Datagram layout: [len:4][srcIp:4][srcPort:2][data:len].
        uint32_t needed = 10 + len;

        uint32_t avail = s.rxCount < s.rxLimit ? s.rxLimit - s.rxCount : 0;
        if (needed > avail) {
            SpinLockRelease(&s.lock);
            // An application that stops reading must cost one counter, not a
            // serial line per datagram (see `bridge net stats`).
            NetCount(g_netCounters.udpRxFull);
            const uint64_t drops = __atomic_load_n(&g_netCounters.udpRxFull, __ATOMIC_RELAXED);
            if (NetLogPowerOfTwo(drops))
                SerialPrintf("net: socket %u rx buffer full, dropping (udp_rx_full=%lu)\n", i, drops);
            return;
        }

        // Write length
        for (int b = 0; b < 4; b++) {
            s.rxBuf[s.rxHead] = static_cast<uint8_t>(len >> (b * 8));
            s.rxHead = (s.rxHead + 1) & (s.rxCapacity - 1);
        }
        // Write source IP
        for (int b = 0; b < 4; b++) {
            s.rxBuf[s.rxHead] = static_cast<uint8_t>(srcIp >> (b * 8));
            s.rxHead = (s.rxHead + 1) & (s.rxCapacity - 1);
        }
        // Write source port
        s.rxBuf[s.rxHead] = static_cast<uint8_t>(srcPort);
        s.rxHead = (s.rxHead + 1) & (s.rxCapacity - 1);
        s.rxBuf[s.rxHead] = static_cast<uint8_t>(srcPort >> 8);
        s.rxHead = (s.rxHead + 1) & (s.rxCapacity - 1);
        // Write data
        const uint8_t* d = static_cast<const uint8_t*>(data);
        for (uint32_t j = 0; j < len; j++) {
            s.rxBuf[s.rxHead] = d[j];
            s.rxHead = (s.rxHead + 1) & (s.rxCapacity - 1);
        }

        __asm__ volatile("mfence" ::: "memory");
        s.rxCount += needed;

        Process* waiter = TakeSocketWaiterLocked(s);
        const uint32_t deliveredCount = s.rxCount;

        SpinLockRelease(&s.lock);

        // Log DNS delivery diagnostics
        if (srcPort == 53) {
            SerialPrintf("[NET_DIAG] udp_deliver_dns sock=%u rxCount=%u waiter=%s\n",
                         i, deliveredCount, waiter ? "yes" : "NO");
        }

        // Wake poll waiter after releasing the lock
        if (waiter) {
            __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
            SchedulerUnblock(waiter);
            ProcessUnref(waiter);
        }

        return; // only deliver to first matching socket
    }
}

// ---------------------------------------------------------------------------
// TCP implementation — delegates to tcp.cpp state machine
// ---------------------------------------------------------------------------

// TCP TX/RX rollup: aggregate per-segment counters and flush a one-line
// summary every 5s. Per-packet logs were drowning the serial log during
// bulk transfers (e.g. speedtest-go).
namespace {
    struct TcpStats {
        uint32_t txPkts;
        uint32_t rxPkts;
        uint64_t txBytes;
        uint64_t rxBytes;
        uint32_t txAcks;
        uint32_t rxAcks;
    };
    TcpStats g_tcpStats = {};
    uint64_t g_tcpStatsLastTick = 0;
    // Cumulative since boot, read on demand by `tcp stats` (the per-segment
    // and per-connection traces are LogCat::Tcp Debug, off by default).
    struct TcpTotals {
        uint64_t txPkts, rxPkts, txBytes, rxBytes, txAcks, rxAcks;
        uint64_t txControl, rxControl, txRst, rxRst, synAcks, sendFailures;
        uint64_t debugClients, debugDisconnects;
    };
    TcpTotals g_tcpTotals = {};
    inline void TcpTotalAdd(uint64_t& field, uint64_t value) { __atomic_fetch_add(&field, value, __ATOMIC_RELAXED); }
    inline uint64_t TcpTotalGet(const uint64_t& field) { return __atomic_load_n(&field, __ATOMIC_RELAXED); }
    inline bool TcpTraceEnabled() { return KLogEnabled(LogCat::Tcp, LogLevel::Debug); }
}

void NetCountDebugClient(bool connected)
{
    TcpTotalAdd(connected ? g_tcpTotals.debugClients : g_tcpTotals.debugDisconnects, 1);
}

static void TcpStatsRecord(bool tx, uint8_t flags, uint32_t dataLen)
{
    bool isPureAck = (flags & ~TCP_ACK) == 0 && dataLen == 0;
    const bool control = (flags & (TCP_SYN | TCP_FIN | TCP_RST)) != 0;
    TcpTotalAdd(tx ? g_tcpTotals.txPkts : g_tcpTotals.rxPkts, 1);
    TcpTotalAdd(tx ? g_tcpTotals.txBytes : g_tcpTotals.rxBytes, dataLen);
    if (isPureAck) TcpTotalAdd(tx ? g_tcpTotals.txAcks : g_tcpTotals.rxAcks, 1);
    if (control) TcpTotalAdd(tx ? g_tcpTotals.txControl : g_tcpTotals.rxControl, 1);
    if (flags & TCP_RST) TcpTotalAdd(tx ? g_tcpTotals.txRst : g_tcpTotals.rxRst, 1);
    if (tx) {
        g_tcpStats.txPkts++;
        g_tcpStats.txBytes += dataLen;
        if (isPureAck) g_tcpStats.txAcks++;
    } else {
        g_tcpStats.rxPkts++;
        g_tcpStats.rxBytes += dataLen;
        if (isPureAck) g_tcpStats.rxAcks++;
    }
}

static void TcpStatsMaybeFlush()
{
    uint64_t now = ApicTickCount();
    if (g_tcpStatsLastTick == 0) g_tcpStatsLastTick = now;

    // Flush delayed ACKs every call (~each packet) if >40ms old.
    // This ensures sparse-traffic sockets don't hold an ACK indefinitely.
    static constexpr uint64_t DELAYED_ACK_MS = 40;
    // Proactive window update: if no data received in 2s and we have free
    // buffer, re-send ACK with current window.  Recovers from lost window
    // updates where server thinks window=0 but we've since drained data.
    // Without this, stall continues until server's zero-window probe timer
    // fires (30-120s in SLiRP), often exceeding our 30s recv timeout.
    static constexpr uint64_t WINDOW_KEEPALIVE_MS = 2000;
    static constexpr uint32_t WINDOW_KEEPALIVE_MSS = 1460;
    for (uint32_t i = 0; i < MAX_SOCKETS; i++) {
        SocketBorrow borrow(i);
        if (!borrow) continue;
        Socket& s = g_sockets[i];
        SpinLockAcquire(&s.lock);
        if(s.tcpState==TcpState::Closed)s.tcpUnackedSegs=0;
        bool delayed = s.type == SOCK_STREAM && s.tcpState!=TcpState::Closed && s.tcpUnackedSegs > 0 &&
            TcpTimerElapsed(now, s.tcpLastDataTick, DELAYED_ACK_MS);
        bool keepalive = s.type == SOCK_STREAM && s.tcpState == TcpState::Established &&
            s.tcpLastRxTick != 0 && TcpTimerElapsed(now, s.tcpLastRxTick, WINDOW_KEEPALIVE_MS) &&
            TcpReceiveFree(s) >= WINDOW_KEEPALIVE_MSS;
        if (delayed) s.tcpUnackedSegs = 0;
        if (keepalive) s.tcpLastRxTick = now;
        const auto snapshot = (delayed || keepalive) ? CaptureTcpTxLocked(s) : TcpTxSnapshot{};
        SpinLockRelease(&s.lock);
        if (delayed || keepalive) {
            int result=TcpSendSnapshot(s, snapshot, snapshot.nextSeq, TCP_ACK, nullptr, 0,
                                       delayed ? "delayed-ack-timer" : "wnd-keepalive");
            if(result)TcpRequeueFailedAck(s);
        }
    }

    if (!TcpTimerElapsed(now, g_tcpStatsLastTick, 5000)) return;
    // The 5 s rollup and idle-socket dump are traces too: with a polling
    // bridge they otherwise add serial output (and a persistent last-log
    // rewrite) every interval. Totals stay available through `tcp stats`.
    if (!TcpTraceEnabled()) {
        g_tcpStats = {};
        g_tcpStatsLastTick = now;
        return;
    }
    if (g_tcpStats.txPkts == 0 && g_tcpStats.rxPkts == 0) {
        // No traffic in 5s — dump state of all established sockets to help
        // diagnose stalls (BRO-153).
        for (uint32_t i = 0; i < MAX_SOCKETS; i++) {
            SocketBorrow borrow(i);
            if (!borrow) continue;
            Socket& sock = g_sockets[i];
            SpinLockAcquire(&sock.lock);
            if (sock.type != SOCK_STREAM || sock.tcpState != TcpState::Established) {
                SpinLockRelease(&sock.lock);
                continue;
            }
            uint32_t freeSpace = TcpReceiveFree(sock);
            uint32_t wnd = freeSpace >> sock.tcpRcvWndScale;
            if (wnd > 65535u) wnd = 65535u;
            SerialPrintf("tcp: IDLE sock=%u pid=%u rxCount=%u free=%u wnd=%u(scale=%u) "
                         "rcvNxt=%u sndUna=%u sndNxt=%u unacked=%u oooBytes=%u "
                         "waiter=%s rxPkts=%u txPkts=%u\n",
                         i, sock.ownerPid, sock.rxCount, freeSpace, wnd,
                         sock.tcpRcvWndScale, sock.tcpRcvNxt,
                         sock.tcpSndUna, sock.tcpSndNxt, sock.tcpUnackedSegs,
                         sock.tcpOooBytes,
                         sock.pollWaiter ? "yes" : "no",
                         sock.rxPktCount, sock.txPktCount);
            SpinLockRelease(&sock.lock);
        }
        g_tcpStatsLastTick = now;
        return;
    }
    SerialPrintf("tcp: stats t=%lums TX %u pkts (%u acks) %lu B  RX %u pkts (%u acks) %lu B\n",
                 now, g_tcpStats.txPkts, g_tcpStats.txAcks,
                 g_tcpStats.txBytes, g_tcpStats.rxPkts,
                 g_tcpStats.rxAcks, g_tcpStats.rxBytes);
    g_tcpStats = {};
    g_tcpStatsLastTick = now;
}

static bool TcpSeqAcked(uint32_t sndUna, uint32_t seqEnd)
{
    return static_cast<int32_t>(sndUna - seqEnd) >= 0;
}

static bool TcpSeqAfter(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) > 0;
}

static int TcpSendSnapshot(Socket& s, const TcpTxSnapshot& snapshot, uint32_t seq, uint8_t flags,
                                const void* data, uint32_t dataLen,
                                const char* why,bool asyncNeighbor,bool localOnly,uint64_t submissionDeadline)
{
    uint8_t options[8];
    uint32_t optLen = TcpWriteSynOptions(flags, snapshot.windowScale, options);
    uint32_t tcpLen  = sizeof(TcpHeader) + optLen + dataLen;
    alignas(16) uint8_t buf[ETH_MTU];
    memset(buf, 0, tcpLen);

    auto* tcp = reinterpret_cast<TcpHeader*>(buf);
    tcp->srcPort  = snapshot.localPort;
    tcp->dstPort  = snapshot.remotePort;
    tcp->seqNum   = htonl(seq);
    tcp->ackNum   = htonl(snapshot.ack);
    tcp->dataOff  = ((sizeof(TcpHeader) + optLen) / 4) << 4;
    tcp->flags    = flags;
    tcp->window = htons((flags & TCP_SYN) ? snapshot.synWindow : snapshot.window);
    tcp->urgentPtr = 0;

    if (optLen) memcpy(buf + sizeof(TcpHeader), options, optLen);

    if (data && dataLen > 0)
        memcpy(buf + sizeof(TcpHeader) + optLen, data, dataLen);

    tcp->checksum = 0;
    tcp->checksum = TcpChecksum(snapshot.localIp, snapshot.remoteIp, buf, tcpLen);

    int sendResult = asyncNeighbor ? NetSendIpv4AsyncNeighbor(snapshot.localIp,snapshot.remoteIp,IP_PROTO_TCP,buf,tcpLen,s.networkScope)
                                   : NetSendIpv4From(snapshot.localIp,snapshot.remoteIp,IP_PROTO_TCP,buf,tcpLen,s.networkScope,
                                                     localOnly,submissionDeadline);
    if (sendResult != 0) {
        if (sendResult != -11 || (!asyncNeighbor && !submissionDeadline)) {
            TcpTotalAdd(g_tcpTotals.sendFailures,1);
            if (!submissionDeadline) SerialPrintf("tcp: send failed flags=0x%02x err=%d\n", flags, sendResult);
        }
    } else {
        SpinLockAcquire(&s.lock);
        const uint32_t packetCount = ++s.txPktCount;
        SpinLockRelease(&s.lock);
        TcpStatsRecord(/*tx=*/true, flags, dataLen);
        // Control segments (SYN/FIN) mark connection state transitions and
        // are traced with `log level tcp debug`; resets are always logged.
        // Pure ACKs and data segments roll up into the 5s summary instead.
        bool isControl = (flags & (TCP_SYN | TCP_FIN | TCP_RST)) != 0;
        if ((flags & TCP_RST) || (isControl && TcpTraceEnabled())) {
            int sockIdx = static_cast<int>(&s - g_sockets);
            SerialPrintf("tcp: TX pid=%u sock=%d t=%lums flags=0x%02x seq=%u ack=%u datalen=%u why=%s [pkt#%u]\n",
                          snapshot.ownerPid, sockIdx, ApicTickCount(), flags,
                          seq, snapshot.ack, dataLen, why, packetCount);
        }
    }
    // BRO-163: do NOT call TcpStatsMaybeFlush() here. It sends ACKs, which
    // re-enter this function, recursing once per socket needing service until
    // the kernel stack overflows (#DF) under many parallel connections.
    // Periodic maintenance is driven from the net_poll loop instead.
    return sendResult;
}

static void TcpSendSegmentAtSeq(Socket& s, uint32_t seq, uint8_t flags,
                                const void* data, uint32_t dataLen,
                                const char* why, bool localOnly)
{
    SpinLockAcquire(&s.lock);
    const auto snapshot = CaptureTcpTxLocked(s);
    SpinLockRelease(&s.lock);
    TcpSendSnapshot(s, snapshot, seq, flags, data, dataLen, why, false, localOnly);
}

static int TcpSendSegment(Socket& s, uint8_t flags,
                           const void* data, uint32_t dataLen,
                           const char* why)
{
    SpinLockAcquire(&s.lock);
    const auto snapshot = CaptureTcpTxLocked(s);
    SpinLockRelease(&s.lock);
    return TcpSendSnapshot(s, snapshot, snapshot.nextSeq, flags, data, dataLen, why);
}

// Caller holds child.lock and the queue guard when changing queue ownership.
static bool RetireAbandonedQueuedChild(Socket& child, uint64_t now)
{
    if (TcpPassiveOpenExpired(child, now)) {
        // Prevent a late final ACK from resurrecting a detached passive open.
        // Disposal from RX must not enter SockClose's graceful FIN wait.
        child.tcpState = TcpState::Closed;
        child.connected = false;
        child.tcpRstRecv = true;
    }
    return child.tcpRstRecv || child.tcpState == TcpState::Closed;
}

// Remove the oldest queued child still in SynRecv for at least a second
// (its handshake never completed). Caller holds g_acceptQueueLock and
// drops the returned reference after releasing it. Returns -1 if none.
static int EvictStaleSynRecvLocked(Socket& listener, uint64_t now)
{
    for (int qi = 0; qi < listener.acceptQueueCount; ++qi) {
        const int childIdx = listener.acceptQueue[qi];
        if (childIdx < 0 || childIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[childIdx]) continue;
        Socket& child = g_sockets[childIdx];
        SpinLockAcquire(&child.lock);
        const bool stale = child.tcpState == TcpState::SynRecv && TcpTimerElapsed(now, child.tcpLastRxTick, 1000);
        if (stale) {
            child.tcpState = TcpState::Closed;
            child.connected = false;
            child.tcpRstRecv = true;
            child.listenSockIdx = -1;
        }
        SpinLockRelease(&child.lock);
        if (!stale) continue;
        for (int j = qi; j < listener.acceptQueueCount - 1; ++j)
            listener.acceptQueue[j] = listener.acceptQueue[j + 1];
        --listener.acceptQueueCount;
        return childIdx;
    }
    return -1;
}

// The command bridge always leaves one pending position for a packet
// received from a NIC. Test both before allocating a child and at publish.
static bool AcceptQueueHasRoom(const Socket& listener, bool localIngress)
{
    if (!listener.listening || listener.acceptQueueCount >= listener.listenBacklog) return false;
    if (!localIngress || !BridgeCommandListener(listener)) return true;
    return listener.listenBacklog > 1 && listener.acceptQueueCount == 0;
}

// Only a peer that completed the TCP handshake can use its address quota.
// Incomplete handshakes still use the bounded queue and ordinary stale eviction.
// Caller holds g_acceptQueueLock and no child lock.
static bool AcceptQueuePeerAllowed(const Socket& listener, uint32_t peer, bool localIngress)
{
#if defined(BROOK_BRIDGE_V3) || defined(BROOK_SOCKET_LIFETIME_TEST)
    if (localIngress || !BridgeCommandListener(listener)) return true;
    unsigned established = 0;
    for (int qi = 0; qi < listener.acceptQueueCount; ++qi) {
        const int childIdx = listener.acceptQueue[qi];
        if (childIdx < 0 || childIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[childIdx])
            continue;
        Socket& child = g_sockets[childIdx];
        if (child.peerLocalIngress || child.remoteIp != peer) continue;
        SpinLockAcquire(&child.lock);
        const bool ready = TcpCanAccept(child);
        SpinLockRelease(&child.lock);
        if (ready && ++established == 2) return false;
    }
#endif
    return true;
}

static void PruneAcceptQueue(Socket& listener)
{
    int retired[Socket::ACCEPT_QUEUE_MAX];
    int retiredCount = 0;
    uint64_t queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
    for (int qi = 0; listener.listening && qi < listener.acceptQueueCount;) {
        int childIdx = listener.acceptQueue[qi];
        bool valid = childIdx >= 0 && childIdx < static_cast<int>(MAX_SOCKETS) && g_sockUsed[childIdx];
        bool discard = !valid;
        if (valid) {
            Socket& child = g_sockets[childIdx];
            SpinLockAcquire(&child.lock);
            discard = RetireAbandonedQueuedChild(child, ApicTickCount());
            if (discard) child.listenSockIdx = -1;
            SpinLockRelease(&child.lock);
        }
        if (!discard) { ++qi; continue; }
        for (int j = qi; j < listener.acceptQueueCount - 1; ++j)
            listener.acceptQueue[j] = listener.acceptQueue[j + 1];
        --listener.acceptQueueCount;
        if (valid) retired[retiredCount++] = childIdx;
    }
    IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
    for (int i = 0; i < retiredCount; ++i) SockUnref(retired[i]);
}

void HandleTcp(const Ipv4Header* ip, const void* payload, uint32_t len,uint64_t scope,bool localIngress)
{
    if (len < sizeof(TcpHeader)) return;

    auto* tcp = static_cast<const TcpHeader*>(payload);
    uint32_t dataOff = ((tcp->dataOff >> 4) & 0xF) * 4;
    if (dataOff < 20 || dataOff > len) return;
    // Nothing below this point verifies the TCP checksum: the e1000/I219
    // drivers leave RXCSUM off and virtio-net does not negotiate checksum
    // offload, so a corrupted segment would otherwise reach the socket.
    // Loopback frames were built and checksummed by this stack.
    if (!localIngress && !TcpChecksumValid(ip->srcIp, ip->dstIp, payload, len)) {
        const uint64_t bad = __atomic_add_fetch(&g_tcpReceiveDiagnostics.checksumBad, 1, __ATOMIC_RELAXED);
        if (bad <= 5 || bad % 1000 == 0)
            SerialPrintf("tcp: RX checksum mismatch dropped len=%u count=%lu\n", len, bad);
        return;
    }

    uint16_t srcPort = tcp->srcPort;
    uint16_t dstPort = tcp->dstPort;
    uint32_t seq     = ntohl(tcp->seqNum);
    uint32_t ack     = ntohl(tcp->ackNum);
    uint8_t  flags   = tcp->flags;
    uint16_t window  = ntohs(tcp->window);
    const uint8_t* tcpData = static_cast<const uint8_t*>(payload) + dataOff;
    uint32_t dataLen = len - dataOff;

    // Find matching connected socket (exact 4-tuple match)
    for (uint32_t i = 0; i < MAX_SOCKETS; i++) {
        SocketBorrow borrow(i);
        if (!borrow) continue;
        Socket& s = g_sockets[i];
        SpinLockAcquire(&s.lock);
        if (s.type != SOCK_STREAM || s.networkScope!=scope || s.localPort != dstPort ||
            s.localIp != ip->dstIp || s.remotePort != srcPort || s.remoteIp != ip->srcIp) {
            SpinLockRelease(&s.lock);
            continue;
        }


        // Parse TCP options from SYN-ACK to extract window scale (RFC 1323)
        if ((flags & (TCP_SYN | TCP_ACK | TCP_RST)) == (TCP_SYN | TCP_ACK) &&
            s.tcpState == TcpState::SynSent && ack == s.tcpSndNxt) {
            const uint8_t* optPtr = static_cast<const uint8_t*>(payload) + sizeof(TcpHeader);
            TcpAcceptSynOptions(s, optPtr, dataOff - sizeof(TcpHeader));
        }

        const uint32_t available=TcpReceiveFree(s);
        const uint32_t receiveWindow=available<g_tcpReceiveWindowCap?available:g_tcpReceiveWindowCap;
        const bool windowChanged=TcpUpdateSendWindow(s,seq,ack,flags,window,
                                                     dataLen+((flags&TCP_FIN)?1u:0u),receiveWindow);

        // Log TCP segments — per-socket counter so each new connection gets
        // fresh verbose logging (the old global static went silent after 3
        // packets from the first connection).
        s.rxPktCount++;
        {
            if (dataLen > 0 && s.tcpState != TcpState::SynRecv)
                s.tcpLastRxTick = ApicTickCount();
        }
        TcpStatsRecord(/*tx=*/false, flags, dataLen);
        bool isControl = (flags & (TCP_SYN | TCP_FIN | TCP_RST)) != 0;
        if ((flags & TCP_RST) || (isControl && TcpTraceEnabled()))
        {
            int sockIdx = static_cast<int>(&s - g_sockets);
            SerialPrintf("tcp: RX pid=%u sock=%d t=%lums flags=0x%02x seq=%u ack=%u datalen=%u rcvNxt=%u [pkt#%u]\n",
                         s.ownerPid, sockIdx, ApicTickCount(), flags, seq, ack, dataLen, s.tcpRcvNxt, s.rxPktCount);
        }
        // BRO-163: TcpStatsMaybeFlush() is no longer called per-RX-packet here.
        // It is driven once per cycle from the net_poll loop, decoupling TCP
        // maintenance (which sends ACKs) from packet processing and the send
        // primitive so it can never recurse into the egress path.

        // Capture before the receive path so wakeups see its deltas.
        uint32_t prevRxCount = s.rxCount;
        uint32_t prevSndUna = s.tcpSndUna;
        const TcpState oldState = s.tcpState;
        // Window clamp, state machine, in-order append and reassembly.
        const auto received = TcpReceiveSegmentLocked(s, seq, ack, flags, tcpData, dataLen,
                                                      ApicTickCount(), g_tcpReceiveDiagnostics);
        TcpAction act = received.act;
        const bool bufferWasFull = received.bufferWasFull;
        if ((oldState == TcpState::SynSent || oldState == TcpState::SynRecv) &&
            s.tcpState == TcpState::Established) {
            const uint64_t rtt = ApicTickCount() - s.tcpRxSynTick;
            s.tcpRxRtt = rtt < 10 ? 10 : rtt <= 1000 ? static_cast<uint32_t>(rtt) : 1000;
            if (oldState == TcpState::SynSent) {
                // A SYN offers an unscaled window before we learn the peer's ISN.
                // SynSent never accepts data, so nothing above used this edge.
                s.tcpRxRightEdge = seq + 1 + s.tcpRxSynGrant;
                s.tcpRxRightEdgeValid = true;
            }
        }
        if (g_tcpSendProbe && s.tcpSndUna!=prevSndUna && g_tcpProbeWorkerWaiting[i] &&
            g_tcpProbeWorkerDisplaced[i])
            TcpProbeAdd(g_tcpSendProbeStats.ackWhileWorkerDisplaced);
        if (g_tcpSendProbe && s.tcpSndUna != prevSndUna)
            g_tcpSendProbeAck[i] = {s.tcpSndUna, ApicTickCount()};

        // CRITICAL: compute shouldWake and capture pollWaiter while still
        // holding the lock.  If we release first, SockRecv can drain the
        // rx buffer on another core before we read s.rxCount here — the
        // delta (s.rxCount > prevRxCount) becomes false and the wakeup is
        // suppressed.  The sleeping SockRecv then waits the full 10-second
        // SchedulerBlock timeout instead of being woken immediately (the
        // 60-second stall = 6 missed wakeups × 10-second timeout).
        bool shouldWake = (s.rxCount > prevRxCount)
                           || (s.tcpSndUna != prevSndUna)
                           || s.tcpRstRecv
                           || s.tcpFinRecv || act.justConnected || windowChanged;
        Process* waiter = nullptr;
        Process* workerWaiter = nullptr;
        // Edge even without a registered waiter (EPOLLET users scan later).
        if (shouldWake)
        {
            waiter = TakeSocketWaiterLocked(s);
        }
        // A handshake completing on a queued child makes its listener
        // acceptable: that listener's edge and wake.
        const int acceptListener = act.justConnected ? s.listenSockIdx : -1;
        if(shouldWake && g_tcpWorkerWaiter[i]) workerWaiter=TakeTcpWorkerWaiterLocked(i);

        bool sendAck = false;

        // Delayed ACK: ACK every 2nd data segment, or immediately for
        // control events (FIN, OOO, buffer-full, connect). This halves
        // the ACK packet count for bulk downloads.
        //
        // CRITICAL: when the buffer is full, we MUST send an ACK even if
        // TcpProcessSegment didn't request one (e.g. because dataLen was
        // clamped to 0).  Without this, the server never sees window=0
        // and keeps blasting data that we silently drop, eventually
        // causing retransmit timeouts and a stalled connection.
        bool mustAckNow = bufferWasFull
                          || act.justConnected
                          || s.tcpFinRecv
                          || act.holdOooData   // gap detected — dup-ACK for fast retransmit
                          || !act.enqueueData; // pure ACK / control segment
        if (act.sendAck || bufferWasFull) {
            if (mustAckNow || s.tcpUnackedSegs >= 1) {
                sendAck = true;
                s.tcpUnackedSegs = 0;
            } else {
                s.tcpUnackedSegs++;
                if (s.tcpUnackedSegs == 1)
                    s.tcpLastDataTick = ApicTickCount();
            }
        }

        const auto snapshot = CaptureTcpTxLocked(s);
        SpinLockRelease(&s.lock);
        if (act.sendSynAck)
            TcpSendSnapshot(s, snapshot, snapshot.iss, TCP_SYN | TCP_ACK, nullptr, 0, "synack-retry");
        if (sendAck) {
            int result=TcpSendSnapshot(s, snapshot, snapshot.nextSeq, TCP_ACK, nullptr, 0,
                                       bufferWasFull ? "rx-bufferfull" : "rx-action");
            if(result)TcpRequeueFailedAck(s);
        }

        // Wake the waiter outside the lock — SchedulerUnblock may need the
        // scheduler lock which must not be acquired while holding s.lock.
        if (waiter)
        {
            __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
            SchedulerUnblock(waiter);
            ProcessUnref(waiter);
        }
        if(workerWaiter) {
            __atomic_store_n(&workerWaiter->pendingWakeup,1,__ATOMIC_RELEASE);
            SchedulerUnblock(workerWaiter);
            ProcessUnref(workerWaiter);
        }
        if (acceptListener >= 0 && acceptListener < static_cast<int>(MAX_SOCKETS)) {
            SocketBorrow listenerBorrow(static_cast<uint32_t>(acceptListener));
            if (listenerBorrow) {
                Socket& listener = g_sockets[acceptListener];
                SpinLockAcquire(&listener.lock);
                Process* listenWaiter = listener.listening ? TakeSocketWaiterLocked(listener) : nullptr;
                SpinLockRelease(&listener.lock);
                if (listenWaiter) {
                    __atomic_store_n(&listenWaiter->pendingWakeup, 1, __ATOMIC_RELEASE);
                    SchedulerUnblock(listenWaiter);
                    ProcessUnref(listenWaiter);
                }
            }
        }

        return; // handled
    }

    // No connected socket — check for listening socket (incoming SYN)
    if (flags & TCP_SYN)
    {
        const auto selected = SelectInboundSocket(scope, true, ip->dstIp, dstPort, ip->srcIp, srcPort);
        const unsigned i = selected.index;
        SocketBorrow borrow(i, selected.generation);
        if (borrow) {
            Socket& s = g_sockets[i];
            SpinLockAcquire(&s.lock);
            const uint32_t ownerPid = s.ownerPid, uid = s.identity.uid, gid = s.identity.gid;
            const uint32_t receiveLimit = s.rxLimit;
            const bool receiveLocked = s.rxUserLimit;
            SpinLockRelease(&s.lock);

            // Reclaim abandoned children even while accept's consumer is still
            // closing its active FD; dead queue entries must not refuse a SYN.
            PruneAcceptQueue(s);
            uint64_t queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
            const bool peerAllowed = AcceptQueuePeerAllowed(s, ip->srcIp, localIngress);
            bool full = !peerAllowed || !AcceptQueueHasRoom(s, localIngress);
            // A local SYN cannot evict a pending remote handshake to make
            // room for itself. Normal listeners retain stale-child eviction.
            const bool canEvict = peerAllowed && !(localIngress && BridgeCommandListener(s));
            const int evicted = full && s.listening && canEvict
                              ? EvictStaleSynRecvLocked(s, ApicTickCount()) : -1;
            if (evicted >= 0) full = !AcceptQueueHasRoom(s, localIngress);
            IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
            if (evicted >= 0) { NetCount(g_netCounters.synRecvEvicted); SockUnref(evicted); }
            if (full) {
                NetCount(g_netCounters.synQueueFull);
                const uint64_t drops = __atomic_load_n(&g_netCounters.synQueueFull, __ATOMIC_RELAXED);
                if (NetLogPowerOfTwo(drops))
                    SerialPrintf("net: TCP SYN dropped — accept queue full (port %u, drops=%lu)\n",
                                 ntohs(dstPort), drops);
                return;
            }

            // Create a new socket for this connection
            int childIdx = SockCreateOwned(AF_INET, SOCK_STREAM, IPPROTO_TCP,
                                           ownerPid,uid,gid,scope,receiveLimit,receiveLocked);
            if (childIdx < 0)
            {
                NetCount(g_netCounters.synNoSocket);
                if (NetLogPowerOfTwo(__atomic_load_n(&g_netCounters.synNoSocket, __ATOMIC_RELAXED)))
                    SerialPrintf("net: TCP SYN dropped — no free sockets\n");
                return;
            }

            Socket& child = g_sockets[childIdx];
            SpinLockAcquire(&child.lock);
            child.localIp    = ip->dstIp;
            child.localPort  = dstPort;
            child.remoteIp   = ip->srcIp;
            child.remotePort = srcPort;
            child.peerLocalIngress = localIngress;
            child.bound      = true;
            child.tcpState   = TcpState::SynRecv;
            child.tcpLastRxTick = ApicTickCount(); // passive-open deadline origin
            child.tcpRcvNxt  = seq + 1;
            child.tcpRxSynTick = child.tcpLastRxTick;
            child.tcpRcvWndScale = Socket::RX_WINDOW_SCALE;
            TcpAcceptSynOptions(child, static_cast<const uint8_t*>(payload) + sizeof(TcpHeader),
                                dataOff - sizeof(TcpHeader));
            child.listenSockIdx = static_cast<int>(i);

            // Generate ISS for the server side
            // NOTE: predictable ISS — acceptable for hobby OS, not production-safe
            child.tcpSndIss = static_cast<uint32_t>(__atomic_load_n(&g_ipId, __ATOMIC_RELAXED)) * 64000 +
                              ntohs(srcPort) + ntohs(dstPort);
            child.tcpSndNxt = child.tcpSndIss + 1; // after SYN-ACK
            child.tcpSndUna = child.tcpSndIss;
            child.tcpSndWnd = window; // passive SYN windows are unscaled

            const auto bindingFlags = IrqSpinLockAcquire(&g_socketRegistryLock);
            auto binding = g_bindings[i];
            binding.ip = binding.sourceIp = child.localIp;
            binding.peerIp = child.remoteIp;
            binding.peerPort = child.remotePort;
            binding.use = PortUse::Connection;
            g_bindings[childIdx] = binding;
            if (static_cast<unsigned>(childIdx) >= g_bindingLimit) g_bindingLimit = childIdx + 1;
            IrqSpinLockRelease(&g_socketRegistryLock, bindingFlags);
            const auto childSnapshot = CaptureTcpTxLocked(child);
            SpinLockRelease(&child.lock);
            // Retain the creator ownership through send and queue publication.
            TcpSendSnapshot(child, childSnapshot, childSnapshot.iss,
                            TCP_SYN | TCP_ACK, nullptr, 0, "synack");

            TcpTotalAdd(g_tcpTotals.synAcks, 1);
            if (TcpTraceEnabled())
                SerialPrintf("net: TCP SYN-ACK sent for port %u -> %u.%u.%u.%u:%u (childIdx=%d)\n",
                             ntohs(dstPort),
                             ip->srcIp & 0xFF, (ip->srcIp >> 8) & 0xFF,
                             (ip->srcIp >> 16) & 0xFF, (ip->srcIp >> 24) & 0xFF,
                             ntohs(srcPort), childIdx);
            // Transfer the creator reference only after sending and logging.
            // Once published, accept/listener close may immediately retire it;
            // successful publication must be our last access to this child.
            queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
            const bool allowed = AcceptQueueHasRoom(s, localIngress)
                              && AcceptQueuePeerAllowed(s, ip->srcIp, localIngress);
            SpinLockAcquire(&child.lock);
            bool publish = allowed && !RetireAbandonedQueuedChild(child, ApicTickCount())
                           && (child.tcpState == TcpState::SynRecv
                               || child.tcpState == TcpState::Established
                               || child.tcpState == TcpState::CloseWait);
            if (publish) {
                s.acceptQueue[s.acceptQueueCount++] = childIdx;
                // An already-established child is acceptable now (listener edge).
                __atomic_fetch_add(&s.pollGeneration, 1, __ATOMIC_ACQ_REL);
            } else {
                // Rejected children must not enter graceful FIN wait in RX,
                // even if a concurrent ACK completed the handshake already.
                child.tcpState = TcpState::Closed;
                child.connected = false;
                child.tcpRstRecv = true;
                child.listenSockIdx = -1;
            }
            SpinLockRelease(&child.lock);
            IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
            if (!publish)
                SockUnref(childIdx);
            return; // queue owns the reference on successful publication
        }
    }

    // No matching socket — send RST
    if (!(flags & TCP_RST)) {
        SerialPrintf("tcp: no socket for %u.%u.%u.%u:%u→%u (flags=0x%02x) — sending RST\n",
                     (ntohl(ip->srcIp) >> 24) & 0xFF, (ntohl(ip->srcIp) >> 16) & 0xFF,
                     (ntohl(ip->srcIp) >> 8) & 0xFF, ntohl(ip->srcIp) & 0xFF,
                     ntohs(srcPort), ntohs(dstPort), flags);
        uint8_t rstBuf[sizeof(TcpHeader)];
        memset(rstBuf, 0, sizeof(TcpHeader));
        auto* rst = reinterpret_cast<TcpHeader*>(rstBuf);
        rst->srcPort = dstPort;
        rst->dstPort = srcPort;
        if (flags & TCP_ACK) {
            rst->seqNum = tcp->ackNum;
        } else {
            rst->seqNum = 0;
            rst->ackNum = htonl(seq + dataLen + ((flags & TCP_SYN) ? 1 : 0) +
                                ((flags & TCP_FIN) ? 1 : 0));
            rst->flags = TCP_ACK;
        }
        rst->flags |= TCP_RST;
        rst->dataOff = (sizeof(TcpHeader) / 4) << 4;
        rst->window = 0;
        rst->checksum = 0;
        rst->checksum = TcpChecksum(ip->dstIp, ip->srcIp,
                                     rstBuf, sizeof(TcpHeader));
        NetSendIpv4From(ip->dstIp,ip->srcIp,IP_PROTO_TCP,rstBuf,sizeof(TcpHeader),scope);
    }
}

int SockConnect(int sockIdx, const SockAddrIn* addr)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;

    Socket& s = g_sockets[sockIdx];
    // As in Linux, INADDR_ANY as a destination means this host. Ad-blocking
    // resolvers answer 0.0.0.0; sending that SYN to the gateway left
    // Chromium's connects hanging instead of being refused immediately.
    const uint32_t destination = addr->sin_addr ? addr->sin_addr : htonl(0x7f000001);
    if(s.networkScope && !Ipv4IsLoopback(destination))return -101;

    // Serialize stream incarnation changes with async-job publication.
    SpinLockAcquire(&s.lock);
    if (s.type == SOCK_STREAM && (s.tcpState == TcpState::Listen ||
        s.tcpState == TcpState::FinWait1 || s.tcpState == TcpState::FinWait2 ||
        s.tcpState == TcpState::LastAck || s.tcpState == TcpState::TimeWait)) {
        SpinLockRelease(&s.lock);
        return -106;
    }
    if (g_tcpAsyncSend && g_tcpAsyncJobs[sockIdx]) {SpinLockRelease(&s.lock);return -114;}
    // Already connecting (nonblocking connect in progress)
    if (s.tcpState == TcpState::SynSent) {SpinLockRelease(&s.lock);return -114;}
    // A half-closed stream is still the same live connection.
    if (s.tcpState == TcpState::Established || (g_tcpAsyncSend && s.tcpState==TcpState::CloseWait)) {
        SpinLockRelease(&s.lock);return -106;
    }
    if(g_tcpAsyncSend){
        if(g_tcpAsyncEpoch[sockIdx]==~uint64_t(0)){SpinLockRelease(&s.lock);return -75;}
        ++g_tcpAsyncEpoch[sockIdx];
    }

    const uint32_t primary = !s.networkScope && NetFindOwnInterface(destination)
                           ? destination : g_netIf ? g_netIf->ipAddr : 0;
    const uint32_t source = Ipv4Source(s.localIp, destination, primary);
    if (!s.bound) {
        const int error = PublishPort(sockIdx, s.type == SOCK_STREAM ? source : 0, 0,
                                      {s.identity.uid, false});
        if (error) {
            SpinLockRelease(&s.lock);
            return error;
        }
    }
    const auto now = ApicTickCount();
    const auto bindingFlags = IrqSpinLockAcquire(&g_socketRegistryLock);
    auto binding = g_bindings[sockIdx];
    binding.use = PortUse::Connection;
    binding.ip = binding.sourceIp = source;
    binding.peerIp = destination;
    binding.peerPort = addr->sin_port;
    const bool conflict = s.type == SOCK_STREAM && TcpPeerConflicts(sockIdx, binding, now);
    if (!conflict) g_bindings[sockIdx] = binding;
    IrqSpinLockRelease(&g_socketRegistryLock, bindingFlags);
    if (conflict) {
        SpinLockRelease(&s.lock);
        return -99;
    }
    s.localIp = source;
    s.remoteIp = destination;
    s.remotePort = addr->sin_port;
    if (s.type == SOCK_DGRAM) {
        s.connected = true;
        SpinLockRelease(&s.lock);
        return 0;
    }

    // Initialize TCP state
    // Use a simple ISS from the IP ID counter + port for uniqueness
    s.tcpSndIss = static_cast<uint32_t>(__atomic_load_n(&g_ipId, __ATOMIC_RELAXED)) * 12345 +
                  ntohs(s.localPort) * 67890;
    s.tcpSndNxt = s.tcpSndIss + 1;
    s.tcpSndUna = s.tcpSndIss;
    s.tcpRcvNxt = 0;
    s.tcpFinRecv = false;
    s.tcpRstRecv = false;
    s.connectError = 0;
    s.tcpSndWnd  = 65535; // assume full window until server tells us otherwise
    s.tcpFlightControl = {};
    s.tcpSndWl1=s.tcpSndWl2=0;s.tcpSndWlValid=false;
    s.tcpSndWndScale = 0; // no peer scale until SYN-ACK parsed
    s.tcpRcvWndScale = Socket::RX_WINDOW_SCALE;
    s.tcpRxSynTick = ApicTickCount();
    s.tcpRxRightEdgeValid = false;
    s.tcpRxSynGrant = 0;
    s.tcpRxDrained = 0;
    s.tcpState = TcpState::SynSent;
    SpinLockRelease(&s.lock);

    // Send SYN
    // Publish the consumed SYN before local delivery can return its ACK.
    TcpSendSegmentAtSeq(s, s.tcpSndIss, TCP_SYN, nullptr, 0, "connect");

    SerialPrintf("[PROFILE] tcp_connect t=%lums -> %u.%u.%u.%u:%u%s\n",
                 ApicTickCount(),
                 (ntohl(s.remoteIp) >> 24) & 0xFF,
                 (ntohl(s.remoteIp) >> 16) & 0xFF,
                 (ntohl(s.remoteIp) >> 8) & 0xFF,
                 ntohl(s.remoteIp) & 0xFF,
                 ntohs(s.remotePort),
                 SockIsNonblock(sockIdx) ? " (nonblock)" : "");

    // Nonblocking: return immediately, application polls for completion
    if (SockIsNonblock(sockIdx)) {
        return -115; // EINPROGRESS
    }

    Process* self = SchedulerCurrentProcess();
    SocketWaitRegistration registration(s, self);

    // Block until SYN-ACK arrives or timeout (5 second per attempt, 2 attempts)
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt == 1) {
            // Retry SYN
            TcpSendSegmentAtSeq(s, s.tcpSndIss, TCP_SYN, nullptr, 0, "connect-retry");
        }

        uint64_t deadline = ApicTickCount() + 5000;
        while (s.tcpState == TcpState::SynSent && ApicTickCount() < deadline) {
            // A killed connector leaves at once; close tears the socket down.
            if (ProcessFatalPending(self)) return -4;
            SpinLockAcquire(&s.lock);
            SetSocketWaiterLocked(s, self);
            self->wakeupTick = ApicTickCount() + 5000;
            SpinLockRelease(&s.lock);
            SchedulerBlockKillable(self);
        }
        if (ProcessFatalPending(self)) return -4;

        if (s.tcpState == TcpState::Established) {
            SerialPrintf("[PROFILE] tcp_established t=%lums%s\n",
                         ApicTickCount(), attempt ? " (retry)" : "");
            return 0;
        }
        if (s.tcpState == TcpState::Closed || s.tcpRstRecv) {
            SerialPrintf("tcp: connection refused (RST)\n");
            return -111; // ECONNREFUSED
        }
    }

    SerialPrintf("tcp: connect timeout\n");
    s.tcpState = TcpState::Closed;
    return -110; // ETIMEDOUT
}

static int TcpWaitForDataAck(Socket& s, int sockIdx,
                             uint32_t seq, const uint8_t* data, uint32_t len,
                             uint64_t operationDeadline = 0, bool localOnly = false)
{

    Process* self = SchedulerCurrentProcess();
    SocketWaitRegistration registration(s, self);
    uint32_t seqEnd = seq + len;
    uint64_t deadline = operationDeadline ? operationDeadline : ApicTickCount() + 30000;
    uint64_t nextRetransmit = ApicTickCount() + 200;  // 200ms initial RTO (was 1000ms)
    uint32_t retransmits = 0;

    while (true) {
        uint64_t now = ApicTickCount();

        SpinLockAcquire(&s.lock);
        bool acked = TcpSeqAcked(s.tcpSndUna, seqEnd);
        bool closed = s.tcpRstRecv || !TcpCanSendData(s.tcpState);
        if (acked || closed || now >= deadline) {
            Process* waiter = nullptr;
            // Once this call returns, its retransmission bytes are gone. Do
            // not leave a live stream with an unrecoverable sequence hole.
            // An ACK observed under the lock always wins the deadline race.
            if (!acked && !closed) {
                s.tcpState = TcpState::Closed;
                s.connected = false;
                s.tcpRstRecv = true; // report an error, never orderly EOF
                s.connectError = 110; // ETIMEDOUT, available through SO_ERROR
                s.tcpUnackedSegs = 0;
                s.tcpLastDataTick = 0;
                waiter = TakeSocketWaiterLocked(s);
            }
            const uint32_t sndUna = s.tcpSndUna;
            SpinLockRelease(&s.lock);
            if (waiter) {
                __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
                SchedulerUnblock(waiter);
                ProcessUnref(waiter);
            }
            if (acked) return 0;
            if (closed) return -104; // ECONNRESET
            SerialPrintf("tcp: data ACK timeout fd=%d seq=%u end=%u una=%u retx=%u\n",
                         sockIdx, seq, seqEnd, sndUna, retransmits);
            return -110; // ETIMEDOUT
        }

        if (self) {
            SetSocketWaiterLocked(s, self);
            self->wakeupTick = nextRetransmit < deadline
                                   ? nextRetransmit
                                   : deadline;
        }
        SpinLockRelease(&s.lock);

        if (now >= nextRetransmit) {
            retransmits++;
            TcpSendSegmentAtSeq(s, seq, TCP_ACK | TCP_PSH, data, len,
                                "data-retry", localOnly);
            uint64_t backoff = 200ULL << (retransmits < 4 ? retransmits : 4);
            nextRetransmit = now + backoff;
            continue;
        }

        if (!self)
            return 0;
        SchedulerBlock(self);
    }
}

static bool TcpSendInterrupted(Process* self)
{
    const uint64_t pending = ProcessPendingSignals(self) | PosixTimerPending(self);
    const uint64_t mask = __atomic_load_n(&self->sigMask, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&self->terminalPending, __ATOMIC_ACQUIRE) || (pending & ~mask);
}

// A temporary owner reference ensures final close cannot reserve FIN while a
// writer is active or queued. The outer kernel region prevents cancellation
// between releasing the gate and dropping that reference. KMutex itself is
// slot-owned and survives socket payload reset and reuse.
class TcpSendOwnership {
    int index_;
    Process* self_;
    KMutex* gate_;
    bool referenced_ = false, locked_ = false, region_ = false;
    uint64_t finalizationDeadline_ = 0;
public:
    TcpSendOwnership(int index, Process* self, KMutex* gate=nullptr)
        : index_(index), self_(self), gate_(gate ? gate :
            (index>=0 && index<static_cast<int>(MAX_SOCKETS) ? &g_tcpSendGates[index] : nullptr)) {}
    int Acquire(uint64_t deadline, bool boundedFinalize = false) {
        if (boundedFinalize) finalizationDeadline_ = deadline;
        if (!self_) return -11; // KMutex is unavailable outside process context
        SchedulerKernelRegionEnter(self_); region_ = true;
        if (!SockTryRef(index_)) return -1;
        referenced_ = true;
        const bool nonblock = __atomic_load_n(&g_sockets[index_].nonblock, __ATOMIC_ACQUIRE);
        for (;;) {
            if (TcpSendInterrupted(self_)) return -4;
            if (ApicTickCount() >= deadline) return -110;
            if (KMutexTryLock(gate_)) { locked_ = true; return 0; }
            if (nonblock) return -11;
            // Try-lock polling keeps acquisition finite and interruptible;
            // no registry or socket spinlock is held while sleeping.
            uint64_t next = ApicTickCount() + 10;
            self_->wakeupTick = next < deadline ? next : deadline;
            const bool producerProbe=g_tcpSendProbe && gate_==&g_tcpAsyncProducerGates[index_];
            const uint64_t wakeTick=self_->wakeupTick;
            if(producerProbe)TcpProbeAdd(g_tcpSendProbeStats.producerGateWaits);
            SchedulerBlockInterruptible(self_);
            if(producerProbe && ApicTickCount()>=wakeTick)TcpProbeAdd(g_tcpSendProbeStats.producerGateDeadline);
        }
    }
    ~TcpSendOwnership() {
        if (locked_) KMutexUnlock(gate_);
        if (referenced_) {
            if (finalizationDeadline_) SockUnrefBefore(index_, finalizationDeadline_);
            else SockUnref(index_);
        }
        if (region_) SchedulerKernelRegionLeave(self_);
    }
    TcpSendOwnership(const TcpSendOwnership&) = delete;
    TcpSendOwnership& operator=(const TcpSendOwnership&) = delete;
};

struct TcpSendSource {
    const uint8_t* data;
    bool fromUser;
    const TcpSendVector* vectors;
    unsigned count;

    bool Copy(uint8_t* destination, uint32_t offset, uint32_t length) const {
        if (!vectors) {
            uint64_t address;
            if (__builtin_add_overflow(reinterpret_cast<uint64_t>(data), static_cast<uint64_t>(offset), &address)) return false;
            if (fromUser) return CopyFromUser(destination, address, length);
            memcpy(destination, reinterpret_cast<const void*>(address), length);
            return true;
        }
        uint64_t skip = offset;
        for (unsigned i = 0; i < count && length; ++i) {
            if (skip >= vectors[i].length) { skip -= vectors[i].length; continue; }
            const uint64_t available = vectors[i].length - skip;
            const uint32_t part = available < length ? static_cast<uint32_t>(available) : length;
            uint64_t address;
            if (__builtin_add_overflow(vectors[i].base, skip, &address) ||
                !CopyFromUser(destination, address, part)) return false;
            destination += part;
            length -= part;
            skip = 0;
        }
        return length == 0;
    }
};

// Explicitly owned flight state. This object is still strictly call-local:
// it must not outlive the sender, and no worker can refer to its storage.
// The inline allocation keeps the ordinary eight-slot path allocation-free.
struct TcpSendFlightState {
    struct Slot {
        uint8_t bytes[ETH_MTU];
        uint32_t seq = 0, len = 0, retries = 0;
        uint64_t retryAt = 0, firstSendAt = 0;
        bool submitted = false, wasRetried = false;
    } inlineSlots[8]{};
    Slot* slots = inlineSlots;
    void* allocation = nullptr;
    void* queueStorage = nullptr;
    TcpSendQueue queue{};
    bool queueEnabled = false;
    bool configured = false;
    unsigned capacity = 8, head = 0, count = 0, limit = 0;
    uint32_t reserved = 0, submitted = 0, acknowledged = 0;
    int deferredError = 0;

    explicit TcpSendFlightState(unsigned initialLimit) : limit(initialLimit) {}
    bool Allocate() {
        if (configured || !limit || limit > 16) return false;
        configured = true;
        if (limit <= 8) return true;
        capacity = 16;
        allocation = kmalloc(sizeof(Slot)*capacity);
        if (!allocation) return false;
        slots = static_cast<Slot*>(allocation);
        for (unsigned n=0;n<capacity;++n) new (&slots[n]) Slot{};
        return true;
    }
    bool AllocateQueue() {
        if(!configured || queueStorage)return false;
        queueStorage=kmalloc(capacity*ETH_MTU);
        if(!queueStorage)return false;
        queueEnabled=queue.Init(static_cast<uint8_t*>(queueStorage),capacity*ETH_MTU);
        return queueEnabled;
    }
    ~TcpSendFlightState() { if (queueStorage) kfree(queueStorage);if (allocation) kfree(allocation); }
    TcpSendFlightState(const TcpSendFlightState&) = delete;
    TcpSendFlightState& operator=(const TcpSendFlightState&) = delete;
};

// A step owns neither a process nor user buffers. WaitLocked deliberately
// returns with the socket lock held, so the caller can arm its wakeup without
// an ACK arriving between the readiness check and waiter registration.
enum class FlightAction { Again, Copy, WaitLocked, Done };
struct FlightStep { FlightAction action; int result; uint32_t copyLength=0; uint64_t wakeTick=0; };
struct TcpFlightPump {
    Socket& s;
    TcpSendFlightState& state;
    const uint32_t base,len,mss,probeIndex;
    const unsigned initialLimit;
    const bool adaptive, boundedSubmit = false;
    int Finish(int error) {
        auto& reserved=state.reserved;auto& submitted=state.submitted;
        auto& acknowledged=state.acknowledged;auto& count=state.count;
        Process* waiter = nullptr;
        SpinLockAcquire(&s.lock);
        uint32_t delta = s.tcpSndUna - base;
        if (delta <= reserved) acknowledged = delta < submitted ? delta : submitted;
        if (count && (s.tcpSndUna != s.tcpSndNxt || (delta <= reserved && delta > submitted)) &&
            TcpCanSendData(s.tcpState)) {
            s.tcpState = TcpState::Closed;
            s.connected = false;
            s.tcpRstRecv = true;
            s.connectError = error < 0 ? -error : 5;
            s.tcpUnackedSegs = 0;
            s.tcpLastDataTick = 0;
            waiter = TakeSocketWaiterLocked(s);
        }
        SpinLockRelease(&s.lock);
        if (waiter) {
            __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
            SchedulerUnblock(waiter);
            ProcessUnref(waiter);
        }
        return acknowledged ? static_cast<int>(acknowledged) : error;
    }

    FlightStep Step(uint64_t now, uint64_t deadline) {
        using Slot=TcpSendFlightState::Slot;
        Slot* const slots=state.slots;const unsigned capacity=state.capacity;
        auto& head=state.head;auto& count=state.count;auto& limit=state.limit;
        auto& reserved=state.reserved;auto& submitted=state.submitted;auto& acknowledged=state.acknowledged;
        auto& deferredError=state.deferredError;
        SpinLockAcquire(&s.lock);
        const uint32_t una = s.tcpSndUna;
        uint32_t delta = una - base;
        if (delta <= reserved && delta > submitted) {
            SpinLockRelease(&s.lock);
            return {FlightAction::Done,Finish(-5)}; // ACK crossed a locally rejected reservation
        }
        if (delta <= submitted && delta > acknowledged) {
            if(state.queueEnabled && !state.queue.Retire(delta-acknowledged)) {
                SpinLockRelease(&s.lock);return {FlightAction::Done,Finish(-5)};
            }
            if (adaptive) s.tcpFlightControl.Ack(delta-acknowledged, mss,initialLimit);
            if (g_tcpSendProbe) TcpProbeAdd(g_tcpSendProbeStats.acked,delta-acknowledged);
            acknowledged = delta;
        }
        while (count && TcpSeqAcked(una, slots[head].seq + slots[head].len)) {
            if (g_tcpSendProbe && slots[head].submitted && !slots[head].wasRetried &&
                g_tcpSendProbeAck[probeIndex].una==una &&
                g_tcpSendProbeAck[probeIndex].tick>=slots[head].firstSendAt &&
                now>=g_tcpSendProbeAck[probeIndex].tick) {
                TcpProbeAdd(g_tcpSendProbeStats.samples);
                TcpProbeAdd(g_tcpSendProbeStats.rttTicks,g_tcpSendProbeAck[probeIndex].tick-slots[head].firstSendAt);
                TcpProbeAdd(g_tcpSendProbeStats.resumeTicks,now-g_tcpSendProbeAck[probeIndex].tick);
            }
            head = (head + 1) % capacity;
            --count;
        }
        if (!TcpCanSendData(s.tcpState) || s.tcpRstRecv) {
            SpinLockRelease(&s.lock);
            return {FlightAction::Done,acknowledged ? static_cast<int>(acknowledged) : -104};
        }
        if (deferredError && !count) {
            SpinLockRelease(&s.lock);
            return {FlightAction::Done,acknowledged ? static_cast<int>(acknowledged) : deferredError};
        }
        if (acknowledged == len) { SpinLockRelease(&s.lock); return {FlightAction::Done,static_cast<int>(acknowledged)}; }
        if (now >= deadline) {
            SpinLockRelease(&s.lock);
            return {FlightAction::Done,Finish(-110)};
        }

        // A reserved-but-unsubmitted entry must be retried before another
        // sequence range is allocated. On RTO send only the oldest suffix.
        int unsentIndex = -1;
        for (unsigned n=0;n<count;++n) {
            const unsigned index = (head+n)%capacity;
            if (!slots[index].submitted) { unsentIndex = static_cast<int>(index); break; }
        }
        int sendIndex = -1;
        // A repeatedly busy local NIC must not starve an older packet's RTO.
        if (count && slots[head].submitted && now >= slots[head].retryAt)
            sendIndex = static_cast<int>(head);
        if (sendIndex < 0 && unsentIndex >= 0 && now >= slots[unsentIndex].retryAt) {
            const Slot& slot = slots[unsentIndex];
            const uint32_t before = slot.seq - una;
            uint32_t window = s.tcpSndWnd;
            if (adaptive && window > s.tcpFlightControl.cwnd) window = s.tcpFlightControl.cwnd;
            if (before <= window && slot.len <= window-before) sendIndex = unsentIndex;
        }
        if (sendIndex >= 0) {
            Slot& slot = slots[sendIndex];
            const uint32_t offset = TcpSeqAfter(una, slot.seq) ? una - slot.seq : 0;
            const uint32_t seq = slot.seq + offset, bytes = slot.len - offset;
            const auto snapshot = CaptureTcpTxLocked(s);
            const bool retry = slot.submitted;
            if (retry) {
                if (g_tcpSendProbe) { slot.wasRetried=true;TcpProbeAdd(g_tcpSendProbeStats.retries); }
                if (adaptive) s.tcpFlightControl.Loss(mss,initialLimit);
                else limit = 1;
            } else if (g_tcpSendProbe) slot.firstSendAt=now;
            SpinLockRelease(&s.lock);
            const int result = TcpSendSnapshot(s, snapshot, seq, TCP_ACK | TCP_PSH,
                                               slot.bytes + offset, bytes, retry ? "flight-retry" : "flight-submit",
                                               !boundedSubmit && g_tcpAsyncNeighbor,false,boundedSubmit ? deadline : 0);
            const uint64_t after = ApicTickCount();
            if (!result) {
                if (!retry) submitted += slot.len;
                else ++slot.retries;
                slot.submitted = true;
                if (g_tcpSendProbe && !retry) {
                    TcpProbeAdd(g_tcpSendProbeStats.submitted,slot.len);
                    SpinLockAcquire(&s.lock);
                    const uint32_t probeDelta=s.tcpSndUna-base;
                    const uint32_t probeAcked=probeDelta<=submitted?probeDelta:acknowledged;
                    TcpProbeMax(g_tcpSendProbeStats.maxOutstanding,submitted-probeAcked);
                    SpinLockRelease(&s.lock);
                }
                const uint32_t shift = slot.retries < 4 ? slot.retries : 4;
                slot.retryAt = after + (200ULL << shift);
            } else if (result == -11) {
                if (g_tcpSendProbe) TcpProbeAdd(g_tcpSendProbeStats.busy);
                slot.retryAt = after + (g_tcpAsyncFastLocalRetry ? 1 : 10);
            } else return {FlightAction::Done,Finish(result < 0 ? result : -5)};
            return {FlightAction::Again,0};
        }

        const uint32_t outstanding = s.tcpSndNxt - una;
        uint32_t credit = s.tcpSndWnd > outstanding ? s.tcpSndWnd - outstanding : 0;
        if (adaptive) {
            const uint32_t congestionCredit = s.tcpFlightControl.cwnd > outstanding ? s.tcpFlightControl.cwnd-outstanding : 0;
            if (credit > congestionCredit) credit = congestionCredit;
        }
        // Do not stage another entry while any reservation has not reached
        // the NIC. In particular, never build a hole behind local EAGAIN.
        if (!deferredError && reserved < len && count < limit && credit && unsentIndex < 0) {
            uint32_t chunk = len - reserved;
            if (chunk > mss) chunk = mss;
            if (chunk > credit) chunk = credit;
            SpinLockRelease(&s.lock);
            return {FlightAction::Copy,0,chunk};
        }

        // Another reader can replace the shared waiter, so do not rely on a
        // window update wakeup alone for forward progress.
        uint64_t wake = now + 20;
        if (g_tcpSendProbe && unsentIndex<0) {
            if (reserved==len && count) TcpProbeAdd(g_tcpSendProbeStats.drainWaits);
            if (reserved<len) {
                if (count>=limit) TcpProbeAdd(g_tcpSendProbeStats.slotWaits);
                if (s.tcpSndWnd<=outstanding) TcpProbeAdd(g_tcpSendProbeStats.peerWindowWaits);
                if (adaptive && s.tcpFlightControl.cwnd<=outstanding) TcpProbeAdd(g_tcpSendProbeStats.congestionWaits);
            }
        }
        if (deadline < wake) wake = deadline;
        if (count && slots[head].retryAt > now && slots[head].retryAt < wake) wake = slots[head].retryAt;
        if (unsentIndex >= 0 && slots[unsentIndex].retryAt > now && slots[unsentIndex].retryAt < wake) wake = slots[unsentIndex].retryAt;
        // Caller must install its wait mechanism and release s.lock.
        return {FlightAction::WaitLocked,0,0,wake};
    }
};

// Every exit retires reservations or closes the stream before call-local state is destroyed.
static int TcpSendPacketFlight(Socket& s, Process* self, const TcpSendSource& source,
                                  uint32_t len, uint32_t mss,
                                  uint64_t deadline, unsigned initialLimit, bool adaptive, bool boundedSubmit=false)
{
    TcpSendFlightState state(initialLimit);
    if (!state.Allocate()) return -12;
    if (!boundedSubmit && g_tcpQueueStage && !state.AllocateQueue()) return -12;
    using Slot = TcpSendFlightState::Slot;
    Slot* const slots=state.slots;
    const unsigned capacity=state.capacity;
    auto& head=state.head;auto& count=state.count;
    auto& reserved=state.reserved;
    auto& deferredError=state.deferredError;
    const auto probeIndex=static_cast<uint32_t>(&s-g_sockets);
    if (g_tcpSendProbe) {
        TcpProbeAdd(g_tcpSendProbeStats.calls);TcpProbeAdd(g_tcpSendProbeStats.bytes,len);
        if (len<=mss) TcpProbeAdd(g_tcpSendProbeStats.smallCalls);
        else if (len<=8*mss) TcpProbeAdd(g_tcpSendProbeStats.mediumCalls);
        else TcpProbeAdd(g_tcpSendProbeStats.largeCalls);
    }
    SpinLockAcquire(&s.lock);
    const uint32_t base = s.tcpSndNxt;
    const bool workerSeparate=g_tcpSeparateWorkerWaiter && self && g_tcpProbeWorker[probeIndex]==self;
    if (adaptive) s.tcpFlightControl.Init(mss,initialLimit);
    SpinLockRelease(&s.lock);
    SocketWaitRegistration registration(s, self,workerSeparate);

    TcpFlightPump pump{s,state,base,len,mss,probeIndex,initialLimit,adaptive,boundedSubmit};
    for (;;) {
        if (TcpSendInterrupted(self)) return pump.Finish(-4);
        const FlightStep outcome=pump.Step(ApicTickCount(),deadline);
        if (outcome.action==FlightAction::Done) return outcome.result;
        if (outcome.action==FlightAction::WaitLocked) {
            const bool workerProbe=g_tcpSendProbe && g_tcpProbeWorker[probeIndex]==self;
            if(workerProbe) {
                g_tcpProbeWorkerWaiting[probeIndex]=true;
                g_tcpProbeWorkerDisplaced[probeIndex]=false;
                TcpProbeAdd(g_tcpSendProbeStats.workerWaits);
            }
            if(workerSeparate)SetTcpWorkerWaiterLocked(probeIndex,self);
            else SetSocketWaiterLocked(s,self);
            self->wakeupTick=outcome.wakeTick;
            SpinLockRelease(&s.lock);SchedulerBlockInterruptible(self);
            if(workerProbe || workerSeparate) {
                if(workerProbe && ApicTickCount()>=outcome.wakeTick)TcpProbeAdd(g_tcpSendProbeStats.workerDeadlineWakeups);
                SpinLockAcquire(&s.lock);
                if(workerSeparate && g_tcpWorkerWaiter[probeIndex]==self)SetTcpWorkerWaiterLocked(probeIndex,nullptr);
                if(workerProbe) {
                    g_tcpProbeWorkerWaiting[probeIndex]=false;
                    g_tcpProbeWorkerDisplaced[probeIndex]=false;
                }
                SpinLockRelease(&s.lock);
            }
        }
        if (outcome.action!=FlightAction::Copy) continue;

        // The syscall caller owns the source and flight state. Copy before
        // reserving sequence space; neither the socket lock nor a worker
        // holds user memory. Recheck peer and congestion credit afterward.
        uint32_t chunk=outcome.copyLength;
        Slot& slot=slots[(head+count)%capacity];
        if (!source.Copy(slot.bytes,reserved,chunk)) {
            if (count) { deferredError=-14; continue; }
            return pump.Finish(-14);
        }
        if (TcpSendInterrupted(self)) return pump.Finish(-4);
        if (ApicTickCount()>=deadline) return pump.Finish(-110);
        SpinLockAcquire(&s.lock);
        if (!TcpCanSendData(s.tcpState) || s.tcpRstRecv) {
            SpinLockRelease(&s.lock); return pump.Finish(-104);
        }
        const uint32_t currentOutstanding=s.tcpSndNxt-s.tcpSndUna;
        uint32_t currentCredit=s.tcpSndWnd>currentOutstanding ? s.tcpSndWnd-currentOutstanding : 0;
        if (adaptive) {
            const uint32_t congestionCredit=s.tcpFlightControl.cwnd>currentOutstanding ? s.tcpFlightControl.cwnd-currentOutstanding : 0;
            if (currentCredit>congestionCredit) currentCredit=congestionCredit;
        }
        if (chunk>currentCredit) chunk=currentCredit;
        if (!chunk) { SpinLockRelease(&s.lock); continue; }
        if(state.queueEnabled && (state.queue.Append(slot.bytes,chunk)!=chunk ||
                                  state.queue.ReserveCopy(slot.bytes,chunk)!=chunk)) {
            SpinLockRelease(&s.lock);return pump.Finish(-5);
        }
        slot.seq=s.tcpSndNxt;slot.len=chunk;slot.retries=0;
        slot.submitted=false;slot.wasRetried=false;slot.retryAt=0;
        s.tcpSndNxt+=chunk;reserved+=chunk;++count;
        SpinLockRelease(&s.lock);
    }
}

static int SockSendImpl(int sockIdx, const TcpSendSource& source, uint32_t len,
                        uint64_t operationDeadline=0, bool boundedSubmit=false)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    Process* self = SchedulerCurrentProcess();
    const uint64_t deadline = operationDeadline ? operationDeadline : ApicTickCount() + 30000;
    TcpSendOwnership ownership(sockIdx, self);
    const int acquire = ownership.Acquire(deadline, boundedSubmit);
    if (acquire) return acquire;

    Socket& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    const bool stream = s.type == SOCK_STREAM;
    const bool canSend = TcpCanSendData(s.tcpState);
    const auto state = s.tcpState;
    const uint32_t mss = TcpEgressLimit(s.tcpPeerMss, g_tcpEgressCeiling);
    SpinLockRelease(&s.lock);
    if (!stream) return -95;
    if (!canSend) {
        SerialPrintf("tcp: SockSend refused: state=%d (send direction closed) fd=%d\n",
                     (int)state, sockIdx);
        return -104; // ECONNRESET
    }

    uint32_t sent = 0;
    uint8_t staged[ETH_MTU];
    if (!mss || mss > sizeof(staged)) return -22;
    if (boundedSubmit && len)
        return TcpSendPacketFlight(s, self, source, len, mss, deadline, 1, false, true);
    if (!operationDeadline && (g_tcpTwoPacketFlight || g_tcpFourPacketFlight || g_tcpAdaptiveFlight) && len)
        return TcpSendPacketFlight(s, self, source, len, mss, deadline,
                                   g_tcpAdaptiveFlight ? (g_tcpAdaptiveFlight16?16:8) : g_tcpFourPacketFlight ? 4 : 2,
                                   g_tcpAdaptiveFlight);

    // Snapshot the negotiated MSS; never hold the socket lock across network
    // submission or an ACK wait. The optional ceiling is boot-time immutable.
    const bool localOnly = operationDeadline != 0;
    while (sent < len) {
        if (TcpSendInterrupted(self)) return sent ? static_cast<int>(sent) : -4;
        if (ApicTickCount() >= deadline) return sent ? static_cast<int>(sent) : -110;
        uint32_t chunk = len - sent;
        if (chunk > mss) chunk = mss;

        // Keep the transmitted bytes stable through the ACK/retry cycle.
        // Stage before reserving sequence space so faults cannot leave a gap.
        if (!source.Copy(staged, sent, chunk)) return sent ? static_cast<int>(sent) : -14;

        if (TcpSendInterrupted(self)) return sent ? static_cast<int>(sent) : -4;
        if (ApicTickCount() >= deadline) return sent ? static_cast<int>(sent) : -110;

        SpinLockAcquire(&s.lock);
        if (!TcpCanSendData(s.tcpState)) {
            SpinLockRelease(&s.lock);
            return sent ? static_cast<int>(sent) : -104;
        }
        uint32_t seq = s.tcpSndNxt;
        s.tcpSndNxt += chunk;
        SpinLockRelease(&s.lock);
        TcpSendSegmentAtSeq(s, seq, TCP_ACK | TCP_PSH, staged, chunk, "data",
                            localOnly);

        int ackStatus = TcpWaitForDataAck(s, sockIdx, seq, staged, chunk, deadline, localOnly);
        if (ackStatus != 0)
            return sent ? static_cast<int>(sent) : ackStatus;

        sent += chunk;

        // Yield after each ACKed segment to let peer responses run without spinning.
        SchedulerYield();

        // An ACKed write stays successful even if the peer's response FIN
        // arrived during the yield. Return accepted bytes on a later reset.
        SpinLockAcquire(&s.lock);
        const bool stillOpen = TcpCanSendData(s.tcpState);
        SpinLockRelease(&s.lock);
        if (!stillOpen) return static_cast<int>(sent);
    }

    return static_cast<int>(sent);
}

#include "tcp_async_send.inc"

int SockSend(int sockIdx, const void* buf, uint32_t len)
{
    const TcpSendSource source{static_cast<const uint8_t*>(buf), false, nullptr, 0};
    return g_tcpAsyncSend ? TcpSendAsync(sockIdx,source,len) : SockSendImpl(sockIdx,source,len);
}

int SockSendUntil(int sockIdx, const void* buf, uint32_t len, uint64_t deadline)
{
    if (!deadline) return -22;
    const TcpSendSource source{static_cast<const uint8_t*>(buf), false, nullptr, 0};
    return SockSendImpl(sockIdx, source, len, deadline);
}

int SockSendBefore(int sockIdx, const void* buf, uint32_t len, uint64_t deadline)
{
    if (!deadline) return -22;
    const TcpSendSource source{static_cast<const uint8_t*>(buf), false, nullptr, 0};
    return SockSendImpl(sockIdx, source, len, deadline, true);
}

int SockSendUser(int sockIdx, uint64_t address, uint32_t len)
{
    const TcpSendSource source{reinterpret_cast<const uint8_t*>(address), true, nullptr, 0};
    return g_tcpAsyncSend ? TcpSendAsync(sockIdx,source,len) : SockSendImpl(sockIdx,source,len);
}

int SockSendUserVector(int sockIdx, const TcpSendVector* vectors, unsigned count, uint32_t len)
{
    const TcpSendSource source{nullptr, true, vectors, count};
    return g_tcpAsyncSend ? TcpSendAsync(sockIdx,source,len) : SockSendImpl(sockIdx,source,len);
}

// Grow when the app drains most of a window within two measured RTTs.
static uint32_t TcpReceiveGrowthLocked(Socket& s, uint32_t read, uint64_t now)
{
    if (s.rxUserLimit || !s.tcpRcvWndScale || !s.tcpRxRtt ||
        s.tcpState != TcpState::Established || s.rxLimit >= Socket::RX_MAX ||
        s.rxLimit >= g_tcpReceiveWindowCap) return 0;

    if (!s.tcpRxDrained || TcpTimerElapsed(now, s.tcpRxDrainStart, 2 * s.tcpRxRtt)) {
        s.tcpRxDrainStart = now;
        s.tcpRxDrained = 0;
    }
    s.tcpRxDrained += read;
    if (s.tcpRxDrained < s.rxLimit - s.rxLimit / 4) return 0;
    s.tcpRxDrained = 0;
    return s.rxLimit * 2 < Socket::RX_MAX ? s.rxLimit * 2 : Socket::RX_MAX;
}

// SO_RCVTIMEO: absolute receive deadline in ApicTickCount ms, 0 = none.
static uint64_t SocketReceiveDeadline(const Socket& s)
{
    const uint32_t timeout = __atomic_load_n(&s.rcvTimeoutMs, __ATOMIC_RELAXED);
    return timeout ? ApicTickCount() + timeout : 0;
}

// Blocked receivers recheck every 100 ms (a competing poller may own the
// single waiter slot) and no later than their deadline.
static uint64_t SocketReceiveWakeTick(uint64_t deadline)
{
    const uint64_t recheck = ApicTickCount() + 100;
    return deadline && deadline < recheck ? deadline : recheck;
}

// A blocked receiver returns EINTR for a deliverable signal, and always when
// its group is being terminated (SIGKILL, fatal signal, exit_group). Those
// waits are killable: SchedulerMarkTerminated resumes them at once.
static bool SocketReceiveInterrupted(Process* self)
{
    if (ProcessFatalPending(self)) return true;
    const uint64_t pending = __atomic_load_n(&self->sigPending, __ATOMIC_ACQUIRE) |
                             PosixTimerPending(self);
    return (pending & ~__atomic_load_n(&self->sigMask, __ATOMIC_ACQUIRE)) != 0;
}

int SockSetReceiveTimeout(int sockIdx, uint32_t milliseconds)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[sockIdx]) return -9;
    __atomic_store_n(&g_sockets[sockIdx].rcvTimeoutMs, milliseconds, __ATOMIC_RELAXED);
    return 0;
}

int SockGetReceiveTimeout(int sockIdx, uint32_t* milliseconds)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[sockIdx]) return -9;
    *milliseconds = __atomic_load_n(&g_sockets[sockIdx].rcvTimeoutMs, __ATOMIC_RELAXED);
    return 0;
}

int SockShutdown(int sockIdx, int how)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[sockIdx]) return -9;
    Socket& s = g_sockets[sockIdx];
    SpinLockAcquire(&s.lock);
    if (how == 0 || how == 2) s.rxShutdown = true;
    if (how == 1 || how == 2) s.txShutdown = true;
    const bool connected = s.type == SOCK_STREAM
        ? s.tcpState != TcpState::Closed && s.tcpState != TcpState::Listen
        : s.connected;
    // Wake a blocked receiver or poller: the socket now reads EOF.
    Process* waiter = TakeSocketWaiterLocked(s);
    SpinLockRelease(&s.lock);
    if (waiter) {
        __atomic_store_n(&waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
        SchedulerUnblock(waiter);
        ProcessUnref(waiter);
    }
    // Linux sets the flags and wakes waiters even when it reports ENOTCONN
    // (the idiom for waking a thread blocked on an unconnected UDP socket).
    return connected ? 0 : -107;
}

int SockRecvFromWait(int sockIdx, void* buf, uint32_t len, SockAddrIn* src,
                     uint32_t flags, uint32_t* fullLength)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[sockIdx]) return -1;
    Socket& s = g_sockets[sockIdx];
    if (s.type != SOCK_DGRAM) return -95;
    const bool dontwait = (flags & SOCK_RECV_DONTWAIT) != 0;
    const bool peek = (flags & SOCK_RECV_PEEK) != 0;
    Process* self = SchedulerCurrentProcess();
    const uint64_t deadline = SocketReceiveDeadline(s);
    for (;;) {
        const int result = SockRecvFrom(sockIdx, buf, len, src, peek, fullLength);
        if (result != -11) return result;
        const bool interrupted = self && SocketReceiveInterrupted(self); // takes the timer lock
        SpinLockAcquire(&s.lock);
        if (s.rxCount) { SpinLockRelease(&s.lock); continue; } // raced with delivery
        // Queued datagrams come first; after SHUT_RD an empty queue is EOF.
        const int error = s.rxShutdown ? 0 :
            (dontwait || !self || (deadline && ApicTickCount() >= deadline)) ? -11 : 1;
        if (error != 1) {
            SpinLockRelease(&s.lock);
            if (!error && fullLength) *fullLength = 0;
            return error;
        }
        if (interrupted) { SpinLockRelease(&s.lock); return -4; }
        SetSocketWaiterLocked(s, self);
        self->wakeupTick = SocketReceiveWakeTick(deadline);
        SpinLockRelease(&s.lock);
        SchedulerBlockKillable(self);
        SpinLockAcquire(&s.lock);
        if (s.pollWaiter == self) SetSocketWaiterLocked(s, nullptr);
        SpinLockRelease(&s.lock);
        if (SocketReceiveInterrupted(self)) return -4;
    }
}

int SockRecv(int sockIdx, void* buf, uint32_t len, bool dontwait)
{
    return SockRecvFlags(sockIdx, buf, len, dontwait ? SOCK_RECV_DONTWAIT : 0);
}

int SockRecvFlags(int sockIdx, void* buf, uint32_t len, uint32_t flags, uint32_t offset)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;

    Socket& s = g_sockets[sockIdx];
    if (s.type != SOCK_STREAM) return -95;
    if (!len) return 0;

    const bool dontwait = (flags & SOCK_RECV_DONTWAIT) != 0;
    const bool peek = (flags & SOCK_RECV_PEEK) != 0;
    const bool peekAll = peek && (flags & SOCK_RECV_WAITALL) && !dontwait;
    if (!peek) offset = 0;

    // Test readiness, install the waiter and consume under the same lock.
    // Competing readers can drain a prior readiness indication; keep waiting
    // against the original deadline instead of manufacturing an early timeout.
    // A blocking receive waits indefinitely (an idle connection is normal)
    // unless SO_RCVTIMEO is set, which ends the wait with EAGAIN as on Linux.
    Process* self=SchedulerCurrentProcess();
    const uint64_t deadline=SocketReceiveDeadline(s);
    bool settle = false; // MSG_PEEK|MSG_WAITALL: stop waiting, peek what is queued
    for (;;) {
        SpinLockAcquire(&s.lock);
        const uint32_t queued = s.rxCount > offset ? s.rxCount - offset : 0;
        const bool final = s.tcpRstRecv || s.tcpFinRecv || s.rxShutdown || s.tcpState == TcpState::Closed;
        const bool expired = deadline && ApicTickCount() >= deadline;
        // retain the lock through the ring copy below
        if (queued && (!peekAll || settle || queued >= len || final || !self ||
                       TcpReceiveFree(s) == 0 || expired)) break;
        if (!queued) {
            // Queued bytes come first; then RST, then EOF (FIN or SHUT_RD).
            const int error=s.tcpRstRecv?-104:
                (s.tcpFinRecv || s.rxShutdown || s.tcpState==TcpState::Closed)?0:
                (dontwait || !self || expired)?-11:1;
            if(error!=1) {
                SpinLockRelease(&s.lock);
                return error;
            }
        }
        if (ProcessFatalPending(self)) { SpinLockRelease(&s.lock); return -4; }
        SetSocketWaiterLocked(s, self);
        self->wakeupTick=SocketReceiveWakeTick(deadline);
        SpinLockRelease(&s.lock);
        SchedulerBlockKillable(self);
        SpinLockAcquire(&s.lock);
        if(s.pollWaiter==self)SetSocketWaiterLocked(s, nullptr);
        const bool partial = peekAll && s.rxCount > offset;
        SpinLockRelease(&s.lock);
        if (ProcessFatalPending(self)) return -4;
        if(SocketReceiveInterrupted(self)) {
            // Linux returns the bytes a waiting MSG_WAITALL peek already has.
            if (!partial) return -4;
            settle = true;
        }
    }

    // A peek copies from the ring and changes nothing else: no consumption,
    // no window growth accounting and no window-update ACK.
    if (peek) {
        const uint32_t copyLen = TcpPeekReceived(s, buf, len, offset);
        SpinLockRelease(&s.lock);
        return static_cast<int>(copyLen);
    }

    // Stream read — no framing, just read bytes from the resident kernel ring.
    // Capture free space BEFORE consuming, to decide whether window was constrained.
    // SOCK_RECV_DISCARD passes a null destination: the ring skips the bytes.
    uint32_t freeBefore = TcpReceiveFree(s);
    const uint32_t copyLen = TcpConsumeReceived(s, (flags & SOCK_RECV_DISCARD) ? nullptr : buf, len);
    uint32_t freeAfter = TcpReceiveFree(s);
    const uint32_t growth = TcpReceiveGrowthLocked(s, copyLen, ApicTickCount());
    TcpState stateSnap = s.tcpState;
    SpinLockRelease(&s.lock);

    // Send a window update ACK only when:
    //   1. The receive window was constrained (< 2 MSS of free space), AND
    //   2. It has now opened up enough for the server to send another segment.
    // During normal flow where the buffer is not near-full, no ACK is needed —
    // HandleTcp already ACKed each incoming segment as it arrived.
    // This prevents ACK storms when the application reads in MSS-sized chunks.
    static constexpr uint32_t MSS = 1460;
    bool wasConstrained = freeBefore < 2 * MSS;
    bool nowOpen        = freeAfter  >= MSS;
    if (growth || (wasConstrained && nowOpen && stateSnap == TcpState::Established)) {
        // Pin the existing socket only for the unlocked send and its possible
        // retry scheduling, not for the blocking receive loop above.
        SocketBorrow borrow(static_cast<uint32_t>(sockIdx));
        if (borrow) {
            if (growth) SetSocketRxLimit(s, growth, false);
            if (wasConstrained && nowOpen && stateSnap == TcpState::Established &&
                TcpSendSegment(s, TCP_ACK, nullptr, 0, "wnd-update")) TcpRequeueFailedAck(s);
        }
    }

    return static_cast<int>(copyLen);
}

bool SockIsStream(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    if (!g_sockUsed[sockIdx]) return false;
    return g_sockets[sockIdx].type == SOCK_STREAM;
}

int SockGetType(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;
    return g_sockets[sockIdx].type;
}

int SockGetProtocol(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;
    return g_sockets[sockIdx].protocol;
}

void SockGetLocal(int sockIdx, uint32_t* ip, uint16_t* port)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;
    Socket& s = g_sockets[sockIdx];
    if (ip)   *ip   = s.localIp;
    if (port) *port = s.localPort;
}

void SockGetRemote(int sockIdx, uint32_t* ip, uint16_t* port)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    if (!g_sockUsed[sockIdx]) return;
    Socket& s = g_sockets[sockIdx];
    if (ip)   *ip   = s.remoteIp;
    if (port) *port = s.remotePort;
}

bool SockPollReady(int sockIdx, bool checkRead, bool checkWrite)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return false;
    if (!g_sockUsed[sockIdx]) return false;

    Socket& s = g_sockets[sockIdx];

    // Poll network to process any pending packets
    if (g_netIf && g_netIf->poll) g_netIf->poll(g_netIf);

    if (checkRead) {
        // A half-open SYN is queued for retransmission/lifetime tracking,
        // but accept cannot return it before the final handshake ACK.
        if (s.listening) {
            bool ready = false;
            uint64_t flags = IrqSpinLockAcquire(&g_acceptQueueLock);
            for (int i = 0; i < s.acceptQueueCount && !ready; ++i) {
                const int childIdx = s.acceptQueue[i];
                if (childIdx < 0 || childIdx >= static_cast<int>(MAX_SOCKETS) || !g_sockUsed[childIdx]) continue;
                Socket& child = g_sockets[childIdx];
                SpinLockAcquire(&child.lock);
                ready = TcpCanAccept(child);
                SpinLockRelease(&child.lock);
            }
            IrqSpinLockRelease(&g_acceptQueueLock, flags);
            return ready;
        }
        if (s.rxCount > 0) return true;
        if (s.tcpFinRecv) return true; // EOF is readable
        if (s.rxShutdown) return true; // SHUT_RD: reads return EOF
        if (s.tcpRstRecv) return true; // RST is readable (returns ECONNRESET)
        if (s.type == SOCK_STREAM &&
            s.tcpState != TcpState::Established &&
            s.tcpState != TcpState::SynSent &&
            s.tcpState != TcpState::Listen) return true; // closed/error
    }
    if (checkWrite) {
        if (s.type == SOCK_DGRAM) return true; // UDP always writable
        if (g_tcpAsyncSend && s.type==SOCK_STREAM) {
            SpinLockAcquire(&s.lock);
            const bool pending=s.tcpState==TcpState::SynSent || s.tcpState==TcpState::SynRecv || s.tcpState==TcpState::Listen;
            const bool ready=!pending && (!TcpCanSendData(s.tcpState) || s.tcpRstRecv ||
                (g_tcpAsyncJobs[sockIdx] ? g_tcpAsyncJobs[sockIdx]->queue.Free()>0 :
                 __atomic_load_n(&g_tcpAsyncWorkers,__ATOMIC_ACQUIRE)<TCP_ASYNC_WORKER_LIMIT));
            SpinLockRelease(&s.lock);return ready;
        }
        if (s.type == SOCK_STREAM && s.tcpState == TcpState::Established)
            return true;
    }
    return false;
}

void SockPollGenerations(int sockIdx, uint64_t* in, uint64_t* out)
{
    *in = *out = 0;
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return;
    const uint64_t generation = __atomic_load_n(&g_sockets[sockIdx].pollGeneration, __ATOMIC_ACQUIRE);
    *in = generation;
    // Asynchronous-send admission also depends on the shared worker pool.
    *out = generation + TcpAsyncPoolGeneration();
}

bool SockPollHangup(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return true;
    if (!g_sockUsed[sockIdx]) return true;

    Socket& s = g_sockets[sockIdx];
    if (s.type != SOCK_STREAM) return false;


    SpinLockAcquire(&s.lock);
    bool hungUp = s.tcpFinRecv || s.tcpRstRecv ||
                  (s.tcpState != TcpState::Established &&
                   s.tcpState != TcpState::SynSent &&
                   s.tcpState != TcpState::Listen);

    // Idle timeout: if we're Established, have received at least one data
    // packet (tcpLastRxTick != 0), but no data has arrived in 60 seconds,
    // the connection is effectively dead.  Report POLLHUP so poll()/select()
    // callers (e.g. curl) notice instead of blocking indefinitely.
    // This prevents the 24h stall seen in nix-install where a TCP connection
    // silently stops delivering data and curl's --max-time can't fire because
    // it relies on poll() returning.
    static constexpr uint64_t TCP_IDLE_TIMEOUT_MS = 60000;
    const uint64_t now = ApicTickCount();
    if (!hungUp && s.tcpState == TcpState::Established &&
        s.tcpLastRxTick != 0 &&
        TcpTimerElapsed(now, s.tcpLastRxTick, TCP_IDLE_TIMEOUT_MS))
    {
        // Readiness can be queried repeatedly: do not log on every poll while
        // holding the socket lock. In particular, backwards time must never
        // synthesize an enormous unsigned idle duration and a false hangup.
        hungUp = true;
    }
    SpinLockRelease(&s.lock);
    return hungUp;
}

uint32_t SockRxCount(int sockIdx)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return 0;
    if (!g_sockUsed[sockIdx]) return 0;
    return g_sockets[sockIdx].rxCount;
}

int SockListen(int sockIdx, int backlog, SocketBindActor actor)
{
    SocketBorrow borrow(sockIdx);
    if (!borrow) return -9;
    auto& socket = g_sockets[sockIdx];
    if (socket.type != SOCK_STREAM) return -95;
    const auto queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
    SpinLockAcquire(&socket.lock);
    int error = 0;
    if (BridgeBindDenied(socket,socket.localPort,actor)) error = -13;
    else if (socket.tcpState != TcpState::Closed && socket.tcpState != TcpState::Listen) error = -22;
    else if (!socket.bound) error = PublishPort(sockIdx, 0, 0, actor);
    if (!error && !socket.listening) {
        const auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
        auto& binding = g_bindings[sockIdx];
        if (PortConflicts(sockIdx, binding, ApicTickCount(), false)) {
            error = -98;
        } else {
            binding.use = PortUse::Listen;
            socket.listening = true;
            socket.tcpState = TcpState::Listen;
            socket.listenSockIdx = -1;
        }
        IrqSpinLockRelease(&g_socketRegistryLock, flags);
    }
    if (!error)
        socket.listenBacklog = backlog > Socket::ACCEPT_QUEUE_MAX
                             ? Socket::ACCEPT_QUEUE_MAX : (backlog < 1 ? 1 : backlog);
    SpinLockRelease(&socket.lock);
    IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
    return error;
}

int SockAccept(int sockIdx, SockAddrIn* addr, bool* peerLocalIngress)
{
    if (sockIdx < 0 || sockIdx >= static_cast<int>(MAX_SOCKETS)) return -1;
    if (!g_sockUsed[sockIdx]) return -1;

    Socket& s = g_sockets[sockIdx];
    if (!s.listening) return -1;

    // Drive the network stack a handful of times with proper yields so we
    // don't monopolise the CPU if no client is pending.  Real wakeup on
    // SYN arrival would be ideal, but this is good enough until we wire
    // per-socket wait queues.  The old 50000-iteration busy loop with a
    // 1000-iter volatile spin burned ~30–50 ms per call and showed up as
    // 17% of non-idle kernel time during a nix install.
    for (int attempt = 0; attempt < 16; attempt++)
    {
        if (g_netIf && g_netIf->poll) g_netIf->poll(g_netIf);

        // Queue entries own one reference until accepted or discarded.
        // FIN after handshake is still accept-able: drain buffered bytes and
        // report EOF normally. Reset/Closed entries cannot become Established.
        int retired[Socket::ACCEPT_QUEUE_MAX];
        int retiredCount = 0;
        int accepted = -1;
        uint64_t queueFlags = IrqSpinLockAcquire(&g_acceptQueueLock);
        for (bool remoteOnly = BridgeCommandListener(s); ; remoteOnly = false) {
            for (int qi = 0; qi < s.acceptQueueCount;) {
                int childIdx = s.acceptQueue[qi];
                bool valid = childIdx >= 0 && childIdx < static_cast<int>(MAX_SOCKETS) && g_sockUsed[childIdx];
                bool discard = !valid;
                bool accept = false;
                if (valid) {
                    Socket& child = g_sockets[childIdx];
                    SpinLockAcquire(&child.lock);
                    discard = RetireAbandonedQueuedChild(child, ApicTickCount());
                    accept = !discard && TcpCanAccept(child) && (!remoteOnly || !child.peerLocalIngress);
                    if (discard || accept) {
                        child.listenSockIdx = -1;
                        if (accept && addr) {
                            addr->sin_family = AF_INET;
                            addr->sin_port = child.remotePort;
                            addr->sin_addr = child.remoteIp;
                        }
                        if (accept && peerLocalIngress) *peerLocalIngress = child.peerLocalIngress;
                    }
                    SpinLockRelease(&child.lock);
                }
                if (!discard && !accept) { ++qi; continue; }
                for (int j = qi; j < s.acceptQueueCount - 1; ++j)
                    s.acceptQueue[j] = s.acceptQueue[j + 1];
                --s.acceptQueueCount;
                if (discard) {
                    if (valid) retired[retiredCount++] = childIdx;
                    continue;
                }
                accepted = childIdx; // queue reference transfers to caller
                break;
            }
            if (accepted >= 0 || !remoteOnly) break;
        }
        IrqSpinLockRelease(&g_acceptQueueLock, queueFlags);
        for (int i = 0; i < retiredCount; ++i) SockUnref(retired[i]);
        if (accepted >= 0) return accepted;

        // Yield so other work can run while we wait for a SYN to land.
        SchedulerYield();
    }

    return -11; // EAGAIN
}

// ---------------------------------------------------------------------------
// Debug channel — TCP connection to host for realtime debugging
// ---------------------------------------------------------------------------

static int g_debugSockIdx = -1;

// Simple integer-to-string for debug formatting (avoids printf dependency)
static int IntToStr(char* buf, int32_t val)
{
    if (val == 0) { buf[0] = '0'; return 1; }
    bool neg = val < 0;
    if (neg) val = -val;
    char tmp[12];
    int len = 0;
    while (val > 0) { tmp[len++] = '0' + (val % 10); val /= 10; }
    int pos = 0;
    if (neg) buf[pos++] = '-';
    for (int i = len - 1; i >= 0; i--) buf[pos++] = tmp[i];
    return pos;
}

static int UintToStr(char* buf, uint64_t val)
{
    if (val == 0) { buf[0] = '0'; return 1; }
    char tmp[20];
    int len = 0;
    while (val > 0) { tmp[len++] = '0' + (val % 10); val /= 10; }
    int pos = 0;
    for (int i = len - 1; i >= 0; i--) buf[pos++] = tmp[i];
    return pos;
}

void DebugHandleCommand(const char* cmd, uint32_t len);

#if defined(BROOK_QEMU_LEGACY_OUTBOUND_DEBUG)
// Kernel thread: attempts to connect the debug channel without blocking boot.
// Tries once with a short timeout; if no server is listening, exits quietly.
static void DebugChannelThreadFn(void* /*arg*/)
{
    int idx = SockCreate(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (idx < 0) {
        SerialPrintf("debug: failed to create socket\n");
        return;
    }

    SockAddrIn addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9999);
    addr.sin_addr = htonl(0x0A000202); // 10.0.2.2

    // Poll with yields instead of busy-spinning.
    // Try for ~2 seconds (200 iterations × ~10ms yield each).
    Socket& s = g_sockets[idx];
    s.remoteIp   = addr.sin_addr;
    s.remotePort = addr.sin_port;

    SpinLockAcquire(&s.lock);
    const int bindError = PublishPort(idx, g_netIf ? g_netIf->ipAddr : 0, 0, {});
    SpinLockRelease(&s.lock);
    if (bindError) {
        SockClose(idx);
        return;
    }

    s.tcpSndIss  = static_cast<uint32_t>(__atomic_load_n(&g_ipId, __ATOMIC_RELAXED)) * 12345 + ntohs(s.localPort) * 67890;
    // Publish the SYN's sequence consumption before local delivery can return
    // the SYN-ACK, as in the normal active-open path.
    s.tcpSndNxt  = s.tcpSndIss + 1;
    s.tcpSndUna  = s.tcpSndIss;
    s.tcpRcvNxt  = 0;
    s.tcpFinRecv = false;
    s.tcpRstRecv = false;
    s.tcpSndWnd  = 65535;
    s.tcpFlightControl = {};
    s.tcpSndWl1=s.tcpSndWl2=0;s.tcpSndWlValid=false;
    s.tcpSndWndScale = 0;
    s.tcpRcvWndScale = Socket::RX_WINDOW_SCALE;
    s.tcpRxSynTick = ApicTickCount();
    s.tcpRxRightEdgeValid = false;
    s.tcpRxSynGrant = 0;
    s.tcpRxDrained = 0;
    s.tcpState   = TcpState::SynSent;

    TcpSendSegmentAtSeq(s, s.tcpSndIss, TCP_SYN, nullptr, 0, "connect-poll");

    for (int i = 0; i < 200; i++) {
        if (g_netIf && g_netIf->poll) g_netIf->poll(g_netIf);
        if (s.tcpState == TcpState::Established) {
            g_debugSockIdx = idx;
            SerialPrintf("debug: connected to host debug server\n");
            const char* hello = "=== Brook Debug Channel ===\n";
            SockSend(idx, hello, NetStrLen(hello));
            return;
        }
        if (s.tcpState == TcpState::Closed) break;
        SchedulerYield();
    }

    SerialPrintf("debug: no debug server on 10.0.2.2:9999 (skipped)\n");
    s.tcpState = TcpState::Closed;
    SockClose(idx);
}
#endif

void DebugChannelInit()
{
#if defined(BROOK_QEMU_LEGACY_OUTBOUND_DEBUG)
    if (!g_netIf) return;
    Process* thread = KernelThreadCreate("debug_ch", DebugChannelThreadFn, nullptr, 3);
    if (!thread) {
        SerialPuts("debug: failed to create thread\n");
        return;
    }
    SchedulerAddProcess(thread);
    SerialPrintf("debug: channel thread created pid=%u\n", thread->pid);
#endif
}

// Thread-local override for routing DebugChannelSend responses to
// whichever socket initiated the command (port 1234 or outbound 9999).
static uint16_t g_debugReplySockets[65536] = {}; // socket+1, scoped by kernel-thread PID
static uint64_t g_debugReplyDeadlines[MAX_SOCKETS]; // live reply socket, read by its owner only
#if defined(BROOK_BRIDGE_V3)
struct DebugReplySlot {
    Process* owner=nullptr;
    DebugReplyWriter writer=nullptr;
    void* context=nullptr;
    bool authenticated=false;
};
static DebugReplySlot g_debugWriters[2];

static DebugReplySlot* DebugReplyWriterForCurrent()
{
    auto* self=ProcessCurrent();
    if(!self)return nullptr;
    for(auto& slot:g_debugWriters)
        if(__atomic_load_n(&slot.owner,__ATOMIC_ACQUIRE)==self)return &slot;
    return nullptr;
}

bool DebugChannelSetReplyWriter(DebugReplyWriter writer,void* context,bool authenticated,bool readOnly)
{
    auto* self=ProcessCurrent();
    auto& slot=g_debugWriters[readOnly?1:0];
    if(!self || !writer || __atomic_load_n(&slot.owner,__ATOMIC_ACQUIRE))return false;
    // Each slot is installed and removed by its own serial listener thread.
    slot.writer=writer;
    slot.context=context;
    slot.authenticated=authenticated;
    __atomic_store_n(&slot.owner,self,__ATOMIC_RELEASE);
    return true;
}

void DebugChannelClearReplyWriter()
{
    auto* slot=DebugReplyWriterForCurrent();
    if(slot)__atomic_store_n(&slot->owner,nullptr,__ATOMIC_RELEASE);
}

bool DebugChannelReplyAuthenticated()
{
    auto* slot=DebugReplyWriterForCurrent();
    return slot && slot->authenticated;
}
#endif

static uint16_t DebugReplyOverride()
{
    Process* process = ProcessCurrent();
    return process ? __atomic_load_n(&g_debugReplySockets[process->pid], __ATOMIC_ACQUIRE) : 0;
}

static int DebugReplySocket()
{
    const uint16_t value = DebugReplyOverride();
    return value ? static_cast<int>(value) - 1 : g_debugSockIdx;
}

void DebugChannelSetReplySock(int sock, uint64_t deadline)
{
    Process* process = ProcessCurrent();
    if (!process || sock < 0 || sock >= static_cast<int>(MAX_SOCKETS)) return;
    __atomic_store_n(&g_debugReplyDeadlines[sock], deadline, __ATOMIC_RELAXED);
    __atomic_store_n(&g_debugReplySockets[process->pid], static_cast<uint16_t>(sock + 1),
                     __ATOMIC_RELEASE);
}

void DebugChannelClearReplySock()
{
    Process* process = ProcessCurrent();
    if (!process) return;
    const uint16_t value = __atomic_exchange_n(&g_debugReplySockets[process->pid], 0, __ATOMIC_ACQ_REL);
    if (value) __atomic_store_n(&g_debugReplyDeadlines[value - 1], 0, __ATOMIC_RELAXED);
}

static int DebugSendAll(int sock, const char* data, uint32_t length)
{
    if (sock < 0 || sock >= static_cast<int>(MAX_SOCKETS)) return -9;
    const uint64_t deadline = DebugReplyOverride() == sock + 1 ?
        __atomic_load_n(&g_debugReplyDeadlines[sock], __ATOMIC_RELAXED) : 0;
    uint32_t sent = 0;
    while (sent < length) {
        const int result = deadline ? SockSendUntil(sock, data + sent, length - sent, deadline)
                                    : SockSend(sock, data + sent, length - sent);
        if (result <= 0) return result < 0 ? result : -104;
        if (static_cast<uint32_t>(result) > length - sent) return -5;
        sent += static_cast<uint32_t>(result);
    }
    return static_cast<int>(sent);
}

static int DebugReplySend(const char* data, uint32_t length)
{
#if defined(BROOK_BRIDGE_V3)
    if(auto* slot=DebugReplyWriterForCurrent())return slot->writer(slot->context,data,length);
#endif
    const int sock = DebugReplySocket();
    return sock >= 0 ? DebugSendAll(sock, data, length) : -1;
}

void DebugChannelSend(const char* msg)
{
    uint32_t len = 0;
    while (msg[len]) len++;
    (void)DebugReplySend(msg, len);
}

bool DebugChannelConnected()
{
    return g_debugSockIdx >= 0;
}

void DebugChannelPoll()
{
    if (g_debugSockIdx < 0) return;

    // Check for incoming commands
    if (!SockPollReady(g_debugSockIdx, true, false)) return;

    char buf[256];
    int n = SockRecv(g_debugSockIdx, buf, sizeof(buf) - 1, true); // poll path: never block
    if (n <= 0) {
        if (n == 0) {
            SerialPrintf("debug: channel closed by host\n");
            SockClose(g_debugSockIdx);
            g_debugSockIdx = -1;
        }
        return;
    }
    buf[n] = '\0';

    // Strip trailing newline
    if (n > 0 && buf[n-1] == '\n') buf[--n] = '\0';
    if (n > 0 && buf[n-1] == '\r') buf[--n] = '\0';

    if (n > 0)
        DebugHandleCommand(buf, static_cast<uint32_t>(n));
}

// String prefix check (no libc dependency in kernel net code)
static bool StrStartsWith(const char* str, const char* prefix)
{
    while (*prefix) {
        if (*str++ != *prefix++) return false;
    }
    return true;
}

// Parse unsigned decimal from string, returns number of chars consumed
static int ParseUint(const char* s, uint32_t* out)
{
    uint32_t val = 0;
    int i = 0;
    // Support 0x hex prefix
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        i = 2;
        while (true) {
            char c = s[i];
            if (c >= '0' && c <= '9')      val = val * 16 + static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val = val * 16 + static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val = val * 16 + static_cast<uint32_t>(c - 'A' + 10);
            else break;
            i++;
        }
    } else {
        while (s[i] >= '0' && s[i] <= '9') {
            val = val * 10 + static_cast<uint32_t>(s[i] - '0');
            i++;
        }
    }
    *out = val;
    return i;
}

static bool ParseCoreLiveDecimal(const char*& text, uint64_t& value)
{
    value = 0;
    if (*text < '0' || *text > '9') return false;
    while (*text >= '0' && *text <= '9') {
        const uint64_t digit = uint64_t(*text++ - '0');
        if (value > (~uint64_t{0} - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return value != 0;
}

// Match a log category name to enum (case insensitive)
static bool MatchLogCat(const char* name, LogCat* out)
{
    static const struct { const char* name; LogCat cat; } kMap[] = {
        {"general", LogCat::General}, {"sched", LogCat::Sched},
        {"mem", LogCat::Mem}, {"vfs", LogCat::Vfs}, {"net", LogCat::Net},
        {"input", LogCat::Input}, {"wm", LogCat::Wm}, {"term", LogCat::Term},
        {"syscall", LogCat::Syscall}, {"driver", LogCat::Driver}, {"prof", LogCat::Prof},
        {"tcp", LogCat::Tcp},
    };
    for (auto& m : kMap) {
        const char* a = name;
        const char* b = m.name;
        bool match = true;
        while (*b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? (*a + 32) : *a;
            if (ca != *b) { match = false; break; }
            a++; b++;
        }
        if (match && (*a == '\0' || *a == ' ' || *a == '\n')) {
            *out = m.cat;
            return true;
        }
    }
    return false;
}

static bool MatchLogLevel(const char* name, LogLevel* out)
{
    static const struct { const char* name; LogLevel level; } kMap[] = {
        {"error", LogLevel::Error}, {"warn", LogLevel::Warn},
        {"info", LogLevel::Info}, {"debug", LogLevel::Debug}, {"trace", LogLevel::Trace},
    };
    for (auto& m : kMap) {
        const char* a = name;
        const char* b = m.name;
        bool match = true;
        while (*b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? (*a + 32) : *a;
            if (ca != *b) { match = false; break; }
            a++; b++;
        }
        if (match && (*a == '\0' || *a == ' ' || *a == '\n')) {
            *out = m.level;
            return true;
        }
    }
    return false;
}

// Fixed-buffer replies: no dependency on a userspace printf implementation.
using BridgeReply = BridgeReplyBuffer<DebugChannelSend>;

static const char* PtePhaseName(PteTimingPhase phase) {
    const char* phases[]={"idle","running","stopped","expired","limit","clock_error"};
    return phases[static_cast<unsigned>(phase)];
}

// Called only after authentication. Keep the AS, scheduler and user-PT locks
// disjoint. A concurrent writer or exec invalidates the observation.
template<typename Space>
static void DebugMappingGrowth(const char* args) {
    uint64_t pid=0,incarnation=0;
    if (*args=='0' || !ParseCoreLiveDecimal(args,pid) || pid>65535 || *args!=' ' ||
        *++args=='0' || !ParseCoreLiveDecimal(args,incarnation) || *args) {
        DebugChannelSend("{\"error\":\"invalid pte hash command\"}\n");return;
    }
    PteHashSnapshot mode{};
    if (!VmmPteHash(PteHashCommand::Status,mode) || mode.timingPhase!=PteTimingPhase::Idle) {
        DebugChannelSend("{\"error\":\"pte timing reserved\"}\n");return;
    }
    bool exists=false;
    Space* space=SchedulerReferenceProcessAddressSpace(uint16_t(pid),incarnation,&exists);
    if (!space) { DebugChannelSend("{\"error\":\"no matching address space\"}\n");return; }
    const auto before=ApicTickCount();
    if (!KRwLockTryReadLock(&space->mutation)) {
        AddressSpaceUnref(space);
        DebugChannelSend("{\"error\":\"address space busy\"}\n");return;
    }
    const auto id=space->identity;
    const auto snapshot=space->growth;
    KRwLockReadUnlock(&space->mutation);
    const auto after=ApicTickCount();
    auto* current=SchedulerReferenceProcessAddressSpace(uint16_t(pid),incarnation,&exists);
    const bool same=current==space;
    AddressSpaceUnref(current);
    AddressSpaceUnref(space);
    PteHashSnapshot end{};
    if (!same || !VmmPteHash(PteHashCommand::Status,end) || end.generation!=mode.generation ||
        end.timingPhase!=PteTimingPhase::Idle) {
        DebugChannelSend("{\"error\":\"mapping observation changed\"}\n");return;
    }
    BridgeReply r;
    r.text("{\"pte_growth_api\":1,");r.field("as_id",id);
    r.text(",");r.field("generation",mode.generation);
    r.text(",");r.field("begin_ms",before);r.text(",");r.field("end_ms",after);
    const auto array=[&](const auto& rows,auto write) {
        r.append('[');
        bool first=true;
        for(const auto& row:rows) {
            if(!first) r.append(',');
            first=false;
            write(row);
        }
        r.append(']');
    };
    const auto extent=[&](const auto& e) { r.number(e.calls);r.append(',');r.number(e.pages); };
    const auto cause=[&](const auto& c) {
        r.append('[');extent(c.extents);r.append(',');r.number(c.exact512);r.append(']');
    };
    const auto value=[&](uint64_t n){r.number(n);};
    r.text(",\"creates\":");
    array(snapshot.creates,[&](const auto& e){r.append('[');extent(e);r.append(']');});
    r.text(",\"advancing\":");
    array(snapshot.advancing,[&](const auto& a){
        r.append('[');extent(a.extents);r.append(',');r.number(a.cursorPages);r.append(']');
    });
    r.text(",\"kinds\":");array(snapshot.kinds,cause);
    r.text(",\"nv\":");array(snapshot.nv,cause);
    r.text(",\"advance_sizes\":");array(snapshot.createSizes,value);
    r.text(",");r.field("hinted512",snapshot.hinted512);
    r.text(",\"removes\":[");extent(snapshot.removes);r.append(']');
    r.text(",\"remove_sizes\":");array(snapshot.removeSizes,value);
    r.text("}\n");r.send();
}

static void DebugPteHashCommand(const char* cmd,uint32_t len) {
    if(!DebugChannelReplyAuthenticated()){
        DebugChannelSend("{\"error\":\"authentication required\"}\n");return;
    }
    PteHashCommand op=PteHashCommand::Status;
    bool valid=true;
    for(uint32_t i=0;i<len;++i)if(!cmd[i])valid=false;
    if constexpr (DebugChannelSupportsAuthentication) {
        constexpr char growth[]="pte hash growth ";
        if(valid && StrStartsWith(cmd,growth)) {
            DebugMappingGrowth<AddressSpaceState>(cmd+sizeof(growth)-1);return;
        }
    }
    if(NetStrEq(cmd,"pte hash legacy"))op=PteHashCommand::Legacy;
    else if(NetStrEq(cmd,"pte hash mixed"))op=PteHashCommand::Mixed;
    else if(NetStrEq(cmd,"pte hash occupancy"))op=PteHashCommand::Occupancy;
    else if(!NetStrEq(cmd,"pte hash status"))valid=false;
    if(!valid){DebugChannelSend("{\"error\":\"invalid pte hash command\"}\n");return;}
    PteHashSnapshot s{};
    const bool ok=VmmPteHash(op,s);
    BridgeReply r;
    r.text("{\"pte_hash_api\":1,\"ok\":");r.text(ok?"true":"false");
    r.text(",\"mode\":");r.quoted(s.mixed?"mixed":"legacy");
    r.text(",");r.field("generation",s.generation);
    r.text(",\"timing_phase\":");r.quoted(PtePhaseName(s.timingPhase));
    r.text(",");r.field("timing_generation",s.timingGeneration);
    if(op==PteHashCommand::Occupancy){
        r.text(",");r.field("live",s.occupancy.live);
        r.text(",");r.field("empty",s.occupancy.empty);
        r.text(",");r.field("peak",s.occupancy.peak);
        r.text(",");r.field("installs",s.occupancy.installs);
        r.text(",");r.field("removals",s.occupancy.removals);
    }
    r.text("}\n");r.send();
}

static void DebugPteTimingCommand(const char* cmd,uint32_t len) {
    if(!DebugChannelReplyAuthenticated()){
        DebugChannelSend("{\"error\":\"authentication required\"}\n");return;
    }
    PteTimingCommand op=PteTimingCommand::Status;
    uint64_t expected=0;
    bool valid=true;
    for(uint32_t i=0;i<len;++i)if(!cmd[i])valid=false;
    if(NetStrEq(cmd,"pte timing arm"))op=PteTimingCommand::Arm;
    else if(!NetStrEq(cmd,"pte timing status")){
        constexpr char stop[]="pte timing stop ",clear[]="pte timing clear ";
        const char* arg=nullptr;
        if(StrStartsWith(cmd,stop)){op=PteTimingCommand::Stop;arg=cmd+sizeof(stop)-1;}
        else if(StrStartsWith(cmd,clear)){op=PteTimingCommand::Clear;arg=cmd+sizeof(clear)-1;}
        if(!arg || *arg=='0' || !ParseCoreLiveDecimal(arg,expected) || *arg)valid=false;
    }
    if(!valid){DebugChannelSend("{\"error\":\"invalid pte timing command\"}\n");return;}
    PteTimingSnapshot s{};
    const bool ok=VmmPteTiming(op,expected,s);
    // The snapshot was copied before formatting. No bridge work under the lock.
    BridgeReply r;
    r.text("{\"pte_timing_api\":1,\"ok\":");r.text(ok?"true":"false");
    r.text(",\"phase\":");r.quoted(PtePhaseName(s.phase));
    r.text(",");r.field("generation",s.generation);
    r.text(",");r.field("duration_limit_ns",PteTimingDurationNs);
    r.text(",");r.field("read_limit",PteTimingReads);
    r.text(",");r.field("range_limit",PteTimingRanges);
    r.text(",");r.field("range_lookup_limit",PteTimingRangeLookups);
    r.text(",");r.field("start_ns",s.startNs);
    r.text(",");r.field("finished_ns",s.finishedNs);
    r.text(",");r.field("reads_closed_ns",s.readsClosedNs);
    r.text(",");r.field("ranges_closed_ns",s.rangesClosedNs);
    r.text(",\"dropped_interval\":");r.text(s.droppedInterval?"true":"false");
    r.text(",\"partial_range\":");r.text(s.partialRange?"true":"false");
    const auto row=[&](const char* name,const PteTimingRow& d){
        r.text(",");r.quoted(name);r.text(":{");r.field("locks",d.locks);
        r.text(",");r.field("acquire_ns",d.acquireNs);r.text(",");r.field("max_acquire_ns",d.maxAcquireNs);
        r.text(",");r.field("hold_ns",d.holdNs);r.text(",");r.field("max_hold_ns",d.maxHoldNs);
        r.text(",");r.field("lookups",d.lookups);r.text(",");r.field("lookup_ns",d.lookupNs);
        r.text(",");r.field("max_lookup_ns",d.maxLookupNs);r.text(",");r.field("probes",d.probes);
        r.text(",");r.field("max_probes",d.maxProbes);r.text(",");r.field("ge16",d.ge16);
        r.text(",");r.field("ge64",d.ge64);r.text(",");r.field("ge256",d.ge256);r.text("}");
    };
    row("read_no_escape",s.plain);row("read_escape",s.escaped);row("range",s.range);
    r.text("}\n");r.send();
}

static void DebugRuntimeHistory(unsigned cpu,bool rows)
{
    RuntimeHistorySnapshot s{};
    if(!SchedulerRuntimeHistoryRead(cpu,&s,rows)){DebugChannelSend("{\"error\":\"invalid online CPU\"}\n");return;}
    BridgeReply r;r.text("{\"enabled\":");r.text(s.enabled?"true":"false");
    auto flag=[&](const char* name,bool value){r.text(",\"");r.text(name);r.text("\":");r.text(value?"true":"false");};
    flag("entries_included",rows);flag("triggered",s.triggered);flag("frozen",s.frozen);flag("all_frozen",s.allFrozen);
    flag("trigger_caught_up",s.caughtUp);flag("baseline_lost",s.baselineLost);flag("overflow",s.overflow);
    r.text(",");r.field("epoch",s.epoch);r.text(",");r.field("sequence",s.sequence);
    r.text(",");r.field("online_cpus",SmpGetCpuCount());r.text(",");r.field("capture_cpus",s.cpus);
    r.text(",");r.field("cpu",s.cpu);r.text(",");r.field("capacity",s.capacity);r.text(",");r.field("count",s.count);
    r.text(",");r.field("post_events",s.postEvents);r.text(",");r.field("prefix_overwritten",s.prefixOverwritten);
    r.text(",");r.field("omitted_after_freeze",s.omittedAfterFreeze);r.text(",");r.field("trigger_cpu",s.triggerCpu);
    r.text(",");r.field("trigger_sequence",s.triggerSequence);r.text(",");r.field("trigger_sample",s.triggerSample);
    r.text(",");r.field("trigger_floor_ns",s.triggerFloorNs);r.text(",");r.field("catchup_sequence",s.catchupSequence);
    r.text(",\"scope\":\"opt-in; existing samples only; 64 total rows per CPU including trigger and 16 post events (owners count); stop before multi-CPU export; owner rows reuse last pair; omitted count stops when all frozen; caught-up does not prove attribution; not panic-safe\"");
    r.text(",\"entries\":[");r.send();
    if(rows)for(unsigned i=0;i<s.count;++i){
        const auto& e=s.entries[i];BridgeReply v;if(i)v.text(",");v.text("{");
        v.field("sequence",e.sequence);v.text(",");v.field("sample",e.sample);
        v.text(",\"kind\":\"");v.text(RuntimeHistoryKindName(e.kind));v.text("\",");
        v.field("wall_ns",e.wallNs);v.text(",");v.field("steal_ns",e.stealNs);
        v.text(",");v.field("floor_before_ns",e.floorBeforeNs);v.text(",");v.field("floor_after_ns",e.floorAfterNs);
        v.text(",");v.field("pid_before",e.pidBefore);v.text(",");v.field("pid_after",e.pidAfter);
        v.text(",");v.field("incarnation_before",e.incarnationBefore);v.text(",");v.field("incarnation_after",e.incarnationAfter);
        v.text(",");v.field("charged_ns",e.chargedNs);v.text(",");v.field("idle_ns",e.idleNs);
        v.text(",");v.field("attempts",e.attempts);v.text(",\"valid\":");v.text(e.valid?"true":"false");
        v.text(",\"baseline_before\":");v.text(e.baselineBefore?"true":"false");
        v.text(",\"baseline_after\":");v.text(e.baselineAfter?"true":"false");v.text("}");v.send();
    }
    DebugChannelSend("]}\n");
}

static void DebugSchedulerWatchdogStatus()
{
    const auto st=SchedWatchdogReadStatus();BridgeReply r;
    r.text("{\"sched_watchdog\":");r.text(st.enabled?"true":"false");
    r.text(",");r.field("threshold_ms",st.thresholdMs);r.text(",");r.field("events",st.events);
    r.text(",");r.field("ring",schedwd::RingSize);r.text(",");r.field("nmi_sent",st.nmiSent);
    r.text(",");r.field("nmi_captured",st.nmiCaptured);r.text(",");r.field("nmi_failed",st.nmiFailed);
    r.text(",");r.field("now_ns",ElapsedClockNs());
    static const char* actions[]={"record","panic","reset"};
    r.text(",");r.field("hard_ms",st.hardMs);
    r.text(",\"hard_action\":\"");r.text(unsigned(st.hardAction)<3?actions[unsigned(st.hardAction)]:"?");r.text("\"");
    r.text(",\"record\":");r.text(st.recordEnabled?"true":"false");
    r.text(",");r.field("records_written",st.recordsWritten);r.text(",");r.field("records_skipped",st.recordsSkipped);
    r.text(",\"record_base\":\"0x");r.number(StallRecordPhysBase(),true);r.text("\"");
    stallrec::Header prev{};const uint8_t* prevPayload=nullptr;
    r.text(",\"previous\":");r.text(StallRecordPrevious(prev,prevPayload)?"true":"false");
    r.text("}\n");r.send();
}
// Previous boot's stall record: the text summary, then the serial tail it
// carried, in chunks (one JSON line each).
static void DebugSchedulerWatchdogPrevious(bool tail)
{
    static char text[16384];
    const uint32_t n=SchedWatchdogFormatPrevious(text,sizeof(text));
    if(!n){DebugChannelSend("{\"previous\":false}\n");return;}
    {BridgeReply r;r.text("{\"previous\":true,\"text\":");r.quoted(text);r.text("}\n");r.send();}
    if(!tail)return;
    stallrec::Header h{};const uint8_t* payload=nullptr;
    if(!StallRecordPrevious(h,payload))return;
    const auto* sum=reinterpret_cast<const SchedWatchdogRecordSummary*>(payload);
    if(sum->eventBytes!=sizeof(SchedWatchdogEvent)||sum->cpuBytes!=sizeof(SchedWatchdogRecordCpu))return;
    const uint64_t at=((sizeof(*sum)+7)&~uint64_t(7))+schedwd::RingSize*sizeof(SchedWatchdogEvent)+
        uint64_t(sum->cpuCount)*sizeof(SchedWatchdogRecordCpu);
    if(at+sum->serialBytes>h.payloadBytes)return;
    static char chunk[2049];
    for(uint32_t off=0;off<sum->serialBytes;off+=2048){
        const uint32_t len=sum->serialBytes-off<2048?sum->serialBytes-off:2048;
        __builtin_memcpy(chunk,payload+at+off,len);chunk[len]=0;
        BridgeReply r;r.text("{");r.field("offset",off);r.text(",\"serial\":");r.quoted(chunk);r.text("}\n");r.send();
    }
}
// One JSON line per retained event, oldest first. duration_ns is to the end of
// the stall, or to now while the CPU has still not made progress (open=true).
static void DebugSchedulerWatchdogDump()
{
    DebugSchedulerWatchdogStatus();
    const auto st=SchedWatchdogReadStatus();
    const uint64_t first=st.events>schedwd::RingSize?st.events-schedwd::RingSize+1:1;
    const uint64_t now=ElapsedClockNs();
    static const char* nmiNames[]={"not_sent","sent","captured","send_failed"};
    for(uint64_t seq=first;seq<=st.events;++seq){
        static SchedWatchdogEvent e;
        if(!SchedWatchdogRead(seq,e))continue;
        const uint64_t end=e.endNs?e.endNs:now;
        BridgeReply r;
        r.text("{");r.field("event",e.sequence);r.text(",");r.field("cpu",e.cpu);r.text(",");r.field("detector",e.detector);
        r.text(",");r.field("progress_ns",e.progressNs);r.text(",");r.field("detect_ns",e.detectNs);
        r.text(",");r.field("end_ns",e.endNs);r.text(",\"open\":");r.text(e.endNs?"false":"true");
        r.text(",");r.field("duration_ns",end>e.progressNs?end-e.progressNs:0);
        r.text(",");r.field("detector_gap_ns",e.detectorGapNs);
        r.text(",");r.field("pid",e.pid);r.text(",");r.field("tgid",e.tgid);
        e.comm[schedwd::CommBytes-1]=0;r.text(",\"comm\":");r.quoted(e.comm);
        r.text(",\"nmi\":\"");r.text(e.nmi<4?nmiNames[e.nmi]:"?");r.text("\"");
        r.text(",\"irqs_off\":");r.text(e.nmi==2?((e.flags&0x200)?"false":"true"):"null");
        r.text(",\"rip\":\"0x");r.number(e.nmi==2?e.rip:e.tickRip,true);r.text("\"");
        r.text(",\"rip_source\":\"");r.text(e.nmi==2?"nmi":"last_tick");r.text("\"");
        r.text(",\"tick_rip\":\"0x");r.number(e.tickRip,true);r.text("\"");
        r.text(",\"rsp\":\"0x");r.number(e.rsp,true);r.text("\"");
        r.text(",\"user\":");r.text((e.cs&3)==3?"true":"false");
        r.text(",\"ready_lock_busy\":");r.text(e.readyLockBusy?"true":"false");
        r.text(",\"all_proc_lock_busy\":");r.text(e.allProcLockBusy?"true":"false");
        r.text(",\"stack\":[");
        const uint32_t frames=e.frames<schedwd::MaxFrames?e.frames:schedwd::MaxFrames;
        for(uint32_t i=0;i<frames;++i){if(i)r.text(",");r.text("\"0x");r.number(e.trace[i],true);r.text("\"");}
        r.text("]}\n");r.send();
    }
}

static void DebugSchedulerLockStats()
{
    // Debug listener is serial; static storage keeps ~8 KiB off its stack.
    static SchedLockStats::Merged m;unsigned cpus=0;
    SchedulerLockStatsRead(&m,&cpus);
    const uint64_t khz=ApicGetTscKhz();
    auto ns=[&](uint64_t cycles)->uint64_t{return khz?cycles*1000000ull/khz:0;};
    static const char* lockNames[LockStatLocks]={"ready","all_proc","pid"};
    BridgeReply h;
    h.text("{\"enabled\":");h.text(SchedulerLockStatsEnabled()?"true":"false");
    h.text(",\"lock_mode\":");h.text(SchedulerLockUnfairMode(-1)?"\"unfair\"":"\"ticket\"");
    h.text(",\"idle_skip\":");h.text(SchedulerIdleTickSkipMode(-1)?"true":"false");
    h.text(",");h.field("cpus",cpus);h.text(",");h.field("cpus_in_epoch",m.cpusInEpoch);
    h.text(",");h.field("tsc_khz",khz);h.text(",");h.field("site_overflow",m.siteOverflow);
    h.text(",");h.field("merge_overflow",m.mergeOverflow);
    h.text(",\"bucket_lower_cycles\":\"2^(b+6), bucket 0 from 0, last open\"");
    h.text(",\"scope\":\"default off; TSC cycles from claim start to ownership (wait, contended only), ownership to release (hold), predecessor release to ownership (handoff, contended only); steal is the measuring vCPU's own KVM steal; rows cleared lazily per CPU on reset; independent relaxed reads\",\"locks\":[");
    h.send();
    for(unsigned l=0;l<LockStatLocks;++l){
        const auto& r=m.lock[l];BridgeReply o;if(l)o.text(",");
        o.text("{\"lock\":\"");o.text(lockNames[l]);o.text("\",");
        o.field("acquisitions",r.acquisitions);o.text(",");o.field("contended",r.contended);
        o.text(",");o.field("wait_ns",ns(r.waitCycles));o.text(",");o.field("max_wait_ns",ns(r.maxWaitCycles));
        o.text(",");o.field("hold_ns",ns(r.holdCycles));o.text(",");o.field("max_hold_ns",ns(r.maxHoldCycles));
        o.text(",");o.field("wait_steal_ns",r.waitStealNs);o.text(",");o.field("hold_steal_ns",r.holdStealNs);
        o.text(",");o.field("stolen_holds",r.stolenHolds);o.text(",");o.field("handoffs",r.handoffs);
        o.text(",");o.field("handoff_ns",ns(r.handoffCycles));o.text(",");o.field("max_handoff_ns",ns(r.maxHandoffCycles));
        const uint64_t* hists[3]={r.waitHist,r.holdHist,r.handoffHist};static const char* hn[3]={"wait_hist","hold_hist","handoff_hist"};
        for(unsigned k=0;k<3;++k){o.text(",\"");o.text(hn[k]);o.text("\":[");
            for(unsigned b=0;b<LockStatBuckets;++b){if(b)o.text(",");o.number(hists[k][b]);}o.text("]");}
        o.text("}");o.send();
    }
    DebugChannelSend("],\"sites\":[");
    for(unsigned i=0;i<m.sites;++i){
        const auto& x=m.site[i];BridgeReply o;if(i)o.text(",");
        o.text("{\"lock\":\"");o.text(x.lock<LockStatLocks?lockNames[x.lock]:"?");o.text("\",\"caller\":");
        o.quoted(x.caller?x.caller:"?");o.text(",");o.field("line",x.line);
        o.text(",");o.field("acquisitions",x.acquisitions);o.text(",");o.field("contended",x.contended);
        o.text(",");o.field("wait_ns",ns(x.waitCycles));o.text(",");o.field("max_wait_ns",ns(x.maxWaitCycles));
        o.text(",");o.field("hold_ns",ns(x.holdCycles));o.text(",");o.field("max_hold_ns",ns(x.maxHoldCycles));
        o.text(",");o.field("hold_steal_ns",x.holdStealNs);o.text("}");o.send();
    }
    DebugChannelSend("]}\n");
}

static void DebugSchedulerLockTrace()
{
    SchedulerLockTraceSnapshot s{};SchedulerLockTraceRead(&s);
    BridgeReply r;r.text("{\"lock\":\"ready\",\"enabled\":");
    const auto epoch=s.state&~uint64_t(1);const bool exhausted=epoch>=~uint64_t(0)-3;
    r.text((s.state&1)&&!exhausted?"true":"false");r.text(",");r.field("epoch",epoch);
    r.text(",");r.field("end_state",s.endState);r.text(",\"epoch_exhausted\":");r.text(exhausted?"true":"false");
    r.text(",\"window_unchanged\":");r.text(s.state==s.endState?"true":"false");
    r.text(",");r.field("storage_bytes",sizeof(SchedulerLockTrace));
    r.text(",");r.field("active_cpu_mask",s.activeMask);
    r.text(",");r.field("next_ticket",s.nextTicket);r.text(",");r.field("serving_before",s.servingBefore);
    r.text(",");r.field("serving_after",s.servingAfter);
    r.text(",\"scope\":\"default off; selected ready lock only; phases 1 waiting, 2 acquired, 3 releasing, 4 released; flags 0..3 valid clock samples and bit 4 steal available; publication gaps are unknown; independent CPU/retained rows, lifetime completed/lost counters; no atomic system snapshot or execution-time attribution\",\"cpus\":[");r.send();
    for(unsigned cpu=0;cpu<s.cpus;++cpu){
        const auto& c=s.cpu[cpu];BridgeReply row;if(cpu)row.text(",");row.text("{");row.field("cpu",cpu);
        row.text(",");row.field("completed",c.completed);row.text(",");row.field("lost",c.lost);
        row.text(",");row.field("clock_errors",c.clockErrors);row.send();
        auto event=[&](const char* name,const LockTraceRecord& e,bool consistent){
            BridgeReply out;out.text(",\"");out.text(name);out.text("\":{\"consistent\":");out.text(consistent?"true":"false");
            out.text(",\"in_window\":");out.text(consistent&&e.epoch==epoch&&e.phase?"true":"false");
#define LOCK_TRACE_JSON(f) out.text(",");out.field(#f,e.f)
            LOCK_TRACE_JSON(epoch);LOCK_TRACE_JSON(serial);LOCK_TRACE_JSON(ticket);LOCK_TRACE_JSON(phase);
            out.text(",\"caller\":\"0x");out.number(e.caller,true);out.text("\"");LOCK_TRACE_JSON(flags);
            LOCK_TRACE_JSON(reservedNs);LOCK_TRACE_JSON(acquiredNs);LOCK_TRACE_JSON(releaseBeforeNs);LOCK_TRACE_JSON(releaseAfterNs);
            LOCK_TRACE_JSON(reservedSteal);LOCK_TRACE_JSON(acquiredSteal);LOCK_TRACE_JSON(releaseBeforeSteal);LOCK_TRACE_JSON(releaseAfterSteal);
#undef LOCK_TRACE_JSON
            out.text("}");out.send();
        };
        event("current",c.current,c.currentValid);event("max_wait",c.maxWait,c.waitValid);event("max_hold",c.maxHold,c.holdValid);
        DebugChannelSend("}");
    }
    DebugChannelSend("]}\n");
}

static void DebugEpollDiagnostics()
{
    struct Row { unsigned pid; EpollDiagSnapshot data; } top[8]{};
    // Keep rare ctl failures visible even when long-lived servers have orders
    // of magnitude more epoll_wait calls. Compare fields lexicographically,
    // rather than summing unbounded counters which can wrap.
    auto ahead=[](const EpollDiagSnapshot& a,const EpollDiagSnapshot& b) {
        const EpollDiagCounter fields[]={EpCtlAddChangedTarget,EpCtlAddExists,EpCalls};
        for(auto field : fields) {
            if(a.counters[field]!=b.counters[field])return a.counters[field]>b.counters[field];
        }
        return false;
    };
    for (unsigned pid = 0; pid < MAX_PROCESSES; ++pid) {
        EpollDiagSnapshot snapshot{};
        if (!EpollDiagRead(pid, &snapshot) ||
            (!snapshot.counters[EpCalls] && !snapshot.counters[EpCtlAddExists])) continue;
        for (unsigned slot = 0; slot < 8; ++slot) {
            if (!ahead(snapshot,top[slot].data)) continue;
            for (unsigned next = 7; next > slot; --next) top[next] = top[next - 1];
            top[slot] = {pid, snapshot}; break;
        }
    }
    static const char* names[EpDiagCount] = {
        "calls", "zero_timeout", "iterations", "initial_ready", "later_ready",
        "timeouts", "interrupts", "block_attempts", "scan_read", "scan_write", "scan_hup",
        "scan_error", "scan_edge", "scan_oneshot", "last_fd", "last_type",
        "last_requested", "last_returned", "ctl_add_exists", "ctl_add_changed_target"
    };
    BridgeReply header;
    header.text("{\"enabled\":"); header.text(EpollDiagEnabled() ? "true" : "false");
    header.text(",\"target_comparison_available\":");
    header.text(EpollDiagTargetAvailable() ? "true" : "false");
    header.text(",\"scope\":\"rolling counters for calls started while enabled; changed target indicates a representation mismatch, not necessarily fd reuse; unchanged does not prove identity; PID incarnation guards reuse; scans are not deliveries\",\"top\":[");
    header.send();
    bool first = true;
    for (const auto& row : top) {
        if (!row.data.counters[EpCalls] && !row.data.counters[EpCtlAddExists]) break;
        BridgeReply reply;
        if (!first) reply.text(",");
        first = false;
        reply.text("{"); reply.field("pid", row.pid); reply.text(",");
        reply.field("incarnation", row.data.incarnation);
        for (unsigned field = 0; field < EpDiagCount; ++field) {
            reply.text(","); reply.field(names[field], row.data.counters[field]);
        }
        reply.text("}"); reply.send();
    }
    DebugChannelSend("]}\n");
}

static void DebugWakeScan(bool requested,bool applied)
{
    const auto s=SchedulerWakeScanRead();BridgeReply r;
    r.text("{\"control_requested\":");r.text(requested?"true":"false");r.text(",\"applied\":");r.text(applied?"true":"false");
    r.text(",\"mode\":\"");r.text(s.shared?"shared":"bsp");r.text("\",");r.field("sequence",s.sequence);
    r.text(",");r.field("end_sequence",s.endSequence);r.text(",");r.field("fallback_ns",s.fallbackNs);
    r.text(",");r.field("last_completion_ns",s.lastCompletionNs);r.text(",");r.field("bsp_scans",s.bspScans);r.text(",");r.field("ap_scans",s.apScans);
    r.text(",");r.field("candidates",s.candidates);r.text(",");r.field("max_completion_gap_ns",s.maxGapNs);r.text(",");r.field("max_scan_ns",s.maxDurationNs);r.send();
    BridgeReply tail;tail.text(",");tail.field("invalid_clock",s.invalidClock);tail.text(",");tail.field("last_cpu",s.lastCpu);
    tail.text(",\"clock\":\"");tail.text(StableClockSourceName(StableElapsedClockSource()));tail.text("\"");
    tail.text(",\"saturated\":");tail.text(s.saturated?"true":"false");tail.text(",\"consistent\":");tail.text(s.consistent?"true":"false");
    tail.text(",\"scope\":\"exclusive wake-scan claim through publication/reference cleanup; APs use periodic IRQs only and require overdue valid completion; active owner never revoked; alarms/POSIX expiry/reaping remain BSP-only; stable clock is pvclock on KVM, invariant TSC on bare metal; default shared\"}\n");tail.send();
}

static void DebugTimerIrqHandlerEvent(const TimerIrqHandlerEvent& e)
{
    BridgeReply r;r.text("{");r.field("entry_ns",e.token.entryNs);r.text(",");r.field("scheduler_ns",e.schedulerNs);
    r.text(",");r.field("end_ns",e.endNs);r.text(",");r.field("prefix_ns",e.prefixNs);
    r.text(",");r.field("scheduler_wall_ns",e.schedulerWallNs);r.text(",");r.field("total_ns",e.totalNs);
    r.text(",\"interrupted_rip\":\"0x");r.number(e.token.rip,true);r.text("\",");r.field("interrupted_cs",e.token.cs);
    r.text(",");r.field("entry_switch_generation",e.token.switchGeneration);r.text(",");r.field("completion_switch_generation",e.completionGeneration);
    r.text(",");r.field("previous_handler_end_ns",e.token.previousEndNs);r.text(",\"no_switch\":");r.text(e.noSwitch?"true":"false");
    r.text(",\"runtime_deferred\":");r.text(e.runtimeDeferred?"true":"false");
    r.text(",\"has_runtime_stages\":");r.text(e.hasStages?"true":"false");r.text(",");r.field("runtime_acquired_ns",e.acquiredNs);
    r.text(",");r.field("runtime_accounted_ns",e.accountedNs);r.text(",");r.field("runtime_acquire_ns",e.acquireNs);
    r.text(",");r.field("runtime_accounting_ns",e.accountingNs);r.text(",");r.field("remaining_ns",e.remainingNs);
    r.text("}");r.send();
}

static void DebugTlbWaits()
{
    const auto s=TlbWaitStatsRead();BridgeReply r;
    r.text("{");r.field("calls",s.calls);r.text(",");r.field("slow",s.slow);r.text(",");r.field("timeouts",s.timeouts);
    r.text(",");r.field("forgiven",s.forgiven);r.text(",");r.field("invalid_clock",s.invalidClock);
    r.text(",");r.field("max_total_ns",s.maxTotalNs);r.text(",");r.field("max_lock_ns",s.maxLockNs);
    r.text(",");r.field("max_ack_ns",s.maxAckNs);r.text(",");r.field("max_end_ns",s.maxEndNs);
    r.text(",");r.field("max_cpu",s.maxCpu);r.text(",\"max_caller\":\"0x");r.number(s.maxCaller,true);
    r.text("\",\"max_pending_mask\":\"0x");r.number(s.maxPendingMask,true);r.text("\"");r.send();
    BridgeReply tail;tail.text(",");tail.field("last_timeout_ns",s.lastTimeoutNs);tail.text(",");tail.field("last_timeout_cpu",s.lastTimeoutCpu);
    tail.text(",\"last_timeout_caller\":\"0x");tail.number(s.lastTimeoutCaller,true);
    tail.text("\",\"last_timeout_pending_mask\":\"0x");tail.number(s.lastTimeoutPendingMask,true);
    tail.text("\",");tail.field("irq_on_lock_waits",s.irqOnLockWaits);
    tail.text(",\"scope\":\"TLB shootdowns with remote targets since boot/reset; times are the IF=0 part: queued lock wait (max_lock_ns) through target acks (max_ack_ns); irq_on_lock_waits count calls that first waited for a busy lock with interrupts on; slow is total at least 1ms; timeouts count 10 ms ack-wait rounds ended with pending_mask CPUs silent; max_* fields describe the longest call; relaxed counters\"}\n");tail.send();
}

static void DebugFaultDump()
{
    const auto s=FaultDumpStatusRead();BridgeReply r;
    r.text("{\"verbose\":");r.text(s.verbose?"true":"false");
    r.text(",");r.field("signal_logged",s.signalLogged);r.text(",");r.field("signal_suppressed",s.signalSuppressed);
    r.text(",");r.field("signal_queue_lost",s.queueLost);
    r.text(",");r.field("fatal_summaries",s.fatalSummaries);r.text(",");r.field("fatal_suppressed",s.fatalSuppressed);
    r.text(",");r.field("signal_burst",FaultDumpLimits::SignalBurst);r.text(",");r.field("fatal_burst",FaultDumpLimits::FatalBurst);
    r.text(",");r.field("window_ms",FaultDumpLimits::WindowMs);
    r.text(",\"scope\":\"user-fault diagnostics since boot; default: FAULT_SIG pair per fault (signal_burst per thread group per window) and a compact [FAULT] summary per fatal fault (fatal_burst machine-wide per window), all via the deferred serial tail; verbose adds the register/stack/page-table, BRO-179 and BRO-194 dumps and [SIG] lines, still deferred but computed with interrupts off\"}\n");r.send();
}

static void DebugTimerIrqArrivals()
{
    const auto epoch=TimerIrqArrivalsEpoch();const auto online=SmpGetCpuCount();
    const auto capacity=TimerIrqArrivalsCpuCapacity();bool consistent=true;
    BridgeReply header;header.text("{");header.field("epoch",epoch);
    header.text(",\"enabled\":");header.text((epoch&1)?"true":"false");
    header.text(",");header.field("online_cpus",online);header.text(",");header.field("capacity",capacity);
    header.text(",\"scope\":\"per-CPU LAPIC IRQ after GS guard; no IPIs; independent try-lock slots; contended counts since boot; clock failures break adjacency; rows sampled separately; on/reset clear window, off preserves it; handler brackets are wall time through C-body return, exclude wrapper validation/epilogue and can include suspension; migrated returns counted separately; sums can overlap and are not CPU occupancy; prefix precedes scheduler call; handler_events retain largest 16 no-switch completions at least 1ms; adjacent pairs require consecutive entries, both no-switch, same generation; between includes wrapper/epilogue and host delay\",\"cpus\":[");header.send();
    for(unsigned cpu=0;cpu<online && cpu<capacity;++cpu){
        const auto s=TimerIrqArrivalsRead(cpu);consistent=consistent && s.epoch==epoch;
        BridgeReply row;if(cpu)row.text(",");row.text("{");row.field("cpu",cpu);row.text(",");row.field("epoch",s.epoch);
        row.text(",");row.field("arrivals",s.arrivals);row.text(",");row.field("gaps",s.gaps);row.text(",");row.field("invalid_clock",s.invalidClock);
        row.text(",");row.field("first_ns",s.firstNs);row.text(",");row.field("last_ns",s.lastNs);
        row.text(",");row.field("max_gap_ns",s.maxGapNs);row.text(",");row.field("max_gap_start_ns",s.maxGapStartNs);row.text(",");row.field("max_gap_end_ns",s.maxGapEndNs);row.send();
        BridgeReply tail;tail.text(",\"max_gap_rip\":\"0x");tail.number(s.maxGapRip,true);tail.text("\",");tail.field("max_gap_cs",s.maxGapCs);
        tail.text(",");tail.field("slow",s.slow);tail.text(",");tail.field("contended",s.contended);
        tail.text(",");tail.field("handler_completed",s.handlerCompleted);tail.text(",");tail.field("handler_invalid_clock",s.handlerInvalidClock);
        tail.text(",");tail.field("handler_migrated",s.handlerMigrated);tail.text(",");tail.field("max_handler_prefix_ns",s.maxHandlerPrefixNs);
        tail.text(",");tail.field("max_handler_scheduler_ns",s.maxHandlerSchedulerNs);tail.text(",");tail.field("max_handler_total_ns",s.maxHandlerTotalNs);
        tail.text(",");tail.field("sum_handler_prefix_ns",s.sumHandlerPrefixNs);tail.text(",");tail.field("sum_handler_scheduler_ns",s.sumHandlerSchedulerNs);
        tail.text(",");tail.field("sum_handler_total_ns",s.sumHandlerTotalNs);
        tail.text(",");tail.field("handler_no_switch",s.handlerNoSwitch);tail.text(",");tail.field("handler_switched",s.handlerSwitched);
        tail.text(",");tail.field("handler_unknown_generation",s.handlerUnknownGeneration);tail.text(",");tail.field("sum_no_switch_total_ns",s.sumNoSwitchTotalNs);
        tail.text(",");tail.field("max_no_switch_total_ns",s.maxNoSwitchTotalNs);tail.text(",");tail.field("max_no_switch_scheduler_ns",s.maxNoSwitchSchedulerNs);
        tail.text(",");tail.field("adjacent_no_switch_pairs",s.adjacentNoSwitchPairs);tail.text(",");tail.field("near_returns",s.nearReturns);
        tail.text(",");tail.field("sum_between_ns",s.sumBetweenNs);tail.text(",");tail.field("max_between_ns",s.maxBetweenNs);
        tail.text(",");tail.field("runtime_stage_deferred",s.stageDeferred);
        tail.text(",");tail.field("runtime_stage_samples",s.stageSamples);tail.text(",");tail.field("sum_runtime_acquire_ns",s.sumAcquireNs);
        tail.text(",");tail.field("sum_runtime_accounting_ns",s.sumAccountingNs);tail.text(",");tail.field("sum_remaining_ns",s.sumRemainingNs);
        tail.text(",");tail.field("max_runtime_acquire_ns",s.maxAcquireNs);tail.text(",");tail.field("max_runtime_accounting_ns",s.maxAccountingNs);
        tail.text(",");tail.field("max_remaining_ns",s.maxRemainingNs);
        tail.text(",");tail.field("handler_slow",s.handlerSlow);tail.text(",");tail.field("handler_excluded",s.handlerExcluded);
        tail.text(",\"saturated\":");tail.text(s.saturated?"true":"false");tail.text(",\"max_prefix_event\":");tail.send();
        DebugTimerIrqHandlerEvent(s.maxPrefixEvent);DebugChannelSend(",\"max_scheduler_event\":");DebugTimerIrqHandlerEvent(s.maxSchedulerEvent);
        DebugChannelSend(",\"max_runtime_acquire_event\":");DebugTimerIrqHandlerEvent(s.maxAcquireEvent);
        DebugChannelSend(",\"max_runtime_accounting_event\":");DebugTimerIrqHandlerEvent(s.maxAccountingEvent);
        DebugChannelSend(",\"handler_events\":[");
        for(unsigned i=0;i<s.handlerRetained;++i){if(i)DebugChannelSend(",");DebugTimerIrqHandlerEvent(s.handlerEvents[i]);}
        DebugChannelSend("]}");
    }
    const auto endEpoch=TimerIrqArrivalsEpoch();BridgeReply end;
    end.text("],");end.field("end_epoch",endEpoch);end.text(",\"consistent_epoch\":");
    end.text(consistent && endEpoch==epoch && online<=capacity?"true":"false");end.text("}\n");end.send();
}

static void DebugTimerWakeTiming(const TimerWakeSnapshot& s)
{
    BridgeReply r;r.text("{");r.field("epoch",s.epoch);r.text(",\"enabled\":");r.text((s.epoch&1)?"true":"false");
    r.text(",");r.field("arrivals",s.arrivals);r.text(",");r.field("completed",s.completed);r.text(",");r.field("invalid_clock",s.invalidClock);
    r.text(",");r.field("max_gap_ns",s.maxGapNs);r.text(",");r.field("max_prefix_ns",s.maxPrefixNs);
    r.text(",");r.field("max_runtime_ns",s.maxRuntimeNs);r.text(",");r.field("max_pre_scan_ns",s.maxPreScanNs);r.text(",");r.field("max_scan_ns",s.maxScanNs);r.text(",");r.field("max_tail_ns",s.maxTailNs);r.send();
    BridgeReply counts;counts.text(",");counts.field("slow",s.slow);counts.text(",");counts.field("excluded",s.excluded);
    counts.text(",");counts.field("contended_entries",s.contendedEntries);counts.text(",");counts.field("contended_records",s.contendedRecords);
    counts.text(",");counts.field("missing_steal_entries",s.missingStealEntries);counts.text(",");counts.field("backwards_steal",s.backwardsSteal);
    counts.text(",");counts.field("steal_exceeds_gap",s.stealExceedsGap);counts.text(",");counts.field("migrated",s.migrated);counts.send();
    BridgeReply metadata;
    metadata.text(",\"saturated\":");metadata.text(s.saturated?"true":"false");metadata.text(",\"scope\":\"BSP LAPIC IRQ after GS guard through BSP housekeeping; excludes IPIs; paired entry wall/steal are separate records, not atomic host-delay truth; tail may include blocking/migration; top 16 completed slow events; contention counts since boot\",\"events\":[");metadata.send();
    for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply row;
        if(i)row.text(",");row.text("{");row.field("sequence",e.token.sequence);row.text(",");row.field("previous_arrival_ns",e.token.previousArrivalNs);
        row.text(",");row.field("arrival_ns",e.token.arrivalNs);row.text(",");row.field("scheduler_ns",e.schedulerNs);
        row.text(",");row.field("after_runtime_ns",e.afterRuntimeNs);row.text(",");row.field("before_scan_ns",e.beforeScanNs);row.text(",");row.field("after_scan_ns",e.afterScanNs);
        row.text(",");row.field("gap_ns",e.token.gapNs);row.text(",");row.field("prefix_ns",e.prefixNs);row.text(",");row.field("runtime_ns",e.runtimeNs);
        row.text(",");row.field("pre_scan_ns",e.preScanNs);row.text(",");row.field("scan_ns",e.scanNs);row.text(",");row.field("candidates",e.candidates);
        row.send();BridgeReply tail;
        tail.text(",");tail.field("after_bsp_ns",e.afterBspNs);tail.text(",");tail.field("tail_ns",e.tailNs);tail.text(",");tail.field("completion_cpu",e.completionCpu);
        tail.text(",");tail.field("steal_ns",e.token.stealNs);tail.text(",");tail.field("previous_steal_ns",e.token.previousStealNs);tail.text(",");tail.field("steal_delta_ns",e.token.stealDeltaNs);
        tail.text(",\"has_steal\":");tail.text(e.token.hasSteal?"true":"false");tail.text(",\"has_steal_gap\":");tail.text(e.token.hasStealGap?"true":"false");
        tail.text(",\"interrupted_rip\":\"0x");tail.number(e.token.rip,true);tail.text("\",");tail.field("interrupted_cs",e.token.cs);tail.text("}");tail.send();
    }
    DebugChannelSend("]}\n");
}

static void DebugReadyWatch(const ReadyWatchSnapshot& s)
{
    BridgeReply r;r.text(",\"watch\":{");r.field("pid",s.pid);r.text(",");r.field("incarnation",s.incarnation);
    r.text(",");r.field("samples",s.samples);r.text(",");r.field("timed_samples",s.timedSamples);
    r.text(",");r.field("max_queue_ns",s.maxQueueNs);r.text(",");r.field("max_late_ms",s.maxLateMs);
    r.text(",");r.field("slow",s.slow);r.text(",");r.field("excluded",s.excluded);r.text(",");r.field("invalid",s.invalid);
    r.text(",");r.field("invalid_activity",s.invalidActivity);
    r.text(",\"pending\":");r.text(s.pending?"true":"false");r.text(",\"saturated\":");r.text(s.saturated?"true":"false");r.send();
    DebugChannelSend(",\"scope\":\"one PID/incarnation; ready insertion to dispatch; deadline lateness sampled after ready insertion in elapsed milliseconds; early wakes clamp to zero; excludes post-dispatch return; largest 16 slow events only\",\"activity_scope\":\"while watched task queued; delivered periodic IRQ contexts, not CPU time; no IPIs; other dispatch bookkeeping, not proof of completed context switches; missing observations do not prove idle; sched irq-accounting status reports potential skipped ticks; zero rows omitted\",\"events\":[");
    for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply row;
        if(i)row.text(",");row.text("{");row.field("ready_ns",e.readyNs);row.text(",");row.field("dispatch_ns",e.dispatchNs);
        row.text(",");row.field("deadline_tick_ms",e.deadlineTick);row.text(",");row.field("ready_tick_ms",e.readyTick);
        row.text(",");row.field("queue_ns",e.queueNs);row.text(",");row.field("late_ms",e.lateMs);
        row.text(",\"has_deadline\":");row.text(e.hasDeadline?"true":"false");row.text(",\"cpus\":[");row.send();
        bool first=true;
        for(unsigned cpu=0;cpu<ReadyWatchCpus;++cpu){const auto& c=e.cpus[cpu];if(!c.Any())continue;BridgeReply activity;
            if(!first)activity.text(",");first=false;activity.text("{");activity.field("cpu",cpu);
            activity.text(",");activity.field("periodic_user_ticks",c.userTicks);activity.text(",");activity.field("periodic_kernel_busy_ticks",c.kernelTicks);
            activity.text(",");activity.field("periodic_idle_ticks",c.idleTicks);activity.text(",");activity.field("periodic_other_ticks",c.otherTicks);
            activity.text(",");activity.field("other_user_dispatches",c.userDispatches);activity.text(",");activity.field("other_kernel_dispatches",c.kernelDispatches);
            activity.text(",");activity.field("context_samples",c.contextSamples);
            activity.text(",\"last_interrupted_rip\":\"0x");activity.number(c.lastRip,true);activity.text("\",");
            activity.field("last_current_pid",c.lastPid);activity.text(",");activity.field("last_current_incarnation",c.lastIncarnation);
            activity.text(",");activity.field("last_context_kind",c.lastKind);
            activity.text("}");activity.send();
        }
        DebugChannelSend("]}");
    }
    DebugChannelSend("]}");
}

static void DebugReadyLatency(ReadyLatencyAction action)
{
    ReadyLatencySnapshot snapshot{};
    SchedulerReadyLatency(action, &snapshot);
    BridgeReply header;
    header.text("{\"enabled\":"); header.text(snapshot.enabled ? "true" : "false");
    header.text(",\"policy\":\""); header.text(snapshot.policy); header.text("\",");
    header.field("reset_generation", snapshot.resetGeneration);
    header.text(","); header.field("enqueues", snapshot.enqueues);
    header.text(","); header.field("cancelled", snapshot.cancelled);
    header.text(","); header.field("pending_captured", snapshot.pending);
    header.text(","); header.field("untracked_dispatches", snapshot.untrackedDispatches);
    header.text(","); header.field("unavailable_clock_events", snapshot.unavailableClock);
    header.text(","); header.field("backwards_clock", snapshot.backwardsClock);
    header.text(","); header.field("preexisting_queued", snapshot.preexistingQueued);
    header.text(","); header.field("preexisting_dispatches", snapshot.preexistingDispatches);
    header.text(",\"scope\":\"observed queue insertion to dispatch bookkeeping; excludes blocked time, pre-enqueue wakeup delay and return-to-user time; stable clock required\",\"histogram_upper_bounds_ns\":[");
    header.send();
    BridgeReply bounds;
    for (unsigned i = 0; i + 1 < ReadyLatencyBins; ++i) {
        if (i) bounds.text(","); bounds.number(ReadyLatencyBoundsNs[i]);
    }
    bounds.text(",null]"); bounds.send();
    auto send = [](const char* name, const ReadyLatencyCounts& counts) {
        BridgeReply row;
        row.text(",\""); row.text(name); row.text("\":{");
        row.field("samples", counts.samples);
        row.text(","); row.field("sum_ns", counts.sumNs);
        row.text(","); row.field("maximum_ns", counts.maximumNs);
        row.text(","); row.field("maximum_pid", counts.maximumPid);
        row.text(","); row.field("maximum_incarnation", counts.maximumIncarnation);
        row.text(",\"sum_saturated\":"); row.text(counts.sumSaturated ? "true" : "false");
        row.text(",\"histogram\":[");
        for (unsigned i = 0; i < ReadyLatencyBins; ++i) {
            if (i) row.text(","); row.number(counts.bins[i]);
        }
        row.text("]}"); row.send();
    };
    send("user", snapshot.user); send("kernel", snapshot.kernel);
    DebugReadyWatch(snapshot.watch);
    DebugChannelSend("}\n");
}

static void DebugAudioDiagnostics()
{
    AudioMixerDiagnostic snapshot{};
    AudioMixerDiagnosticSnapshot(&snapshot);
    BridgeReply header;
    header.text("{"); header.field("guest_clock_ns", snapshot.clockNs);
    header.text(","); header.field("ready", snapshot.ready);
    header.text(","); header.field("clocked", snapshot.clocked);
    header.text(",\"scope\":\"cached mixer accounting; separately sampled clock; no driver polling; identities and epochs guard reuse/reset\",\"streams\":[");
    header.send();
    bool first = true;
    for (const auto& stream : snapshot.streams) {
        if (!stream.identity) continue;
        BridgeReply row;
        if (!first) row.text(",");
        first = false;
        row.text("{"); row.field("identity", stream.identity);
        row.text(","); row.field("epoch", stream.epoch);
        row.text(","); row.field("submitted_frames", stream.submittedFrames);
        row.text(","); row.field("completed_frames", stream.completedFrames);
        row.text(","); row.field("software_frames", stream.softwareFrames);
        row.text(","); row.field("inflight_frames", stream.inFlightFrames);
        row.text(","); row.field("capacity_frames", stream.capacityFrames);
        row.text(","); row.field("fragment_frames", stream.fragmentFrames);
        row.text(","); row.field("available_frames", stream.availableFrames);
        row.text(","); row.field("staging_frames", stream.stagingFrames);
        row.text(","); row.field("writable_frames", stream.writableFrames);
        row.text(","); row.field("enabled", stream.enabled);
        row.text(","); row.field("discontinuity", stream.discontinuity);
        row.text("}"); row.send();
    }
    DebugChannelSend("]}\n");
}

static void DebugTaskbarLayout()
{
    WmTaskbarDebugState state;
    WmTaskbarDebugSnapshot(state);
    BridgeReply r;
    r.text("{"); r.field("count", state.count);
    r.text(",\"bar_y\":"); r.number(uint64_t(state.barY < 0 ? 0 : state.barY));
    r.text(state.held ? ",\"held\":true" : ",\"held\":false");
    r.text(state.dragging ? ",\"dragging\":true" : ",\"dragging\":false");
    r.text(state.previewActive ? ",\"preview\":true" : ",\"preview\":false");
    r.text(state.menuOpen ? ",\"menu\":" : ",\"menu\":null");
    if (state.menuOpen) {
        r.quoted(state.menuTaskbar ? "taskbar" : "app");
        r.text(","); r.field("menu_rows", state.menuRows);
        r.text(",\"menu_row0\":[");
        for (int i = 0; i < 4; ++i) {
            if (i) r.text(",");
            r.number(uint64_t(state.menuRow[i] < 0 ? 0 : state.menuRow[i]));
        }
        r.text("]");
    }
    r.text(",\"buttons\":[");
    for (uint32_t i = 0; i < state.count; ++i) {
        const auto& b = state.buttons[i];
        if (i) r.text(",");
        r.text("{\"x\":"); r.number(uint64_t(b.x < 0 ? 0 : b.x));
        r.text(",\"y\":"); r.number(uint64_t(b.y < 0 ? 0 : b.y));
        r.text(","); r.field("w", uint64_t(b.w < 0 ? 0 : b.w));
        r.text(","); r.field("h", uint64_t(b.h < 0 ? 0 : b.h));
        r.text(","); r.field("window", b.window);
        r.text(",\"pin\":"); r.quoted(b.pin);
        r.text(b.highlighted ? ",\"highlighted\":true}" : ",\"highlighted\":false}");
    }
    r.text("]}\n");
    r.send();
}

static void DebugLauncherStatus()
{
    LauncherPersistenceStatus state;
    WmLauncherPersistenceStatus(state);
    BridgeReply r;
    r.text("{\"worker\":"); r.quoted(state.worker);
    r.text(",\"path\":"); r.quoted(state.path); r.text(",");
    r.field("layout_epoch", state.layoutEpoch); r.text(",");
    r.field("saved_epoch", state.savedEpoch);
    r.text(state.pending ? ",\"pending\":true" : ",\"pending\":false");
    r.text(state.saving ? ",\"saving\":true" : ",\"saving\":false");
    r.text(",\"last_load\":{\"stage\":"); r.quoted(state.load.stage); r.text(",");
    r.field("errno", -state.load.error);
    r.text("},\"last_save\":{\"stage\":"); r.quoted(state.save.stage); r.text(",");
    r.field("errno", -state.save.error);
    r.text("},\"pins\":[");
    for (uint32_t i = 0; i < state.pinCount; ++i) {
        if (i) r.text(",");
        r.quoted(state.pins[i]);
    }
    const auto user = WmLauncherUserManifestStatus();
    r.text("],\"user_manifest\":{\"path\":"); r.quoted(UserLauncherManifestPath);
    r.text(",\"last_load\":{\"stage\":"); r.quoted(user.load.stage); r.text(",");
    r.field("errno", -user.load.error);
    r.text("},"); r.field("entries", user.entries);
    r.text(","); r.field("rejected", user.rejected);
    r.text("}}\n");
    r.send();
}

// Process-context only: pin completed AS identities without following a raw
// proc->addressSpace pointer that a concurrent exec could retire.
static void DebugMemoryBreakdown()
{
    constexpr unsigned ownerCapacity = 2048, topOwners = 16;
    auto* owners = static_cast<BdwBufferOwnerUsage*>(kmalloc(sizeof(BdwBufferOwnerUsage) * ownerCapacity));
    auto* tasks = static_cast<DebugTaskSnapshot*>(kmalloc(sizeof(DebugTaskSnapshot) * MAX_PROCESSES));
    auto* live = static_cast<uint64_t*>(kmalloc(sizeof(uint64_t) * MAX_PROCESSES));
    if (!owners || !tasks || !live) {
        kfree(owners); kfree(tasks); kfree(live);
        DebugChannelSend("{\"error\":\"memory_breakdown_allocation_failed\"}\n");
        return;
    }
    memset(owners, 0, sizeof(BdwBufferOwnerUsage) * ownerCapacity);
    memset(live, 0, sizeof(uint64_t) * MAX_PROCESSES);
    uint32_t total = 0;
    uint64_t begin = 0, end = 0;
    const unsigned count = SchedulerSnapshotDebugTasks(tasks, MAX_PROCESSES, &total, &begin, &end);
    for (unsigned i = 0; i < count; ++i) {
        const auto& task = tasks[i];
        if (task.tgid < MAX_PROCESSES && task.state != ProcessState::Terminated)
            live[task.tgid] = task.groupIncarnation;
    }
    kfree(tasks);
    auto* actor = ProcessCurrent();
    if (actor) SchedulerKernelRegionEnter(actor);
    const auto gpu = BdwGpuBufferMemorySnapshot(owners, ownerCapacity, live, MAX_PROCESSES);
    if (actor) SchedulerKernelRegionLeave(actor);
    kfree(live);
    BdwBufferOwnerUsage top[topOwners]{};
    for (unsigned i = 0; i < ownerCapacity; ++i) {
        auto candidate = owners[i];
        for (auto& row : top) {
            if (candidate.bytes <= row.bytes) continue;
            const auto previous = row;
            row = candidate;
            candidate = previous;
        }
    }
    kfree(owners);
    const auto memory = PmmReadOwnerStats();
    BridgeReply r;
    r.text("{\"version\":1,");
    r.field("ram_pages", memory.ramPages); r.text(",");
    r.field("free_pages", memory.freePages); r.text(",");
    r.field("quarantined_pages", memory.quarantinedPages); r.text(",");
    r.field("cached_pages", memory.CachedPages()); r.text(",");
    r.field("available_pages", memory.AvailablePages()); r.text(",");
    r.field("reclaimable_exec_cache_pages", memory.idleExecCachePages); r.text(",");
    r.field("reclaimable_fs_buffer_pages", memory.Pages(PmmOwner::FsBlockCache));
    r.text(",\"classes\":{");
    for (unsigned i = 1; i < PmmOwnerCount; ++i) {
        if (i > 1) r.text(",");
        r.quoted(PmmOwnerNames[i]); r.text(":{");
        r.field("pages", memory.pages[i]); r.text(",");
        r.field("bytes", memory.pages[i] * 4096); r.text("}");
    }
    r.text("},\"gpu\":{");
    r.field("buffers", gpu.buffers); r.text(",");
    r.field("bytes", gpu.bytes); r.text(",");
    r.field("mapped_buffers", gpu.mappedBuffers); r.text(",");
    r.field("mapped_bytes", gpu.mappedBytes); r.text(",");
    r.field("unreferenced_buffers", gpu.unusedBuffers); r.text(",");
    r.field("unreferenced_bytes", gpu.unusedBytes); r.text(",");
    r.field("imported_buffers", gpu.importedBuffers); r.text(",");
    r.field("imported_bytes", gpu.importedBytes); r.text(",");
    r.field("exited_creator_buffers", gpu.exitedBuffers); r.text(",");
    r.field("exited_creator_bytes", gpu.exitedBytes); r.text(",");
    r.field("owner_table_overflow_buffers", gpu.unlistedOwnersBuffers);
    r.text(",\"top_owners\":[");
    for (unsigned i = 0; i < topOwners && top[i].buffers; ++i) {
        if (i) r.text(",");
        r.text("{"); r.field("pid", top[i].pid); r.text(",");
        r.field("incarnation", top[i].incarnation); r.text(",");
        r.text(top[i].exited ? "\"exited\":true," : "\"exited\":false,");
        r.field("buffers", top[i].buffers); r.text(",");
        r.field("bytes", top[i].bytes); r.text("}");
    }
    r.text("]}}\n"); r.send();
}

static void DebugMemoryCensus()
{
    Process* actor=ProcessCurrent();
    if(!actor) { DebugChannelSend("{\"error\":\"process_context_required\"}\n");return; }
    struct Operation {
        Process* process;
        explicit Operation(Process* p):process(p) { SchedulerKernelRegionEnter(process); }
        ~Operation() { SchedulerKernelRegionLeave(process); }
    } operation(actor);
    const uint64_t ceiling=AddressSpaceIdentityCeiling();
    BridgeReply header;header.text("{\"kind\":\"memory_census\",\"scope\":\"completed_user_address_spaces\",");
    header.field("identity_ceiling",ceiling);header.text("}\n");header.send();
    uint64_t cursor=0,spaces=0;
    while(auto* space=AddressSpaceNextReference(cursor,ceiling)) {
        struct Pin { AddressSpaceState* space;~Pin(){AddressSpaceUnref(space);}
            void release(){AddressSpaceUnref(space);space=nullptr;} } pin{space};
        cursor=space->identity;++spaces;const uint16_t allocationPid=space->allocationPid;
        constexpr unsigned kinds=static_cast<unsigned>(MappingKind::Heap)+1;
        struct Category { uint64_t virtualPages=0,ramPages=0,ranges=0;VmmRangeStats pages; } categories[kinds]{};
        uint64_t generation=0;bool valid=true;
        KRwLockWriteLock(&space->mutation);
        generation=space->generation;
        for(auto* node=space->ranges.head;node;node=node->next) {
            const auto& range=node->range;const unsigned index=static_cast<unsigned>(range.kind);
            if(index>=kinds) { valid=false;break; }
            VmmRangeStats pages{};
            const bool ram=range.kind!=MappingKind::Device || range.leafOwnership!=MappingLeafOwnership::Borrowed;
            if(!VmmMeasureRange(space->pageTable,range.begin,range.end,ram,&pages)) { valid=false;break; }
            auto& category=categories[index];++category.ranges;
            category.virtualPages+=(range.end-range.begin)/4096;
            if(ram)category.ramPages+=pages.backedPages;
            auto& total=category.pages;
            total.backedPages+=pages.backedPages;total.hiddenPages+=pages.hiddenPages;
            total.cowPages+=pages.cowPages;total.writablePages+=pages.writablePages;
            total.multiplyMappedPages+=pages.multiplyMappedPages;
            total.unknownMapCountPages+=pages.unknownMapCountPages;
            total.proportionalUnits+=pages.proportionalUnits;
            total.tableEntriesVisited+=pages.tableEntriesVisited;total.lockBatches+=pages.lockBatches;
        }
        KRwLockWriteUnlock(&space->mutation);
        pin.release(); // backpressured output must not pin a large exiting AS
        // Never format or send while holding AS/PT/registry locks.
        if(!valid) {
            BridgeReply r;r.text("{\"error\":\"unsupported_range\",");r.field("as_id",cursor);r.text("}\n");r.send();continue;
        }
        static const char* names[kinds]={"anonymous","file","memfd","device","image","stack","heap"};
        for(unsigned i=0;i<kinds;++i) {
            const auto& category=categories[i];if(!category.ranges)continue;
            const auto& pages=category.pages;
            BridgeReply r;r.text("{");r.field("as_id",cursor);r.text(",");r.field("allocation_pid",allocationPid);
            r.text(",");r.field("generation",generation);r.text(",\"mapping_kind\":\"");r.text(names[i]);r.text("\",");
            r.field("ranges",category.ranges);r.text(",");r.field("virtual_bytes",category.virtualPages*4096);
            r.text(",");r.field("backed_bytes",pages.backedPages*4096);
            r.text(",");r.field("mapped_ram_bytes",category.ramPages*4096);
            r.text(",");r.field("proportional_bytes",pages.proportionalUnits>>16);
            r.text(",");r.field("hidden_bytes",pages.hiddenPages*4096);
            r.text(",");r.field("cow_bytes",pages.cowPages*4096);
            r.text(",");r.field("writable_bytes",pages.writablePages*4096);
            r.text(",");r.field("multiply_mapped_bytes",pages.multiplyMappedPages*4096);
            r.text(",");r.field("unknown_mapcount_pages",pages.unknownMapCountPages);
            r.text(",");r.field("table_entries_visited",pages.tableEntriesVisited);
            r.text(",");r.field("pt_lock_batches",pages.lockBatches);r.text("}\n");r.send();
        }
    }
    BridgeReply footer;footer.text("{\"snapshot\":\"rolling\",");footer.field("spaces",spaces);
    footer.text(",\"excludes\":\"construction,staging,cache-only,kernel,page-tables,queued-teardown,quarantine\"}\n");footer.send();
}

// Explicitly enabled diagnostic; call only in a scheduled kernel thread with
// interrupts enabled and no locks held. The temporary lock is private to this
// invocation. No I/O or scheduler call is made while interrupts are disabled.
static uint32_t DebugIrqTryLockProbe()
{
    uint64_t original;
    __asm__ volatile("pushfq; pop %0" : "=r"(original) :: "memory");
    if(!(original&0x200) || !ProcessCurrent() || !ProcessCurrent()->isKernelThread)return 0;
    uint32_t passed=0;
    for(unsigned enabled=0;enabled<2;++enabled) {
        IrqSpinLock lock{};uint64_t saved=~uint64_t(0),during=0,after=0;
        if(enabled)__asm__ volatile("sti" ::: "memory");
        else __asm__ volatile("cli" ::: "memory");
        const bool acquired=IrqSpinLockTryAcquire(&lock,&saved);
        __asm__ volatile("pushfq; pop %0" : "=r"(during) :: "memory");
        if(acquired)IrqSpinLockRelease(&lock,saved);
        __asm__ volatile("pushfq; pop %0" : "=r"(after) :: "memory");
        if(acquired && !(during&0x200) && bool(saved&0x200)==bool(enabled) &&
           bool(after&0x200)==bool(enabled) && lock.next==lock.serving)passed|=1u<<(enabled*2);
        // Simulate a held ticket without involving another CPU or touching
        // diagnostic ownership. Failure must not alter the caller's flags.
        lock.next=1;lock.serving=0;saved=~uint64_t(0);
        const bool busy=IrqSpinLockTryAcquire(&lock,&saved);
        __asm__ volatile("pushfq; pop %0" : "=r"(after) :: "memory");
        if(!busy && saved==~uint64_t(0) && bool(after&0x200)==bool(enabled) &&
           lock.next==1 && lock.serving==0)passed|=2u<<(enabled*2);
        if(busy)IrqSpinLockRelease(&lock,saved);
    }
    __asm__ volatile("sti" ::: "memory"); // original IF was checked above
    return passed;
}

void DebugHandleCommand(const char* cmd, uint32_t len)
{
    (void)len;

    // Request envelopes separate replies from the continuously streamed logs.
    // Tokens are bounded decimal IDs; no recursive envelopes are accepted.
    if (cmd[0] == '@') {
        char token[24]; uint32_t i = 1, n = 0;
        while (cmd[i] >= '0' && cmd[i] <= '9' && n < sizeof(token)-1)
            token[n++] = cmd[i++];
        token[n] = 0;
        if (!n || cmd[i] != ' ' || cmd[i+1] == '@') return;
        char marker[64];
        // Token is decimal-only, so it cannot inject another protocol line.
        uint32_t p = 0; const char* begin = "BRIDGE_BEGIN ";
        while (*begin) marker[p++] = *begin++;
        for (uint32_t j=0;j<n;++j) marker[p++] = token[j];
        marker[p++]='\n';marker[p]=0;DebugChannelSend(marker);
        DebugHandleCommand(cmd+i+1, len-i-1);
        p=0;const char* end="BRIDGE_END ";
        while (*end) marker[p++]=*end++;
        for (uint32_t j=0;j<n;++j) marker[p++]=token[j];
        marker[p++]='\n';marker[p]=0;DebugChannelSend(marker);
        return;
    }
#if defined(BROOK_SSD_AUTO_RECOVERY)
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    if (!GuardedDesktopBridgeEnabled()) {
#endif
    switch(RecoveryDebugClassify(cmd)) {
        case RecoveryDebugCommand::Guard:
        case RecoveryDebugCommand::Hardware:
            if(DebugHardwareHandleCommand(cmd,len))return;
            break;
        case RecoveryDebugCommand::Epoch:
            if(DebugEpochHandleCommand(cmd))return;
            break;
        case RecoveryDebugCommand::JobCaps:DebugChannelSend("{\"job_api\":0}\n");return;
        case RecoveryDebugCommand::UiCaps:DebugChannelSend("{\"ui_api\":0}\n");return;
        case RecoveryDebugCommand::Deny:break;
    }
    DebugChannelSend("{\"recovery_error\":\"Command unavailable in guarded recovery\"}\n");return;
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    }
#endif
#endif
    if (DebugHardwareHandleCommand(cmd,len)) return;
    if (DebugEpochHandleCommand(cmd)) return;
#if defined(BROOK_BRIDGE_V3) && !defined(BROOK_HOST_TEST)
    if (DebugRoHandleCommand(cmd)) return;
#endif
    if (DebugPresenceHandleCommand(cmd)) return;
    if (DebugJobHandleCommand(cmd)) return;
    if (DebugUiHandleCommand(cmd)) return;
    if (CompositorSnipDebugCommand(cmd)) return;
    // Guarded frame leases bind request/status/release to one guest boot.
    // Legacy unguarded capture remains available for older bridge clients.
    char guardedFrame[224];
    if(StrStartsWith(cmd,"bridge frame guarded ")) {
        const char* argument=cmd+21;char boot[33]{};
        for(uint32_t i=0;i<32;++i) {
            if(!argument[i]){DebugChannelSend("{\"frame_error\":\"Invalid frame epoch\"}\n");return;}
            boot[i]=argument[i];
        }
        if(argument[32]!=' '||!DebugEpochMatches(boot)) {
            DebugChannelSend("{\"frame_error\":\"Stale guest boot\"}\n");return;
        }
        uint32_t n=0;const char* prefix="bridge frame ";
        while(*prefix)guardedFrame[n++]=*prefix++;
        argument+=33;
        while(*argument&&n+1<sizeof(guardedFrame))guardedFrame[n++]=*argument++;
        if(*argument){DebugChannelSend("{\"frame_error\":\"Command too long\"}\n");return;}
        guardedFrame[n]=0;cmd=guardedFrame;len=n;
    }
    if (NetStrEq(cmd, "bridge sync")) {
        // Synchronous acknowledgement: a process-launch reply cannot tell
        // the host whether filesystem metadata has actually been flushed.
        // Quiesce writing workloads before this command and host shutdown.
        int result = VfsSync(nullptr);
        BridgeReply r;
        r.text("{\"guest_sync_completed\":");
        r.text(result == 0 ? "true" : "false");
        r.text(",\"sync_guarantee\":\"checked_filesystem_and_device_flush\"}\n");
        r.send(); return;
    }
    if (NetStrEq(cmd, "bridge irq-trylock-probe")) {
        const auto status=__atomic_load_n(&g_irqTryLockProbeState,__ATOMIC_ACQUIRE);
        const auto passed=__atomic_load_n(&g_irqTryLockProbePassed,__ATOMIC_RELAXED);
        BridgeReply r;r.text("{\"enabled\":");r.text(g_irqTryLockProbe?"true":"false");
        r.text(",");r.field("state",status);r.text(",");r.field("passed_mask",passed);r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "bridge tcp send-probe")) {
        BridgeReply r;r.text("{\"enabled\":");r.text(g_tcpSendProbe?"true":"false");
        auto field=[&](const char* name,uint64_t& value) {r.text(",");r.field(name,__atomic_load_n(&value,__ATOMIC_RELAXED));};
        field("calls",g_tcpSendProbeStats.calls);field("bytes",g_tcpSendProbeStats.bytes);
        field("calls_at_most_mss",g_tcpSendProbeStats.smallCalls);field("calls_at_most_8mss",g_tcpSendProbeStats.mediumCalls);
        field("calls_over_8mss",g_tcpSendProbeStats.largeCalls);field("submitted_bytes",g_tcpSendProbeStats.submitted);
        field("acked_bytes",g_tcpSendProbeStats.acked);field("max_observed_outstanding",g_tcpSendProbeStats.maxOutstanding);
        field("retry_attempts",g_tcpSendProbeStats.retries);field("local_busy",g_tcpSendProbeStats.busy);
        field("congestion_waits",g_tcpSendProbeStats.congestionWaits);field("peer_window_waits",g_tcpSendProbeStats.peerWindowWaits);
        field("slot_capacity_waits",g_tcpSendProbeStats.slotWaits);field("call_drain_waits",g_tcpSendProbeStats.drainWaits);
        field("ack_samples",g_tcpSendProbeStats.samples);field("latest_ack_latency_ticks",g_tcpSendProbeStats.rttTicks);
        field("resume_since_latest_ack_ticks",g_tcpSendProbeStats.resumeTicks);
        field("worker_waits",g_tcpSendProbeStats.workerWaits);field("worker_waiter_displacements",g_tcpSendProbeStats.workerDisplacements);
        field("acks_while_worker_displaced",g_tcpSendProbeStats.ackWhileWorkerDisplaced);
        field("worker_at_or_after_wait_deadline",g_tcpSendProbeStats.workerDeadlineWakeups);
        field("producer_gate_waits",g_tcpSendProbeStats.producerGateWaits);field("producer_gate_at_or_after_deadline",g_tcpSendProbeStats.producerGateDeadline);
        field("producer_queue_waits",g_tcpSendProbeStats.producerQueueWaits);field("producer_queue_without_token",g_tcpSendProbeStats.producerQueueNoToken);
        field("producer_queue_at_or_after_deadline",g_tcpSendProbeStats.producerQueueDeadline);
        field("producer_pool_waits",g_tcpSendProbeStats.producerPoolWaits);field("producer_pool_at_or_after_deadline",g_tcpSendProbeStats.producerPoolDeadline);
        r.text("}\n");r.send();return;
    }
    if (StrStartsWith(cmd,"bridge arp-probe ")) {
        const char* address=cmd+sizeof("bridge arp-probe ")-1;
        uint32_t ip=0;uint32_t n=0;while(address[n])++n;
        if(!ParseDottedQuad(address,n,&ip)) { DebugChannelSend("{\"arp_probe_error\":\"invalid address\"}\n");return; }
        auto result=ArpAsyncProbeQuery(ip);
        if(result.status==AsyncArpTracker::Status::Pending){ArpAsyncProbeService();result=ArpAsyncProbeQuery(ip);}
        const char* status=result.status==AsyncArpTracker::Status::Pending?"pending":
            result.status==AsyncArpTracker::Status::Resolved?"resolved":
            result.status==AsyncArpTracker::Status::Failed?"failed":
            result.status==AsyncArpTracker::Status::Full?"full":"invalid";
        BridgeReply r;r.text("{\"arp_probe_api\":1,\"status\":\"");r.text(status);
        r.text("\",\"errno\":");r.number(result.error<0?static_cast<uint64_t>(-static_cast<int64_t>(result.error)):0);
        r.text(",");r.field("mac",result.mac);r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "bridge net arp flush")) {
        // Like `ip neigh flush all`: entries and queued frames are dropped.
        // net_poll flushes 50 ms later, after this exchange completes, so the
        // client's next connection is answered (SYN-ACK) from receive
        // processing with an empty table: the 2026-11-16 Dell failure path.
        SpinLockAcquire(&g_arpLock);
        const uint32_t entries = g_arpTable.Count(), frames = g_arpTable.QueuedFrames();
        SpinLockRelease(&g_arpLock);
        __atomic_store_n(&g_arpFlushAt, ApicTickCount() + 50, __ATOMIC_RELEASE);
        BridgeReply r;r.text("{\"arp_api\":1,\"deferred_ms\":50,");r.field("entries",entries);
        r.text(",");r.field("queued_frames",frames);r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "bridge net arp") || NetStrEq(cmd, "bridge net stats")) {
        const bool table = NetStrEq(cmd, "bridge net arp");
        struct Row { uint32_t ip; uint8_t state; uint8_t mac[6]; uint32_t probes, queued; uint64_t confirmed, used; };
        Row rows[ARP_CACHE_SIZE]; // ~2.5 KiB: copied out so no lock is held while replying
        uint32_t count = 0;
        SpinLockAcquire(&g_arpLock);
        const ArpNeighborStats st = g_arpTable.Stats();
        const uint32_t queuedFrames = g_arpTable.QueuedFrames();
        if (table)
            g_arpTable.ForEach([&](const ArpTable::EntryView& v) {
                if (count >= ARP_CACHE_SIZE) return;
                Row& row = rows[count++];
                row.ip = v.ip; row.state = static_cast<uint8_t>(v.state); memcpy(row.mac, v.mac, 6);
                row.probes = v.probes; row.queued = v.queued; row.confirmed = v.confirmedMs; row.used = v.usedMs;
            });
        else count = g_arpTable.Count();
        SpinLockRelease(&g_arpLock);
        const uint64_t now = ApicTickCount();
        BridgeReply r;
        r.text(table ? "{\"arp_api\":1," : "{\"net_stats_api\":1,");
        r.field("arp_capacity",ARP_CACHE_SIZE);r.text(",");r.field("arp_entries",count);
        r.text(",");r.field("arp_queued_frames",queuedFrames);
        r.text(",\"arp\":{");
        r.field("requests",st.requests);r.text(",");r.field("refresh_probes",st.refreshProbes);
        r.text(",");r.field("resolved",st.resolved);r.text(",");r.field("created",st.created);
        r.text(",");r.field("updated",st.updated);r.text(",");r.field("mac_changes",st.macChanges);
        r.text(",");r.field("failures",st.failures);r.text(",");r.field("refresh_failures",st.refreshFailures);
        r.text(",");r.field("evictions",st.evictions);r.text(",");r.field("queued",st.queued);
        r.text(",");r.field("queue_drops",st.queueDrops);r.text(",");r.field("fail_drops",st.failDrops);
        r.text(",");r.field("released",st.released);r.text("}");
        if (table) {
            r.text(",\"entries\":[");
            for (uint32_t i = 0; i < count; ++i) {
                const Row& row = rows[i];
                if (i) r.text(",");
                r.text("{\"ip\":\"");
                for (int b = 0; b < 4; ++b) { if (b) r.text("."); r.number((row.ip >> (8 * b)) & 0xFF); }
                r.text("\",\"state\":\"");
                r.text(row.state == static_cast<uint8_t>(ArpTable::State::Valid) ? "valid" : "incomplete");
                r.text("\",\"mac\":\"");
                for (int b = 0; b < 6; ++b) {
                    if (b) r.text(":");
                    const char* hex = "0123456789abcdef";
                    char pair[3] = {hex[row.mac[b] >> 4], hex[row.mac[b] & 15], 0}; r.text(pair);
                }
                r.text("\",");r.field("confirmed_age_ms",row.confirmed ? now - row.confirmed : 0);
                r.text(",");r.field("idle_ms",now - row.used);
                r.text(",");r.field("probes",row.probes);r.text(",");r.field("queued",row.queued);r.text("}");
            }
            r.text("]");
        } else {
            auto field=[&](const char* name,uint64_t& value){r.text(",");r.field(name,__atomic_load_n(&value,__ATOMIC_RELAXED));};
            auto& c = g_netCounters;
            field("arp_rx_requests",c.arpRxRequests);field("arp_rx_replies",c.arpRxReplies);
            field("arp_rx_ignored",c.arpRxIgnored);field("arp_rx_for_us",c.arpRxForUs);
            field("arp_rx_learned",c.arpRxLearned);field("arp_rx_not_learned",c.arpRxNotLearned);
            field("arp_requests_sent",c.arpRequestsSent);field("arp_replies_sent",c.arpRepliesSent);
            field("resolve_blocking",c.resolveBlocking);field("resolve_blocking_failed",c.resolveBlockingFailed);
            field("resolve_nonblocking",c.resolveNonBlocking);field("resolve_queued",c.resolveQueued);
            field("send_no_neighbor",c.sendNoNeighbor);field("rx_thread_overflow",c.rxThreadOverflow);
            field("socket_rx_bytes",g_socketRxBytes);field("socket_rx_denied",g_socketRxDenied);
            field("tcp_rx_growths",g_tcpRxGrowths);
            field("udp_rx_full",c.udpRxFull);field("udp_rx_corrupt",c.udpRxCorrupt);
            field("udp_tx_busy_retries",g_udpTxBusyRetries);field("udp_tx_busy_drops",g_udpTxBusyDrops);field("syn_queue_full",c.synQueueFull);
            field("syn_no_socket",c.synNoSocket);field("syn_recv_evicted",c.synRecvEvicted);
            uint32_t rxThreads = 0;
            for (auto* p : g_netRxThreads) rxThreads += __atomic_load_n(&p, __ATOMIC_RELAXED) != nullptr;
            r.text(",");r.field("rx_threads_active",rxThreads);
        }
        r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "bridge network")) {
        NetDriverSnapshot s{};
        NetSingleInterfaceSnapshot interface{};
        const bool singleInterface=NetReadSingleInterface(&interface);
        const bool available=g_netIf && g_netIf->snapshot && g_netIf->snapshot(g_netIf,&s);
        BridgeReply r;r.text("{\"network_driver_snapshot\":");
        if(!available) r.text("null");
        else {
            r.text("{");r.field("rx_completed",s.received);
            r.text(",");r.field("tx_completed",s.transmitted);
            r.text(",");r.field("rx_dropped",s.dropped);
            r.text(",");r.field("tx_busy",s.txBusy);
            r.text(",");r.field("rx_backpressure_entries",s.rxBackpressureEntries);
            r.text(",");r.field("rx_zero_outstanding_entries",s.rxZeroOutstandingEntries);
            r.text(",");r.field("rx_dispatch_busy",s.rxDispatchBusy);
            r.text(",");r.field("rx_depth",s.rxDepth);
            r.text(",");r.field("rx_outstanding",s.rxOutstanding);
            r.text(",");r.field("rx_queued",s.rxQueued);
            r.text(",");r.field("rx_queue_high_water",s.rxQueueHighWater);
            r.text(",");r.field("tx_depth",s.txDepth);
            r.text(",");r.field("rx_missed",s.rxMissed);
            r.text(",");r.field("rx_no_buffer",s.rxNoBuffer);
            r.text(",");r.field("net_poll_fast_wakes",g_netPollFastWakes);
            r.text(",");r.field("net_poll_cycles",__atomic_load_n(&g_netPollCycles,__ATOMIC_RELAXED));
            r.text(",");r.field("msi_enabled",__atomic_load_n(&g_netPollMsiMask,__ATOMIC_ACQUIRE)&1u);
            r.text(",");r.field("msi_wakes",__atomic_load_n(&g_netPollMsiWakes[0],__ATOMIC_RELAXED));
            r.text(",\"failed\":");r.text(s.failed?"true":"false");r.text("}");
        }
        r.text(",");r.field("tcp_ack_submit_failures",__atomic_load_n(&g_tcpAckSubmissionFailures,__ATOMIC_RELAXED));
        r.text(",");r.field("single_interface_generation",singleInterface?interface.generation:0);
        r.text(",");r.field("tcp_recv_window_cap_bytes",g_tcpReceiveWindowCap==~uint32_t(0)?0:g_tcpReceiveWindowCap);
        r.text(",");r.field("socket_rx_bytes",__atomic_load_n(&g_socketRxBytes,__ATOMIC_RELAXED));
        r.text(",");r.field("socket_rx_budget_bytes",SocketRxBudget);
        r.text(",");r.field("socket_rx_denied",__atomic_load_n(&g_socketRxDenied,__ATOMIC_RELAXED));
        r.text(",");r.field("tcp_rx_growths",__atomic_load_n(&g_tcpRxGrowths,__ATOMIC_RELAXED));
        r.text(",\"tcp_receive\":{");r.field("ooo_arrivals",__atomic_load_n(&g_tcpReceiveDiagnostics.oooArrivals,__ATOMIC_RELAXED));
        r.text(",");r.field("ooo_stored",__atomic_load_n(&g_tcpReceiveDiagnostics.oooStored,__ATOMIC_RELAXED));
        r.text(",");r.field("ooo_overlap",__atomic_load_n(&g_tcpReceiveDiagnostics.oooOverlap,__ATOMIC_RELAXED));
        r.text(",");r.field("ooo_capacity",__atomic_load_n(&g_tcpReceiveDiagnostics.oooCapacity,__ATOMIC_RELAXED));
        // Legacy fixed-slot diagnostics. The bitmap has no slot length
        // or slot count limit. Out-of-window data is ooo_capacity.
        r.text(",");r.field("ooo_oversize",0);
        r.text(",");r.field("ooo_full",0);
        r.text(",");r.field("clipped_segments",__atomic_load_n(&g_tcpReceiveDiagnostics.clippedSegments,__ATOMIC_RELAXED));
        r.text(",");r.field("checksum_bad",__atomic_load_n(&g_tcpReceiveDiagnostics.checksumBad,__ATOMIC_RELAXED));r.text("}");
        r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "tcp stats")) {
        BridgeReply r;r.text("{\"tcp_stats_api\":1,\"trace\":");r.text(TcpTraceEnabled()?"true":"false");
        const struct { const char* name; const uint64_t& value; } fields[] = {
            {"tx_packets",g_tcpTotals.txPkts},{"rx_packets",g_tcpTotals.rxPkts},
            {"tx_bytes",g_tcpTotals.txBytes},{"rx_bytes",g_tcpTotals.rxBytes},
            {"tx_pure_acks",g_tcpTotals.txAcks},{"rx_pure_acks",g_tcpTotals.rxAcks},
            {"tx_control",g_tcpTotals.txControl},{"rx_control",g_tcpTotals.rxControl},
            {"tx_resets",g_tcpTotals.txRst},{"rx_resets",g_tcpTotals.rxRst},
            {"synacks_sent",g_tcpTotals.synAcks},{"send_failures",g_tcpTotals.sendFailures},
            {"debug_clients",g_tcpTotals.debugClients},{"debug_disconnects",g_tcpTotals.debugDisconnects},
        };
        for (const auto& f : fields) {r.text(",");r.field(f.name,TcpTotalGet(f.value));}
        r.text("}\n");r.send();return;
    }
    if (NetStrEq(cmd, "bridge stats")) {
        uint64_t total = PmmGetRamPageCount(), free = PmmGetFreePageCount();
        uint32_t count=0,running=0;SchedulerGetProcessCounts(count,running);
        auto t = CompositorGetTiming();
        BridgeReply r;r.text("{");r.field("total_memory_bytes",total*4096);
        r.text(",");r.field("wait_stats_api",1);
        r.text(",");r.field("free_memory_bytes",free*4096);
        r.text(",");r.field("used_memory_bytes",(total-free)*4096);
        const auto tasks = SchedulerTaskIdStats();
        r.text(",\"user_birth_closed\":");r.text(tasks.userClosed ? "true" : "false");
        r.text(",");r.field("pending_user_births", tasks.pendingUser);
#if defined(BROOK_BRIDGE_V3)
        if (DebugChannelReplyAuthenticated()) {
            r.text(",\"task_ids\":");
            WriteBridgeTaskStats(r, tasks, ProcessTaskAllocationFailures(), SmpGetCpuCount(), KERNEL_STACK_SIZE);
        }
#endif
        const auto cleanup=ProcessGetCleanupStatus();
        r.text(",\"cleanup\":{");r.field("live_user_address_spaces",cleanup.liveUserAddressSpaces);
        r.text(",");r.field("queued_processes",cleanup.queuedProcesses);
        r.text(",");r.field("queued_address_spaces",cleanup.queuedAddressSpaces);
        r.text(",");r.field("active_finalizers",cleanup.activeFinalizers);
        r.text(",");r.field("completed_processes",cleanup.completedProcesses);
        r.text(",");r.field("completed_address_spaces",cleanup.completedAddressSpaces);r.text("}");
        const auto oom=OomRecoverySnapshot();
        const char* phases[]={"idle","reclaiming","selecting","waiting","stalled","cooldown","draining"};
        r.text(",\"oom\":{\"enabled\":");r.text(oom.enabled?"true":"false");
        r.text(",\"phase\":\"");r.text(oom.phase<sizeof(phases)/sizeof(phases[0])?phases[oom.phase]:"unknown");r.text("\"");
        r.text(",");r.field("allocation_failures",oom.failures);
        r.text(",");r.field("last_victim_pid",oom.lastVictimPid);
        r.text(",");r.field("last_victim_incarnation",oom.lastVictimIncarnation);
        r.text(",");r.field("exclusive_pages_estimate",oom.exclusivePagesEstimate);
        r.text(",");r.field("free_before_bytes",oom.lastFreeBeforeBytes);
        r.text(",");r.field("free_after_bytes",oom.lastFreeAfterBytes);
        r.text(",");r.field("last_event_sequence",oom.lastEventSequence);r.text("}");
        r.text(",");r.field("process_count",count);
        r.text(",");r.field("running_process_count",running);
        // Device transfer totals per storage source plus the taskbar's last
        // R/W sample (bytes/s, refreshed every 500 ms by the compositor).
        const auto desktop=WmDesktopTelemetryRead();
        r.text(",\"storage\":{");r.field("taskbar_sample_tick_ms",desktop.tick);
        r.text(",");r.field("taskbar_read_bytes_per_second",desktop.readBytesPerSecond);
        r.text(",");r.field("taskbar_write_bytes_per_second",desktop.writeBytesPerSecond);
        for(uint32_t source=0;source<uint32_t(StorageIoSource::Count);++source) {
            const auto id=StorageIoSource(source);const auto totals=StorageIoRead(id);
            r.text(",\"");r.text(StorageIoSourceName(id));r.text("\":{");
            r.field("read_ops",totals.readOps);r.text(",");r.field("write_ops",totals.writeOps);
            r.text(",");r.field("flush_ops",totals.flushOps);r.text(",");r.field("read_bytes",totals.readBytes);
            r.text(",");r.field("write_bytes",totals.writeBytes);r.text("}");
        }
        r.text("}");
        r.text(",");r.field("sample_tick_ms",t.tick);
        r.text(",\"frametimes\":{\"source\":\"compositor_interval\",");r.field("count",t.count);
        r.text(",");r.field("p50_ms",t.p50Ms);r.text(",");r.field("p90_ms",t.p90Ms);
        r.text(",");r.field("p95_ms",t.p95Ms);r.text(",");r.field("max_ms",t.maxMs);
        r.text("}}\n");r.send();return;
    }
    if (NetStrEq(cmd,"bridge frame") || NetStrEq(cmd,"bridge frame request") ||
        StrStartsWith(cmd,"bridge frame status ") || StrStartsWith(cmd,"bridge frame window ")) {
        if (SessionLocked() && !DebugChannelReplyAuthenticated()) {
            DebugChannelSend("{\"frame_error\":\"Authenticated operator required\"}\n");
            return;
        }
        DebugFrameSnapshot frame{};
        if (StrStartsWith(cmd,"bridge frame status ")) {
            uint32_t token=0;const char* argument=cmd+20;
            int consumed=ParseUint(argument,&token);
            if (consumed<=0 || argument[consumed]) token=0;
            frame=CompositorDebugFrameStatus(token);
        } else if (StrStartsWith(cmd, "bridge frame window ")) {
            const char* argument = cmd + 20;
            uint32_t id = 0;
            const int consumed = ParseUint(argument, &id);
            uint64_t incarnation = 0;
            bool valid = consumed > 0 && argument[consumed] == ' ';
            if (valid) {
                argument += consumed + 1;
                for (; *argument; ++argument) {
                    if (*argument < '0' || *argument > '9' ||
                        incarnation > (~uint64_t{0} - uint64_t(*argument - '0')) / 10) {
                        valid = false;
                        break;
                    }
                    incarnation = incarnation * 10 + uint64_t(*argument - '0');
                }
            }
            if (!valid || !id || !incarnation) {
                DebugChannelSend("{\"frame_error\":\"Invalid capture window\"}\n");
                return;
            }
            int error = 0;
            frame = CompositorRequestDebugFrameOptions(0, BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP, id, incarnation, &error);
            if (error) {
                DebugChannelSend(error == -13 ? "{\"frame_error\":\"Window is excluded from capture\"}\n" :
                                                "{\"frame_error\":\"Capture window no longer exists\"}\n");
                return;
            }
        } else frame=CompositorRequestDebugFrame();
        BridgeReply r;r.text("{\"capture_api\":2,");r.field("token",frame.token);
        r.text(",");r.field("state",static_cast<uint32_t>(frame.state));
        r.text(",\"address\":\"0x");
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        // Legacy clients cache raw pointers. Pairing-capable boots may export
        // pixels only through the checked typed capture route.
        r.number(0,true);
#else
        r.number(frame.address,true);
#endif
        r.text("\",");
        r.field("width",frame.width);r.text(",");r.field("height",frame.height);r.text(",");r.field("stride",frame.stride);
        r.text(",");r.field("frame_tick_ms",frame.tick);r.text(",");r.field("frame_epoch",frame.epoch);
        // Raw panic capture can be offered only before any exclusion has
        // been armed, because the surviving pixels have no scene metadata.
        uint32_t panicStride=0;
        uint64_t panicAddress=0;
#if !defined(BROOK_RTX_PAIRING_RUNTIME)
        if (!SessionLocked() && !WmCaptureProtectionEpoch())
            panicAddress=reinterpret_cast<uint64_t>(CompositorGetPhysFb(&panicStride));
#endif
        r.text(",\"panic_address\":\"0x");r.number(panicAddress,true);
        r.text("\",");r.field("panic_stride",panicStride);r.text("}\n");r.send();return;
    }
    if (StrStartsWith(cmd,"bridge frame release ")) {
        uint32_t token=0;const char* argument=cmd+21;
        int consumed=ParseUint(argument,&token);
        bool valid=consumed>0 && !argument[consumed];
        BridgeReply r;r.text("{\"released\":");
        r.text(valid && CompositorReleaseDebugFrame(token)?"true":"false");
        r.text("}\n");r.send();return;
    }
    if (StrStartsWith(cmd,"bridge run ")) {
        int pid=ShellLaunchCommand(cmd+11);
        BridgeReply r;r.text("{");r.field("pid",pid>0?pid:0);
        r.text(",\"launched\":");r.text(pid>0?"true":"false");r.text("}\n");r.send();return;
    }

    // -----------------------------------------------------------------------
    // help — list all commands
    // -----------------------------------------------------------------------
    if (NetStrEq(cmd, "help")) {
        DebugChannelSend(
            "=== Brook Debug Channel ===\n"
            "Diagnostics:\n"
            "  mouse           - mouse position/buttons\n"
            "  procs           - process list\n"
            "  net             - network interface info\n"
            "  sock            - open sockets\n"
            "  mem             - memory statistics (PMM + heap summary)\n"
            "  mem heap        - detailed heap block breakdown\n"
            "  heap poison on|off - runtime alloc/free poison (default off)\n"
            "  heap timing on|off|reset|status - allocator raw-cycle counters (default off)\n"
            "  heap check      - validate heap block metadata\n"
            "  epoll diag on|off|status - bounded per-task epoll counters (default off)\n"
            "  audio stats - cached stream queues, completion and guest clock\n"
            "  audio hda status - virtual HDA register and DMA polling snapshot\n"
            "  audio stop - stop output and invalidate active mixer streams\n"
            "  audio staging on|off|1024|4096|status - prospective native downstream budget (default off)\n"
            "  sched decision watch PID INC | off | reset | status - MLFQ decisions (default off)\n"
            "  sched syscall watch PID INC | off | reset | status - thread syscall brackets (default off)\n"
            "  audio producer on|off|reset|status - DSP producer elapsed brackets (default off)\n"
            "  audio timing on|off|reset|status - mixer service brackets (default off)\n"
            "  audio delivery on|off|reset|status - HDA silence/copy diagnostics (default off)\n"
            "  gpu glass on|off|status - frame-boundary material toggle; keeps GPU composition\n"
            "  gpu uploads - cumulative requested bytes by desktop/chrome/overlay/cursor layer\n"
            "  gpu frame timing on|off|reset|status|frames - bounded exclusive compositor stages\n"
            "  gpu submission timing watch INC|off|status - diagnostic kernel submission wall times\n"
            "  gpu completion wake on|off|status - default-off IRQ completion wait experiment\n"
            "  gpu wakeups on|off|status - M4a prompt GPU wakeups (default off; off = 1 ms polling)\n"
            "  input touchpad synaptics on|off|status | natural on|off | tap on|off | speed N | probe | trace on|off|dump - Synaptics two-finger scroll touchpad (probe: raw query replies; trace: raw packet ring, dump stops it)\n"
            "  gpu video on|off|status|probe|reset|selftest - VCS0 video engine bring-up (VA-API phase 1; build option, default off)\n"
            "  cpu idle mwait on|off | cpu idle state hlt|c1|c1e|c3|c6|auto | cpu idle status|reset - idle C-state (default auto = menu governor; hlt = old C1 behaviour)\n"
            "  cpu epb <0-15>|default|status - IA32_ENERGY_PERF_BIAS on every CPU (boot: firmware 0/15 -> 6)\n"
            "  gpu worker overhead [reset] - gpu-submit worker fixed per-job cost breakdown\n"
            "  gpu exec refusals - execbuffer decode refusals per check since boot, with the last value/limit\n"
            "  gpu hang [status|last|ring [n]|reference arm|reference|marker on|off] - RCS hang breadcrumbs and pre-reset capture\n"
            "  gpu audit batch on|off|status - batched MTRR/PAT observation in GPU critical-section audits (default on)\n"
            "  gpu ppgtt cache on|off|status - reuse exact-match PPGTT table sets across GPU jobs (default off)\n"
            "  gpu clock <MHz>|auto|status - render clock request (fixed 600 at boot, auto opt-in, 90 C fallback)\n"
            "  thermal status|history|graph|power|reset - CPU/GPU temperature, power and frequency sampler\n"
            "  thermal cpu-first epb BIAS SECONDS | ratio RATIO SECONDS | status | off - timed AC-only EPB / PERF_CTL ratio-cap experiments\n"
            "  thermal cpu-budget WATTS|off|status | temp C|off | power WATTS|off - AC-only closed-loop PERF_CTL cap on cores (PP0) power / package temp (default off)\n"
            "  thermal balance on|off|status | target C | power WATTS - AC-only combined CPU cap + GPU clock boost under sustained load, idle floor at light load (Dell default on unless /etc/dell-thermal-no-balance; off disarms for the boot; target 75 C)\n"
            "  gpu scene wake on|off|status - default-off scene completion notification experiment\n"
            "  audio shared-prefix on|off|reset|status - experimental headroom-gated mix batching (default off)\n"
            "  audio horizon on|off|reset|status - experimental guarded output target and prospective OSS geometry (default off)\n"
            "  audio contributions on|off|reset|status - accepted native mix contributions (default off)\n"
            "  audio coalesce on|off|reset|status - experimental HDA 12-KiB refill grace (default off)\n"
            "  clock status - elapsed source (CLOCK_SOURCE decision), raw IRQs and timer calibration\n"
            "  clock sample - compact stable pvclock or invariant-TSC nanoseconds, or explicit error\n"
            "  timer timing on|off|reset|status - BSP timer/wake-scan brackets (default off)\n"
            "  sched irq-accounting try|blocking|status - experimental AP accounting deferral\n"
            "  sched lock-yield on|off|status - bounded owner hint (default off; requires lock-owner)\n"
            "  sched lock-owner on|off|status - bounded ready-lock owner observations (default off)\n"
            "  sched irq-idle-accounting on|off|status - experimental idle sample coalescing\n"
            "  timer peers on|off|reset|status - per-CPU timer arrivals (default off)\n"
            "  tlb waits status|reset - IRQ-off time in TLB shootdown lock/ack waits\n"
            "  fault dump status|verbose on|verbose off - user-fault forensic dumps (default off)\n"
            "  sched timing on|off|reset|status - ready-queue latency (default off)\n"
            "  sched timing watch PID - target wake/queue timing; 0 clears target\n"
            "  mapping timing on|off|reset|status - preflight mutex timings (default off)\n"
            "  sched policy status|rr|mlfq|eevdf - inspect or select a registered policy\n"
            "  sched wakes status|bsp|shared|reset - AP wake-scan handoff when BSP scans are overdue (default shared)\n"
            "  sched runtime status - running intervals, steal availability and read errors\n"
            "  sched runtime history on|off|reset|status|cpu N - bounded clamp/owner history\n"
            "  sched kvm status - advertised PV features and independent preemption hints\n"
            "  sched lock-trace on|off|reset|status - ready-lock ticket and clock observations\n"
            "  sched lock-stats on|off|reset|status - scheduler-lock hold/wait/handoff histograms and sites (default off)\n"
            "  sched watchdog on|off|reset|status|dump|threshold <ms> - CPUs that go <ms> (default 100) without scheduling: NMI RIP/stack, task, IF (default on)\n"
            "  sched watchdog hard <ms> [record|panic|reset]|hard off - stall that long: halt CPUs, RAM record, reset (default 10000 reset)\n"
            "  sched watchdog record on|off|now|previous [tail] - RAM stall record kept across warm resets; previous boot's record\n"
            "  sched watchdog test-stall <ms> - hold this CPU with interrupts off (diagnostic)\n"
            "  sched lock-mode ticket|unfair|status - FIFO tickets or unfair claims (default unfair under a hypervisor)\n"
            "  sched kregion locked|lockfree|status - kernel-region entry via ready lock (A/B) or lock-free (default)\n"
            "  sched idle-skip on|off|status - idle ticks skip the ready lock while nothing is queued (default on)\n"
            "  mem cleanup status - exec-cache release trims and PMM drain TLB barriers (rates: diff two reads)\n"
            "  mem exec-cache  - executable page sharing counters\n"
            "  mem breakdown   - physical RAM classes and live Broadwell buffer owners\n"
            "  launcher status - launcher layout persistence and pins\n"
            "  mem census      - rolling per-address-space mapping/RAM attribution\n"
            "  lastlog status|on|off|flush | lastlog previous OFFSET COUNT - on-disk kernel log tail + census (/nix/var/log/brook), previous boot's record\n"
            "  compat census [N (default 128, max 512)] | compat census reset - ENOSYS and unsupported ioctl/fcntl/prctl/sockopt/socket/clone/mmap/path hits, sorted by count\n"
            "  mem pids        - per-PID PMM page counts (to serial)\n"
            "  mem drm         - cumulative DRM backing mapping counters\n"
            "  uptime          - system uptime + wall clock\n"
            "  cpus            - CPU count + SMP info\n"
            "\n"
            "Log control:\n"
            "  log status      - show current log levels per category\n"
            "  log level <cat> <level>  - set level for category\n"
            "  log level all <level>    - set level for all categories\n"
            "  log stream on|off        - enable/disable log streaming here\n"
            "  (categories: general sched mem vfs net input wm term syscall driver prof tcp)\n"
            "  tcp stats                - cumulative TCP/debug-client counters (per-connection\n"
            "                             traces need: log level tcp debug)\n"
            "  (levels: error warn info debug trace)\n"
            "\n"
            "Profiler:\n"
            "  proc dump PID /path [--full] - queue a live ELF core and return its ticket\n"
            "  proc dump-async PID INC /path [--pages] - queue private core notes or capped pages\n"
            "  proc dump-status TICKET | dump-cancel TICKET - inspect or cancel a queued live core\n"
            "  proc autodump on|off|status - control managed crash dumps\n"
            "  prof start [ms] [/dir] - start profiler (ms=0 or omitted: indefinite)\n"
            "  prof sample TID [INC] - arm/poll a running thread's RIP and kernel frames\n"
            "  prof frame PID MS [/dir] - targeted frame and wait trace (1–4000 ms)\n"
            "  prof stop        - stop profiler + flush\n"
            "  prof status      - profiler status\n"
            "\n"
            "Input injection:\n"
            "  inject click X Y      - click at absolute coords\n"
            "  inject move X Y       - move cursor without clicking\n"
            "  inject button B down|up - mouse button B (0 left, 1 right, 2 middle)\n"
            "  inject rel DX DY      - relative pointer motion (mouse-look)\n"
            "  inject key SC [ASCII] - press+release scan code (decimal or 0x hex)\n"
            "  inject keydown SC     - press key (no release, for modifiers)\n"
            "  inject keyup SC       - release key\n"
            "  inject type TEXT      - type ASCII string (auto shift)\n"
            "  inject combo MOD+KEY  - modifier combo (e.g. ctrl+a, alt+f)\n"
            "  inject sleep MS       - pause for MS milliseconds\n"
            "\n"
            "Execution:\n"
            "  exec <path>           - execute a shell script\n"
            "\n"
            "Window manager:\n"
            "  wm [list]             - list all windows\n"
            "  wm focus IDX          - focus window by index\n"
            "\n"
            "Syscall tracing:\n"
            "  strace <pid|name|all> [filter] [klog]  - enable strace (klog: KPrintf ring, 200 lines/s per tgid)\n"
            "  strace off <pid|name|all>       - disable strace\n"
            "  Filters: net file mem proc sig io (combine with spaces)\n"
            "  Example: strace all net         - trace only network syscalls\n"
            "\n"
        );
    }

    // -----------------------------------------------------------------------
    // mouse — mouse position and buttons
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "mouse")) {
        int32_t mx = 0, my = 0;
        MouseGetPosition(&mx, &my);
        uint8_t btns = MouseGetButtons();
        bool avail = MouseIsAvailable();

        char buf[128];
        int p = 0;
        const char* h = "mouse: avail=";
        for (int i = 0; h[i]; i++) buf[p++] = h[i];
        buf[p++] = avail ? '1' : '0';
        const char* xh = " x=";
        for (int i = 0; xh[i]; i++) buf[p++] = xh[i];
        p += IntToStr(buf + p, mx);
        const char* yh = " y=";
        for (int i = 0; yh[i]; i++) buf[p++] = yh[i];
        p += IntToStr(buf + p, my);
        const char* bh = " btn=0x";
        for (int i = 0; bh[i]; i++) buf[p++] = bh[i];
        const char* hex = "0123456789abcdef";
        buf[p++] = hex[(btns >> 4) & 0xF];
        buf[p++] = hex[btns & 0xF];
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // Process dump controls and process list
    // -----------------------------------------------------------------------
    else if(NetStrEq(cmd,"proc autodump on") || NetStrEq(cmd,"proc autodump off") ||
            NetStrEq(cmd,"proc autodump status")){
        if(NetStrEq(cmd,"proc autodump on"))CoreAutoSetMode(CoreAutoMode::AllUsers);
        if(NetStrEq(cmd,"proc autodump off"))CoreAutoSetMode(CoreAutoMode::Off);
        const auto s=CoreAutoReadStats();
        BridgeReply reply;
        reply.text("{\"policy\":");
        reply.quoted(s.mode==CoreAutoMode::Off?"off":s.mode==CoreAutoMode::AllUsers?"all_users":"uid_1000");
        reply.text(",\"worker\":");reply.text(s.worker?"true":"false");
        reply.text(",");reply.field("queued",s.queued);
        reply.text(",");reply.field("completed",s.completed);
        reply.text(",");reply.field("failed",s.failed);
        reply.text(",");reply.field("timed_out",s.timedOut);
        reply.text(",");reply.field("busy",s.busy);
        reply.text(",");reply.field("rate_limited",s.rateLimited);
        reply.text(",");reply.field("active_ms",s.activeMs);
        reply.text(",\"last_error\":");
        if(s.lastError.stage){
            reply.text("{\"stage\":");reply.quoted(s.lastError.stage);
            reply.text(",");reply.field("pid",s.lastError.pid);
            reply.text(",");reply.field("errno",s.lastError.error);
            const auto& losses=s.lastError.discarded;
            if(losses.any()){
                reply.text(",");reply.field("dropped_file_pages",losses.filePages);
                reply.text(",");reply.field("dropped_data_pages",losses.dataPages);
                reply.text(",");reply.field("dropped_stack_heap_pages",losses.stackHeapPages);
                reply.text(",");reply.field("dropped_file_notes",losses.fileNotes);
            }
            if(losses.secretRanges){
                reply.text(",");reply.field("excluded_secret_ranges",losses.secretRanges);
                reply.text(",");reply.field("excluded_secret_pages",losses.secretPages);
            }
            reply.text("}");
        }else reply.text("null");
        reply.text("}\n");reply.send();
    }
    else if (StrStartsWith(cmd, "proc dump ") || StrStartsWith(cmd, "proc dump-async ")) {
        const bool diagnostic = StrStartsWith(cmd, "proc dump-async ");
        const char* text = cmd + (diagnostic ? sizeof("proc dump-async ") : sizeof("proc dump ")) - 1;
        const auto usage = [diagnostic] {
            DebugChannelSend(diagnostic
                ? "{\"error\":\"usage: proc dump-async PID INC /absolute/path [--pages]\"}\n"
                : "{\"error\":\"usage: proc dump PID /absolute/path [--full]\"}\n");
        };
        uint64_t pid = 0, incarnation = 0;
        if (!ParseCoreLiveDecimal(text, pid) || pid > 65535 || *text != ' ') {
            usage();
            return;
        }
        while (*text == ' ') ++text;
        if (diagnostic) {
            if (!ParseCoreLiveDecimal(text, incarnation) || *text != ' ') {
                usage();
                return;
            }
            while (*text == ' ') ++text;
        }
        char path[1024];
        uint32_t length = 0;
        while (*text && *text != ' ' && length + 1 < sizeof(path)) path[length++] = *text++;
        path[length] = 0;
        const bool pathOverflow = *text && *text != ' ';
        while (*text == ' ') ++text;
        const bool option = *text && NetStrEq(text, diagnostic ? "--pages" : "--full");
        if (pathOverflow || path[0] != '/' || !path[1] || (*text && !option)) {
            usage();
            return;
        }
        const auto mode = diagnostic
            ? (option ? CoreLiveMode::CappedPages : CoreLiveMode::Notes)
            : (option ? CoreLiveMode::Full : CoreLiveMode::Standard);
        uint32_t ticket = 0;
        const int error = CoreLiveSubmit(uint16_t(pid), incarnation, path, mode, ticket);
        BridgeReply reply;
        if (error) {
            reply.text("{\"error\":\"core request refused\",");
            reply.field("errno", uint64_t(-error));
        } else {
            reply.text("{");
            reply.field("ticket", ticket);
            reply.text(",\"mode\":");
            reply.quoted(CoreLiveModeName(mode));
        }
        reply.text("}\n");
        reply.send();
    }
    else if (StrStartsWith(cmd, "proc dump-status ") || StrStartsWith(cmd, "proc dump-cancel ")) {
        static_assert(sizeof("proc dump-status ") == sizeof("proc dump-cancel "));
        const bool cancel = StrStartsWith(cmd, "proc dump-cancel ");
        const char* text = cmd + sizeof("proc dump-status ") - 1;
        uint64_t ticket = 0;
        if (!ParseCoreLiveDecimal(text, ticket) || *text || ticket > static_cast<uint32_t>(-1)) {
            DebugChannelSend("{\"error\":\"expected live core ticket\"}\n");
            return;
        }
        CoreLiveStatus status;
        if ((cancel && !CoreLiveCancel(uint32_t(ticket))) || !CoreLiveQuery(uint32_t(ticket), status)) {
            DebugChannelSend("{\"error\":\"no matching live core ticket for this operation\"}\n");
            return;
        }
        BridgeReply reply;
        CoreLiveWriteStatus(reply, status);
        reply.send();
    }
    else if (NetStrEq(cmd, "procs")) {
        extern uint32_t SchedulerSnapshotProcesses(ProcessSnapshot* out, uint32_t maxCount);

        auto* snaps = static_cast<ProcessSnapshot*>(kmalloc(MAX_PROCESSES * sizeof(ProcessSnapshot)));
        if (!snaps) {
            DebugChannelSend("procs: out of memory\n");
            return;
        }
        uint32_t count = SchedulerSnapshotProcesses(snaps, MAX_PROCESSES);

        char buf[128];
        for (uint32_t i = 0; i < count; i++) {
            int p = 0;
            const char* ph = "  pid=";
            for (int j = 0; ph[j]; j++) buf[p++] = ph[j];
            p += UintToStr(buf + p, snaps[i].pid);
            const char* sh = " state=";
            for (int j = 0; sh[j]; j++) buf[p++] = sh[j];
            p += UintToStr(buf + p, static_cast<uint32_t>(snaps[i].state));
            const char* nh = " cpu=";
            for (int j = 0; nh[j]; j++) buf[p++] = nh[j];
            p += IntToStr(buf + p, snaps[i].runningOnCpu);
            buf[p++] = ' ';
            buf[p++] = '\'';
            for (int j = 0; snaps[i].name[j] && j < 31; j++)
                buf[p++] = snaps[i].name[j];
            buf[p++] = '\'';
            const char* ih = " incarnation=";
            for (int j = 0; ih[j]; j++) buf[p++] = ih[j];
            p += UintToStr(buf + p, snaps[i].incarnation);
            buf[p++] = '\n';
            DebugReplySend( buf, static_cast<uint32_t>(p));
        }
        const char* done = "---\n";
        DebugReplySend( done, 4);
        kfree(snaps);
    }

    // -----------------------------------------------------------------------
    // proc blocked <pid> — per-thread syscall and wait site of a thread group
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "proc blocked ")) {
        uint32_t pid = 0;
        const char* arg = cmd + 13;
        while (*arg == ' ') ++arg;
        if (ParseUint(arg, &pid) <= 0 || !pid || pid > 65535) {
            DebugChannelSend("{\"error\":\"usage: proc blocked <pid>\"}\n"); return;
        }
        auto* snap = static_cast<ProcessSnapshot*>(kmalloc(sizeof(ProcessSnapshot)));
        auto* wait = static_cast<ProcWaitDescription*>(kmalloc(sizeof(ProcWaitDescription)));
        if (!snap || !wait) {
            if (snap) kfree(snap); if (wait) kfree(wait);
            DebugChannelSend("{\"error\":\"out_of_memory\"}\n"); return;
        }
        if (!SchedulerSnapshotProcess(static_cast<uint16_t>(pid), snap)) {
            kfree(snap); kfree(wait);
            DebugChannelSend("{\"error\":\"no_such_process\"}\n"); return;
        }
        const uint16_t tgid = snap->tgid;
        const uint64_t group = snap->groupIncarnation;
        BridgeReply r;
        r.text("{");r.field("pid",pid);r.text(",");r.field("tgid",tgid);
        r.text(",");r.field("now_ms",ApicTickCount());r.text(",\"threads\":[");
        const char* states[] = {"ready","running","blocked","stopped","terminated"};
        uint32_t minTid = 0, count = 0;
        while (count < 512 && SchedulerSnapshotTask(tgid, group, 0, minTid, snap)) {
            minTid = uint32_t{snap->pid} + 1;
            ProcDescribeWait(*snap, wait);
            if (count++) r.text(",");
            r.text("{");r.field("tid",snap->pid);r.text(",\"name\":");r.quoted(snap->name);
            const uint32_t st = static_cast<uint32_t>(snap->state);
            r.text(",\"state\":\"");r.text(st < 5 ? states[st] : "unknown");r.text("\"");
            r.text(",\"cpu\":");
            if (snap->runningOnCpu < 0) r.text("-1"); else r.number(static_cast<uint32_t>(snap->runningOnCpu));
            r.text(",\"wait\":\"");r.text(wait->kind);r.text("\"");
            if (snap->state == ProcessState::Blocked || snap->state == ProcessState::Stopped) {
                if (!snap->kernelThread) {
                    r.text(",");r.field("syscall",snap->syscallNr);r.text(",\"args\":[");
                    for (int i = 0; i < 3; ++i) { if (i) r.text(","); r.text("\"0x"); r.number(snap->syscallArgs[i], true); r.text("\""); }
                    r.text("]");
                }
                r.text(",");r.field("blocked_ms",wait->blockedForMs);
                if (snap->wakeupTick) { r.text(",");r.field("wakeup_tick",snap->wakeupTick); }
                if (wait->fd >= 0) {
                    r.text(",");r.field("fd",static_cast<uint32_t>(wait->fd));
                    r.text(",\"fd_type\":");
                    if (wait->fdType < 0) r.text("-1"); else r.number(static_cast<uint32_t>(wait->fdType));
                }
                r.text(",\"sites\":[");
                for (uint32_t i = 0; i < wait->siteCount; ++i) { if (i) r.text(","); r.quoted(wait->sites[i]); }
                r.text("]");
            }
            r.text("}");
        }
        r.text("]}\n");r.send();
        kfree(snap); kfree(wait);
    }

    // -----------------------------------------------------------------------
    // net — network interface info
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "net")) {
        if (!g_netIf) {
            DebugChannelSend("net: no interface\n");
            return;
        }
        char buf[256];
        int p = 0;
        const char* h = "net: ip=";
        for (int i = 0; h[i]; i++) buf[p++] = h[i];
        uint32_t ip = ntohl(g_netIf->ipAddr);
        for (int oct = 3; oct >= 0; oct--) {
            p += UintToStr(buf + p, (ip >> (oct * 8)) & 0xFF);
            if (oct > 0) buf[p++] = '.';
        }
        const char* gh = " gw=";
        for (int i = 0; gh[i]; i++) buf[p++] = gh[i];
        uint32_t gw = ntohl(g_netIf->gateway);
        for (int oct = 3; oct >= 0; oct--) {
            p += UintToStr(buf + p, (gw >> (oct * 8)) & 0xFF);
            if (oct > 0) buf[p++] = '.';
        }
        const char* dh = " dns=";
        for (int i = 0; dh[i]; i++) buf[p++] = dh[i];
        uint32_t dns = ntohl(g_netIf->dns);
        for (int oct = 3; oct >= 0; oct--) {
            p += UintToStr(buf + p, (dns >> (oct * 8)) & 0xFF);
            if (oct > 0) buf[p++] = '.';
        }
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // sock — open sockets
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "sock")) {
        for (uint32_t i = 0; i < MAX_SOCKETS; i++) {
            SocketBorrow borrow(i);
            if (!borrow) continue;
            Socket& s = g_sockets[i];
            char buf[128];
            int p = 0;
            const char* h = "  sock ";
            for (int j = 0; h[j]; j++) buf[p++] = h[j];
            p += UintToStr(buf + p, i);
            const char* th = s.type == SOCK_STREAM ? " TCP" : " UDP";
            for (int j = 0; th[j]; j++) buf[p++] = th[j];
            if (s.type == SOCK_STREAM) {
                const char* sh = " state=";
                for (int j = 0; sh[j]; j++) buf[p++] = sh[j];
                p += UintToStr(buf + p, static_cast<uint32_t>(s.tcpState));
            }
            const char* rh = " rx=";
            for (int j = 0; rh[j]; j++) buf[p++] = rh[j];
            p += UintToStr(buf + p, s.rxCount);
            buf[p++] = '\n';
            DebugReplySend( buf, static_cast<uint32_t>(p));
        }
        DebugChannelSend("---\n");
    }

    // -----------------------------------------------------------------------
    // mem — memory statistics
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "mem")) {
        uint64_t freePages = PmmGetFreePageCount();
        uint64_t freeMB = (freePages * 4096) / (1024 * 1024);
        uint64_t heapFree = HeapFreeBytes();

        char buf[256];
        int p = 0;
        const char* h1 = "mem: pmm_free_pages=";
        for (int i = 0; h1[i]; i++) buf[p++] = h1[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(freePages));
        const char* h2 = " (";
        for (int i = 0; h2[i]; i++) buf[p++] = h2[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(freeMB));
        const char* h3 = " MB) heap_free=";
        for (int i = 0; h3[i]; i++) buf[p++] = h3[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(heapFree / 1024));
        const char* h4 = " KB\n";
        for (int i = 0; h4[i]; i++) buf[p++] = h4[i];
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // Runtime heap diagnostics are also available to the VM bridge.
    // Toggle through HeapSetPoison so free-region reseeding is synchronized.
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "heap poison on") || NetStrEq(cmd, "heap poison off")) {
        bool enable = NetStrEq(cmd, "heap poison on");
        HeapSetPoison(enable);
        DebugChannelSend(enable ? "heap poison: on\n" : "heap poison: off\n");
    }
    else if (NetStrEq(cmd, "heap timing") || NetStrEq(cmd, "heap timing status") ||
             NetStrEq(cmd, "heap timing on") || NetStrEq(cmd, "heap timing off") ||
             NetStrEq(cmd, "heap timing reset")) {
        if (NetStrEq(cmd, "heap timing on")) HeapTimingEnable(true);
        else if (NetStrEq(cmd, "heap timing off")) HeapTimingEnable(false);
        else if (NetStrEq(cmd, "heap timing reset")) HeapTimingReset();
        char report[768];
        HeapTimingFormat(report, sizeof(report));
        DebugChannelSend(report);
    }
    else if (StrStartsWith(cmd,"pte timing ")) {
        DebugPteTimingCommand(cmd,len);
    }
    else if (StrStartsWith(cmd,"pte hash ")) {
        DebugPteHashCommand(cmd,len);
    }
    else if (NetStrEq(cmd, "mapping timing on") || NetStrEq(cmd, "mapping timing off") ||
             NetStrEq(cmd, "mapping timing reset") || NetStrEq(cmd, "mapping timing status")) {
        if(NetStrEq(cmd,"mapping timing on"))MappingAccessTimingEnable(true);
        else if(NetStrEq(cmd,"mapping timing off"))MappingAccessTimingEnable(false);
        else if(NetStrEq(cmd,"mapping timing reset"))MappingAccessTimingReset();
        const auto s=MappingAccessTimingRead();BridgeReply header;
        header.text("{");header.field("epoch",s.epoch);header.text(",\"enabled\":");
        header.text((s.epoch&1)?"true":"false");
        header.text(",\"scope\":\"UserMappingPageAccess preflight only; wait includes scheduling; hold excludes unlock and CoW; nanoseconds; clock/measurement overhead included; intervals crossing control changes ignored\",\"bounds_ns\":[");
        for(unsigned i=0;i+1<MappingAccessTimingBins;++i){if(i)header.text(",");header.number(MappingAccessTimingBounds[i]);}
        header.text("],");header.send();
        const auto row=[](const char* name,const MappingAccessTimingCounts& c){
            BridgeReply r;r.text("\"");r.text(name);r.text("\":{");
            r.field("samples",c.samples);r.text(",");r.field("invalid_clock",c.invalidClock);
            r.text(",");r.field("wait_ns",c.waitNs);r.text(",");r.field("hold_ns",c.holdNs);
            r.text(",");r.field("max_wait_ns",c.maxWaitNs);r.text(",");r.field("max_hold_ns",c.maxHoldNs);
            r.text(",");r.field("max_wait_pid",c.maxWaitPid);r.text(",");r.field("max_wait_incarnation",c.maxWaitIncarnation);
            r.text(",");r.field("max_hold_pid",c.maxHoldPid);r.text(",");r.field("max_hold_incarnation",c.maxHoldIncarnation);
            r.text(",\"saturated\":");r.text(c.saturated?"true":"false");r.send();
            BridgeReply w;w.text(",\"wait_bins\":[");
            for(unsigned i=0;i<MappingAccessTimingBins;++i){if(i)w.text(",");w.number(c.waitBins[i]);}w.text("]");w.send();
            BridgeReply h;h.text(",\"hold_bins\":[");
            for(unsigned i=0;i<MappingAccessTimingBins;++i){if(i)h.text(",");h.number(c.holdBins[i]);}h.text("]}");h.send();
        };
        row("read",s.read);DebugChannelSend(",");row("write",s.write);DebugChannelSend("}\n");
    }
    else if (NetStrEq(cmd, "epoll diag on") || NetStrEq(cmd, "epoll diag off") ||
             NetStrEq(cmd, "epoll diag status")) {
        if (NetStrEq(cmd, "epoll diag on")) EpollDiagEnable(true);
        if (NetStrEq(cmd, "epoll diag off")) EpollDiagEnable(false);
        DebugEpollDiagnostics();
    }
    else if (NetStrEq(cmd, "heap check")) {
        DebugChannelSend(HeapCheckIntegrity() ? "heap integrity: OK\n" : "heap integrity: CORRUPT\n");
    }
    else if (NetStrEq(cmd, "clock sample")) {
        // Compact reply for host/guest probes on a warmed connection. Clients
        // bracket actual command/reply; connection latency is not clock precision.
        // Failure is explicit; IRQ-count time is not a stable-ns substitute.
        uint64_t ns = 0;
        if (TscClockAvailable()) ns = TscClockReadNs();
        if (!ns && !KvmClockReadStableNs(&ns)) {
            DebugChannelSend("{\"error\":\"stable clock unavailable\"}\n");
        } else {
            BridgeReply reply;
            reply.text("{"); reply.field("ns", ns); reply.text("}\n"); reply.send();
        }
    }
    else if (NetStrEq(cmd, "clock status")) {
        const auto clock = ApicGetClockSnapshot();
        BridgeReply reply;
        const auto tsc = TscClockReadStatus();
        reply.text("{\"source\":\""); reply.text(clock.pvclock ? "pvclock" : clock.vmwareTsc ? "vmware-tsc" : clock.nativeTsc ? "tsc" : "lapic-irqs");
        reply.text("\",\"clock_source\":\""); reply.text(ClockSourceName(tsc.kind));
        reply.text("\",\"clock_reason\":\""); reply.text(tsc.reason ? tsc.reason : "");
        reply.text("\","); reply.field("monotonic_ns", ElapsedClockNs());
        reply.text(","); reply.field("tsc_clock_khz", tsc.khz);
        reply.text(","); reply.field("tsc_sync_max_ns", tsc.syncMaxNs);
        reply.text(","); reply.field("tsc_sync_max_ticks", tsc.syncMaxTicks);
        reply.text(","); reply.field("tsc_sync_cpus", tsc.syncCpus);
        reply.text(","); reply.field("tsc_floor_returns", tsc.floorHits);
        reply.text(",\"tsc_vdso\":"); reply.text(tsc.vdso ? "true" : "false");
        reply.text(",\"tsc_sync_warp_free\":"); reply.text(tsc.warpFree ? "true" : "false");
        reply.text(",\"tsc_invariant\":"); reply.text(tsc.invariant ? "true" : "false");
        reply.text(",\"hypervisor\":"); reply.text(tsc.hypervisor ? "true" : "false");
        reply.text(","); reply.field("elapsed_ms", clock.elapsedMs);
        reply.text(","); reply.field("raw_bsp_irqs", clock.rawBspIrqs);
        reply.text(","); reply.field("pvclock_cpu_mask",KvmClockRegisteredCpuMask());
        reply.text(","); reply.field("origin_ns", clock.originNs);
        reply.text(","); reply.field("origin_ms", clock.originMs);
        reply.text(","); reply.field("rejected_samples", clock.rejectedSamples);
        reply.text(","); reply.field("rate_adjustments", clock.rateAdjustments);
        reply.text(","); reply.field("timer_ticks_per_ms", clock.timerTicksPerMs);
        reply.text(","); reply.field("initial_timer_ticks_per_ms", clock.initialTimerTicksPerMs);
        reply.text(","); reply.field("origin_tsc",clock.originTsc);
        reply.text(","); reply.field("tsc_khz",clock.tscKhz);
        reply.text("}\n"); reply.send();
    }
    else if(StrStartsWith(cmd,"sched decision watch ") || NetStrEq(cmd,"sched decision off") ||
            NetStrEq(cmd,"sched decision reset") || NetStrEq(cmd,"sched decision status")) {
        SchedDecisionSnapshot s{};bool ok=false;
        if(StrStartsWith(cmd,"sched decision watch ")){
            const char* p=cmd+sizeof("sched decision watch ")-1;
            auto decimal=[&](uint64_t& value){
                if(*p<'0' || *p>'9')return false;
                while(*p>='0' && *p<='9'){const uint64_t digit=*p++-'0';if(value>(~uint64_t(0)-digit)/10)return false;value=value*10+digit;}return true;
            };
            uint64_t pid=0,incarnation=0;bool valid=decimal(pid);
            if(*p==' ')++p;else valid=false;
            valid=valid && decimal(incarnation) && !*p && pid && pid<=65535 && incarnation;
            if(!valid){DebugChannelSend("{\"error\":\"expected PID and nonzero incarnation\",\"applied\":false}\n");return;}
            ok=SchedDecisionWatch(pid,incarnation,&s);
        }else if(NetStrEq(cmd,"sched decision off"))ok=SchedDecisionOff(&s);
        else if(NetStrEq(cmd,"sched decision reset"))ok=SchedDecisionReset(&s);
        else ok=SchedDecisionRead(&s);
        if(!ok){DebugChannelSend("{\"error\":\"diagnostic busy; no control effect\",\"applied\":false}\n");return;}
        BridgeReply h;h.text("{");h.field("epoch",s.epoch);h.text(",");h.field("pid",s.pid);h.text(",");h.field("incarnation",s.incarnation);
        h.text(",\"enabled\":");h.text((s.epoch&1)?"true":"false");h.send();
        DebugChannelSend(" ,\"scope\":\"positive MLFQ decisions, not proof of completed switches; largest 32 used-service budgets; raw dispatch/drain wall and steal brackets are not ledger-corrected service; no continuity across drops; unmatched epoch/generation has no dispatch pair; contention since boot\",");
        BridgeReply c;c.field("observations",s.observations);c.text(",");c.field("service_expiry",s.serviceExpiry);c.text(",");c.field("wall_expiry",s.wallExpiry);c.text(",");c.field("higher_priority",s.higherPriority);
        c.text(",");c.field("invalid",s.invalid);c.text(",");c.field("unpaired_dispatch",s.unpaired);c.text(",");c.field("contended_records",s.contended);c.text(",");c.field("excluded",s.excluded);c.text(",");c.field("max_used_ns",s.maxUsedNs);
        c.text(",\"saturated\":");c.text(s.saturated?"true":"false");c.text(",\"events\":[");c.send();
        for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply r;if(i)r.text(",");r.text("{");r.field("now_ns",e.nowNs);r.text(",");r.field("cpu",e.cpu);r.text(",");r.field("generation",e.generation);r.text(",");r.field("rip",e.rip);r.text(",");r.field("priority",e.priority);r.text(",");r.field("used_ns",e.usedNs);r.text(",");r.field("quantum_ns",e.quantumNs);
            r.text(",\"reason\":\"");r.text(e.reason==MlfqDecisionReason::Service?"service":e.reason==MlfqDecisionReason::LegacyWall?"legacy_wall":"higher_priority");r.text("\"");r.text(",");r.field("higher_priority_level",e.higherPriority);r.send();
            BridgeReply b;b.text(",\"service_seen\":");b.text(e.serviceSeen?"true":"false");b.text(",\"periodic\":");b.text(e.periodic?"true":"false");b.text(",\"has_steal\":");b.text(e.hasSteal?"true":"false");b.text(",\"has_dispatch\":");b.text(e.hasDispatch?"true":"false");b.text(",\"has_drain\":");b.text(e.hasDrain?"true":"false");
            b.text(",");b.field("dispatch_wall_ns",e.dispatch.wallNs);b.text(",");b.field("dispatch_steal_ns",e.dispatch.stealNs);b.text(",");b.field("drain_wall_ns",e.drained.wallNs);b.text(",");b.field("drain_steal_ns",e.drained.stealNs);b.text("}");b.send();}
        DebugChannelSend("]}\n");
    }
    else if(StrStartsWith(cmd,"sched syscall watch ") || NetStrEq(cmd,"sched syscall off") ||
            NetStrEq(cmd,"sched syscall reset") || NetStrEq(cmd,"sched syscall status")) {
        SyscallTimingSnapshot s{};bool ok=false;
        if(StrStartsWith(cmd,"sched syscall watch ")){
            const char* p=cmd+sizeof("sched syscall watch ")-1;
            auto decimal=[&](uint64_t& value){
                bool any=false;while(*p>='0' && *p<='9'){
                    const uint64_t digit=*p++-'0';if(value>(~uint64_t(0)-digit)/10)return false;
                    value=value*10+digit;any=true;
                }return any;
            };
            uint64_t pid=0,incarnation=0;bool valid=decimal(pid);
            if(*p==' ')++p;else valid=false;
            valid=valid && decimal(incarnation) && !*p && pid && pid<=65535 && incarnation;
            if(!valid){DebugChannelSend("{\"error\":\"expected PID and nonzero incarnation\",\"applied\":false}\n");return;}
            ok=SyscallTimingWatch(pid,incarnation,&s);
        }else if(NetStrEq(cmd,"sched syscall off"))ok=SyscallTimingOff(&s);
        else if(NetStrEq(cmd,"sched syscall reset"))ok=SyscallTimingReset(&s);
        else ok=SyscallTimingRead(&s);
        if(!ok){DebugChannelSend("{\"error\":\"diagnostic busy; no control effect\",\"applied\":false}\n");return;}
        BridgeReply h;h.text("{");h.field("epoch",s.epoch);h.text(",");h.field("pid",s.pid);h.text(",");h.field("incarnation",s.incarnation);
        h.text(",\"enabled\":");h.text((s.epoch&1)?"true":"false");
        h.text(",\"clock_source\":\"");h.text(!s.pid?"unselected":s.coarseClock?"lapic_delivered_ticks":"kvm_stable");h.text("\"");
        h.text(",\"scope\":\"selected PID/incarnation, not liveness query; dispatch and return_check spans, counts are spans not user syscall count; raw C results before or after signal checks; elapsed spans include scheduling, no CPU/steal apportionment; LAPIC fallback has 1ms granularity and can undercount stalls or drift; gap covers recorded phase boundaries plus recorder/asm/user/interrupt time; drops invalidate continuity; unmatched entry may be exit or dropped completion; top 16 events and 16 syscall kinds; failures are first 16 distinct syscall/result pairs from negative dispatch results, last_arg0 may be a pointer, overflow counts omitted occurrences; contention since boot\"");
        h.text(",");h.field("entries",s.entries);
        h.text(",");h.field("completed",s.completed);
        h.text(",");h.field("invalid",s.invalid);
        h.text(",");h.field("incomplete",s.incomplete);
        h.text(",");h.field("overflow_kinds",s.overflowKinds);
        h.text(",");h.field("contended_records",s.contended);h.text(",");h.field("continuity_breaks",s.continuityBreaks);
        h.text(",");h.field("max_call_ns",s.maxCallNs);
        h.text(",");h.field("max_gap_ns",s.maxGapNs);
        h.text(",");h.field("slow",s.slow);
        h.text(",");h.field("excluded",s.excluded);
        h.text(",");h.field("active_syscall",s.activeNumber);
        h.text(",");h.field("active_arg0",s.activeArg0);
        h.text(",");h.field("active_ioctl_request",s.activeIoctlRequest);
        h.text(",");h.field("active_begin_ns",s.activeBeginNs);
        h.text(",");h.field("sequence",s.sequence);
        h.text(",\"unmatched_entry\":");h.text(s.active?"true":"false");h.text(",\"active_phase\":\"");h.text(s.activePhase==SyscallTimingPhase::ReturnCheck?"return_check":"dispatch");h.text("\"");h.text(",\"saturated\":");h.text(s.saturated?"true":"false");h.text(",\"kinds\":[");h.send();
        for(unsigned i=0;i<s.kinds;++i){const auto& k=s.kind[i];BridgeReply r;if(i)r.text(",");r.text("{");r.field("number",k.number);r.text(",\"phase\":\"");r.text(k.phase==SyscallTimingPhase::ReturnCheck?"return_check":"dispatch");r.text("\"");
            r.text(",");r.field("calls",k.calls);r.text(",");r.field("sum_ns",k.sumNs);r.text(",");r.field("max_ns",k.maxNs);r.text(",");r.field("negative_results",k.negativeResults);r.text("}");r.send();}
        DebugChannelSend("],\"present\":[");
        for(unsigned i=0;i<3;++i){BridgeReply r;if(i)r.text(",");r.text("{");r.field("op",i+BROOK_GPU_HANDOFF_PRESENT_PROBE);
            r.text(",");r.field("success",s.present[i].success);r.text(",");r.field("failure",s.present[i].failure);r.text("}");r.send();}
        DebugChannelSend("],\"failures\":[");
        for(unsigned i=0;i<s.failures;++i){const auto& f=s.failure[i];BridgeReply r;if(i)r.text(",");r.text("{");r.field("number",f.number);r.text(",");r.field("last_arg0",f.arg0);r.text(",");r.field("count",f.count);r.text(",\"result\":-");r.number(uint64_t(0)-uint64_t(f.result));r.text("}");r.send();}
        {BridgeReply r;r.text("],");r.field("overflow_failures",s.overflowFailures);r.text(",\"events\":[");r.send();}
        for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply r;if(i)r.text(",");r.text("{");r.field("number",e.number);r.text(",\"phase\":\"");r.text(e.phase==SyscallTimingPhase::ReturnCheck?"return_check":"dispatch");r.text("\"");
            r.text(",");r.field("arg0",e.arg0);r.text(",");r.field("ioctl_request",e.ioctlRequest);r.text(",");r.field("begin_ns",e.beginNs);r.text(",");r.field("end_ns",e.endNs);r.text(",");r.field("call_ns",e.endNs-e.beginNs);
            r.text(",");r.field("gap_ns",e.gapNs);r.text(",\"has_gap\":");r.text(e.hasGap?"true":"false");r.text(",\"result\":");
            if(e.result<0)r.text("-");r.number(e.result<0?uint64_t(0)-uint64_t(e.result):uint64_t(e.result));r.text("}");r.send();}
        DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"audio producer on") || NetStrEq(cmd,"audio producer off") ||
            NetStrEq(cmd,"audio producer reset") || NetStrEq(cmd,"audio producer status")) {
        if(NetStrEq(cmd,"audio producer on"))DspProducerTimingEnable(true);
        else if(NetStrEq(cmd,"audio producer off"))DspProducerTimingEnable(false);
        else if(NetStrEq(cmd,"audio producer reset"))DspProducerTimingReset();
        const auto s=DspProducerTimingRead();BridgeReply h;h.text("{");h.field("epoch",s.epoch);
        h.text(",\"enabled\":");h.text((s.epoch&1)?"true":"false");
        h.text(",\"scope\":\"completed DSP branch calls only; KVM elapsed wall time includes scheduling/host delay, no CPU/steal apportionment; gap from previous recorded terminal measurement to next branch entry includes syscall tails/user/prefix and recording overhead; dropped records inflate gaps; mutex acquisition and backpressure sleeps disjoint; top 16 slow events, 8 writer identities; control-crossing/incomplete calls excluded; contention since boot\"");
        h.text(",");h.field("completed",s.completed);
        h.text(",");h.field("errors",s.errors);
        h.text(",");h.field("accepted_bytes",s.acceptedBytes);
        h.text(",");h.field("invalid",s.invalid);
        h.text(",");h.field("overflow_writers",s.overflowWriters);
        h.text(",");h.field("sum_call_ns",s.sumCallNs);
        h.text(",");h.field("sum_mutex_ns",s.sumMutexNs);
        h.text(",");h.field("sum_backpressure_ns",s.sumBackpressureNs);
        h.text(",");h.field("max_call_ns",s.maxCallNs);
        h.text(",");h.field("max_mutex_ns",s.maxMutexNs);
        h.text(",");h.field("max_backpressure_ns",s.maxBackpressureNs);
        h.text(",");h.field("max_gap_ns",s.maxGapNs);
        h.text(",");h.field("slow",s.slow);
        h.text(",");h.field("excluded",s.excluded);
        h.text(",");h.field("contended_records",s.contended);
        h.text(",");h.field("writers",s.writers);
        h.text(",\"saturated\":");h.text(s.saturated?"true":"false");h.text(",\"events\":[");h.send();
        for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply r;if(i)r.text(",");r.text("{");
            r.field("pid",e.pid);
            r.text(",");r.field("incarnation",e.incarnation);
            r.text(",");r.field("stream",e.stream);
            r.text(",");r.field("begin_ns",e.beginNs);
            r.text(",");r.field("end_ns",e.endNs);
            r.text(",");r.field("requested_bytes",e.requested);
            r.text(",");r.field("mutex_ns",e.mutexNs);
            r.text(",");r.field("backpressure_ns",e.backpressureNs);
            r.text(",");r.field("attempts",e.attempts);
            r.text(",");r.field("sleeps",e.sleeps);
            r.text(",");r.field("gap_ns",e.gapNs);
            r.text(",");r.field("call_ns",e.endNs-e.beginNs);r.text(",");r.field("other_ns",e.endNs-e.beginNs-e.mutexNs-e.backpressureNs);
            r.text(",\"result\":");if(e.result<0)r.text("-");r.number(e.result<0?uint64_t(0)-uint64_t(e.result):uint64_t(e.result));
            r.text(",\"has_gap\":");r.text(e.hasGap?"true":"false");r.text("}");r.send();
        }DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"audio timing on") || NetStrEq(cmd,"audio timing off") ||
            NetStrEq(cmd,"audio timing reset") || NetStrEq(cmd,"audio timing status")) {
        if(NetStrEq(cmd,"audio timing on"))AudioServiceTimingEnable(true);
        else if(NetStrEq(cmd,"audio timing off"))AudioServiceTimingEnable(false);
        else if(NetStrEq(cmd,"audio timing reset"))AudioServiceTimingReset();
        const auto s=AudioServiceTimingRead();BridgeReply header;header.text("{");header.field("epoch",s.epoch);
        header.text(",\"enabled\":");header.text((s.epoch&1)?"true":"false");
        header.text(",");header.field("worker_pid",s.workerPid);header.text(",");header.field("worker_incarnation",s.workerIncarnation);
        header.text(",\"scope\":\"audio_mix KVM-clock brackets only; late is lower bound after nominal 10ms; service includes locks/host delay; top slow episodes, not timeline; contended records since boot\",");header.send();
        BridgeReply r;
        r.field("cycles",s.cycles);r.text(",");r.field("worked",s.worked);r.text(",");r.field("invalid_clock",s.invalidClock);
        r.text(",");r.field("sum_sleep_ns",s.sumSleepNs);r.text(",");r.field("max_sleep_ns",s.maxSleepNs);
        r.text(",");r.field("sum_late_lower_ns",s.sumLateLowerNs);r.text(",");r.field("max_late_lower_ns",s.maxLateLowerNs);
        r.text(",");r.field("sum_service_ns",s.sumServiceNs);r.text(",");r.field("max_service_ns",s.maxServiceNs);
        r.text(",");r.field("max_setup_ns",s.maxSetupNs);r.text(",");r.field("max_tail_ns",s.maxTailNs);
        r.text(",");r.field("slow_cycles",s.slowCycles);r.text(",");r.field("excluded_slow",s.excludedSlow);
        r.text(",");r.field("contended_records",s.contendedRecords);r.text(",\"saturated\":");r.text(s.saturated?"true":"false");r.text(",\"events\":[");r.send();
        for(unsigned i=0;i<s.retained;++i){const auto& e=s.events[i];BridgeReply row;
            if(i)row.text(",");row.text("{");row.field("before_sleep_ns",e.beforeSleepNs);
            row.text(",");row.field("after_deadline_ns",e.afterDeadlineNs);row.text(",");row.field("wake_ns",e.wakeNs);
            row.text(",");row.field("end_ns",e.endNs);row.text(",");row.field("setup_ns",e.setupNs);
            row.text(",");row.field("late_lower_ns",e.lateLowerNs);row.text(",");row.field("service_ns",e.serviceNs);
            row.text(",");row.field("tail_ns",e.tailNs);row.text(",");row.field("score_ns",e.scoreNs);
            row.text(",\"worked\":");row.text(e.worked?"true":"false");row.text("}");row.send();
        }
        DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"audio horizon on") || NetStrEq(cmd,"audio horizon off") ||
            NetStrEq(cmd,"audio horizon reset") || NetStrEq(cmd,"audio horizon status")) {
        bool accepted=true;
        if(NetStrEq(cmd,"audio horizon on"))accepted=AudioMixerHorizonEnable(true);
        else if(NetStrEq(cmd,"audio horizon off"))accepted=AudioMixerHorizonEnable(false);
        else if(NetStrEq(cmd,"audio horizon reset"))AudioMixerHorizonReset();
        const auto s=AudioMixerHorizonRead();BridgeReply r;r.text("{\"enabled\":");r.text(s.enabled?"true":"false");
        r.text(",\"accepted\":");r.text(accepted?"true":"false");r.text(",");r.field("epoch",s.epoch);
        r.text(",");r.field("target_frames",s.targetFrames);r.text(",");r.field("decisions",s.decisions);
        r.text(",");r.field("refill_allowance_ms",AudioRefillAllowanceMs);
        r.text(",");r.field("refill_allowance_frames",AudioRefillAllowanceFrames);
        r.text(",");r.field("deferrals",s.deferrals);r.text(",");r.field("shortened_attempts",s.shortenedAttempts);
        r.text(",");r.field("shortened_receipts",s.shortenedReceipts);r.text(",");r.field("accepted_prefix_frames",s.acceptedFrames);
        r.text(",");r.field("headroom_bypasses",s.headroomBypasses);r.text(",");r.field("invalid_clock",s.invalidClock);
        r.text(",");r.field("unsupported_driver",s.unsupportedDriver);r.text(",");r.field("qualified_streams",s.qualifiedStreams);
        r.text(",");r.field("unqualified_streams",s.unqualifiedStreams);r.text(",\"saturated\":");r.text(s.saturated?"true":"false");
        r.text(",\"exhausted\":");r.text(s.exhausted?"true":"false");
        r.text(",\"scope\":\"default off; fixed intel_hda 12KiB lead; guarded4096-frame target, startup/recovery may exceed it; no receipt on deferral; no source credit for silence; prospective SETFRAGMENT may enlarge size/reduce count within requested maximum; existing queues unchanged; qualification requires target+actual fragment+40ms refill allowance, not scheduling guarantee; hardware target does not bound software backlog; exclusive with coalesce/shared-prefix\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"audio shared-prefix on") || NetStrEq(cmd,"audio shared-prefix off") ||
            NetStrEq(cmd,"audio shared-prefix reset") || NetStrEq(cmd,"audio shared-prefix status")) {
        if(NetStrEq(cmd,"audio shared-prefix on"))AudioMixerSharedPrefixEnable(true);
        else if(NetStrEq(cmd,"audio shared-prefix off"))AudioMixerSharedPrefixEnable(false);
        else if(NetStrEq(cmd,"audio shared-prefix reset"))AudioMixerSharedPrefixReset();
        const auto s=AudioMixerSharedPrefixRead();BridgeReply r;r.text("{\"enabled\":");r.text(s.enabled?"true":"false");
        r.text(",");r.field("epoch",s.epoch);r.text(",");r.field("candidates",s.candidates);
        r.text(",");r.field("shortened_attempts",s.shortenedAttempts);r.text(",");r.field("shortened_receipts",s.shortenedReceipts);
        r.text(",");r.field("accepted_prefix_frames",s.acceptedPrefixFrames);r.text(",");r.field("requested_tail_frames",s.requestedTailFrames);
        r.text(",");r.field("headroom_bypasses",s.headroomBypasses);r.text(",");r.field("invalid_clock",s.invalidClock);
        r.text(",");r.field("unsupported_driver",s.unsupportedDriver);r.text(",\"saturated\":");r.text(s.saturated?"true":"false");
        r.text(",\"exhausted\":");r.text(s.exhausted?"true":"false");
        r.text(",\"scope\":\"default-off fixed intel_hda 12-KiB shared-positive-prefix experiment; nominal headroom only, not response guarantee; requested tail is planned surplus per accepted shortened receipt, not avoided loss; one ordinary submission, empty queues do not restrict\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"audio contributions on") || NetStrEq(cmd,"audio contributions off") ||
            NetStrEq(cmd,"audio contributions reset") || NetStrEq(cmd,"audio contributions status")) {
        if(NetStrEq(cmd,"audio contributions on"))AudioMixerContributionsEnable(true);
        else if(NetStrEq(cmd,"audio contributions off"))AudioMixerContributionsEnable(false);
        else if(NetStrEq(cmd,"audio contributions reset"))AudioMixerContributionsReset();
        const auto s=AudioMixerContributionsRead();BridgeReply h;h.text("{\"enabled\":");h.text((s.epoch&1)?"true":"false");
        h.text(",");h.field("epoch",s.epoch);h.text(",");h.field("observations",s.observations);
        h.text(",");h.field("output_frames",s.outputFrames);h.text(",");h.field("omitted_stream_frames",s.omittedStreamFrames);
        h.text(",");h.field("omitted_observations",s.omittedObservations);h.text(",");h.field("invalid",s.invalid);
        h.text(",\"saturated\":");h.text(s.saturated?"true":"false");h.text(",\"exhausted\":");h.text(s.exhausted?"true":"false");
        h.text(",");h.field("capacity",AudioMixContributionSlots);h.text(",");h.field("count",s.count);
        h.text(",\"scope\":\"validated native accepted prefixes only; controls/delivery retirement racing copy excluded; captured stream epoch, not completion or demand; drained-open producers included, never-written/disabled excluded; software bins 0/1..440/441..1023/1024+, in-flight bins 0/positive below half/half+; bins weight missing frames; omissions are stream-frames\",\"streams\":[");h.send();
        for(unsigned i=0;i<s.count;++i){
            const auto& row=s.rows[i];BridgeReply r;if(i)r.text(",");r.text("{");
            r.field("identity",row.identity);r.text(",");r.field("epoch",row.epoch);
            r.text(",");r.field("accepted_output_frames",row.acceptedOutputFrames);r.text(",");r.field("contributed_frames",row.contributedFrames);
            r.text(",");r.field("missing_empty_frames",row.missingEmptyFrames);r.text(",");r.field("missing_short_frames",row.missingShortFrames);
            r.text(",\"missing_software_bins\":[");for(unsigned b=0;b<4;++b){if(b)r.text(",");r.number(row.missingSoftwareBins[b]);}
            r.text("],\"missing_inflight_bins\":[");for(unsigned b=0;b<3;++b){if(b)r.text(",");r.number(row.missingInFlightBins[b]);}
            r.text("]}");r.send();
        }
        DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"audio coalesce on") || NetStrEq(cmd,"audio coalesce off") ||
            NetStrEq(cmd,"audio coalesce reset") || NetStrEq(cmd,"audio coalesce status")) {
        if(NetStrEq(cmd,"audio coalesce on"))AudioMixerCoalesceEnable(true);
        else if(NetStrEq(cmd,"audio coalesce off"))AudioMixerCoalesceEnable(false);
        else if(NetStrEq(cmd,"audio coalesce reset"))AudioMixerCoalesceReset();
        const auto s=AudioMixerCoalesceRead();BridgeReply r;r.text("{\"enabled\":");r.text(s.enabled?"true":"false");
        r.text(",\"saturated\":");r.text(s.saturated?"true":"false");
        r.text(",");r.field("deferrals",s.deferrals);r.text(",");r.field("recovered_ready_contributors",s.recoveredContributors);
        r.text(",");r.field("forced_resumes",s.forcedResumes);r.text(",");r.field("headroom_bypasses",s.headroomBypasses);
        r.text(",");r.field("invalid_clock",s.invalidClock);r.text(",");r.field("unsupported_driver",s.unsupportedDriver);
        r.text(",");r.field("late_resumes",s.lateResumes);
        r.text(",\"scope\":\"default-off fixed intel_hda 12-KiB lead experiment; one deferred opportunity, not a wall-time guarantee; recovered means ready at next preparation, not proven playback\"}\n");r.send();
    }
    else if(StrStartsWith(cmd,"gpu submission timing watch ") || NetStrEq(cmd,"gpu submission timing off") ||
            NetStrEq(cmd,"gpu submission timing status")) {
#if defined(BROOK_GPU_SUBMISSION_TIMING)
        bool applied=true;
        if(StrStartsWith(cmd,"gpu submission timing watch ")){
            const char* p=cmd+sizeof("gpu submission timing watch ")-1;uint64_t owner=0;bool any=false,valid=true;
            while(*p>='0' && *p<='9'){const uint64_t digit=*p++-'0';
                if(owner>(~uint64_t{0}-digit)/10){valid=false;break;}owner=owner*10+digit;any=true;}
            if(!valid || !any || *p || !owner){DebugChannelSend("{\"error\":\"expected nonzero owner incarnation\"}\n");return;}
            applied=BdwTimingConfigure(owner);
        }else if(NetStrEq(cmd,"gpu submission timing off"))applied=BdwTimingConfigure(0);
        BdwTimingSnapshot s{};
        if(!applied || !BdwTimingRead(s)){DebugChannelSend("{\"error\":\"submission timing busy\"}\n");return;}
        BridgeReply r;r.text("{\"owner\":");r.number(s.owner);r.text(",");r.field("dropped",s.dropped);
        r.text(",\"saturated\":");r.text(s.saturated?"true":"false");r.text(",\"stages\":[");r.send();
        for(unsigned i=0;i<BdwTimingStageCount;++i){const auto& b=s.stages[i];BridgeReply row;
            if(i)row.text(",");row.text("{");row.field("count",b.count);row.text(",");row.field("total_us",b.totalUs);
            row.text(",");row.field("max_us",b.maxUs);row.text(",");row.field("total_pages",b.totalPages);row.text("}");row.send();}
        DebugChannelSend("],\"scope\":\"queue, device sync, preparation including device sync, device including reset, retirement, CPU sync, admission lock wait, snapshot build, WRITE pages, ASYNC pages, GT init, PAT setup, render run, context save, reset and unbind, PAT restore, issue to breadcrumb observation, breadcrumb observation to context retirement, unique buffer-object pages, repeated buffer-object pages; duplicate counts are within a submission and do not detect distinct objects aliasing pages; WRITE/ASYNC are overlapping hints, not access directions; later intervals nest inside device and render run; observed times include polling and scheduling, not GPU timestamps; cross-CPU TSC requires validation\"}\n");
#else
        DebugChannelSend("{\"error\":\"diagnostic kernel required\"}\n");
#endif
    }
    else if(NetStrEq(cmd,"gpu ppgtt cache on") || NetStrEq(cmd,"gpu ppgtt cache off") || NetStrEq(cmd,"gpu ppgtt cache status")) {
#if defined(BROOK_SSD_AUTO_RECOVERY)
        // M5 part 1 kill switch: reuse of exact-match PPGTT table sets across
        // retained submissions (boot default off). Applies at the next job.
        if(NetStrEq(cmd,"gpu ppgtt cache on"))BdwPpgttCacheSetEnabled(true);
        else if(NetStrEq(cmd,"gpu ppgtt cache off"))BdwPpgttCacheSetEnabled(false);
        BdwPpgttCacheStats s{};uint32_t sets=0;BdwPpgttCacheStatsRead(s,sets);
        BridgeReply r;r.text("{\"enabled\":");r.text(BdwPpgttCacheEnabled()?"true":"false");
        r.text(",");r.field("cached_sets",sets);
        r.text(",");r.field("builds",s.builds);r.text(",");r.field("hits",s.hits);
        r.text(",");r.field("miss_disabled",s.missDisabled);r.text(",");r.field("miss_empty",s.missEmpty);
        r.text(",");r.field("miss_signature",s.missSignature);r.text(",");r.field("miss_checksum",s.missChecksum);
        r.text(",");r.field("evictions",s.evictions);r.text(",");r.field("dropped",s.dropped);
        r.text(",");r.field("built_pages",s.builtPages);r.text(",");r.field("build_us",s.buildUs);
        r.text(",");r.field("adopt_us",s.adoptUs);r.text(",");r.field("last_build_us",s.lastBuildUs);
        r.text(",\"scope\":\"retained-submission PPGTT tables; builds=fresh table builds (with the cache on, each keeps its own scratch and mapping list), hits=jobs that adopted an unchanged table set after an exact address/DMA/permission/cache match plus a checksum of every table word; build_us/adopt_us = time attaching the image (build or adopt plus ring), worker-thread counters, read without locking\"}\n");
        r.send();
#else
        DebugChannelSend("{\"error\":\"diagnostic kernel required\"}\n");
#endif
    }
    else if(StrStartsWith(cmd,"cpu idle") || StrStartsWith(cmd,"cpu epb")) {
        // Idle C-state selection (default hlt = C1, the pre-existing behaviour)
        // and IA32_ENERGY_PERF_BIAS. Changes apply at each CPU's next idle entry.
        const char* note="";
        bool bad=false;
        if(NetStrEq(cmd,"cpu idle mwait on"))note=CpuIdleStateName(CpuIdleRequest(CpuIdleState::C6).state);
        else if(NetStrEq(cmd,"cpu idle mwait off"))note=CpuIdleStateName(CpuIdleRequest(CpuIdleState::Hlt).state);
        else if(StrStartsWith(cmd,"cpu idle state ")){
            const char* v=cmd+15;CpuIdleState st=CpuIdleState::Count;
            for(uint32_t i=0;i<uint32_t(CpuIdleState::Count);++i)if(NetStrEq(v,CpuIdleStateName(CpuIdleState(i))))st=CpuIdleState(i);
            if(NetStrEq(v,"auto")){CpuIdleRequestAuto();note="auto";}
            else if(st==CpuIdleState::Count)bad=true;else note=CpuIdleStateName(CpuIdleRequest(st).state);
        }
        else if(NetStrEq(cmd,"cpu idle reset")){CpuIdleResetCounters();note="counters reset";}
        else if(NetStrEq(cmd,"cpu idle audio-poll on")){CpuIdleTimerPollAllow(true);note="audio timer keep-alive allowed";}
        else if(NetStrEq(cmd,"cpu idle audio-poll off")){CpuIdleTimerPollAllow(false);note="audio timer keep-alive off";}
        else if(StrStartsWith(cmd,"cpu idle pkg-limit ")){
            const char* v=cmd+19;const bool digit=v[0]>='0'&&v[0]<='8'&&!v[1];
            const int r=digit?CpuIdleRequestPackageLimit(uint32_t(v[0]-'0')):-22;
            if(r==-22)bad=true;else note=r==0?"package C-state limit requested":r==-1?"refused: MSR 0xe2 locked":"unsupported";
        }
        else if(NetStrEq(cmd,"cpu epb default")){
            CpuIdleStatus cur{};CpuIdleRequestSample();CpuIdleReadStatus(cur);
            const int32_t t=CpuEpbBootTarget(cur.cpus[0].epb);
            note=t<0?"left unchanged":(CpuIdleRequestEpb(uint32_t(t))?"set 6":"unsupported or trial restoring");
        }
        else if(StrStartsWith(cmd,"cpu epb ") && !NetStrEq(cmd,"cpu epb status")){
            uint32_t v=0;const char* q=cmd+8;bool digits=*q!=0;
            for(;*q;++q){if(*q<'0'||*q>'9'){digits=false;break;}v=v*10+uint32_t(*q-'0');}
            if(!digits||v>15)bad=true;else note=CpuIdleRequestEpb(v)?"requested":"unsupported or trial restoring";
        }
        else if(!NetStrEq(cmd,"cpu idle status") && !NetStrEq(cmd,"cpu idle") && !NetStrEq(cmd,"cpu epb status"))bad=true;
        if(bad){DebugChannelSend("{\"error\":\"usage: cpu idle mwait on|off | cpu idle state hlt|c1|c1e|c3|c6|auto | cpu idle audio-poll on|off | cpu idle status|reset | cpu epb <0-15>|default|status\"}\n");}
        else {
            CpuIdleRequestSample();
            // Give idle loops a moment to honour the sample/EPB request.
            for(int i=0;i<20;++i)SchedulerSleepMs(5);
            CpuIdleStatus st{};CpuIdleReadStatus(st);
            BridgeReply r;
            auto hex=[&](const char* name,uint64_t v){r.text(",\"");r.text(name);r.text("\":\"0x");r.number(v,true);r.text("\"");};
            r.text("{\"note\":\"");r.text(note);r.text("\",\"bare_intel\":");r.text(st.bareIntel?"true":"false");
            r.text(",\"mwait\":");r.text(st.caps.mwait?"true":"false");r.text(",\"arat\":");r.text(st.caps.arat?"true":"false");
            r.text(",\"interrupt_break\":");r.text(st.caps.interruptBreak?"true":"false");hex("cpuid5_edx",st.caps.leaf5Edx);
            r.text(",\"requested\":\"");r.text(st.autoMode?"auto":CpuIdleStateName(st.requested));r.text("\",\"state\":\"");r.text(CpuIdleStateName(st.choice.state));
            r.text("\",");r.field("hint",st.choice.hint<0?0xffffffffu:uint64_t(st.choice.hint));r.text(",");r.field("ecx",st.choice.ecx);
            r.text(",\"clamp\":\"");r.text(st.choice.clamp);r.text("\"");
            r.text(",\"audio_poll\":{\"allowed\":");r.text(CpuIdleTimerPollAllowed()?"true":"false");
            r.text(",\"active\":");r.text(CpuIdleTimerPollActive()?"true":"false");r.text("}");
            r.text(",\"epb_supported\":");r.text(st.epbSupported?"true":"false");
            r.text(",\"epb_target\":");if(st.epbTarget<0)r.text("null");else r.number(uint64_t(st.epbTarget));
            r.text(",\"epb_firmware\":");if(st.epbFirmware<0)r.text("null");else r.number(uint64_t(st.epbFirmware));
            r.text(",\"epb_boot_applied\":");r.text(st.epbBootApplied?"true":"false");
            hex("misc_enable",st.miscEnable);r.text(",\"turbo_disabled\":");r.text((st.miscEnable>>38)&1?"true":"false");
            hex("turbo_ratio_limit",st.turboRatioLimit);hex("pkg_cst_config_control",st.pkgCstConfig);
            r.text(",");r.field("tsc",st.tsc);
            r.text(",\"pkg\":{");r.field("c2",st.pkgC2);r.text(",");r.field("c3",st.pkgC3);r.text(",");r.field("c6",st.pkgC6);r.text(",");r.field("c7",st.pkgC7);r.text("}");
            {   // Residency as % of the TSC interval since the previous status call.
                const uint64_t dt=st.prevTsc&&st.tsc>st.prevTsc?st.tsc-st.prevTsc:0;
                auto pct=[&](uint64_t now,uint64_t before){return dt&&now>=before?(now-before)*100/dt:0;};
                r.text(",\"pkg_pct\":{");r.field("interval_tsc",dt);r.text(",");r.field("c2",pct(st.pkgC2,st.prevPkgC2));r.text(",");
                r.field("c3",pct(st.pkgC3,st.prevPkgC3));r.text(",");r.field("c6",pct(st.pkgC6,st.prevPkgC6));r.text(",");
                r.field("c7",pct(st.pkgC7,st.prevPkgC7));r.text("}");
            }
            r.text(",\"cpus\":[");
            for(uint32_t i=0;i<st.cpuCount;++i){if(i)r.text(",");const auto& c=st.cpus[i];
                r.text("{");r.field("hlt",c.entries[0]);r.text(",");r.field("c1",c.entries[1]);r.text(",");r.field("c1e",c.entries[2]);
                r.text(",");r.field("c3",c.entries[3]);r.text(",");r.field("c6",c.entries[4]);r.text(",");r.field("idle_tsc",c.idleTsc);
                r.text(",");r.field("poll_slices",c.pollSlices);r.text(",");r.field("long_idles",c.longIdles);
                r.text(",");r.field("core_c3",c.coreC3);r.text(",");r.field("core_c6",c.coreC6);r.text(",");r.field("core_c7",c.coreC7);
                r.text(",");r.field("sample_tsc",c.sampleTsc);r.text(",");r.field("sample_gen",c.sampleGen);hex("epb",c.epb);
                r.text(",\"auto\":{");r.field("c1",c.autoSelected[1]);r.text(",");r.field("c1e",c.autoSelected[2]);r.text(",");r.field("c3",c.autoSelected[3]);
                r.text(",");r.field("c6",c.autoSelected[4]);r.text(",");r.field("hlt",c.autoSelected[0]);r.text(",");r.field("holds",c.holds);
                r.text(",");r.field("hits",c.hits);r.text(",");r.field("too_deep",c.tooDeep);r.text(",");r.field("too_shallow",c.tooShallow);
                const uint64_t judged=c.hits+c.tooDeep+c.tooShallow;r.text(",");r.field("hit_pct",judged?c.hits*100/judged:0);
                r.text(",");r.field("last_predict_us",c.lastPredictUs);r.text("}}");}
            r.text("]");
            r.text(",\"scope\":\"idle C-state: hlt (default) or MWAIT hint from CPUID.05H; C3/C6 need ARAT; counts per CPU since boot or reset; idle_tsc includes the waking ISR; core/pkg residency MSRs count at TSC rate (core values sampled by each CPU's idle loop at sample_tsc); epb is IA32_ENERGY_PERF_BIAS read back per CPU\"}\n");
            r.send();
        }
    }
    else if(NetStrEq(cmd,"thermal cpu-first status") || NetStrEq(cmd,"thermal cpu-first off") ||
            StrStartsWith(cmd,"thermal cpu-first epb ") || StrStartsWith(cmd,"thermal cpu-first ratio ")) {
        int result=0;
        auto decimal=[](const char*& input,unsigned digits,unsigned& value){
            unsigned read=0;
            for(;*input>='0' && *input<='9' && read<digits;++input,++read)
                value=value*10+unsigned(*input-'0');
            return read>0;
        };
        if(NetStrEq(cmd,"thermal cpu-first off")){CpuIdleCancelEpbTrial();CpuIdleCancelRatioTrial();}
        else if(StrStartsWith(cmd,"thermal cpu-first epb ")){
            const char* args=cmd+sizeof("thermal cpu-first epb ")-1;
            unsigned bias=0,seconds=0;
            if(!decimal(args,2,bias) || *args++!=' ' || !decimal(args,3,seconds) || *args)
                result=-22;
            else result=ThermalStartEpbTrial(bias,seconds);
        }
        else if(StrStartsWith(cmd,"thermal cpu-first ratio ")){
            const char* args=cmd+sizeof("thermal cpu-first ratio ")-1;
            unsigned ratio=0,seconds=0;
            if(!decimal(args,2,ratio) || *args++!=' ' || !decimal(args,3,seconds) || *args)
                result=-22;
            else result=ThermalStartRatioTrial(ratio,seconds);
        }
        const auto trial=CpuIdleReadEpbTrial();
        const auto ratioTrial=CpuIdleReadRatioTrial();
        static const char* phases[]={"off","snapshot","apply","hold","restore"};
        static const char* outcomes[]={"none","complete","cancelled","ineligible","timeout","readback","superseded"};
        const uint64_t now=ApicTickCount();
        BridgeReply r;
        r.text("{");r.field("errno",uint64_t(-result));
        r.text(",\"phase\":");r.quoted(phases[unsigned(trial.phase)]);
        r.text(",\"outcome\":");r.quoted(outcomes[unsigned(trial.outcome)]);
        r.text(",");r.field("bias",trial.value);
        r.text(",");r.field("remaining_ms",trial.deadline>now?trial.deadline-now:0);
        r.text(",");r.field("sampled_mask",trial.sampled);
        r.text(",");r.field("attempted_mask",trial.touched);
        r.text(",");r.field("resolved_restore_mask",trial.restored);
        r.text(",");r.field("restore_failed_mask",trial.restoreFailed);
        r.text(",\"cpus\":[");
        for(unsigned i=0;i<trial.cpuCount;++i){
            if(i)r.text(",");
            r.text("{");r.field("cpu",i);
            r.text(",\"baseline\":");if(trial.sampled&(1u<<i))r.number(trial.original[i]);else r.text("null");
            r.text(",\"observed\":");if(trial.sampled&(1u<<i))r.number(trial.observed[i]);else r.text("null");
            r.text("}");
        }
        r.text("],\"ratio_trial\":{\"phase\":");r.quoted(phases[unsigned(ratioTrial.phase)]);
        r.text(",\"outcome\":");r.quoted(outcomes[unsigned(ratioTrial.outcome)]);
        r.text(",");r.field("ratio",ratioTrial.value);
        r.text(",");r.field("remaining_ms",ratioTrial.deadline>now?ratioTrial.deadline-now:0);
        r.text(",");r.field("attempted_mask",ratioTrial.touched);
        r.text(",");r.field("resolved_restore_mask",ratioTrial.restored);
        r.text(",");r.field("restore_failed_mask",ratioTrial.restoreFailed);
        r.text(",\"cpus\":[");
        for(unsigned i=0;i<ratioTrial.cpuCount;++i){
            if(i)r.text(",");
            r.text("{");r.field("cpu",i);
            r.text(",\"baseline\":");if(ratioTrial.sampled&(1u<<i))r.number(ratioTrial.original[i]);else r.text("null");
            r.text(",\"observed\":");if(ratioTrial.sampled&(1u<<i))r.number(ratioTrial.observed[i]);else r.text("null");
            r.text("}");
        }
        r.text("]}}\n");r.send();
    }
    else if(NetStrEq(cmd,"thermal balance") || StrStartsWith(cmd,"thermal balance ")) {
        // Combined CPU + GPU controller (thermal_balance.h). target/power set
        // the config (live when on, kept for the next `on`).
        const char* arg=cmd+sizeof("thermal balance")-1;
        int result=0;
        auto config=ThermalBalanceRead().config;
        if(!*arg || NetStrEq(arg," status")){}
        else if(NetStrEq(arg," on")) result=ThermalBalanceEnable();
        else if(NetStrEq(arg," off")) ThermalBalanceDisable();
        else if(StrStartsWith(arg," target ")){
            const char* t=arg+sizeof(" target ")-1;unsigned c=0,d=0;
            for(;*t>='0' && *t<='9' && d<3;++t,++d) c=c*10+unsigned(*t-'0');
            if(!d || *t) result=-22; else {config.targetC=int32_t(c);result=ThermalBalanceConfigure(config);}
        }
        else if(StrStartsWith(arg," power ")){
            const char* t=arg+sizeof(" power ")-1;uint32_t whole=0,frac=0,d=0,fd=0;
            for(;*t>='0' && *t<='9' && d<3;++t,++d) whole=whole*10+uint32_t(*t-'0');
            if(*t=='.'){++t;for(;*t>='0' && *t<='9' && fd<2;++t,++fd) frac=frac*10+uint32_t(*t-'0');}
            if(!d || *t) result=-22;
            else {config.pkgLimitMw=whole*1000+(fd==1?frac*100:frac*10);result=ThermalBalanceConfigure(config);}
        }
        else result=-22;
        const auto b=ThermalBalanceRead();
        const auto& st=b.state;
        static const char* outcomes[]={"none","running","disabled","ineligible","owner_lost","unsupported"};
        static const char* reasons[]={"none","no_sample","settling","wait","band","load_heavy","load_light","hold_hot","spike","trip",
                                      "over_temp","predicted","over_power","gpu_idle","headroom","idle","wake","falling"};
        static const char* actions[]={"none","engage","release","cpu_down","cpu_up","gpu_down","gpu_up","cpu_cap_hot","at_floor","at_top",
                                      "idle_down","idle_up"};
        auto sfield=[](BridgeReply& r,const char* name,int64_t v){r.text("\"");r.text(name);r.text("\":");if(v<0){r.text("-");v=-v;}r.number(uint64_t(v));};
        const uint64_t now=ApicTickCount();
#if defined(BROOK_BDW_RPS_TRIAL)
        const auto clock=BdwClockReadStatus();
        const uint64_t effectiveMhz=BdwClockEffectiveBin(clock)*BdwClockBinMhz;
        const uint64_t lastJobMhz=clock.lastRequestedBin*BdwClockBinMhz;
        const bool tripped=clock.tripped;
#else
        const uint64_t effectiveMhz=0,lastJobMhz=0;const bool tripped=false;
#endif
        BridgeReply r;
        r.text("{");r.field("errno",uint64_t(-result));
        r.text(",\"available\":");r.text(b.available?"true":"false");
        r.text(",\"enabled\":");r.text(b.enabled?"true":"false");
        r.text(",\"outcome\":");r.quoted(outcomes[unsigned(b.outcome)]);
        r.text(",\"owner_active\":");r.text(b.ownerActive?"true":"false");
        r.text(",\"mode\":");r.quoted(!b.enabled?"off":!b.ownerActive?"starting":st.mode==BalanceMode::Heavy?"heavy":st.idle?"idle":"light");
        r.text(",\"default_on\":");r.text(b.autoState.decided && !b.autoState.optedOut?"true":"false");
        r.text(",\"opted_out\":");r.text(b.autoState.optedOut?"true":"false");
        r.text(",\"auto_armed\":");r.text(b.autoState.armed?"true":"false");
        r.text(",");r.field("auto_enables",b.autoState.enables);
        r.text(",");r.field("auto_failures",b.autoState.failures);
        r.text(",");sfield(r,"auto_last_errno",-b.autoState.lastResult);
        r.text(",");sfield(r,"target_c",b.config.targetC);
        r.text(",");r.field("pkg_limit_mw",b.config.pkgLimitMw);
        r.text(",\"last_reason\":");r.quoted(reasons[unsigned(st.lastReason)]);
        r.text(",\"last_action\":");r.quoted(actions[unsigned(st.lastAction)]);
        r.text(",\"last_step_reason\":");r.quoted(reasons[unsigned(st.lastStepReason)]);
        r.text(",");r.field("gpu_busy_permille",st.filter.busy);
        r.text(",");r.field("c0_pct",st.filter.c0);
        r.text(",");sfield(r,"filtered_pkg_c",st.filter.Temp());
        r.text(",");sfield(r,"predicted_pkg_c",st.filter.Predicted());
        r.text(",");sfield(r,"slow_pkg_c",(st.filter.slow16+8)/16);
        r.text(",");r.field("filtered_pkg_mw",st.filter.pkgMw);
        r.text(",");r.field("filtered_gt_mw",st.filter.gtMw);
        r.text(",");sfield(r,"last_pkg_c",b.last.pkgC);
        r.text(",");r.field("last_pkg_mw",b.last.pkgMw);
        r.text(",");r.field("last_gt_mw",b.last.gtMw);
        r.text(",");r.field("last_gpu_busy_permille",b.last.gpuBusyPermille);
        r.text(",");r.field("cpu_cap_ratio",st.cap);
        r.text(",\"cpu_released\":");r.text(st.cap?"false":"true");
        r.text(",");r.field("cpu_applied_cap",b.appliedCap);
        r.text(",");r.field("cpu_floor",b.limits.floorRatio);
        r.text(",");r.field("cpu_cap_top",b.limits.capTop);
        r.text(",");r.field("cpu_min_ratio",b.limits.minRatio);
        r.text(",");r.field("gpu_requested_mhz",st.gpuMhz);
        r.text(",");r.field("gpu_overlay_mhz",b.appliedGpuMhz);
        r.text(",");r.field("gpu_effective_mhz",effectiveMhz);
        r.text(",");r.field("gpu_last_job_mhz",lastJobMhz);
        r.text(",");r.field("gpu_actual_mhz",b.gpuActualMhz);
        r.text(",");r.field("gpu_base_mhz",b.limits.gpuBaseMhz);
        r.text(",");r.field("gpu_max_mhz",b.limits.gpuMaxMhz);
        r.text(",\"gpu_tripped\":");r.text(tripped?"true":"false");
        r.text(",");r.field("samples",st.samples);
        r.text(",");r.field("engages",st.engages);
        r.text(",");r.field("releases",st.releases);
        r.text(",");r.field("reengages",st.reengages);
        r.text(",");r.field("cpu_down",st.cpuDown);
        r.text(",");r.field("cpu_up",st.cpuUp);
        r.text(",");r.field("gpu_down",st.gpuDown);
        r.text(",");r.field("gpu_up",st.gpuUp);
        r.text(",");r.field("gpu_idle_down",st.gpuIdleDown);
        r.text(",");r.field("spikes",st.spikes);
        r.text(",");r.field("trips_seen",st.trips);
        r.text(",");r.field("reversals",st.reversals);
        r.text(",");r.field("premature_ups",st.prematureUps);
        r.text(",");r.field("below_floor_steps",st.belowFloor);
        r.text(",");r.field("min_cap_seen",st.minCapSeen);
        r.text(",");r.field("max_gpu_seen_mhz",st.maxGpuSeen);
        r.text(",");r.field("up_backoff",st.upBackoff);
        r.text(",");r.field("light_hold_ms",uint64_t(st.lightHold)*ThermalPeriodMs);
        r.text(",");r.field("release_hold_ms",uint64_t(st.releaseHold)*ThermalPeriodMs);
        r.text(",");r.field("gpu_ceiling_mhz",st.gpuCeilingMhz);
        r.text(",");r.field("cpu_idle_ratio",b.limits.idleRatio);
        r.text(",");r.field("gpu_idle_mhz",b.limits.gpuIdleMhz);
        r.text(",");r.field("idle_entries",st.idleEntries);
        r.text(",");r.field("wakes",st.wakes);
        r.text(",");r.field("spike_holds",st.spikeHolds);
        r.text(",");r.field("recaps",st.recaps);
        r.text(",");r.field("ceiling_holds",st.ceilingHolds);
        r.text(",");r.field("falling_holds",st.fallingHolds);
        r.text(",");r.field("active_ms",b.enabled && b.startedAt?now-b.startedAt:0);
        r.text(",");r.field("since_step_ms",st.lastStepMs && b.enabled?now-st.lastStepMs:0);
        r.text(",\"scope\":\"heavy = gpu worker app+compositor busy >= 80% or avg C0 >= 70% for 1 s; light = busy < 50% and C0 < 40% for light_hold_ms. Heavy caps PERF_CTL at cap_top, raises the render clock 50/100 MHz per >= 2 s while filtered pkg <= target-5 and predicted <= target-3, lowers CPU to floor then GPU then CPU below floor at target-1 / predicted target+3 / pkg power over limit, fast-down at instant >= target+8 (at most once per s; doubles up_backoff; in light mode caps turbo) or a 90 C trip. Damping: light re-cap within 30 s of a release doubles release_hold_ms; a hot GPU down leaves gpu_ceiling_mhz for 60 s; slow-filter-only downs wait while the fast filter is falling. Idle: busy < 10% and C0 < 12% for 5 s caps the CPU at cpu_idle_ratio and the render clock at gpu_idle_mhz (0 = unchanged) until an instant busy >= 25% or C0 >= 30%. Off restores PERF_CTL and the default render request; the 90 C trip is unchanged.\"}\n");
        r.send();
    }
    else if(StrStartsWith(cmd,"thermal cpu-budget")) {
        // Closed-loop PERF_CTL ratio cap (cpu_power_budget.h). WATTS accepts
        // up to two decimals ("3.5"); `temp C` adds a package target.
        int result=0;
        const auto before=CpuIdleReadBudget();
        const bool running=before.phase==CpuPowerBudget::Phase::Snapshot || before.phase==CpuPowerBudget::Phase::Active;
        uint32_t mw=running?before.config.coresMw:0;
        int32_t tempC=running?before.config.tempC:0;
        auto watts=[](const char* in,uint32_t& out){
            uint32_t whole=0,frac=0,digits=0,fd=0;
            for(;*in>='0' && *in<='9' && digits<3;++in,++digits) whole=whole*10+uint32_t(*in-'0');
            if(!digits) return false;
            if(*in=='.'){++in;for(;*in>='0' && *in<='9' && fd<2;++in,++fd) frac=frac*10+uint32_t(*in-'0');if(!fd) return false;}
            if(*in) return false;
            out=whole*1000+(fd==1?frac*100:frac*10);
            return true;
        };
        const char* arg=cmd+sizeof("thermal cpu-budget")-1;
        bool change=true;
        if(!*arg || NetStrEq(arg," status")) change=false;
        else if(NetStrEq(arg," off")){mw=0;tempC=0;}
        else if(NetStrEq(arg," temp off")) tempC=0;
        else if(NetStrEq(arg," power off")) mw=0;
        else if(StrStartsWith(arg," temp ")){
            const char* t=arg+sizeof(" temp ")-1;unsigned c=0,d=0;
            for(;*t>='0' && *t<='9' && d<3;++t,++d) c=c*10+unsigned(*t-'0');
            if(!d || *t) result=-22; else tempC=int32_t(c);
        }
        else if(StrStartsWith(arg," power ")){if(!watts(arg+sizeof(" power ")-1,mw)) result=-22;}
        else if(*arg==' '){if(!watts(arg+1,mw)) result=-22;}
        else result=-22;
        if(change && !result) result=ThermalSetCpuBudget(mw,tempC);
        const auto b=CpuIdleReadBudget();
        static const char* phases[]={"off","snapshot","active","restore"};
        static const char* outcomes[]={"none","running","disabled","ineligible","timeout","readback","superseded","no_range"};
        static const char* reasons[]={"none","no_sample","settling","wait","band","over_power","over_temp","hot_emergency","step_up","release","at_floor"};
        const uint64_t now=ApicTickCount();
        auto sfield=[](BridgeReply& r,const char* name,int64_t v){r.text("\"");r.text(name);r.text("\":");if(v<0){r.text("-");v=-v;}r.number(uint64_t(v));};
        BridgeReply r;
        r.text("{");r.field("errno",uint64_t(-result));
        r.text(",\"phase\":");r.quoted(phases[unsigned(b.phase)]);
        r.text(",\"outcome\":");r.quoted(outcomes[unsigned(b.outcome)]);
        r.text(",");r.field("target_cores_mw",b.config.coresMw);
        r.text(",");sfield(r,"target_pkg_c",b.config.tempC);
        r.text(",\"external\":");r.text(b.config.external?"true":"false");
        r.text(",");r.field("cap_ratio",b.cap);
        r.text(",\"released\":");r.text(b.cap?"false":"true");
        r.text(",");r.field("min_ratio",b.limits.minRatio);
        r.text(",");r.field("cap_top",b.limits.capTop);
        r.text(",");r.field("release_ratio",b.limits.releaseRatio);
        r.text(",\"last_reason\":");r.quoted(reasons[unsigned(b.lastReason)]);
        r.text(",");r.field("filtered_cores_mw",b.filter.mw);
        r.text(",");sfield(r,"filtered_pkg_c",(b.filter.temp16+8)/16);
        r.text(",");r.field("last_cores_mw",b.lastSample.coresMw);
        r.text(",");sfield(r,"last_pkg_c",b.lastSample.pkgC);
        r.text(",");r.field("controls",b.controls);
        r.text(",");r.field("steps_down",b.stepsDown);
        r.text(",");r.field("steps_up",b.stepsUp);
        r.text(",");r.field("releases",b.releases);
        r.text(",");r.field("msr_writes",b.writes);
        r.text(",");r.field("active_ms",b.startedAt && b.phase!=CpuPowerBudget::Phase::Off?now-b.startedAt:0);
        r.text(",");r.field("since_step_ms",b.lastStepAt?now-b.lastStepAt:0);
        r.text(",");r.field("sampled_mask",b.sampled);
        r.text(",");r.field("attempted_mask",b.touched);
        r.text(",");r.field("resolved_restore_mask",b.restored);
        r.text(",");r.field("restore_failed_mask",b.restoreFailed);
        r.text(",\"cpus\":[");
        for(unsigned i=0;i<b.cpuCount;++i){
            if(i)r.text(",");
            const bool seen=b.sampled&(1u<<i);
            r.text("{");r.field("cpu",i);
            r.text(",\"baseline\":");if(seen)r.number(b.original[i]);else r.text("null");
            r.text(",\"desired\":");if(seen && b.phase==CpuPowerBudget::Phase::Active)r.number(b.Desired(i));else r.text("null");
            r.text(",\"observed\":");if(seen)r.number(b.observed[i]);else r.text("null");
            r.text("}");
        }
        r.text("]}\n");r.send();
    }
    else if(NetStrEq(cmd,"thermal status") || NetStrEq(cmd,"thermal history") || NetStrEq(cmd,"thermal graph") ||
            NetStrEq(cmd,"thermal power") || NetStrEq(cmd,"thermal reset")) {
        // CPU/GPU temperature and power from the per-CPU thermal sampler
        // (250 ms); `power` reads the P-state/C-state scoping MSRs once.
        auto sfield=[](BridgeReply& r,const char* name,int64_t v){r.text("\"");r.text(name);r.text("\":");if(v<0){r.text("-");v=-v;}r.number(uint64_t(v));};
        auto sample=[&](BridgeReply& r,const ThermalSample& v){
            r.text("{");r.field("tick_ms",v.tick);r.text(",");sfield(r,"pkg_c",v.pkgC);r.text(",");sfield(r,"core_max_c",v.maxCoreC);
            r.text(",");r.field("pkg_mw",v.pkgMw);r.text(",");r.field("cores_mw",v.coreMw);r.text(",");r.field("gt_mw",v.gtMw);
            r.text(",");r.field("cpu_mhz",v.cpuMhz);r.text(",");r.field("c0_pct",v.c0Percent);r.text(",");r.field("gpu_mhz",v.gpuMhz);r.text("}");
        };
        BridgeReply r;
        if(NetStrEq(cmd,"thermal reset")){ThermalResetMaxima();DebugChannelSend("{\"ok\":true,\"note\":\"maxima reset\"}\n");}
        else if(NetStrEq(cmd,"thermal power")){
            const auto p=ThermalReadPowerRegs();
            r.text("{\"valid\":");r.text(p.valid?"true":"false");r.text(",");r.field("model",p.model);r.text(",");r.field("cpu",p.cpu);
            r.text(",\"hwp_supported\":");r.text(p.hwpSupported?"true":"false");r.text(",\"epb_supported\":");r.text(p.epbSupported?"true":"false");
            auto hex=[&](const char* name,uint64_t v){r.text(",\"");r.text(name);r.text("\":\"0x");r.number(v,true);r.text("\"");};
            hex("misc_enable",p.miscEnable);hex("perf_ctl",p.perfCtl);hex("perf_status",p.perfStatus);hex("energy_perf_bias",p.epb);
            hex("platform_info",p.platformInfo);hex("turbo_ratio_limit",p.turboRatioLimit);hex("pkg_cst_config_control",p.pkgCstConfig);
            hex("pkg_power_limit",p.pkgPowerLimit);hex("pkg_power_info",p.pkgPowerInfo);hex("cpuid5_edx",p.mwaitLeaf5Edx);
            if (p.valid) {
                hex("rapl_power_unit", p.raplPowerUnit);
                const auto limits = ThermalDecodeRaplPackageLimits(p.raplPowerUnit, p.pkgPowerLimit);
                auto limit = [&](const char* name, const ThermalRaplLimit& v) {
                    r.text(",\""); r.text(name); r.text("\":{");
                    r.field("power_uw", v.powerUw);
                    r.text(","); r.field("time_window_us", v.timeWindowUs);
                    r.text(",\"enabled\":"); r.text(v.enabled ? "true" : "false");
                    r.text(",\"clamp\":"); r.text(v.clamp ? "true" : "false");
                    r.text("}");
                };
                r.text(",\"pkg_power_limits\":{");
                r.field("power_unit_exponent", limits.units.powerExponent);
                r.text(","); r.field("energy_unit_exponent", limits.units.energyExponent);
                r.text(","); r.field("time_unit_exponent", limits.units.timeExponent);
                r.text(",\"locked\":"); r.text(limits.locked ? "true" : "false");
                limit("pl1", limits.pl1);
                limit("pl2", limits.pl2);
                r.text("}");
            } else {
                r.text(",\"rapl_power_unit\":null,\"pkg_power_limits\":null");
            }
            r.text(",");r.field("tsc",p.tsc);
            r.text(",\"residency\":{");r.field("pkg_c2",p.pkgC2);r.text(",");r.field("pkg_c3",p.pkgC3);r.text(",");r.field("pkg_c6",p.pkgC6);
            r.text(",");r.field("pkg_c7",p.pkgC7);r.text(",");r.field("pkg_c8",p.pkgC8);r.text(",");r.field("pkg_c9",p.pkgC9);r.text(",");r.field("pkg_c10",p.pkgC10);
            r.text(",");r.field("core_c3",p.coreC3);r.text(",");r.field("core_c6",p.coreC6);r.text(",");r.field("core_c7",p.coreC7);r.text("}");
            r.text(",\"scope\":\"raw P-state/C-state/RAPL-limit MSRs read on the calling CPU (residency counters count at TSC rate since reset; core counters are this CPU's core); IdleLoop uses sti;hlt (C1) today\"}\n");r.send();
        } else {
            ThermalSnapshot snap{};ThermalReadSnapshot(snap);
            r.text("{\"available\":");r.text(snap.available?"true":"false");r.text(",\"rapl\":");r.text(snap.rapl?"true":"false");
            r.text(",\"aperf\":");r.text(snap.aperf?"true":"false");r.text(",");r.field("tjmax_c",snap.tjmax);r.text(",");r.field("base_mhz",snap.baseMhz);
            r.text(",");r.field("samples",snap.samples);r.text(",");r.field("misplaced",snap.misplaced);r.text(",");r.field("period_ms",ThermalPeriodMs);
            r.text(",\"latest\":");sample(r,snap.latest);
            r.text(",\"max\":{");sfield(r,"pkg_c",snap.maxima.pkgC);r.text(",");sfield(r,"core_c",snap.maxima.coreC);
            r.text(",");r.field("pkg_mw",snap.maxima.pkgMw);r.text(",");r.field("gt_mw",snap.maxima.gtMw);
            r.text(",");r.field("cpu_mhz",snap.maxima.cpuMhz);r.text(",");r.field("gpu_mhz",snap.maxima.gpuMhz);r.text("}");
            r.text(",\"cpus\":[");
            for(uint32_t i=0;i<snap.cpuCount;++i){if(i)r.text(",");const auto& c=snap.cpus[i];
                r.text("{");sfield(r,"temp_c",c.tempC);r.text(",");r.field("mhz",c.mhz);r.text(",");r.field("c0_pct",c.c0Percent);
                r.text(",");r.field("ratio",c.ratio);r.text(",\"valid\":");r.text(c.valid?"true":"false");r.text("}");}
            r.text("]");
            const bool graph=NetStrEq(cmd,"thermal graph");
            if(NetStrEq(cmd,"thermal history") || graph){
                // RWX and RO both inspect the sampler, with separate result buffers.
                auto* rows=static_cast<ThermalSample*>(kmalloc(sizeof(ThermalSample)*ThermalHistory));
                const uint32_t n=rows?(graph?ThermalReadGraph(rows,ThermalGraphHistory):ThermalReadHistory(rows,ThermalHistory)):0;
                r.text(graph?",\"graph\":[":",\"history\":[");
                for(uint32_t i=0;i<n;++i){if(i)r.text(",");sample(r,rows[i]);}
                if(rows)kfree(rows);
                r.text("]");
            }
            r.text(",\"scope\":\"per-CPU pinned sampler every period_ms: pkg_c=IA32_PACKAGE_THERM_STATUS DTS, core temps IA32_THERM_STATUS per logical CPU (siblings share a core), mhz=base*dAPERF/dMPERF (C0 average), c0_pct=dMPERF/dTSC, ratio=IA32_PERF_STATUS, power=RAPL PKG/PP0/PP1 energy deltas, gpu_mhz=last render-job RPSTAT1 CAGF within 2 s (0 = GPU idle); max since boot or 'thermal reset'; history=60 s of samples, graph=1 s points (max temp, mean power)\"}\n");
            r.send();
        }
    }
    else if(StrStartsWith(cmd,"gpu clock")) {
#if defined(BROOK_BDW_RPS_TRIAL)
        // Runtime render-clock request. Only the per-job GEN6_RPNSWREQ ratio
        // changes; it is clamped to the fused caps and falls back to 500 MHz
        // (latched) at the package thermal limit.
        const char* arg=cmd+9;while(*arg==' ')++arg;
        bool bad=false;
        if(NetStrEq(arg,"auto"))BdwClockConfigure(0);
        else if(*arg && !NetStrEq(arg,"status")){
            uint32_t mhz=0;
            if(ParseUint(arg,&mhz)<=0 || mhz<100 || mhz>2000)bad=true;
            else BdwClockConfigure(mhz);
        }
        if(bad){DebugChannelSend("{\"error\":\"usage: gpu clock <MHz>|auto|status\"}\n");}
        else {
            const auto st=BdwClockReadStatus();
            static BdwClockEnergy prev{};
            const auto now=BdwClockReadEnergy();
            const auto caps=BdwClockDecodeCaps(st.lastCaps);
            const int32_t temp=BdwClockReadTempC();
            BridgeReply r;
            r.text("{");r.field("requested_mhz",st.automatic?st.policy.requestedMhz:st.requestedMhz);
            r.text(",\"mode\":");r.quoted(st.balanceMhz?"balance":st.automatic?"auto":"fixed");
            r.text(",");r.field("balance_mhz",st.balanceMhz);
            r.text(",\"auto_admitted\":");r.text(st.autoAdmitted?"true":"false");
            r.text(",");r.field("auto_render_load_permille",st.automatic?st.policy.loadPermille:0);
            r.text(",");r.field("effective_mhz",
                st.automatic && !st.autoAdmitted && !st.balanceMhz?0:BdwClockEffectiveBin(st)*BdwClockBinMhz);
            r.text(",");r.field("last_job_mhz",st.lastRequestedBin*BdwClockBinMhz);
            r.text(",\"caps_valid\":");r.text(caps.valid?"true":"false");
            r.text(",");r.field("rpn_mhz",caps.rpn*BdwClockBinMhz);
            r.text(",");r.field("rp1_mhz",caps.rp1*BdwClockBinMhz);
            r.text(",");r.field("rp0_mhz",caps.rp0*BdwClockBinMhz);
            r.text(",");r.field("caps_raw",st.lastCaps);
            r.text(",\"thermal_available\":");r.text(BdwClockPlatformInfo().thermal?"true":"false");
            r.text(",");r.field("temp_c",temp<0?0:uint64_t(temp));
            r.text(",");r.field("max_temp_c",st.maxTempC<0?0:uint64_t(st.maxTempC));
            r.text(",");r.field("limit_c",uint64_t(st.limitC));
            r.text(",\"tripped\":");r.text(st.tripped?"true":"false");
            r.text(",");r.field("trips",st.trips);r.text(",");r.field("recoveries",st.recoveries);
            r.text(",");r.field("thermal_samples",st.samples);
            r.text(",\"rapl_available\":");r.text(now.valid?"true":"false");
            if(now.valid && prev.valid && now.tsc>prev.tsc){
                const auto t=TscClockReadStatus();
                const uint64_t us=t.khz?(now.tsc-prev.tsc)*1000/t.khz:0;
                if(us){
                    r.text(",");r.field("pkg_mw",BdwClockEnergyDeltaUj(prev.pkg,now.pkg,now.unit)*1000/us);
                    r.text(",");r.field("gt_mw",BdwClockEnergyDeltaUj(prev.pp1,now.pp1,now.unit)*1000/us);
                    r.text(",");r.field("power_window_ms",us/1000);
                }
            }
            if(now.valid)prev=now;
            r.text(",\"scope\":\"requested=policy target; effective=fused RPn..RP0 clamped bin, 500 during thermal fallback, zero when auto lacks safe input; auto_render_load_permille=render worker occupancy in the last policy window; actual clock=mhz in gpu worker stats (RPSTAT1 CAGF at issue/breadcrumb); temp=package DTS; a trip recovers after 5 s at or below limit-15 C (or after a manual frequency command); pkg/gt power=RAPL energy delta since the previous status call\"}\n");
            r.send();
        }
#else
        DebugChannelSend("{\"error\":\"BROOK_BDW_RPS_TRIAL kernel required\"}\n");
#endif
    }
    else if(StrStartsWith(cmd,"gpu ioctl trace")) {
        // VA-API phase 2: which i915 ioctls a userspace driver uses on Brook.
        auto& t=BdwIoctlTraceState();
        if(NetStrEq(cmd,"gpu ioctl trace on")){t.reset();__atomic_store_n(&t.enabled,1u,__ATOMIC_RELEASE);}
        else if(NetStrEq(cmd,"gpu ioctl trace off"))__atomic_store_n(&t.enabled,0u,__ATOMIC_RELEASE);
        else if(NetStrEq(cmd,"gpu ioctl trace reset"))t.reset();
        else if(!NetStrEq(cmd,"gpu ioctl trace dump") && !NetStrEq(cmd,"gpu ioctl trace status")){
            DebugChannelSend("Usage: gpu ioctl trace on|off|reset|status|dump\n");return;}
        const uint32_t next=__atomic_load_n(&t.next,__ATOMIC_ACQUIRE);
        BridgeReply r;r.text("{\"enabled\":");r.text(t.enabled?"true":"false");
        r.text(",");r.field("recorded",next);r.text(",");r.field("dropped",__atomic_load_n(&t.dropped,__ATOMIC_RELAXED));
        if(NetStrEq(cmd,"gpu ioctl trace dump")){
            r.text(",\"entries\":[");
            const uint32_t count=next<BdwIoctlTraceCapacity?next:BdwIoctlTraceCapacity;
            const uint32_t first=next-count;
            for(uint32_t k=0;k<count;++k){const auto& e=t.entries[(first+k)%BdwIoctlTraceCapacity];
                if(k)r.text(",");
                r.text("{");r.field("seq",e.seq);r.text(",");r.field("pid",e.pid);r.text(",");r.field("nr",e.nr);
                r.text(",\"name\":\"");r.text(BdwIoctlName(e.nr));r.text("\"");
                r.text(",");r.field("size",e.size);r.text(",");r.field("detail",e.detail);
                r.text(",\"result\":");if(e.result<0){r.text("-");r.number(uint64_t(-e.result));}else r.number(uint64_t(e.result));
                r.text("}");}
            r.text("]");
        }
        r.text(",\"scope\":\"i915 ioctls seen by Brook since trace on: nr (core DRM or 0x40+i915 nr), size, detail = GETPARAM id or execbuffer2 flags, result; 256-entry ring\"}\n");
        r.send();
    }
    else if(StrStartsWith(cmd,"gpu video")) {
        // VA-API phase 1: VCS0 (video engine) bring-up. Build option
        // BROOK_BDW_VIDEO_ENGINE plus this runtime gate (boot default off).
        // Phase 4 tuning of VCS user jobs: `gpu video tune resets min|full`,
        // `gpu video tune coherent on|off` (read by the worker per job).
        {struct {const char* c;uint32_t bit;bool on;} knobs[]={
             {"gpu video tune resets min",BdwVcsTuneMinimalResets,true},{"gpu video tune resets full",BdwVcsTuneMinimalResets,false},
             {"gpu video tune coherent on",BdwVcsTuneCoherent,true},{"gpu video tune coherent off",BdwVcsTuneCoherent,false},
             {"gpu video tune async on",BdwVcsTuneAsync,true},{"gpu video tune async off",BdwVcsTuneAsync,false},
             {"gpu video tune spin on",BdwVcsTuneLaneSpin,true},{"gpu video tune spin off",BdwVcsTuneLaneSpin,false}};
         for(const auto& k:knobs)if(NetStrEq(cmd,k.c)){
             if(k.on)__atomic_or_fetch(&BdwVideoUserTuningStorage(),k.bit,__ATOMIC_ACQ_REL);
             else __atomic_and_fetch(&BdwVideoUserTuningStorage(),~k.bit,__ATOMIC_ACQ_REL);
             BridgeReply r;r.text("{");r.field("tune",BdwVideoUserTuning());r.text("}\n");r.send();return;}}
        const bool on=NetStrEq(cmd,"gpu video on"),off=NetStrEq(cmd,"gpu video off");
        const bool probe=NetStrEq(cmd,"gpu video probe"),reset=NetStrEq(cmd,"gpu video reset");
        const bool selftest=NetStrEq(cmd,"gpu video selftest"),status=NetStrEq(cmd,"gpu video status");
        // VCS power-management experiments (gen 391 clock sag): sample, (a)..(e).
        uint8_t pmOp=0;
        if(NetStrEq(cmd,"gpu video pm sample"))pmOp=uint8_t(BdwVcsPmOp::Sample);
        else if(NetStrEq(cmd,"gpu video pm stop-start"))pmOp=uint8_t(BdwVcsPmOp::StopStart);
        else if(NetStrEq(cmd,"gpu video pm idle-ring"))pmOp=uint8_t(BdwVcsPmOp::IdleRing);
        else if(NetStrEq(cmd,"gpu video pm rps-rewrite"))pmOp=uint8_t(BdwVcsPmOp::RpsRewrite);
        else if(NetStrEq(cmd,"gpu video pm engine-restore"))pmOp=uint8_t(BdwVcsPmOp::EngineRestore);
        if(!on && !off && !probe && !reset && !selftest && !status && !pmOp){
            DebugChannelSend("Usage: gpu video on|off|status|probe|reset|selftest|pm sample|pm stop-start|pm idle-ring|pm rps-rewrite|pm engine-restore\n");return;}
        BdwVideoRefusal refusal=BdwVideoRefusal::None;bool ok=true;
        BdwForcewakeAdapterResult fw{};BdwRcsResetTestResult rs{};
        BdwBcsRunResult st{};uint32_t readback=0,expected=0;bool pending=false;
        if(on || off)ok=BdwVideoSetEnabled(on,refusal);
        else if(probe || reset || selftest)
            ok=BdwVideoRunOnCpu0(probe?1:reset?2:3,fw,rs,st,readback,expected,refusal,pending);
        else if(pmOp)
            ok=BdwVideoRunOnCpu0(uint8_t(10+pmOp),fw,rs,st,readback,expected,refusal,pending);
        BdwVideoGate g{};const bool have=BdwVideoStatus(g);
        BdwGtPmRecord pm{};VmmDellVcsPmRecord(pm);
        BridgeReply r;r.text("{\"built\":");r.text(BdwVideoBuilt()?"true":"false");
        r.text(",\"ok\":");r.text(ok?"true":"false");
        r.text(",\"refusal\":\"");r.text(BdwVideoRefusalName(refusal));r.text("\"");
        if(have){
            r.text(",\"stage\":\"");r.text(BdwVideoStageName(g.stage()));r.text("\"");
            r.text(",");r.field("probes",g.probes());r.text(",");r.field("resets",g.resets());
            r.text(",");r.field("refusals",g.refusals());
            r.text(",\"last_refusal\":\"");r.text(BdwVideoRefusalName(g.lastRefusal()));r.text("\"");
            r.text(",\"advertised\":");r.text(g.advertiseBsd()?"true":"false");
            // Phase 1c: what userspace actually sees (HAS_BSD / BSD admission) and
            // the worker's VCS user-job counters.
            r.text(",\"user_ready\":");r.text(BdwVideoUserSubmissionReady()?"true":"false");
            {BdwVcsUserCounts c{};BdwVideoUserCountsRead(c);
             r.text(",\"user_jobs\":{");r.field("jobs",c.jobs);r.text(",");r.field("completed",c.completed);
             r.text(",");r.field("refused",c.refused);r.text(",");r.field("failed",c.failed);
             r.text(",");r.field("retries",c.retries);r.text(",");r.field("last_us",c.lastUs);r.text(",");r.field("max_us",c.maxUs);
             r.text(",\"quarantined\":");r.text(c.quarantined?"true":"false");
             r.text(",\"quarantine_detail\":\"");r.text(c.detail);r.text("\"");
             r.text(",");r.field("tune",BdwVideoUserTuning());r.text(",");r.field("timed",c.timed);
             r.text(",");r.field("prep_us",c.prepUs);r.text(",");r.field("run_us",c.runUs);r.text(",");r.field("release_us",c.releaseUs);
             r.text(",");r.field("reset_before_us",c.resetBeforeUs);r.text(",");r.field("pat_us",c.patUs);
             r.text(",");r.field("init_us",c.initUs);r.text(",");r.field("decode_us",c.decodeUs);r.text(",");r.field("csb_us",c.csbUs);
             r.text(",");r.field("tail_us",c.tailUs);r.text(",");r.field("max_run_us",c.maxRunUs);
             r.text(",");r.field("skipped_resets_before",c.skippedResetsBefore);r.text(",");r.field("skipped_resets_after",c.skippedResetsAfter);
             r.text(",");r.field("span_ms",c.lastJobNs>c.firstJobNs?(c.lastJobNs-c.firstJobNs)/1000000:0);
             r.text(",");r.field("lane_jobs",c.laneJobs);r.text(",");r.field("lane_latency_us",c.laneLatencyUs);
             r.text(",");r.field("lane_complete_retries",c.laneCompleteRetries);r.text(",");r.field("parked",c.parked);
             r.text(",");r.field("overlapped",c.overlapped);r.text(",");r.field("lane_crumb_us",c.laneCrumbUs);
             r.text(",");r.field("lane_retire_us",c.laneRetireUs);r.text(",");r.field("lane_polls",c.lanePolls);r.text(",\"lane_busy\":");r.text(BdwVcsLaneBusy()?"true":"false");r.text("}");}
            r.text(",");r.field("selftests",g.selftests());r.text(",");r.field("selftest_passes",g.selftestPasses());
            r.text(",");r.field("retries",g.retries());
            r.text(",\"detail\":\"");r.text(g.detail());r.text("\"");
            r.text(",\"rc6_checked\":");r.text(g.rc6Checked()?"true":"false");
            r.text(",");r.field("rc6_pct",g.rc6Pct());
            r.text(",\"rc6_resumed\":");r.text(g.rc6Resumed()?"true":"false");
            {uint32_t restores=0,failures=0;VmmDellVcsEngineRestoreCounts(restores,failures);
             r.text(",");r.field("engine_restores",restores);r.text(",");r.field("engine_restore_failures",failures);}
            {uint64_t serviced=0,leaseBusy=0,timeouts=0;BdwVideoWorkerCounts(serviced,leaseBusy,timeouts);
             r.text(",\"worker_steps\":{");r.field("serviced",serviced);r.text(",");r.field("lease_busy",leaseBusy);
             r.text(",");r.field("timeouts",timeouts);r.text("}");}
            const auto& v=g.sample();
            r.text(",\"vcs\":{\"sampled\":");r.text(v.sampled?"true":"false");
            r.text(",\"idle\":");r.text(v.idle?"true":"false");
            r.text(",\"quiescent\":");r.text(v.quiescent?"true":"false");
            r.text(",");r.field("head",v.head);r.text(",");r.field("tail",v.tail);
            r.text(",");r.field("mi_mode",v.mode);r.text(",");r.field("start",v.start);
            r.text(",");r.field("control",v.control);r.text(",");r.field("execlist_lo",v.execlistLo);
            r.text(",");r.field("execlist_hi",v.execlistHi);r.text(",");r.field("gfx_mode",v.submissionMode);r.text("}");
        }
        if(pending){r.text(",\"pending\":true");}
        if(pmOp==uint8_t(BdwVcsPmOp::Sample)){
            BdwGtPmSnapshot a{},b{};uint64_t us=0;BdwVideoPmSamples(a,b,us);
            auto at=[](const BdwGtPmSnapshot& x,uint32_t reg){const int i=BdwGtPmIndex(reg);return i<0?0u:x.value[i];};
            auto pct=[&](uint32_t reg){const uint32_t d=at(b,reg)-at(a,reg);return us?uint64_t(d)*128/(us)/1:0;};
            // RC6 residency counters count in 1.28 us units: percent = delta*1.28/us*100 = delta*128/us.
            r.text(",\"sample\":{");r.field("interval_us",us);
            r.text(",");r.field("rc6_delta",at(b,0x138108)-at(a,0x138108));r.text(",");r.field("rc6_pct",pct(0x138108));
            r.text(",");r.field("rc6p_delta",at(b,0x13810c)-at(a,0x13810c));r.text(",");r.field("rc6p_pct",pct(0x13810c));
            r.text(",");r.field("rc6pp_delta",at(b,0x138110)-at(a,0x138110));r.text(",");r.field("rc6pp_pct",pct(0x138110));
            r.text(",");r.field("rc_state",at(b,0xa094));r.text(",");r.field("rc_control",at(b,0xa090));
            r.text(",");r.field("cagf_a_mhz",BdwGtCagfMhz(at(a,0xa01c)));r.text(",");r.field("cagf_b_mhz",BdwGtCagfMhz(at(b,0xa01c)));
            r.text(",");r.field("thread_status",at(b,0x13805c));
            r.text(",");r.field("vcs_mi_mode",at(b,0x1209c));r.text(",");r.field("vcs_max_idle",at(b,0x12054));
            r.text(",");r.field("bcs_max_idle",at(b,0x22054));r.text(",");r.field("rcs_max_idle",at(b,0x2054));
            r.text(",");r.field("vcs_psmi",at(b,0x12050));r.text("}");
        }
        if(pmOp && pmOp!=uint8_t(BdwVcsPmOp::Sample)){
            BdwGtPmSnapshot after{};uint32_t writes=0,failures=0;VmmDellVcsPmSample(after,writes,failures);
            r.text(",\"pm_op\":{\"op\":\"");r.text(BdwVcsPmOpName(BdwVcsPmOp(pmOp)));r.text("\"");
            r.text(",\"attempted\":");r.text(rs.attempted?"true":"false");
            r.text(",\"complete\":");r.text(rs.complete?"true":"false");
            r.text(",");r.field("writes",writes);r.text(",");r.field("failures",failures);r.text("}");
        }
        if(pm.op && (status || reset || selftest)){
            // GT PM before/after the last VCS operation (gen 390 clock-sag investigation).
            r.text(",\"pm\":{\"op\":\"");r.text(pm.op==1?"reset":"selftest");r.text("\"");
            r.text(",\"valid\":");r.text(pm.before.valid && pm.after.valid?"true":"false");
            r.text(",");r.field("changed_mask",pm.changedMask);r.text(",");r.field("restored_mask",pm.restoredMask);
            r.text(",");r.field("restore_failed_mask",pm.restoreFailedMask);
            r.text(",");r.field("cagf_before_mhz",BdwGtCagfMhz(pm.before.value[4]));
            r.text(",");r.field("cagf_after_mhz",BdwGtCagfMhz(pm.after.value[4]));
            r.text(",\"regs\":[");
            for(unsigned i=0;i<BdwGtPmRegCount;++i){if(i)r.text(",");
                r.text("{");r.field("r",BdwGtPmRegs[i]);r.text(",");r.field("f",pm.first.value[i]);r.text(",");r.field("b",pm.before.value[i]);
                r.text(",");r.field("a",pm.after.value[i]);r.text("}");}
            r.text("]}");
        }
        if(reset){r.text(",\"reset\":{\"attempted\":");r.text(rs.attempted?"true":"false");
            r.text(",\"complete\":");r.text(rs.complete?"true":"false");
            r.text(",\"uncertain\":");r.text(rs.uncertain?"true":"false");
            r.text(",\"wake_released\":");r.text(fw.sequence.released?"true":"false");r.text("}");}
        if(selftest){r.text(",\"selftest\":{\"attempted\":");r.text(st.attempted?"true":"false");
            r.text(",\"reset_before\":");r.text(st.resetBefore?"true":"false");
            r.text(",\"breadcrumb\":");r.text(st.copyComplete?"true":"false");
            r.text(",\"context_complete\":");r.text(st.contextComplete?"true":"false");
            r.text(",\"reset_after\":");r.text(st.resetAfter?"true":"false");
            r.text(",\"retired\":");r.text(st.scanoutRetired?"true":"false");
            r.text(",\"pat_restored\":");r.text(st.patRestored?"true":"false");
            r.text(",");r.field("expected",expected);r.text(",");r.field("readback",readback);
            r.text(",");r.field("ggtt_writes",st.ggttWriteAttempts);r.text(",");r.field("elsp_writes",st.portWriteAttempts);
            if(st.engineSampled){r.text(",");r.field("head",st.head);r.text(",");r.field("tail",st.tail);
                r.text(",");r.field("acthd",st.acthd);r.text(",");r.field("ipehr",st.ipehr);r.text(",");r.field("execlist",st.execlist);}
            r.text(",");r.field("refusal_step",st.refusalStep);r.text(",");r.field("adapter_refusal",fw.refusal);
            r.text(",\"wake_released\":");r.text(fw.sequence.released?"true":"false");r.text("}");}
        r.text(",\"scope\":\"VCS0 video engine phase 1: probe = read-only double sample via the shared forcewake observation; reset = GEN6_GRDOM_MEDIA domain reset of an idle, unowned VCS (IdleTakeover; uncertain outcome panics like the RCS reset test); selftest = reset VCS, init execlists, one-shot submission (PPGTT batch MI_STORE_DATA_IMM plus ring breadcrumb) with CSB retirement, reset after and unbind; failures after an engine write quarantine VCS for the boot, uncertain GT reset/PAT/forcewake state panics; user submission (I915_EXEC_BSD) not implemented; HAS_BSD stays 0\"}\n");
        r.send();
    }
    else if(StrStartsWith(cmd,"input touchpad ")) {
        // Synaptics touchpad: absolute mode with two-finger scroll (boot default
        // on when detected), or plain relative PS/2.
        if(NetStrEq(cmd,"input touchpad synaptics on"))MouseTouchpadSet(true);
        else if(NetStrEq(cmd,"input touchpad synaptics off"))MouseTouchpadSet(false);
        else if(NetStrEq(cmd,"input touchpad natural on"))MouseTouchpadSetNatural(true);
        else if(NetStrEq(cmd,"input touchpad natural off"))MouseTouchpadSetNatural(false);
        else if(NetStrEq(cmd,"input touchpad tap on"))MouseTouchpadSetTap(true);
        else if(NetStrEq(cmd,"input touchpad tap off"))MouseTouchpadSetTap(false);
        else if(NetStrEq(cmd,"input touchpad probe"))MouseTouchpadProbe();
        else if(NetStrEq(cmd,"input touchpad trace on"))MouseTouchpadTraceStart();
        else if(NetStrEq(cmd,"input touchpad trace off"))(void)MouseTouchpadTraceStop();
        else if(NetStrEq(cmd,"input touchpad trace dump")){
            // Oldest first: [ms, "6 raw bytes hex", x, y, z, w, click, buttons]
            // where click is the decoded clickpad bit and buttons what the
            // gesture code reported (bit0 left, bit1 right). Dumping stops
            // the trace; "trace on" clears and restarts it.
            const auto v=MouseTouchpadTraceStop();
            const bool clickpad=MouseTouchpadGetStatus().clickpad;
            BridgeReply r;
            r.text("{");r.field("total",v.total);r.text(",");r.field("count",v.count);
            r.text(",");r.field("dropped",v.total-v.count);
            r.text(",\"clickpad\":");r.text(clickpad?"true":"false");
            r.text(",\"format\":\"ms,bytes,x,y,z,w,click,buttons\",\"packets\":[");
            static const char hex[]="0123456789abcdef";
            for(uint32_t i=0;i<v.count;++i){
                const auto& e=v.entries[(v.first+i)%v.capacity];
                const auto p=SynapticsDecodePacket(e.bytes,clickpad);
                if(i)r.text(",");
                r.text("[");r.number(e.ms);r.text(",\"");
                for(int j=0;j<6;++j){r.append(hex[e.bytes[j]>>4]);r.append(hex[e.bytes[j]&15]);}
                r.text("\",");
                if(p.w==2&&p.agm){r.number(uint32_t(p.agmX));r.text(",");r.number(uint32_t(p.agmY));r.text(",");r.number(uint32_t(p.agmZ));}
                else{r.number(uint32_t(p.x));r.text(",");r.number(uint32_t(p.y));r.text(",");r.number(uint32_t(p.z));}
                r.text(",");r.number(uint32_t(p.w));r.text(",");r.number(p.left?1:0);r.text(",");r.number(e.buttons);r.text("]");
            }
            r.text("],\"scope\":\"most recent packets while tracing (ring of 2048); W=2 rows show the AGM second finger; y is up from the pad bottom\"}\n");
            r.send();
            return;}
        else if(StrStartsWith(cmd,"input touchpad speed ")){
            const char* v=cmd+21;uint32_t n=0,d=0;while(*v>='0'&&*v<='9'&&d<4){n=n*10+uint32_t(*v++-'0');++d;}
            if(!d||*v||!MouseTouchpadSetSpeed(n)){DebugChannelSend("{\"error\":\"usage: input touchpad speed <25-300>\"}\n");return;}}
        else if(!NetStrEq(cmd,"input touchpad status") && !NetStrEq(cmd,"input touchpad synaptics status")){
            DebugChannelSend("{\"error\":\"usage: input touchpad synaptics on|off|status | natural on|off | tap on|off | speed <25-300> | probe | trace on|off|dump\"}\n");return;}
        const auto st=MouseTouchpadGetStatus();
        BridgeReply r;
        r.text("{\"wanted\":");r.text(st.wanted?"true":"false");
        r.text(",\"active\":");r.text(st.active?"true":"false");
        r.text(",\"reason\":\"");r.text(st.reason?st.reason:"");r.text("\"");
        r.text(",\"identified\":");r.text(st.identified?"true":"false");
        r.text(",");r.field("major",st.major);r.text(",");r.field("minor",st.minor);r.text(",");r.field("model",st.model);
        r.text(",");r.field("caps",st.caps);r.text(",");r.field("ext",st.ext);r.text(",");r.field("ext0c",st.ext0c);
        r.text(",\"clickpad\":");r.text(st.clickpad?"true":"false");
        r.text(",");r.field("mode",st.mode);r.text(",");r.field("mode_readback",st.modeReadback);
        r.text(",");r.field("packet_len",st.packetLen);r.text(",");r.field("relative_id",st.relativeId);
        r.text(",");r.field("packets",st.packets);r.text(",");r.field("resyncs",st.resyncs);
        r.text(",");r.field("scroll_ticks",st.scrollTicks);
        r.text(",\"fingers\":[");for(int i=0;i<4;++i){if(i)r.text(",");r.number(st.fingers[i]);}r.text("]");
        r.text(",\"natural\":");r.text(st.natural?"true":"false");
        r.text(",\"agm\":");r.text(st.agm?"true":"false");
        r.text(",");r.field("speed",st.speed);
        r.text(",\"tap\":");r.text(st.tap?"true":"false");
        r.text(",\"taps\":{");r.field("left",st.tapLeft);r.text(",");r.field("right",st.tapRight);
        r.text(",");r.field("drags",st.tapDrags);r.text(",");r.field("double",st.tapDoubles);
        r.text(",");r.field("rejected_physical",st.tapRejectedPhysical);r.text(",");r.field("rejected_palm",st.tapRejectedPalm);
        r.text(",");r.field("rejected_phantom",st.tapRejectedPhantom);r.text("}");
        r.text(",");r.field("scroll_ticks_low_z",st.scrollLowZ);
        r.text(",");r.field("scroll_rejected",st.scrollRejected);
        r.text(",");r.field("gesture_resets",st.gestureResets);
        r.text(",\"clicks\":{");r.field("left",st.clicksLeft);r.text(",");r.field("right",st.clicksRight);
        r.text(",");r.field("right_area",st.clicksRightArea);r.text(",");r.field("two_finger",st.clicksTwoFinger);
        r.text(",");r.field("thumb_left",st.clicksThumbLeft);r.text(",");r.field("stale_position",st.clicksStalePos);
        r.text(",");r.field("no_position",st.clicksNoPos);r.text("}");
        r.text(",\"range\":{");r.field("x_min",uint32_t(st.xMin));r.text(",");r.field("x_max",uint32_t(st.xMax));
        r.text(",");r.field("y_min",uint32_t(st.yMin));r.text(",");r.field("y_max",uint32_t(st.yMax));
        r.text(",\"reported_max\":");r.text(st.rangeReportedMax?"true":"false");
        r.text(",\"reported_min\":");r.text(st.rangeReportedMin?"true":"false");r.text("}");
        r.text(",\"soft_buttons\":{\"enabled\":");r.text(st.softButtons?"true":"false");
        r.text(",");r.field("top_y",uint32_t(st.buttonTopY));r.text(",");r.field("split_x",uint32_t(st.buttonSplitX));r.text("}");
        r.text(",\"trace\":{\"on\":");r.text(st.traceOn?"true":"false");r.text(",");r.field("total",st.traceTotal);r.text("}");
        {static const char* const names[MouseTouchpadRawReplies]={"identify","caps","ext09","ext0c","modes","max_coords","min_coords"};
         r.text(",\"raw\":{");bool first=true;
         for(int i=0;i<MouseTouchpadRawReplies;++i){if(!(st.rawValid&(1u<<i)))continue;if(!first)r.text(",");first=false;
          r.text("\"");r.text(names[i]);r.text("\":[");
          for(int j=0;j<3;++j){if(j)r.text(",");r.number(st.raw[i][j]);}r.text("]");}
         r.text("}");}
        r.text(",\"scope\":\"fingers = packets seen with 0,1,2,3+ fingers; resyncs = bytes failing Synaptics packet sync; clicks = clickpad press decisions (right_area: a contact in the bottom-right strip; two_finger: two contacts above the strip; thumb_left: two contacts, one in the strip, none right); range is nominal unless reported; off renegotiates relative IntelliMouse PS/2; tap on|off is live only (Settings persists [Desktop] touchpad_tap)\"}\n");
        r.send();
    }
    else if(NetStrEq(cmd,"gpu wakeups on") || NetStrEq(cmd,"gpu wakeups off") || NetStrEq(cmd,"gpu wakeups status")) {
#if defined(BROOK_SSD_AUTO_RECOVERY)
        // M4a kill switch: off (the boot default) keeps 1 ms polling for every
        // GPU wait and disables RCS completion spin slices.
        if(NetStrEq(cmd,"gpu wakeups on"))BdwPromptWakeSet(true);
        else if(NetStrEq(cmd,"gpu wakeups off"))BdwPromptWakeSet(false);
        const auto& w=BdwPromptWake();
        BridgeReply r;r.text("{\"enabled\":");r.text(BdwPromptWakeEnabled()?"true":"false");
        r.text(",");r.field("armed",__atomic_load_n(&w.armed,__ATOMIC_RELAXED));
        r.text(",");r.field("stale",__atomic_load_n(&w.stale,__ATOMIC_RELAXED));
        r.text(",");r.field("refused_while_off",__atomic_load_n(&w.refused,__ATOMIC_RELAXED));
        r.text(",");r.field("if_restores",__atomic_load_n(&w.ifRestores,__ATOMIC_RELAXED));
        r.text(",");r.field("work_generation",BdwGpuEventGeneration(BdwGpuEvent::Work));
        r.text(",");r.field("retire_generation",BdwGpuEventGeneration(BdwGpuEvent::Retire));
        {uint64_t presentOwner=0;const auto q=BdwApplicationQueueSpaceStats(presentOwner);
         r.text(",");r.field("queue_waits",q.waits);r.text(",");r.field("queue_granted",q.granted);
         r.text(",");r.field("queue_refused",q.refused);r.text(",");r.field("queue_abandoned",q.abandoned);
         r.text(",");r.field("queue_space_signals",q.signals);r.text(",");r.field("queue_occupied",uint64_t{q.occupied});
         r.text(",");r.field("queue_reserved",uint64_t{q.reserved});r.text(",");r.field("queue_waiters",uint64_t{q.waiters});
         r.text(",");r.field("present_owner",presentOwner);}
        r.text(",\"scope\":\"M4a prompt GPU wakeups; off = pre-M4a 1 ms polling (Dell boot default is on unless /etc/dell-gpu-no-prompt-wake); on = wait-registry wakes plus RCS completion spin slices (spins also need no /etc/dell-gpu-no-poll-spin); new waits follow the switch immediately, armed waits end at their one-tick timeout; if_restores counts worker waits that returned with IF=0 and were re-enabled (should stay 0 outside spin slices); queue_* = execbuffers that waited for a submission-queue slot (granted, refused poisoned/frozen, abandoned on signal/stall) and current occupancy; present_owner keeps a reserved slice\"}\n");
        r.send();
#else
        DebugChannelSend("{\"error\":\"diagnostic kernel required\"}\n");
#endif
    }
    else if(NetStrEq(cmd,"gpu exec refusals")) {
        BridgeReply r;r.text("{\"counts\":[");bool first=true;
        for(unsigned i=0;i<unsigned(BdwExecReject::Count);++i){
            const uint64_t n=BdwExecRejectCount(BdwExecReject(i));if(!n)continue;
            if(!first)r.text(",");first=false;
            r.text("[");r.quoted(BdwExecRejectName(BdwExecReject(i)));r.text(",");r.number(n);r.text("]");
        }
        const BdwRefusalDetail d=g_bdwRefusalDetail;
        r.text("],\"last\":");
        if(d.why){r.text("{\"reason\":");r.quoted(d.why);r.text(",");r.field("value",d.value);r.text(",");r.field("limit",d.limit);
            r.text(",\"object\":");if(d.object==BdwRefusalNoObject)r.text("-1");else r.number(d.object);r.text("}");}
        else r.text("null");
        r.text(",");r.field("max_pages",BdwExecMaxPages);r.text(",");r.field("max_tables",BdwPpgttMaxTables);
        r.text(",\"scope\":\"execbuffer decode refusals per check since boot (nonzero only); last = most recent specific refusal (value/limit per check, object = exec-list index or -1)\"}\n");
        r.send();
    }
    else if(NetStrEq(cmd,"gpu worker overhead") || NetStrEq(cmd,"gpu worker overhead reset")) {
        if(NetStrEq(cmd,"gpu worker overhead reset")){BdwOverheadRequestReset();
            DebugChannelSend("{\"reset\":\"requested\",\"scope\":\"applied at the worker's next recorded step\"}\n");return;}
        const auto& tsc=NativeTscObserveRead();
        const uint64_t khz=tsc.capable && tsc.measured && tsc.consistent?tsc.khz:0;
        auto us=[khz](uint64_t t){return khz?t*1000/khz:0;};
        auto& st=BdwOverhead();
        BridgeReply r;r.text("{");r.field("khz",khz);r.text(",\"audit_batch\":");r.text(BdwAuditBatchEnabled()?"true":"false");
        r.text(",\"steps\":{");
        for(unsigned i=0;i<BdwOhStepCount;++i){
            const uint64_t c=__atomic_load_n(&st.steps[i].count,__ATOMIC_RELAXED),t=__atomic_load_n(&st.steps[i].ticks,__ATOMIC_RELAXED),
                m=__atomic_load_n(&st.steps[i].maxTicks,__ATOMIC_RELAXED);
            if(i)r.text(",");r.text("\"");r.text(BdwOverheadStepName(i));r.text("\":[");
            r.number(c);r.text(",");r.number(us(t));r.text(",");r.number(c?us(t)*1000/c:0);r.text(",");r.number(us(m));r.text("]");
        }
        r.text("},");r.field("audit_batches",__atomic_load_n(&st.counters.auditBatches,__ATOMIC_RELAXED));
        r.text(",");r.field("audit_batch_fallbacks",__atomic_load_n(&st.counters.auditBatchFallbacks,__ATOMIC_RELAXED));
        r.text(",");r.field("workspace_reuses",__atomic_load_n(&st.counters.workspaceReuses,__ATOMIC_RELAXED));
        r.text(",");r.field("workspace_allocs",__atomic_load_n(&st.counters.workspaceAllocs,__ATOMIC_RELAXED));
        r.text(",\"scope\":\"gpu-submit worker fixed per-job costs since boot or reset; steps=[count,total_us,avg_ns,max_us]; prepare includes tables..arm; render_run is the forcewake critical section including GPU time, audit and yield_wait; audit = one critical-section re-audit after a GPU-wait yield (interrupts off), audit_types its MTRR/PAT observation; relaxed reads may mix two jobs\"}\n");
        r.send();
    }
    else if(NetStrEq(cmd,"gpu audit batch on") || NetStrEq(cmd,"gpu audit batch off") || NetStrEq(cmd,"gpu audit batch status")) {
        if(NetStrEq(cmd,"gpu audit batch on"))BdwAuditBatchSet(true);
        else if(NetStrEq(cmd,"gpu audit batch off"))BdwAuditBatchSet(false);
        BridgeReply r;r.text("{\"enabled\":");r.text(BdwAuditBatchEnabled()?"true":"false");
        r.text(",\"scope\":\"on (default) = one MTRR/PAT/CR0 observation window per critical-section audit; off = the previous per-page observation; results are identical by construction\"}\n");r.send();
    }
    else if(LastLogHandleCommand(cmd)) {}
    else if(FaultGuardHandleCommand(cmd)) {}
    else if(LastGaspHandleCommand(cmd)) {}
    else if(BdwHangHandleCommand(cmd)) {}
    else if(NetStrEq(cmd,"compat census reset")) {
        CompatCensusReset();
        DebugChannelSend("{\"reset\":true,\"scope\":\"compat census tables cleared; concurrent hits may be lost\"}\n");
    }
    else if(NetStrEq(cmd,"compat census") || StrStartsWith(cmd,"compat census ")) {
        uint32_t limit=0;
        for(const char* p=cmd+14;*p>='0' && *p<='9';++p)limit=limit*10+static_cast<uint32_t>(*p-'0');
        CompatCensusReplyJson(limit);
    }
    else if(NetStrEq(cmd,"gpu worker stats") || NetStrEq(cmd,"gpu worker stats reset")) {
#if defined(BROOK_GPU_SUBMISSION_TIMING)
        if(NetStrEq(cmd,"gpu worker stats reset")){
            BdwWorkerStatsReset();DebugChannelSend("{\"reset\":\"requested\",\"scope\":\"applied at the worker's next boundary, within about 1 ms when idle\"}\n");return;
        }
        BdwWorkerStats s{};
        if(!BdwWorkerStatsRead(s)){DebugChannelSend("{\"error\":\"worker stats busy\"}\n");return;}
        const auto& tsc=NativeTscObserveRead();
        const uint64_t khz=tsc.capable && tsc.measured && tsc.consistent?tsc.khz:0;
        auto us=[khz](uint64_t ticks){return BdwWorkerTicksToUs(ticks,khz);};
        BridgeReply r;r.text("{");r.field("khz",khz);r.text(",");r.field("elapsed_us",us(s.elapsedTicks));
        r.text(",");r.field("resets",s.resets);r.text(",\"class\":{");
        const char* classes[]={"app","compositor","present","other","idle"};
        for(unsigned i=0;i<BdwWorkerClassCount;++i){const auto& c=s.classes[i];
            if(i)r.text(",");r.text("\"");r.text(classes[i]);r.text("\":[");
            r.number(c.count);r.text(",");r.number(us(c.ticks));r.text(",");r.number(us(c.maxTicks));r.text("]");}
        r.text("},\"present\":{");r.field("failed",s.presentFailed);
        const char* kinds[]={"full","partial"};
        for(unsigned k=0;k<2;++k){
            r.text(",\"");r.text(kinds[k]);r.text("\":{");r.field("count",s.present[k][BdwPresentTotal].count);
            r.text(",");r.field("pixels",s.presentPixels[k]);
            const char* stages[]={"prepare","device","blit","retire","total"};
            for(unsigned i=0;i<BdwPresentStageCount;++i){const auto& b=s.present[k][i];
                r.text(",\"");r.text(stages[i]);r.text("\":[");r.number(us(b.ticks));r.text(",");r.number(us(b.maxTicks));r.text("]");}
            r.text("}");
        }
        r.text("},\"client_scanout\":{");
        r.text("\"publication_worker\":");r.quoted(BdwClientScanoutApPublication()?"ap":"bsp");r.text(",");
        r.field("count",s.clientScanout[BdwClientScanoutTotal].count);
        r.text(",");r.field("rejected",s.clientScanoutRejected);
        const char* clientStages[]={"bind","flush","finish","total"};
        for(unsigned i=0;i<BdwClientScanoutStageCount;++i){
            const auto& span=s.clientScanout[i];
            r.text(",\"");r.text(clientStages[i]);r.text("\":[");
            r.number(us(span.ticks));r.text(",");r.number(us(span.maxTicks));r.text("]");
        }
        r.text("},\"yields\":{");
        const char* jobs[]={"app","compositor","present"};
        for(unsigned i=0;i<3;++i){const auto& y=s.yields[i];
            if(i)r.text(",");r.text("\"");r.text(jobs[i]);r.text("\":{");r.field("jobs",y.jobs);
            r.text(",");r.field("yields",y.yields);r.text(",");r.field("breadcrumb_yields",y.breadcrumbYields);
            r.text(",");r.field("sleep_us",us(y.sleepTicks));
            r.text(",");r.field("spins",y.spins);r.text(",");r.field("breadcrumb_spins",y.breadcrumbSpins);
            r.text(",");r.field("spin_us",us(y.spinTicks));r.text(",\"hist\":[");
            for(unsigned b=0;b<BdwWorkerYieldBuckets;++b){if(b)r.text(",");r.number(y.buckets[b]);}
            r.text("]}");}
        r.text("},\"mhz\":{");
        for(unsigned i=0;i<2;++i){const auto& f=s.frequency[i];
            if(i)r.text(",");r.text("\"");r.text(jobs[i]);r.text("\":{");
            const BdwWorkerFrequency* points[]={&f.issue,&f.end};const char* names[]={"issue","end"};
            for(unsigned p=0;p<2;++p){const auto& v=*points[p];
                r.text("\"");r.text(names[p]);r.text("\":[");r.number(v.samples);r.text(",");r.number(v.minMhz);
                r.text(",");r.number(v.samples?v.sumMhz/v.samples:0);r.text(",");r.number(v.maxMhz);r.text("],");}
            r.field("rising",f.rising);r.text(",");r.field("missing",f.missing);r.text("}");}
        r.text("},\"scanout\":{\"targets\":[");
        for(unsigned i=0;i<3;++i){if(i)r.text(",");r.number(s.presentTarget[i]);}
        r.text("],");r.field("flip_armed",s.flipArmed);r.text(",");r.field("flip_queued",s.flipQueued);
        r.text(",");r.field("flip_latched",s.flipLatched);r.text(",");r.field("missed_vblanks",s.flipMissedVblanks);
        r.text(",");r.field("flip_uncertain",s.flipUncertain);
        r.text(",\"latch_us\":[");r.number(s.flipLatch.count?us(s.flipLatch.ticks)/s.flipLatch.count:0);
        r.text(",");r.number(us(s.flipLatch.maxTicks));r.text("],\"latch_frames\":[");
        for(unsigned i=0;i<4;++i){if(i)r.text(",");r.number(s.flipLatchFrames[i]);}
        r.text("],");r.field("map_hits",s.mapHits);r.text(",");r.field("map_full",s.mapFull);
        r.text(",");r.field("map_failed",s.mapFailed);
        r.text("},\"scope\":\"gpu-submit worker since reset; scanout targets=[gop per-present map,gop persistent map,flip buffer] presents, latch_us=[avg,max] from DSPASURF write to first observed DSPASURFLIVE (about 1 ms poll), latch_frames=vblanks 1,2,3,>3, missed_vblanks=vblanks beyond the first; class=[count,us,max_us], class us sum to elapsed_us; client_scanout=[total_us,max_us] per stage, flush on the admitted publication worker, bind and finish on gpu-submit, total sums the three stages; compositor=RCS job referencing a protected (non-user-mappable) buffer; present stage=[us,max_us], prepare=CPU checks, GOP backing and PPGTT build, device=forcewake critical section incl. resets, blit=run inside it, retire=release; hist buckets 0,1,2,3-4,5-8,>8 yields per job; yields/sleep_us count one-tick sleeps and include unlock, sleep and re-audit; spins/spin_us count interrupts-enabled spin slices near predicted completion, also including unlock and re-audit; hist counts sleeps; BCS completion spins and never yields; mhz=[samples,min,avg,max] RPSTAT1 CAGF at first completion poll and at breadcrumb poll; rising=end above issue; TSC wall time\"}\n");r.send();
#else
        DebugChannelSend("{\"error\":\"diagnostic kernel required\"}\n");
#endif
    }
    else if(StrStartsWith(cmd,"desktop present light")) {
        // Light present (T34, nv_glass_light.h): RAM policy bit read by the
        // renderer every frame; the Settings flag nv-glass-light-present sets
        // the same bit. Counters are the kernel side of each fullscreen copy.
        if(NetStrEq(cmd,"desktop present light on"))DesktopPresentLightSet(true);
        else if(NetStrEq(cmd,"desktop present light off"))DesktopPresentLightSet(false);
        else if(!NetStrEq(cmd,"desktop present light") && !NetStrEq(cmd,"desktop present light status")){
            DebugChannelSend("{\"error\":\"usage: desktop present light [status]|on|off\"}\n");return;}
        const auto& st=g_desktopLightStats;
        const uint64_t copies=__atomic_load_n(&st.copies,__ATOMIC_RELAXED);
        BridgeReply r;r.text("{\"ok\":true,\"light\":");r.text(DesktopPresentLightEnabled()?"true":"false");
        r.text(",");r.field("copies",copies);
        r.text(",");r.field("copy_failures",__atomic_load_n(&st.copyFailures,__ATOMIC_RELAXED));
        r.text(",");r.field("copy_avg_us",copies?__atomic_load_n(&st.copyNs,__ATOMIC_RELAXED)/copies/1000:0);
        r.text(",");r.field("copy_max_us",__atomic_load_n(&st.copyMaxNs,__ATOMIC_RELAXED)/1000);
        r.text(",");r.field("sibling_presents",__atomic_load_n(&st.siblingPresents,__ATOMIC_RELAXED));
        r.text(",");r.field("sibling_failures",__atomic_load_n(&st.siblingFailures,__ATOMIC_RELAXED));
        r.text(",\"last_copy_error\":");r.number(uint64_t(-__atomic_load_n(&st.lastCopyError,__ATOMIC_RELAXED)));
        r.text(",\"last_sibling_error\":");r.number(uint64_t(-__atomic_load_n(&st.lastSiblingError,__ATOMIC_RELAXED)));
        r.text(",");r.field("copy_busy",__atomic_load_n(&st.copyBusy,__ATOMIC_RELAXED));
        r.text(",");r.field("sibling_busy",__atomic_load_n(&st.siblingBusy,__ATOMIC_RELAXED));
        r.text(",");r.field("copy_slow",__atomic_load_n(&st.copySlow,__ATOMIC_RELAXED));
        static_assert(uint32_t(NvGlassSiblingCheck::Count)<=DesktopLightSiblingChecks);
        for(uint32_t side=0;side<2;++side){
            r.text(side?",\"sibling_present_checks\":{":",\"copy_sibling_checks\":{");
            bool first=true;
            for(uint32_t c=1;c<uint32_t(NvGlassSiblingCheck::Count);++c){
                if(!first)r.text(",");
                first=false;
                r.field(NvGlassSiblingCheckName(NvGlassSiblingCheck(c)),__atomic_load_n(&st.siblingCheck[side][c],__ATOMIC_RELAXED));
            }
            r.text("}");
        }
        r.text(",\"scope\":\"kernel side since boot: copies = accepted fullscreen CE copies (boot copy flag or light), copy_us = whole synchronous handoff incl. CE wait, copy_slow = copies over 4 ms, *_busy = EAGAIN retries (a full head or a contended display lock; not failures), *_failures = refusals, errors are negated errno; *_checks = sibling-head checks that did not pass by cause (lock_busy retries, the rest refuse); renderer side (frames taken, fallbacks by reason, copy wait) in /tmp/brook-desktop-stats.json fullscreen_copy\"}\n");
        r.send();
    }
    else if(NetStrEq(cmd,"desktop present") || StrStartsWith(cmd,"desktop present ")) {
        // App-driven present cadence and direct scanout (docs/app-driven-present.md).
        // RAM only; the renderer reads the policy with BROOK_DESKTOP_FOCUS_QUERY
        // every frame, so a change applies at its next frame.
        uint32_t policy=DesktopPresentPolicy();bool ok=true;
        if(NetStrEq(cmd,"desktop present app on"))policy|=BROOK_DESKTOP_POLICY_APP_CADENCE;
        else if(NetStrEq(cmd,"desktop present app off"))policy&=~BROOK_DESKTOP_POLICY_APP_CADENCE;
        else if(NetStrEq(cmd,"desktop present direct off"))policy&=~(BROOK_DESKTOP_POLICY_DIRECT_SHADOW|BROOK_DESKTOP_POLICY_DIRECT_ON);
        else if(NetStrEq(cmd,"desktop present direct shadow"))
            policy=(policy&~BROOK_DESKTOP_POLICY_DIRECT_ON)|BROOK_DESKTOP_POLICY_DIRECT_SHADOW;
        else if(NetStrEq(cmd,"desktop present direct on"))policy|=BROOK_DESKTOP_POLICY_DIRECT_SHADOW|BROOK_DESKTOP_POLICY_DIRECT_ON;
        else if(StrStartsWith(cmd,"desktop present defer ")){
            const char* p=cmd+sizeof("desktop present defer ")-1;uint64_t ms=0;bool any=false;
            while(*p>='0' && *p<='9' && ms<=1000){ms=ms*10+uint64_t(*p++-'0');any=true;}
            ok=any && !*p && ms<=100;
            if(ok)DesktopPresentDeferSet(uint32_t(ms*1000));
        }else if(!NetStrEq(cmd,"desktop present") && !NetStrEq(cmd,"desktop present status"))ok=false;
        if(!ok){DebugChannelSend("{\"error\":\"usage: desktop present [status]|app on|app off|direct off|direct shadow|direct on|defer <0..100 ms, 0 = renderer default>\"}\n");return;}
        DesktopPresentPolicySet(policy);
        BridgeReply r;r.text("{\"ok\":true,\"app_cadence\":");r.text(policy&BROOK_DESKTOP_POLICY_APP_CADENCE?"true":"false");
        r.text(",\"direct\":");r.quoted(policy&BROOK_DESKTOP_POLICY_DIRECT_ON?"on":policy&BROOK_DESKTOP_POLICY_DIRECT_SHADOW?"shadow":"off");
        r.text(",");r.field("defer_us",DesktopPresentDeferUs());
        r.text(",\"counters\":\"/tmp/brook-desktop-stats.json app_present and direct_scanout\"}\n");r.send();
    }
    else if(StrStartsWith(cmd,"gpu zerocopy ")) {
#if defined(BROOK_SSD_AUTO_RECOVERY)
        // Zero-copy scanout of renderer images (docs/bdw-zero-copy-scanout.md).
        // RAM-only runtime gate: every boot starts with the BCS copy.
        const char* note="";bool ok=true;
        if(NetStrEq(cmd,"gpu zerocopy verify")){
            BdwZeroCopyVerify v{};const bool done=BdwZeroCopyVerifyFront(v);
            BridgeReply r;r.text("{\"ok\":");r.text(done?"true":"false");r.text(",\"result\":");r.quoted(v.result?v.result:"");
            r.text(",");r.field("front",v.front);r.text(",");r.field("sequence",v.sequence);
            r.text(",\"crc_before\":[");r.number(v.before[0]);r.text(",");r.number(v.before[1]);
            r.text("],\"crc_after_flush\":[");r.number(v.after[0]);r.text(",");r.number(v.after[1]);
            r.text("],");r.field("flushed_pages",v.flushedPages);
            r.text(",\"uncached_render\":");r.text(BdwZeroCopyUncachedRender()?"true":"false");
            r.text(",\"scope\":\"pipe A CRC (primary plane) of the front image, twice before and twice after a CLFLUSH of every line of it; a change means the display was scanning stale memory. Keep the desktop idle.\"}\n");
            r.send();return;
        }
        if(NetStrEq(cmd,"gpu zerocopy client-timeline")){
            BdwClientTimelineEntry entries[BdwClientTimeline::Capacity];
            const uint32_t n=BdwClientScanoutReadTimeline(entries,BdwClientTimeline::Capacity);
            BridgeReply r;r.text("{");r.field("count",n);
            r.text(",\"clock\":\"monotonic\",\"columns\":[\"sequence\",\"owner\",\"offer\",\"buffer\",\"worker\",\"admitted_us\",\"flush_start_us\",\"flush_end_us\",\"arm_us\",\"latch_us\",\"retired_us\",\"retired_by\",\"retirement\",\"latch_observer\"],\"rows\":[");
            for(uint32_t i=0;i<n;++i){
                const auto& e=entries[i];
                if(i)r.text(",");
                r.text("[");r.number(e.sequence);r.text(",");r.number(e.owner);r.text(",");
                r.number(e.offer);r.text(",");r.number(e.buffer);r.text(",");r.quoted(e.publishOnAp?"ap":"bsp");
                r.text(",");r.number(e.admittedNs/1000);r.text(",");r.number(e.flushStartNs/1000);
                r.text(",");r.number(e.flushEndNs/1000);r.text(",");r.number(e.armNs/1000);
                r.text(",");r.number(e.latchNs/1000);r.text(",");r.number(e.retiredNs/1000);
                r.text(",");r.number(e.retiredBy);r.text(",");
                switch(e.retirement){
                    case BdwClientRetirement::Held:r.quoted("held");break;
                    case BdwClientRetirement::Replacement:r.quoted("replacement");break;
                    case BdwClientRetirement::Restore:r.quoted("restore");break;
                    case BdwClientRetirement::Rejected:r.quoted("rejected");break;
                }
                r.text(",");r.quoted(!e.latchNs?"none":e.latchOffWorker?"offworker":"existing");
                r.text("]");
            }
            r.text("],\"scope\":\"client direct scanout, oldest first; offer is renderer frame ID, buffer is DMA-BUF inode, zero time means phase not reached; latch is the first poll that proved the surface live; existing covers the original polling paths; retired is release of the kernel buffer hold; retired_by is the replacement sequence, or zero on restore or failure\"}\n");
            r.send();return;
        }
        if(NetStrEq(cmd,"gpu zerocopy timeline")){
            static BdwZeroCopyTimelineEntry entries[64];uint64_t khz=0;
            const uint32_t n=BdwZeroCopyReadTimeline(entries,64,khz);
            const auto clock=TscClockReadStatus();
            const bool monotonic=clock.kind==ClockSourceKind::Tsc && !KvmClockAvailable();
            auto us=[&](uint64_t tsc)->uint64_t{
                if(!tsc)return 0;
                if(monotonic)return TscClockValue(tsc,clock.originTsc,clock.originNs,clock.scale)/1000;
                return khz?BdwWorkerTicksToUs(tsc,khz):0;
            };
            BridgeReply r;r.text("{");r.field("count",n);
            r.text(",\"clock\":");r.quoted(monotonic?"monotonic":"raw-tsc");
            r.text(",\"columns\":[\"sequence\",\"image\",\"queued\",\"present_us\",\"arm_us\",\"latch_us\",\"vblanks\"],\"rows\":[");
            for(uint32_t i=0;i<n;++i){const auto& e=entries[i];if(i)r.text(",");
                r.text("[");r.number(e.sequence);r.text(",");r.number(e.slot);r.text(",");r.number(e.queued);r.text(",");
                r.number(us(e.presentTsc));r.text(",");r.number(us(e.armTsc));r.text(",");r.number(us(e.latchTsc));r.text(",");r.number(e.frames);r.text("]");}
            r.text("],\"scope\":\"zero-copy presents, oldest first; times are microseconds in the stated clock domain; present=worker acceptance, arm=DSPASURF write (0 if replaced in the mailbox), latch=first poll that saw it live\"}\n");
            r.send();return;
        }
        if(NetStrEq(cmd,"gpu zerocopy arm"))ok=BdwZeroCopyArm(note);
        else if(NetStrEq(cmd,"gpu zerocopy off")){BdwZeroCopyDisarm();note="leaving at the next present";}
        else if(NetStrEq(cmd,"gpu zerocopy uc on") || NetStrEq(cmd,"gpu zerocopy uc off")){
            BdwZeroCopySetUncachedRender(NetStrEq(cmd,"gpu zerocopy uc on"));note="cache mode set (uc on = uc, uc off = flush)";
        }else if(NetStrEq(cmd,"gpu zerocopy cache flush") || NetStrEq(cmd,"gpu zerocopy cache uc") || NetStrEq(cmd,"gpu zerocopy cache wt")){
            ok=BdwZeroCopySetCacheMode(NetStrEq(cmd,"gpu zerocopy cache uc")?1u:NetStrEq(cmd,"gpu zerocopy cache wt")?2u:0u);
            note=ok?"cache mode applied; each image is flushed in full at its next present":"not built";
        }else if(NetStrEq(cmd,"gpu zerocopy publish bsp") || NetStrEq(cmd,"gpu zerocopy publish ap")){
            ok=BdwClientScanoutSetApPublication(NetStrEq(cmd,"gpu zerocopy publish ap"));
            note=ok?"client publication worker set for new requests":"client publication worker unavailable";
        }else if(NetStrEq(cmd,"gpu zerocopy client-observe worker") || NetStrEq(cmd,"gpu zerocopy client-observe offworker")){
            ok=BdwClientScanoutSetOffWorkerObservation(NetStrEq(cmd,"gpu zerocopy client-observe offworker"));
            note=ok?"client latch observation mode set":"off-worker client latch observer unavailable";
        }else if(!NetStrEq(cmd,"gpu zerocopy status")){
            DebugChannelSend("{\"error\":\"usage: gpu zerocopy arm|off|status|verify|timeline|client-timeline|cache flush|cache uc|cache wt|publish bsp|publish ap|client-observe worker|client-observe offworker\"}\n");return;
        }
        BdwZeroCopyStatus z{};BdwZeroCopyReadStatus(z);
        BridgeReply r;r.text("{\"ok\":");r.text(ok?"true":"false");r.text(",\"note\":");r.quoted(note);
        r.text(",\"built\":");r.text(z.built?"true":"false");
        r.text(",\"registered\":");r.text(z.registered?"true":"false");
        r.text(",\"requested\":");r.text(z.requested?"true":"false");
        r.text(",\"active\":");r.text(z.active?"true":"false");
        r.text(",\"disabled\":");r.text(z.disabled?"true":"false");
        r.text(",\"reason\":");r.quoted(z.reason?z.reason:"");
        r.text(",\"registration_refusal\":");r.quoted(BdwZeroCopyRefusalName(z.refusal));
        r.text(",");r.field("images",z.images);r.text(",");r.field("free_mask",z.freeMask);
        r.text(",");r.field("front",z.front);r.text(",");r.field("armed",z.armed);r.text(",");r.field("queued",z.queued);
        r.text(",");r.field("sequence",z.sequence);r.text(",");r.field("setup_us",z.setupUs);
        r.text(",");r.field("gop_returns",z.gopReturns);
        r.text(",\"uncached_render\":");r.text(z.uncachedRender?"true":"false");
        r.text(",\"auto_arm\":");r.text(BdwZeroCopyAutoArm()?"true":"false");
        r.text(",\"cache_mode\":");r.quoted(BdwZeroCopyCacheModeName());
        r.text(",\"client_publication_worker\":");r.quoted(BdwClientScanoutApPublication()?"ap":"bsp");
        r.text(",\"client_latch_observation\":");r.quoted(BdwClientScanoutOffWorkerObservation()?"offworker":"worker");
        r.text(",");r.field("render_jobs_uc",z.renderJobsUc);r.text(",");r.field("render_jobs_wb",z.renderJobsWb);
        r.text(",\"surfaces\":[");for(unsigned i=0;i<BdwZeroCopyMaxImages;++i){if(i)r.text(",");r.number(z.surfaces[i]);}
        r.text("],\"ages\":[");for(unsigned i=0;i<BdwZeroCopyMaxImages;++i){if(i)r.text(",");r.number(z.ages[i]);}
        const auto& st=z.stats;
        r.text("],\"stats\":{");r.field("presents",st.presents);r.text(",");r.field("armed_now",st.armedNow);
        r.text(",");r.field("queued",st.queued);r.text(",");r.field("replaced",st.replaced);
        r.text(",");r.field("latched",st.latched);r.text(",");r.field("missed_vblanks",st.missedVblanks);
        r.text(",");r.field("uncertain",st.uncertain);r.text(",");r.field("refused_reserve",st.refusedReserve);
        r.text(",");r.field("deferred_presents",st.deferredPresents);r.text(",");r.field("adopted_presents",st.adoptedPresents);
        r.text(",");r.field("worker_waits",st.workerWaits);
        r.text(",");r.field("flushes",st.flushes);r.text(",");r.field("full_flushes",st.fullFlushes);
        r.text(",");r.field("flush_bytes",st.flushBytes);
        r.text(",\"flush_us\":[");r.number(st.flushes?st.flushUsSum/st.flushes:0);r.text(",");r.number(st.flushUsMax);r.text("]");
        r.text(",\"latch_us\":[");r.number(st.latched?st.latchUsSum/st.latched:0);r.text(",");r.number(st.latchUsMax);
        r.text("],\"latch_frames\":[");for(unsigned i=0;i<4;++i){if(i)r.text(",");r.number(st.latchFrames[i]);}
        r.text("],\"fallback\":{");
        for(unsigned i=0;i<unsigned(BdwZeroCopyFallback::Count_);++i){if(i)r.text(",");
            r.quoted(BdwZeroCopyFallbackName(BdwZeroCopyFallback(i)));r.text(":");r.number(st.fallback[i]);}
        r.text("}},\"last_fallback\":");r.quoted(BdwZeroCopyFallbackName(z.last));
        const auto& g=z.ggtt;
        r.text(",\"ggtt\":{\"stage\":");r.quoted(BdwFlipGgttStageName(g.stage));
        r.text(",");r.field("image",g.buffer);r.text(",");r.field("first",g.first);r.text(",");r.field("count",g.count);
        r.text(",");r.field("zero",g.zero);r.text(",");r.field("valid",g.valid);r.text(",");r.field("other",g.other);
        r.text(",");r.field("audit_page",g.auditPage);r.text(",\"takeover\":");r.text(g.takeover?"true":"false");
        r.text("},\"scope\":\"presents=image presents armed or queued without a copy; latch_us=[avg,max] DSPASURF write to observed DSPASURFLIVE (about 1 ms poll); latch_frames=vblanks 1,2,3,>3; fallback=presents that used the BCS copy or left zero-copy, by reason; refused_reserve=GPU reservations of a displayed image refused\"}\n");
        r.send();
#else
        DebugChannelSend("{\"error\":\"guarded Dell kernel required\"}\n");
#endif
    }
    else if(StrStartsWith(cmd,"cursor timing ")) {
        const char* arg=cmd+14;
        if (NetStrEq(arg,"on") || NetStrEq(arg,"off")) {
            const bool ok=CursorTimingSet(NetStrEq(arg,"on"));
            BridgeReply r;
            r.text(ok?"{\"ok\":true,":"{\"ok\":false,\"error\":\"stable clock unavailable\",");
            r.field("generation",CursorTimingMode());r.text("}\n");r.send();
        } else if (NetStrEq(arg,"pending")) {
            uint64_t since=0,age=0,cpus=0;
            uint32_t generation=0;
            const bool stalled=CursorTimingPending(since,age,generation,cpus);
            BridgeReply r;
            r.text(stalled?"{\"stage\":\"cursor_overlay_pending\",":"{\"stage\":null,");
            r.field("generation",generation);r.text(",");r.field("since_ns",since);r.text(",");
            r.field("age_ns",age);r.text(",");r.field("motion_cpu_mask",cpus);r.text("}\n");r.send();
        } else if (StrStartsWith(arg,"current ") || StrStartsWith(arg,"previous ")) {
            const bool previous=arg[0]=='p';
            const char* id=arg+(previous?9:8);
            uint32_t cpu;
            const int digits=ParseUint(id,&cpu);
            CursorTimingWindow stats{};
            uint64_t drops=0;
            if (digits<=0 || digits>2 || id[digits] || !CursorTimingRead(cpu,previous,stats,drops)) {
                DebugChannelSend("{\"error\":\"invalid CPU or inactive timing window\"}\n");return;
            }
            BridgeReply r;
            r.text("{");r.field("cpu",cpu);r.text(",");r.field("window_ns",CursorTimingWindowNs);
            r.text(",");r.field("window",stats.index);r.text(",");r.field("generation",stats.generation);
            r.text(",");r.field("lifetime_drops",drops);r.text(",");r.field("hid_reports",stats.reports);
            const auto histogram=[&](const char* name,const CursorTimingHistogram& h){
                r.text(",\"");r.text(name);r.text("\":[");r.number(h.samples);r.text(",");
                r.number(h.p99UpperNs());r.text(",");r.number(h.maxNs);r.text("]");
            };
            histogram("hid_gap_ns",stats.gap);
            histogram("overlay_oldest_ns",stats.oldest);
            histogram("overlay_newest_ns",stats.newest);
            r.text(",");r.field("delivered_motions",stats.deliveredMotions);
            r.text(",");r.field("undisplayed_motions",stats.undisplayedMotions);
            r.text(",");r.field("motion_cpu_mask",stats.sourceCpus);
            r.text(",");r.field("overlay_stall_batches",stats.stalledBatches);
            r.text(",");r.field("first_overlay_stall_ns",stats.firstStallNs);
            r.text(",\"xhci\":[");
            for(unsigned i=0;i<CursorTimingControllers;++i) {
                const auto& c=stats.drain[i];
                if(i)r.text(",");
                r.text("[");r.number(c.drains);r.text(",");r.number(c.events);r.text(",");
                r.number(c.storageEvents);r.text(",");r.number(c.peak);r.text("]");
            }
            r.text("]}\n");r.send();
        } else {
            DebugChannelSend("{\"error\":\"expected cursor timing on|off|pending|current CPU|previous CPU\"}\n");
        }
    }
    else if(StrStartsWith(cmd,"gpu cursor ")) {
        const bool on=NetStrEq(cmd,"gpu cursor on"),off=NetStrEq(cmd,"gpu cursor off");
        if(!on && !off && !NetStrEq(cmd,"gpu cursor status")){
            DebugChannelSend("{\"error\":\"expected gpu cursor on|off|status\"}\n");
        }else{
            const bool ok=(!on && !off) || BdwCursorRequest(on);
            const auto cursor=BdwCursorReadStatus();
            BridgeReply r;
            r.text("{\"ok\":");r.text(ok?"true":"false");
            r.text(",\"requested\":");r.text(cursor.requested?"true":"false");
            r.text(",\"bound\":");r.text(cursor.bound?"true":"false");
            r.text(",\"active\":");r.text(cursor.active?"true":"false");
            r.text(",\"armed\":");r.text(cursor.armed?"true":"false");
            r.text(",\"transparent_target\":");r.text(cursor.transparentTarget?"true":"false");
            r.text(",");r.field("images",cursor.images);
            r.text(",");r.field("cached_arms",cursor.cachedArms);
            r.text(",");r.field("positions",cursor.positions);
            r.text(",");r.field("fallbacks",cursor.fallbacks);
            r.text("}\n");r.send();
        }
    }
    else if(StrStartsWith(cmd,"gpu flip ") || StrStartsWith(cmd,"gpu scanout map ")) {
#if defined(BROOK_SSD_AUTO_RECOVERY)
        // Runtime gates for the Broadwell scanout targets. They live in RAM
        // only: every boot starts with the default per-present BCS copy.
        const char* note="";bool ok=true;
        if(NetStrEq(cmd,"gpu flip probe")){
            BdwFlipProbe probe{};BdwFlipRefusal refusal{};ok=BdwScanoutFlipProbe(probe,refusal);
            note=ok?BdwFlipRefusalName(refusal):"unavailable (not built, preconditions, or plane not on the GOP)";
        }else if(NetStrEq(cmd,"gpu flip arm"))ok=BdwScanoutFlipArm(note);
        else if(NetStrEq(cmd,"gpu flip off")){BdwScanoutFlipDisarm();note="leaving flip mode at the next present";}
        else if(NetStrEq(cmd,"gpu scanout map on") || NetStrEq(cmd,"gpu scanout map off")){
            ok=BdwScanoutMapEnable(NetStrEq(cmd,"gpu scanout map on"));note=ok?"applied":"not built";
        }else if(!NetStrEq(cmd,"gpu flip status") && !NetStrEq(cmd,"gpu scanout map status")){
            DebugChannelSend("{\"error\":\"usage: gpu flip probe|arm|off|status, gpu scanout map on|off|status\"}\n");return;
        }
        BdwScanoutTargetStatus t{};BdwScanoutTargetReadStatus(t);
        BridgeReply r;r.text("{\"ok\":");r.text(ok?"true":"false");r.text(",\"note\":");r.quoted(note);
        r.text(",\"flip_built\":");r.text(t.flipBuilt?"true":"false");
        r.text(",\"map_built\":");r.text(t.mapBuilt?"true":"false");
        r.text(",\"map_enabled\":");r.text(t.mapEnabled?"true":"false");
        r.text(",\"flip\":{\"requested\":");r.text(t.flipRequested?"true":"false");
        r.text(",\"active\":");r.text(t.flipActive?"true":"false");
        r.text(",\"disabled\":");r.text(t.flipDisabled?"true":"false");
        r.text(",\"reason\":");r.quoted(t.reason?t.reason:"");
        r.text(",");r.field("front",t.front);r.text(",");r.field("latest",t.latest);
        r.text(",");r.field("armed",t.armed);r.text(",");r.field("queued",t.queued);
        r.text(",\"surfaces\":[");for(unsigned i=0;i<BdwFlipMaxSlots-1;++i){if(i)r.text(",");r.number(t.surfaces[i]);}
        r.text("],");r.field("gop_returns",t.gopReturns);r.text(",");r.field("setup_us",t.activationUs);
        r.text(",\"activation_step\":");r.quoted(t.activationStep?t.activationStep:"");
        const auto& g=t.ggtt;
        r.text(",\"ggtt\":{\"stage\":");r.quoted(BdwFlipGgttStageName(g.stage));
        r.text(",");r.field("buffer",g.buffer);r.text(",");r.field("first",g.first);r.text(",");r.field("count",g.count);
        r.text(",");r.field("entries",g.entries);r.text(",");r.field("audit_page",g.auditPage);
        r.text(",");r.field("zero",g.zero);r.text(",");r.field("valid",g.valid);r.text(",");r.field("other",g.other);
        r.text(",");r.field("first_nonzero",g.firstNonzero);r.text(",\"first_nonzero_value\":\"0x");
        r.number(g.firstNonzeroValue,true);r.text("\",\"takeover\":");r.text(g.takeover?"true":"false");r.text("}");
        r.text("},\"probe\":{\"sampled\":");r.text(t.probeSampled?"true":"false");
        r.text(",\"refusal\":");r.quoted(BdwFlipRefusalName(t.refusal));
        const auto& p=t.probe;
        const uint32_t values[]={p.pipeSource,p.ddiEdp,p.psr,p.pipeConfA,p.pipeConfEdp,p.control,p.linearOffset,
            p.stride,p.surface,p.tileOffset,p.surfaceLive,p.controlB,p.controlC,p.frame0,p.frame1,p.flipCount};
        const char* names[]={"pipesrc_a","ddi_edp","psr_ctl","pipeconf_a","pipeconf_edp","dspacntr","dspalinoff",
            "dspastride","dspasurf","dspatileoff","dspasurflive","dspbcntr","dspccntr","frame0","frame1","flipcount_a"};
        for(unsigned i=0;i<16;++i){r.text(",");r.field(names[i],values[i]);}
        r.text(",");r.field("elapsed_us",p.elapsedUs);
        r.text("},\"scope\":\"read-only probe of pipe A, eDP transcoder and plane A; arm requires a passing probe on this boot; off returns to the GOP at the next present\"}\n");
        r.send();
#else
        DebugChannelSend("{\"error\":\"guarded Dell kernel required\"}\n");
#endif
    }
    else if(NetStrEq(cmd,"gpu completion wake on") || NetStrEq(cmd,"gpu completion wake off") ||
            NetStrEq(cmd,"gpu completion wake status")) {
        const bool applied=NetStrEq(cmd,"gpu completion wake status") ||
            GpuCompletionControl(NetStrEq(cmd,"gpu completion wake on"));
        const auto s=GpuCompletionRead();BridgeReply r;r.text("{\"applied\":");r.text(applied?"true":"false");
        r.text(",\"registered\":");r.text(s.registered?"true":"false");
        r.text(",\"enabled\":");r.text(s.enabled?"true":"false");
        r.text(",\"waiting\":");r.text(s.waiting?"true":"false");
        r.text(",\"saturated\":");r.text(s.saturated?"true":"false");
        r.text(",");r.field("irq",s.irq);r.text(",");r.field("vector",s.vector);
        r.text(",");r.field("irq_calls",s.irqCalls);r.text(",");r.field("queue_irqs",s.queueIrqs);
        r.text(",");r.field("notifications",s.notifications);r.text(",");r.field("waits",s.waits);
        r.text(",");r.field("block_calls",s.blockCalls);r.text(",");r.field("ready_before_block",s.readyBeforeBlock);
        r.text(",");r.field("incomplete_resumes",s.incompleteResumes);r.text(",");r.field("safety_expiries",s.safetyExpiries);
        r.text(",");r.field("latency_samples",s.latencySamples);r.text(",");r.field("latency_sum_ns",s.latencySumNs);
        r.text(",");r.field("latency_max_ns",s.latencyMaxNs);r.text(",");r.field("invalid_latency",s.invalidLatency);
        r.text(",\"scope\":\"default-off notification experiment; IRQ never consumes completion; latency to waiter cleanup, not scanout\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"gpu scene wake on") || NetStrEq(cmd,"gpu scene wake off") ||
            NetStrEq(cmd,"gpu scene wake status")) {
        if(NetStrEq(cmd,"gpu scene wake on"))SceneCompletionWakeEnable(true);
        if(NetStrEq(cmd,"gpu scene wake off"))SceneCompletionWakeEnable(false);
        BridgeReply r;r.text("{\"enabled\":");r.text(SceneCompletionWakeEnabled()?"true":"false");
        r.text(",\"scope\":\"default-off scene completion wake experiment; per-wait snapshot, existing registrations retained\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"compositor idle status") || NetStrEq(cmd,"compositor idle reset")) {
        const auto s=CompositorReadIdleStats(NetStrEq(cmd,"compositor idle reset"));BridgeReply r;r.text("{");
        r.field("loops",s.loops);r.text(",");r.field("lease_active_loops",s.leaseActiveLoops);
        r.text(",");r.field("software_flips",s.softwareFlips);r.text(",");r.field("full_flips",s.fullFlips);
        r.text(",");r.field("rows_dirty",s.rowsDirty);r.text(",");r.field("rows_copied",s.rowsCopied);
        r.text(",");r.field("rows_skipped",s.rowsSkipped);r.text(",");r.field("bytes_copied",s.bytesCopied);
        r.text(",");r.field("shadow_invalidations",s.shadowInvalidations);r.text(",");r.field("shadow_unavailable",s.shadowUnavailable);
        r.text(",");r.field("cpu_overlay_draws",s.cpuOverlayDraws);r.text(",");r.field("cpu_overlay_skips",s.cpuOverlaySkips);
        r.text(",");r.field("overlay_renders",s.overlayRenders);r.text(",");r.field("overlay_bumps",s.overlayBumps);
        r.text(",");r.field("overlay_surface_draws",s.overlaySurfaceDraws);r.text(",");r.field("overlay_surface_keeps",s.overlaySurfaceKeeps);
        r.text(",");r.field("overlay_key_checks",s.overlayKeyChecks);r.text(",");r.field("cpu_scene_skips",s.cpuSceneSkips);
        r.text(",\"scope\":\"cumulative since boot or reset; loops=compositor frames (wakes); software flips copy back buffer rows to the firmware framebuffer, skipping rows equal to the cached shadow; cpu_overlay_* = CPU-path taskbar/popup draws vs skips while a renderer holds the present lease; overlay_* = renderer overlay captures, generation bumps, shell surfaces rasterised vs kept by key, key-only checks; cpu_scene_skips = loops without CPU window/chrome raster under a lease\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"desktop chrome status") || NetStrEq(cmd,"desktop chrome reset")) {
        auto& g=g_chromeCaptureStats;
        auto take=[&](uint64_t& v){return NetStrEq(cmd,"desktop chrome reset")?__atomic_exchange_n(&v,0,__ATOMIC_RELAXED):__atomic_load_n(&v,__ATOMIC_RELAXED);};
        const uint64_t keeps=take(g.keeps),misses=take(g.keepMisses),captures=take(g.captures),copied=take(g.bytesCopied),kept=take(g.bytesKept);
        BridgeReply r;r.text("{");r.field("keeps",keeps);r.text(",");r.field("keep_misses",misses);
        r.text(",");r.field("captures",captures);r.text(",");r.field("bytes_copied",copied);r.text(",");r.field("bytes_kept",kept);
        r.text(",\"scope\":\"renderer window-chrome requests since boot or reset; keeps reuse the renderer's held pixels (no render, no copy); keep_misses are keeps refused because the chrome changed; captures render and copy the outer surface\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"gpu node cache on") || NetStrEq(cmd,"gpu node cache off") || NetStrEq(cmd,"gpu node cache status")) {
        auto& c=BdwIntelNodeCache();
        if(NetStrEq(cmd,"gpu node cache on"))BdwNodeCacheSetEnabled(c,true);
        else if(NetStrEq(cmd,"gpu node cache off"))BdwNodeCacheSetEnabled(c,false);
        BridgeReply r;r.text("{\"enabled\":");r.text(__atomic_load_n(&c.disabled,__ATOMIC_RELAXED)?"false":"true");
        r.text(",");r.field("hits",__atomic_load_n(&c.hits,__ATOMIC_RELAXED));r.text(",");r.field("checks",__atomic_load_n(&c.checks,__ATOMIC_RELAXED));
        r.text(",");r.field("ttl_ms",BdwNodeCacheTtlMs);
        r.text(",\"scope\":\"Intel GPU ioctl admission gate; checks = live PCI identity/BAR/D0 reads, hits = reuse of a passing check younger than ttl_ms; the submission worker still checks live around every job\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"desktop capture status") || NetStrEq(cmd,"desktop capture reset")) {
        auto& g=g_desktopCaptureStats;
        auto take=[&](uint64_t& v){return NetStrEq(cmd,"desktop capture reset")?__atomic_exchange_n(&v,0,__ATOMIC_RELAXED):__atomic_load_n(&v,__ATOMIC_RELAXED);};
        const uint64_t calls=take(g.calls),keeps=take(g.keeps),misses=take(g.keepMisses),captures=take(g.captures),copied=take(g.bytesCopied),kept=take(g.bytesKept);
        const uint64_t occluded=take(g.occluded),occludedBytes=take(g.bytesOccluded);
        const uint64_t writerBusy=take(g.writerBusy),writerRaced=take(g.writerRaced);
        BridgeReply r;r.text("{");r.field("calls",calls);r.text(",");r.field("keeps",keeps);r.text(",");r.field("keep_misses",misses);
        r.text(",");r.field("captures",captures);r.text(",");r.field("bytes_copied",copied);r.text(",");r.field("bytes_kept",kept);
        r.text(",");r.field("occluded",occluded);r.text(",");r.field("bytes_occluded",occludedBytes);
        r.text(",");r.field("writer_busy",writerBusy);r.text(",");r.field("writer_raced",writerRaced);
        r.text(",\"scope\":\"renderer client-layer captures since boot or reset; occluded = layers not copied because an opaque legacy window above covers them; keeps = CPU window layers whose published content generation was unchanged, so nothing was copied; keep_misses = keeps requested but recopied because the window published; captures = layers copied (GPU-source windows are not counted)\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"gpu uploads")) {
        const auto s=CompositorReadUploads();BridgeReply r;r.text("{\"layers\":[");
        const char* names[]={"desktop","chrome","overlay","cursor"};
        for(unsigned i=0;i<4;++i){if(i)r.text(",");r.text("{\"name\":\"");r.text(names[i]);r.text("\",");
            r.field("calls",s.calls[i]);r.text(",");r.field("requested_bytes",s.bytes[i]);r.text("}");}
        r.text("],\"scope\":\"Cumulative compositor layer upload requests, not measured bus traffic; fields sampled independently; excludes app-owned captures\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"gpu glass on") || NetStrEq(cmd,"gpu glass off") || NetStrEq(cmd,"gpu glass status")) {
        if(!NetStrEq(cmd,"gpu glass status"))CompositorSetGlassEnabled(NetStrEq(cmd,"gpu glass on"));
        BridgeReply r;r.text("{\"requested\":");r.text(CompositorGlassRequested()?"true":"false");
        r.text(",\"active\":");r.text(CompositorGlassActive()?"true":"false");
        r.text(",\"gpu_composition\":");r.text(CompositorGpuActive()?"true":"false");
        r.text(",\"backend_blur\":");r.text(CompositorBackendBlurActive()?"true":"false");
        {const auto d=CompositorReadBlurDiagnostics();
         static const char* const reasons[]={"renderer","gpu","writer_unleased","writer_revoked","foreign_writer",
             "caps_owner_mismatch","caps_bit_clear","lease_lapsed","no_renderer","renderer_grace"};
         static_assert(sizeof(reasons)/sizeof(reasons[0])==uint32_t(CompositorBlurReason::Count),"blur reason names");
         r.text(",");r.field("backend_blur_changes",d.changes);
         r.text(",\"backend_blur_change_reasons\":{");
         for(uint32_t i=0;i<uint32_t(CompositorBlurReason::Count);++i){if(i)r.text(",");r.field(reasons[i],d.reasons[i]);}
         r.text("},\"backend_blur_recent\":[");bool first=true;
         for(uint32_t k=0;k<COMPOSITOR_BLUR_CHANGE_RING;++k){
             const auto& c=d.ring[(d.changes+k)%COMPOSITOR_BLUR_CHANGE_RING];
             if(!c.tick || c.reason>=uint32_t(CompositorBlurReason::Count))continue;
             if(!first)r.text(",");first=false;
             r.text("{");r.field("tick_ms",c.tick);r.text(",\"blur\":");r.text(c.blur?"true":"false");
             r.text(",\"reason\":\"");r.text(reasons[c.reason]);r.text("\",");r.field("leased_frame_age_ms",c.leasedFrameAgeMs);r.text("}");
         }
         r.text("],");r.field("cpu_frames_over_renderer",d.cpuFramesOverRenderer);
         r.text(",");r.field("lease_live_renewals",d.leaseLiveRenewals);
         r.text(",");r.field("material_flips_per_minute",d.materialFlipsPerMinute);
         r.text(",");r.field("material_grace_ms",d.materialGraceMs);
         r.text(",\"material_grace_active\":");r.text(d.materialGraceActive?"true":"false");}
        {   // One compositor path when a GPU is present (glass_cpu_policy.h): violation must stay 0.
            const auto c=CompositorReadCpuScanout();
            static const char* const verdicts[]={"no_gpu","boot","kernel_screen","shutdown","recovery","refused","violation"};
            r.text(",\"cpu_scanout\":{\"now\":\"");r.text(c.verdict<7?verdicts[c.verdict]:"?");r.text("\"");
            for(uint32_t i=0;i<7;++i){r.text(",");r.field(verdicts[i],c.frames[i]);}
            r.text(",");r.field("presenter_refused",c.presenterRefused);r.text("}");
        }
        r.text(",");r.field("appearance",WmGetAppearance());
        r.text(",");r.field("effective_opacity",CompositorGlassActive()?CompositorMaterialOpacity():255);
        r.text(",");r.field("effective_blur_strength",CompositorGlassActive()?CompositorMaterialBlur():0);
        r.text(",");r.field("material_cache_rebuilds",WmMaterialCacheRebuilds());
        r.text(",\"scope\":\"Material change applied at the next compositor frame boundary; GPU compositor remains unchanged\"}\n");r.send();
    }
    else if(NetStrEq(cmd,"gpu frame timing on") || NetStrEq(cmd,"gpu frame timing off") ||
            NetStrEq(cmd,"gpu frame timing reset") || NetStrEq(cmd,"gpu frame timing status") ||
            NetStrEq(cmd,"gpu frame timing frames")) {
        const int mode=NetStrEq(cmd,"gpu frame timing on")?1:NetStrEq(cmd,"gpu frame timing off")?0:-1;
        const bool applied=FrameTimingControl(mode,NetStrEq(cmd,"gpu frame timing reset"));
        const auto s=FrameTimingReadStatus();BridgeReply r;r.text("{\"applied\":");r.text(applied?"true":"false");
        r.text(",\"enabled\":");r.text(s.enabled?"true":"false");r.text(",");r.field("epoch",s.epoch);
        r.text(",");r.field("completed",s.completed);r.text(",");r.field("retained",s.count);
        r.text(",");r.field("overwritten",s.overwritten);r.text(",");r.field("invalid_frames",s.invalidFrames);
        r.text(",");r.field("aborted_frames",s.abortedFrames);r.text(",");r.field("clock_failures",s.clockFailures);
        r.text(",");r.field("contended_records",s.contendedRecords);r.text(",\"capacity\":256,\"phase_names\":[");r.send();
        for(unsigned i=0;i<FramePhaseCount;++i){BridgeReply name;if(i)name.text(",");name.text("\"");name.text(FramePhaseName(i));name.text("\"");name.send();}
        DebugChannelSend("],\"frames\":[");
        const bool exportRows=NetStrEq(cmd,"gpu frame timing frames");bool consistent=!exportRows || !s.enabled;
        if(exportRows && !s.enabled)for(unsigned i=0;i<s.count;++i){
            FrameTimingRow row;if(!FrameTimingReadRow(s.epoch,i,&row)){consistent=false;break;}
            FrameTimingWriteRow<DebugChannelSend>(row,i!=0);
        }
        const auto after=FrameTimingReadStatus();
        if(exportRows && (after.epoch!=s.epoch || after.enabled || after.completed!=s.completed))consistent=false;
        BridgeReply end;end.text("],\"export_consistent\":");end.text(consistent?"true":"false");
        end.text(",\"scope\":\"default off; stable-pvclock elapsed phases, includes preemption/host steal; nested scopes exclusive; 256 retained compositor thread cycles, not app frames or physical scanout; driver commands filtered to current compositor owner; stop before frames; contention lifetime counter; incomplete in-flight frame aborted on stop; not panic-safe export\"}\n");end.send();
    }
    else if(NetStrEq(cmd,"audio delivery on") || NetStrEq(cmd,"audio delivery off") ||
            NetStrEq(cmd,"audio delivery reset") || NetStrEq(cmd,"audio delivery status")) {
        if(NetStrEq(cmd,"audio delivery on"))AudioDeliveryTimingEnable(true);
        else if(NetStrEq(cmd,"audio delivery off"))AudioDeliveryTimingEnable(false);
        else if(NetStrEq(cmd,"audio delivery reset"))AudioDeliveryTimingReset();
        const auto s=AudioDeliveryTimingRead();BridgeReply h;h.text("{");h.field("epoch",s.epoch);
        h.text(",\"enabled\":");h.text((s.epoch&1)?"true":"false");
        h.text(",\"scope\":\"accepted HDA submissions only; physical bytes include unowned silence; diagnostic adds pre-copy KVM read, no extra MMIO; recent events and reservation pairs not full timeline; previous means observed same-control submission, not wakeup; contention since boot\",");h.send();
        BridgeReply r;
        r.field("observations",s.observations);r.text(",");r.field("accepted_bytes",s.acceptedBytes);
        r.text(",");r.field("reservations",s.reservations);r.text(",");r.field("reserved_bytes",s.reservedBytes);
        r.text(",");r.field("invalid_clock",s.invalidClock);r.text(",");r.field("invalid_position",s.invalidPosition);
        r.text(",");r.field("unsafe",s.unsafe);r.text(",");r.field("running_samples",s.runningSamples);
        r.text(",");r.send();BridgeReply m;
        m.field("max_copy_ns",s.maxCopyNs);m.text(",");m.field("max_copy_and_position_ns",s.maxSubmissionNs);
        m.text(",");m.field("max_advance_bytes",s.maxAdvanceBytes);m.text(",");m.field("min_headroom_bytes",s.runningSamples?s.minHeadroomBytes:0);
        m.text(",");m.field("max_reserved_bytes",s.maxReservedBytes);m.text(",");m.field("contended_records",s.contendedRecords);
        m.text(",\"saturated\":");m.text(s.saturated?"true":"false");
        m.text(",\"copy_bin_edges_ns\":[1000,10000,100000,1000000,10000000,100000000],\"copy_bins\":[");
        for(unsigned i=0;i<7;++i){if(i)m.text(",");m.number(s.copyBins[i]);}m.text("],\"events\":[");m.send();
        auto emit=[](const AudioDeliveryEvent& e){BridgeReply row;
            row.text("{");row.field("hardware_epoch",e.hardwareEpoch);
            row.text(",");row.field("before_copy_ns",e.beforeCopyNs);row.text(",");row.field("after_copy_ns",e.afterCopyNs);
            row.text(",");row.field("after_position_ns",e.afterPositionNs);row.text(",");row.field("pending_before_reserve",e.pendingBeforeReserve);
            row.text(",");row.field("reserved_bytes",e.reservedBytes);row.text(",");row.field("lead_before_bytes",e.leadBeforeBytes);
            row.text(",");row.field("accepted_bytes",e.acceptedBytes);row.text(",");row.field("advanced_bytes",e.advancedBytes);
            row.text(",\"running\":");row.text(e.running?"true":"false");row.text(",\"position_valid\":");row.text(e.positionValid?"true":"false");
            row.text(",\"publish_safe\":");row.text(e.publishSafe?"true":"false");row.text("}");row.send();
        };
        for(unsigned i=0;i<s.retained;++i){
            if(i)DebugChannelSend(",");emit(s.events[(s.next+AudioDeliveryEventSlots-s.retained+i)%AudioDeliveryEventSlots]);
        }
        DebugChannelSend("],\"max_advance_event\":");emit(s.maxAdvanceEvent);
        DebugChannelSend(",\"min_headroom_event\":");emit(s.minHeadroomEvent);
        BridgeReply retained;retained.text(",");retained.field("reservation_capacity",AudioDeliveryReservationSlots);
        retained.text(",");retained.field("reservations_retained",s.reservationsRetained);
        retained.text(",");retained.field("reservations_overwritten",s.reservationsOverwritten);
        retained.text(",\"reservation_events\":[");retained.send();
        for(unsigned i=0;i<s.reservationsRetained;++i){
            const auto& pair=s.reservationEvents[(s.reservationNext+AudioDeliveryReservationSlots-s.reservationsRetained+i)%AudioDeliveryReservationSlots];
            BridgeReply row;if(i)row.text(",");row.text("{");row.field("control_epoch",pair.controlEpoch);
            row.text(",");row.field("observation",pair.observation);row.text(",\"has_previous\":");row.text(pair.hasPrevious?"true":"false");
            row.text(",\"previous\":");row.send();
            if(pair.hasPrevious)emit(pair.previous);else DebugChannelSend("null");
            DebugChannelSend(",\"current\":");emit(pair.current);DebugChannelSend("}");
        }
        DebugChannelSend("]");
        DebugChannelSend("}\n");
    }
    else if(NetStrEq(cmd,"audio staging on") || NetStrEq(cmd,"audio staging off") ||
            NetStrEq(cmd,"audio staging 1024") || NetStrEq(cmd,"audio staging 4096") ||
            NetStrEq(cmd,"audio staging status")) {
        if(NetStrEq(cmd,"audio staging 1024") || NetStrEq(cmd,"audio staging 4096")) {
            AudioMixerStagingSetFrameLimit(NetStrEq(cmd,"audio staging 4096")?4096:1024);
            AudioMixerStagingEnable(true);
        } else if(!NetStrEq(cmd,"audio staging status"))
            AudioMixerStagingEnable(NetStrEq(cmd,"audio staging on"));
        BridgeReply r;r.text("{\"enabled\":");r.text(AudioMixerStagingEnabled()?"true":"false");
        r.text(",");r.field("frame_limit",AudioMixerStagingFrameLimit());
        r.text(",\"scope\":\"Prospective native capacity negotiations only; independent downstream budget bounded by the configured frame limit (maximum 4096). Existing per-stream limits unchanged on configuration; completion and queued delay remain physical-source accounting.\"}\n");r.send();
    }
    else if (NetStrEq(cmd, "audio hda status")) {
        AudioHdaStatus status{};
        if (!AudioReadHdaStatus(status)) {
            DebugChannelSend("{\"available\":false}\n");
            return;
        }
        BridgeReply r;r.text("{\"available\":true,\"irq_count\":0,\"irq_mode\":\"polling\"");
        r.text(",");r.field("sdctl",status.sdctl);
        r.text(",");r.field("sdsts",status.sdsts);
        r.text(",");r.field("lpib",status.lpib);
        r.text(",");r.field("intsts",status.intsts);
        r.text(",");r.field("intctl",status.intctl);
        r.text(",");r.field("walclk",status.walclk);
        r.text(",");r.field("format",status.format);
        r.text(",");r.field("rate_hz",status.rate);
        r.text(",");r.field("polls",status.polls);
        r.text(",");r.field("progress_polls",status.completionPolls);
        r.text(",");r.field("stalls",status.stalls);
        r.text(",");r.field("running",status.running);
        r.text(",");r.field("native",status.native);
        r.text("}\n");r.send();
    }
    else if (NetStrEq(cmd, "audio stats")) {
        DebugAudioDiagnostics();
    }
    else if (NetStrEq(cmd, "audio stop")) {
        AudioStop();DebugChannelSend("{\"stop_requested\":true}\n");
    }
    else if (NetStrEq(cmd, "sched policy status") ||
             NetStrEq(cmd, "sched policy rr") || NetStrEq(cmd, "sched policy mlfq") || NetStrEq(cmd, "sched policy eevdf")) {
        // This normal debug-channel thread is process context. Panic inspection
        // uses its separate read-only path; never attempt a transition there.
        if (!ProcessCurrent()) {
            DebugChannelSend("{\"error\":\"process_context_required\"}\n");
            return;
        }
        bool selected = true;
        if (NetStrEq(cmd, "sched policy rr")) selected = SchedulerSwitchPolicy("rr");
        else if (NetStrEq(cmd, "sched policy mlfq")) selected = SchedulerSwitchPolicy("mlfq");
        else if (NetStrEq(cmd, "sched policy eevdf")) selected = SchedulerSwitchPolicy("eevdf");
        BridgeReply reply;
        reply.text("{\"selected\":"); reply.text(selected ? "true" : "false");
        reply.text(",\"policy\":\""); reply.text(SchedulerPolicyName());
        reply.text("\"}\n"); reply.send();
    }
    else if(NetStrEq(cmd,"sched wakes status") || NetStrEq(cmd,"sched wakes bsp") ||
            NetStrEq(cmd,"sched wakes shared") || NetStrEq(cmd,"sched wakes reset")) {
        const bool requested=!NetStrEq(cmd,"sched wakes status");bool applied=true;
        if(requested)applied=SchedulerWakeScanControl(NetStrEq(cmd,"sched wakes shared")?1:NetStrEq(cmd,"sched wakes bsp")?0:-1,NetStrEq(cmd,"sched wakes reset"));
        DebugWakeScan(requested,applied);
    }
    else if (NetStrEq(cmd, "sched policy service")) {
        PolicyServiceStatus status{};SchedulerPolicyServiceStatus(&status);
        BridgeReply reply;reply.text("{\"policy\":\"");reply.text(status.name);reply.text("\",");
        reply.field("abi",SCHED_POLICY_ABI_VERSION);reply.text(",");
        reply.field("state_bytes",status.stateBytes);reply.text(",");
        reply.field("ledger_since_selection_ns",status.ledgerSinceSelectionNs);reply.text(",\"has_policy_service\":");
        reply.text(status.debug.hasServiceInfo?"true":"false");reply.text(",");
        reply.field("policy_service_ns",status.debug.serviceNs);reply.text(",");
        reply.field("inactive_service_ns",status.debug.inactiveServiceNs);reply.text(",\"has_queue_debug\":");
        reply.text(status.hasQueueDebug?"true":"false");reply.text(",");
        reply.field("ready",status.debug.readyCount);reply.text(",");
        reply.field("actual_ready",status.debug.listLen);reply.text(",");
        reply.field("rebases",status.debug.rebases);reply.text(",");
        reply.field("saturations",status.debug.saturations);reply.text(",");
        reply.field("deferred_removals",status.debug.deferredRemovals);reply.text(",");
        reply.field("work_conserving_selections",status.debug.workConservingSelections);reply.text("}\n");reply.send();
    }
    else if(NetStrEq(cmd,"sched irq-accounting try") || NetStrEq(cmd,"sched irq-accounting blocking") || NetStrEq(cmd,"sched irq-accounting status")){
        if(NetStrEq(cmd,"sched irq-accounting try"))SchedulerIrqAccountingMode(true);
        if(NetStrEq(cmd,"sched irq-accounting blocking"))SchedulerIrqAccountingMode(false);
        IrqAccountingSnapshot s{};SchedulerIrqAccountingRead(&s);BridgeReply header;
        header.text("{\"mode\":\"");header.text(s.enabled?"try":"blocking");
        header.text("\",\"scope\":\"default blocking; try only AP periodic non-idle kernel initial accounting; all housekeeping retained; counters since boot, rows sampled independently; deferred ticks skip potential ready-watch observations and are not idle; CPU-time/remote policy attribution may be stale until catch-up\",\"cpus\":[");header.send();
        for(unsigned cpu=0;cpu<s.cpus;++cpu){const auto& c=s.cpu[cpu];BridgeReply r;if(cpu)r.text(",");r.text("{");r.field("cpu",cpu);
            r.text(",");r.field("attempts",c.attempts);r.text(",");r.field("successes",c.successes);r.text(",");r.field("deferred",c.deferred);
            r.text(",");r.field("potential_watch_ticks_skipped",c.deferred);r.text(",");r.field("if_errors",c.ifErrors);r.text(",");r.field("stale_ticket_waits",c.staleTicketWaits);r.text("}");r.send();
        }DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"sched lock-owner on") || NetStrEq(cmd,"sched lock-owner off") || NetStrEq(cmd,"sched lock-owner status") || NetStrEq(cmd,"sched lock-yield on") || NetStrEq(cmd,"sched lock-yield off") || NetStrEq(cmd,"sched lock-yield status")){
        if(NetStrEq(cmd,"sched lock-owner on"))SchedulerReadyLockOwnerMode(true);
        if(NetStrEq(cmd,"sched lock-owner off"))SchedulerReadyLockOwnerMode(false);
        if(NetStrEq(cmd,"sched lock-yield on") || NetStrEq(cmd,"sched lock-yield off")){
            if(!SchedulerReadyLockYieldMode(NetStrEq(cmd,"sched lock-yield on"))){DebugChannelSend("{\"applied\":false,\"error\":\"enable lock-owner first, or concurrent control raced\"}\n");return;}
        }
        ReadyLockOwnerSnapshot s{};SchedulerReadyLockOwnerRead(&s);BridgeReply header;
        header.text("{\"enabled\":");header.text(s.enabled?"true":"false");header.text(",\"saturated\":");header.text(s.saturated?"true":"false");
        header.text(",");header.field("owner_descriptor",s.owner);header.text(",\"yield_enabled\":");header.text(s.yieldEnabled?"true":"false");
        header.text(",\"scope\":\"default off; advisory ready-lock owner published after ownership and cleared before release; at most20 observations per wait at exponential spin counts64..33554432; counts not durations or exposure rates; unavailable publication includes handoff gaps; independently sampled preempted hint, clear is not running proof; yield off by default; optional at most one advisory hint per wait; no admission/IF changes; cumulative independent rows; disable and drain before reconciliation\",\"cpus\":[");header.send();
        static const char* names[]={"missing_owner","ticket_mismatch","changed","self","missing_steal","preempted","not_preempted","already_granted"};
        for(unsigned cpu=0;cpu<s.cpus;++cpu){const auto& c=s.cpu[cpu];BridgeReply r;if(cpu)r.text(",");r.text("{");r.field("cpu",cpu);
            r.text(",");r.field("published",c.published);r.text(",");r.field("cleared",c.cleared);r.text(",");r.field("waits",c.waits);
            r.text(",");r.field("observations",c.observations);r.text(",");r.field("other_hints",c.otherHints);r.text(",");r.field("errors",c.errors);
            r.text(",");r.field("hint_eligible",c.hintEligible);r.text(",");r.field("hint_attempted",c.hintAttempted);r.text(",");r.field("hint_unsupported",c.hintUnsupported);
            r.text(",");r.field("hint_errors",c.hintErrors);r.text(",");r.field("hint_budget_exhausted",c.hintBudgetExhausted);r.text(",");r.field("hint_races",c.hintRaces);r.text(",");r.field("if_errors",c.ifErrors);
            for(unsigned k=0;k<OwnerWaitKinds;++k){r.text(",");r.field(names[k],c.kind[k]);}r.text("}");r.send();
        }DebugChannelSend("]}\n");
    }
    else if(NetStrEq(cmd,"sched irq-idle-accounting on") || NetStrEq(cmd,"sched irq-idle-accounting off") || NetStrEq(cmd,"sched irq-idle-accounting status")){
        if(NetStrEq(cmd,"sched irq-idle-accounting on"))SchedulerIdleIrqAccountingMode(true);
        if(NetStrEq(cmd,"sched irq-idle-accounting off"))SchedulerIdleIrqAccountingMode(false);
        IdleIrqAccountingSnapshot s{};SchedulerIdleIrqAccountingRead(&s);BridgeReply header;
        header.text("{\"enabled\":");header.text(s.enabled?"true":"false");
        header.text(",\"scope\":\"default off; periodic AP idle only with IF=0; samples under existing blocking idle-dispatch hold before pick; mandatory outgoing flush retained; moved sampling may omit transient errors and does not repair earlier clamps; idle watch observation moves later; cumulative saturating counters, independently read rows; reject saturated counts; disable and drain in-flight handlers before checking coalesced=late_samples+fallbacks and late_samples=late_no_next+late_dispatch\",\"cpus\":[");header.send();
        for(unsigned cpu=0;cpu<s.cpus;++cpu){const auto& c=s.cpu[cpu];BridgeReply r;if(cpu)r.text(",");r.text("{");r.field("cpu",cpu);
            r.text(",");r.field("coalesced",c.coalesced);r.text(",");r.field("late_samples",c.lateSamples);
            r.text(",");r.field("fallbacks",c.fallbacks);r.text(",");r.field("identity_errors",c.identityErrors);
            r.text(",");r.field("if_errors",c.ifErrors);r.text(",");r.field("late_watch_ticks",c.lateWatchTicks);
            r.text(",");r.field("late_no_next",c.lateNoNext);r.text(",");r.field("late_dispatch",c.lateDispatch);r.text("}");r.send();
        }DebugChannelSend("]}\n");
    }
    else if (NetStrEq(cmd, "wait-stats status")) {
        DebugWaitStatsStatus();
    }
    else if (StrStartsWith(cmd, "wait-stats ")) {
        DebugWaitStatsControl(cmd + sizeof("wait-stats ") - 1);
    }
    else if(NetStrEq(cmd,"sched lock-trace on") || NetStrEq(cmd,"sched lock-trace off") ||
            NetStrEq(cmd,"sched lock-trace reset") || NetStrEq(cmd,"sched lock-trace status")) {
        if(!NetStrEq(cmd,"sched lock-trace status")) {
            const int mode=NetStrEq(cmd,"sched lock-trace on")?1:NetStrEq(cmd,"sched lock-trace off")?0:-1;
            if(!SchedulerLockTraceControl(mode,NetStrEq(cmd,"sched lock-trace reset"))) {
                DebugChannelSend("{\"error\":\"lock trace control raced or epoch exhausted; inspect status\",\"applied\":false}\n");return;
            }
        }
        DebugSchedulerLockTrace();
    }
    else if(StrStartsWith(cmd,"sched watchdog")){
        const char* a=cmd+sizeof("sched watchdog")-1;
        while(*a==' ')++a;
        if(!*a||NetStrEq(a,"status"))DebugSchedulerWatchdogStatus();
        else if(NetStrEq(a,"on")){SchedWatchdogControl(1,false);DebugSchedulerWatchdogStatus();}
        else if(NetStrEq(a,"off")){SchedWatchdogControl(0,false);DebugSchedulerWatchdogStatus();}
        else if(NetStrEq(a,"reset")){SchedWatchdogControl(-1,true);DebugSchedulerWatchdogStatus();}
        else if(NetStrEq(a,"dump"))DebugSchedulerWatchdogDump();
        else if(NetStrEq(a,"previous"))DebugSchedulerWatchdogPrevious(false);
        else if(NetStrEq(a,"previous tail"))DebugSchedulerWatchdogPrevious(true);
        else if(NetStrEq(a,"record on")){SchedWatchdogSetRecord(true);DebugSchedulerWatchdogStatus();}
        else if(NetStrEq(a,"record off")){SchedWatchdogSetRecord(false);DebugSchedulerWatchdogStatus();}
        else if(NetStrEq(a,"record now")){
            if(!SchedWatchdogRecordNow())DebugChannelSend("{\"error\":\"record busy or unavailable\"}\n");
            else DebugSchedulerWatchdogStatus();
        }
        else if(NetStrEq(a,"hard off")){SchedWatchdogSetHard(0,SchedWatchdogReadStatus().hardAction);DebugSchedulerWatchdogStatus();}
        else if(StrStartsWith(a,"hard ")){
            // hard <ms> [record|panic|reset]
            const char* p=a+sizeof("hard ")-1;uint64_t ms=0;
            while(*p>='0'&&*p<='9'&&ms<=1000000)ms=ms*10+uint64_t(*p++-'0');
            while(*p==' ')++p;
            auto action=SchedWatchdogReadStatus().hardAction;bool ok=true;
            if(!*p){}
            else if(NetStrEq(p,"record"))action=SchedWatchdogHardAction::Record;
            else if(NetStrEq(p,"panic"))action=SchedWatchdogHardAction::Panic;
            else if(NetStrEq(p,"reset"))action=SchedWatchdogHardAction::Reset;
            else ok=false;
            if(!ok||ms>1000000||!SchedWatchdogSetHard(uint32_t(ms),action))
                DebugChannelSend("{\"error\":\"usage: sched watchdog hard <500..600000 ms> [record|panic|reset] | hard off\"}\n");
            else DebugSchedulerWatchdogStatus();
        }
        else if(StrStartsWith(a,"test-stall ")){
            // Holds the bridge CPU with interrupts off. Refused at or past an
            // armed reset/panic threshold so a typo cannot reboot the machine.
            uint32_t ms=0;const auto st=SchedWatchdogReadStatus();
            if(!schedwd::ParseThresholdMs(a+sizeof("test-stall ")-1,&ms)||ms>30000||
               (st.hardMs&&ms+500>=st.hardMs&&st.hardAction!=SchedWatchdogHardAction::Record))
                DebugChannelSend("{\"error\":\"test-stall 1..30000 ms, below the hard threshold minus 500 ms unless hard action is record\"}\n");
            else{SchedWatchdogTestStall(ms);DebugSchedulerWatchdogStatus();}
        }
        else if(StrStartsWith(a,"threshold ")){
            uint32_t ms=0;
            if(!schedwd::ParseThresholdMs(a+sizeof("threshold ")-1,&ms)||!SchedWatchdogSetThresholdMs(ms))
                DebugChannelSend("{\"error\":\"threshold is 1..60000 ms\"}\n");
            else DebugSchedulerWatchdogStatus();
        }
        else DebugChannelSend("{\"error\":\"usage: sched watchdog on|off|reset|status|dump|threshold <ms>|hard <ms> [record|panic|reset]|hard off|record on|off|now|previous [tail]|test-stall <ms>\"}\n");
    }
    else if(StrStartsWith(cmd,"sched lock-stats ")){
        const char* a=cmd+sizeof("sched lock-stats ")-1;
        if(NetStrEq(a,"on"))SchedulerLockStatsControl(1,false);
        else if(NetStrEq(a,"off"))SchedulerLockStatsControl(0,false);
        else if(NetStrEq(a,"reset"))SchedulerLockStatsControl(-1,true);
        else if(!NetStrEq(a,"status")){DebugChannelSend("{\"error\":\"usage: sched lock-stats on|off|reset|status\"}\n");return;}
        DebugSchedulerLockStats();
    }
    else if(NetStrEq(cmd,"sched lock-mode ticket") || NetStrEq(cmd,"sched lock-mode unfair") || NetStrEq(cmd,"sched lock-mode status")){
        int mode=NetStrEq(cmd,"sched lock-mode ticket")?0:NetStrEq(cmd,"sched lock-mode unfair")?1:-1;
        const bool unfair=SchedulerLockUnfairMode(mode);BridgeReply r;
        r.text("{\"mode\":");r.text(unfair?"\"unfair\"":"\"ticket\"");r.text("}\n");r.send();
    }
    else if(NetStrEq(cmd,"sched kregion locked") || NetStrEq(cmd,"sched kregion lockfree") || NetStrEq(cmd,"sched kregion status")){
        int mode=NetStrEq(cmd,"sched kregion locked")?1:NetStrEq(cmd,"sched kregion lockfree")?0:-1;
        const bool locked=SchedulerKernelRegionLockedMode(mode);BridgeReply r;
        r.text("{\"mode\":");r.text(locked?"\"locked\"":"\"lockfree\"");r.text("}\n");r.send();
    }
#if defined(BROOK_HIGHRES_TRANSIENT)
    else if (StrStartsWith(cmd, "sched highres-deadline ")) {
        const char* mode = cmd + sizeof("sched highres-deadline ") - 1;
        const bool on = NetStrEq(mode, "on");
        const bool status = NetStrEq(mode, "status");
        if (!on && !status && !NetStrEq(mode, "off")) {
            DebugChannelSend("{\"error\":\"usage: sched highres-deadline on|off|status\"}\n");
            return;
        }
        const auto result = status ? HighresModeResult::Accepted : SchedulerRequestHighresMode(on);
        const auto snapshot = SchedulerHighresModeStatus();
        BridgeReply reply;
        reply.text("{\"request\":");
        reply.quoted(result == HighresModeResult::Accepted ? "accepted" :
                     result == HighresModeResult::Busy ? "busy" : "unavailable");
        reply.text(",\"state\":");
        reply.quoted(snapshot.clockFallback ? "clock-fallback" : snapshot.pending ? "pending" : "applied");
        reply.text(",\"requested\":");
        reply.quoted(snapshot.requested ? "on" : "off");
        reply.text(","); reply.field("epoch", snapshot.epoch);
        reply.text(","); reply.field("participants", snapshot.participants);
        reply.text(","); reply.field("periodic", snapshot.periodic);
        reply.text(","); reply.field("one_shot", snapshot.oneShot);
        reply.text(","); reply.field("pending", snapshot.pending);
        reply.text(","); reply.field("clock_fallback", snapshot.clockFallback);
        reply.text(",\"can_enable\":"); reply.text(snapshot.canEnable ? "true" : "false");
        reply.text(",\"can_disable\":"); reply.text(snapshot.canDisable ? "true" : "false");
        reply.text("}\n");
        reply.send();
    }
#endif
    else if (NetStrEq(cmd, "sched yield-native on") || NetStrEq(cmd, "sched yield-native off") ||
             NetStrEq(cmd, "sched yield-native status")) {
        const int mode = NetStrEq(cmd, "sched yield-native on") ? 1 :
                         NetStrEq(cmd, "sched yield-native off") ? 0 : -1;
        BridgeReply reply;
        reply.text("{\"yield_native\":");
        reply.text(SyscallNativeYieldMode(mode) ? "true" : "false");
        reply.text("}\n");
        reply.send();
    }
    else if(StrStartsWith(cmd,"sched yield-fast ") || StrStartsWith(cmd,"sched wake-idle ") ||
            NetStrEq(cmd,"sched yield-stats") || NetStrEq(cmd,"sched yield-stats reset")){
        // int30p A/B toggles (boot features sched-yield-fast / sched-wake-idle) and counters.
        const bool yield=StrStartsWith(cmd,"sched yield-fast ");
        if(yield || StrStartsWith(cmd,"sched wake-idle ")){
            const char* a=cmd+(yield?sizeof("sched yield-fast ")-1:sizeof("sched wake-idle ")-1);
            const int mode=NetStrEq(a,"on")?1:NetStrEq(a,"off")?0:NetStrEq(a,"status")?-1:-2;
            if(mode==-2){DebugChannelSend("{\"error\":\"usage: sched yield-fast|wake-idle on|off|status\"}\n");return;}
            if(yield)SchedulerYieldFastMode(mode);else SchedulerWakeIdleMode(mode);
        }
        static SchedulerYieldStats st;SchedulerYieldStatsRead(&st,NetStrEq(cmd,"sched yield-stats reset"));
        BridgeReply r;
        r.text("{\"yield_fast\":");r.text(SchedulerYieldFastMode(-1)?"true":"false");
        r.text(",\"wake_idle\":");r.text(SchedulerWakeIdleMode(-1)?"true":"false");
        r.text(",\"yield\":{");r.field("fast_empty",st.yield.fastEmpty);r.text(",");r.field("no_peer",st.yield.noPeer);
        r.text(",");r.field("kicked",st.yield.kicked);r.text(",");r.field("switched",st.yield.switched);
        r.text(",");r.field("legacy",st.yield.legacy);r.text("},\"wake\":{");
        r.field("prev_core",st.wake.prevCore);r.text(",");r.field("idle_core",st.wake.idleCore);
        r.text(",");r.field("prev_thread",st.wake.prevThread);r.text(",");r.field("any_idle",st.wake.anyIdle);
        r.text(",");r.field("none",st.wake.none);r.text(",");r.field("bsp_used",st.wake.avoided);
        r.text(",");r.field("in_flight",st.wake.inFlight);r.text(",");r.field("requeue_kicks",st.wake.requeueKicks);
        r.text("},");r.field("idle_mask",st.idleMask);r.text(",");r.field("kick_pending_mask",st.kickPendingMask);
        r.text(",");r.field("ready_hint",st.readyHint);r.text(",");r.field("cpus",st.cpus);r.text(",\"core\":[");
        for(uint32_t i=0;i<st.cpus;++i){if(i)r.text(",");r.number(st.core[i]);}
        r.text("]}\n");r.send();
    }
    else if(NetStrEq(cmd,"sched idle-skip on") || NetStrEq(cmd,"sched idle-skip off") || NetStrEq(cmd,"sched idle-skip status")){
        int mode=NetStrEq(cmd,"sched idle-skip on")?1:NetStrEq(cmd,"sched idle-skip off")?0:-1;
        const bool on=SchedulerIdleTickSkipMode(mode);BridgeReply r;
        r.text("{\"enabled\":");r.text(on?"true":"false");r.text("}\n");r.send();
    }
    else if (NetStrEq(cmd, "sched kvm status")) {
        KvmVirtualizationStatus status{}; KvmVirtualizationRead(SmpGetCpuCount(), &status);
        BridgeReply reply; reply.text("{\"kvm_present\":"); reply.text(status.present?"true":"false");
        reply.text(","); reply.field("feature_bits", status.features);
        reply.text(","); reply.field("hint_bits", status.hints);
        reply.text(",\"steal_time_advertised\":"); reply.text((status.features&(1u<<5))?"true":"false");
        reply.text(",\"pv_unhalt_advertised\":"); reply.text((status.features&(1u<<7))?"true":"false");
        reply.text(",\"pv_sched_yield_advertised\":"); reply.text((status.features&(1u<<13))?"true":"false");
        reply.text(","); reply.field("cpus", status.cpus);
        reply.text(","); reply.field("registered_steal_cpu_mask", status.registeredStealMask);
        reply.text(","); reply.field("preempted_hint_cpu_mask", status.preemptedHintMask);
        reply.text(","); reply.field("other_preempted_byte_bits_cpu_mask", status.otherHintMask);
        reply.text(",\"pv_lock_wait_implemented\":false,\"pv_sched_yield_implemented\":true,");
        reply.field("pv_sched_yield_issuer_mask",KvmSchedYieldIssuerMask());reply.text(",");
        reply.text("\"scope\":\"CPUID and per-vCPU hint bytes sampled independently, not a coherent running-state snapshot; zero does not prove running or host support; hints used only by explicit default-off ready-lock experiment\"}\n");
        reply.send();
    }
    else if(NetStrEq(cmd,"sched runtime history on") || NetStrEq(cmd,"sched runtime history off") ||
            NetStrEq(cmd,"sched runtime history reset") || NetStrEq(cmd,"sched runtime history status")) {
        const int mode=NetStrEq(cmd,"sched runtime history on")?1:NetStrEq(cmd,"sched runtime history off")?0:-1;
        if(!SchedulerRuntimeHistoryControl(mode,NetStrEq(cmd,"sched runtime history reset")))
            DebugChannelSend("{\"error\":\"runtime history control failed; no accounting reset\"}\n");
        else DebugRuntimeHistory(0,false);
    }
    else if(StrStartsWith(cmd,"sched runtime history cpu ")) {
        const char* a=cmd+sizeof("sched runtime history cpu ")-1;unsigned cpu=0;bool valid=*a!=0;
        for(;*a && valid;++a){
            if(*a<'0' || *a>'9' || cpu>(~unsigned(0)-unsigned(*a-'0'))/10)valid=false;
            else cpu=cpu*10+unsigned(*a-'0');
        }
        if(!valid)DebugChannelSend("{\"error\":\"invalid CPU index\"}\n");else DebugRuntimeHistory(cpu,true);
    }
    else if (NetStrEq(cmd, "sched runtime status")) {
        RuntimeStatus status{}; SchedulerRuntimeStatus(&status);
        const auto& d = status.diagnostics;
        BridgeReply reply;
        reply.text("{\"source\":\"");
        reply.text(status.stableClock ? "stable_kvm_pvclock" : "elapsed_ms_fallback");
        reply.text("\",\"includes_kernel_irq\":true,");
        reply.field("storage_bytes",status.storageBytes); reply.text(",");
        reply.field("steal_cpu_mask",status.stealCpuMask); reply.text(",");
        reply.field("samples",d.samples); reply.text(",");
        reply.field("charged_ns",d.chargedNs); reply.text(",");
        reply.field("observed_steal_ns",d.observedStealNs); reply.text(",");
        reply.field("idle_ns",d.idleNs); reply.text(",");
        reply.field("invalid_samples",d.invalidSamples); reply.text(",");
        reply.field("backwards_wall",d.backwardsWall); reply.text(",");
        reply.field("backwards_steal",d.backwardsSteal); reply.text(",");
        reply.field("max_wall_rewind_ns",d.maxWallRewindNs); reply.text(",");
        reply.field("max_steal_rewind_ns",d.maxStealRewindNs); reply.text(",");
        reply.field("backwards_cpu_mask",d.backwardsCpuMask); reply.text(",");
        reply.field("last_backwards_cpu",d.lastBackwardsCpu); reply.text(",");
        reply.field("last_backwards_pid",d.lastBackwardsPid); reply.text(",");
        reply.field("last_backwards_sample",d.lastBackwardsSample); reply.text(",");
        reply.field("last_previous_wall_ns",d.lastPreviousWallNs); reply.text(",");
        reply.field("last_wall_ns",d.lastWallNs); reply.text(",");
        reply.field("last_previous_steal_ns",d.lastPreviousStealNs); reply.text(",");
        reply.field("last_steal_ns",d.lastStealNs); reply.text(",");
        reply.field("clamped_service",d.clampedService); reply.text(",");
        reply.field("stale_identity",d.staleIdentity); reply.text(",");
        reply.field("saturated",d.saturated); reply.send();
        auto clamp=[&](const char* name,const RuntimeClampEvidence& e){
            BridgeReply r;r.text(",\"");r.text(name);r.text("\":{\"valid\":");r.text(d.clampedService?"true":"false");r.text(",");
            r.field("sample",e.sample);r.text(",");r.field("cpu",e.cpu);r.text(",");r.field("pid",e.pid);r.text(",");r.field("incarnation",e.incarnation);
            r.text(",");r.field("previous_wall_ns",e.previousWallNs);r.text(",");r.field("wall_ns",e.wallNs);
            r.text(",");r.field("previous_steal_ns",e.previousStealNs);r.text(",");r.field("steal_ns",e.stealNs);
            r.text(",");r.field("service_floor_ns",e.serviceFloorNs);r.text(",");r.field("deficit_ns",e.deficitNs);r.text("}");r.send();
        };
        clamp("first_clamp",d.firstClamp);clamp("max_clamp",d.maxClamp);
        const auto& debt=status.debt;
        BridgeReply r;r.text(",\"debt\":{");
        r.field("known_ns",debt.knownDebtNs);r.text(",");
        r.field("baseline_cpu_mask",debt.baselineCpuMask);r.text(",");
        r.field("max_cpu_ns",debt.maxCpuDebtNs);r.text(",");
        r.field("episodes",debt.episodes);r.text(",");
        r.field("catchups",debt.catchups);r.text(",");
        r.field("discarded_ns",debt.discardedDebtNs);r.text(",");
        r.field("invalidated_epochs",debt.invalidatedEpochs);r.text(",");
        r.field("owner_transitions",debt.ownerTransitions);r.text(",\"saturated\":");
        r.text(debt.saturated?"true":"false");r.text("}}\n");r.send();
    }
    else if(NetStrEq(cmd,"fault dump status") || NetStrEq(cmd,"fault dump verbose on") ||
            NetStrEq(cmd,"fault dump verbose off")) {
        if(NetStrEq(cmd,"fault dump verbose on"))FaultDumpSetVerbose(true);
        else if(NetStrEq(cmd,"fault dump verbose off"))FaultDumpSetVerbose(false);
        DebugFaultDump();
    }
    else if(NetStrEq(cmd,"tlb waits status") || NetStrEq(cmd,"tlb waits reset")) {
        if(NetStrEq(cmd,"tlb waits reset"))TlbWaitStatsReset();
        DebugTlbWaits();
    }
    else if(NetStrEq(cmd,"timer peers on") || NetStrEq(cmd,"timer peers off") ||
            NetStrEq(cmd,"timer peers reset") || NetStrEq(cmd,"timer peers status")) {
        if(NetStrEq(cmd,"timer peers on"))TimerIrqArrivalsEnable(true);
        else if(NetStrEq(cmd,"timer peers off"))TimerIrqArrivalsEnable(false);
        else if(NetStrEq(cmd,"timer peers reset"))TimerIrqArrivalsReset();
        DebugTimerIrqArrivals();
    }
    else if(NetStrEq(cmd,"timer timing on") || NetStrEq(cmd,"timer timing off") ||
            NetStrEq(cmd,"timer timing reset") || NetStrEq(cmd,"timer timing status")) {
        if(NetStrEq(cmd,"timer timing on"))TimerWakeTimingEnable(true);
        else if(NetStrEq(cmd,"timer timing off"))TimerWakeTimingEnable(false);
        else if(NetStrEq(cmd,"timer timing reset"))TimerWakeTimingReset();
        DebugTimerWakeTiming(TimerWakeTimingRead());
    }
    else if(StrStartsWith(cmd,"sched timing watch ")) {
        const char* a=cmd+sizeof("sched timing watch ")-1;uint32_t pid=0;bool valid=*a!=0;
        for(;*a && valid;++a){
            if(*a<'0' || *a>'9' || pid>(~uint32_t(0)-uint32_t(*a-'0'))/10)valid=false;
            else pid=pid*10+uint32_t(*a-'0');
        }
        if(!valid || !SchedulerReadyLatencyWatch(pid))DebugChannelSend("{\"error\":\"invalid live PID\"}\n");
        else DebugReadyLatency(ReadyLatencyAction::Status);
    }
    else if (NetStrEq(cmd, "sched timing on") || NetStrEq(cmd, "sched timing off") ||
             NetStrEq(cmd, "sched timing reset") || NetStrEq(cmd, "sched timing status")) {
        auto action = NetStrEq(cmd, "sched timing on") ? ReadyLatencyAction::On :
                      NetStrEq(cmd, "sched timing off") ? ReadyLatencyAction::Off :
                      NetStrEq(cmd, "sched timing reset") ? ReadyLatencyAction::Reset : ReadyLatencyAction::Status;
        DebugReadyLatency(action);
    }

    // -----------------------------------------------------------------------
    // mem heap — detailed heap block stats
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "mem heap") || NetStrEq(cmd, "heap")) {
        HeapStats s;
        HeapGetStats(&s);
        char buf[320];
        int p = 0;
        const char* h1 = "heap: size=";
        for (int i = 0; h1[i]; i++) buf[p++] = h1[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(s.heapSizeBytes / 1024));
        const char* h2 = " KB blocks=";
        for (int i = 0; h2[i]; i++) buf[p++] = h2[i];
        p += UintToStr(buf + p, s.totalBlocks);
        const char* h3 = " used=";
        for (int i = 0; h3[i]; i++) buf[p++] = h3[i];
        p += UintToStr(buf + p, s.usedBlocks);
        const char* h4 = " free=";
        for (int i = 0; h4[i]; i++) buf[p++] = h4[i];
        p += UintToStr(buf + p, s.freeBlocks);
        const char* h5 = "\n      used_bytes=";
        for (int i = 0; h5[i]; i++) buf[p++] = h5[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(s.usedBytes));
        const char* h6 = " free_bytes=";
        for (int i = 0; h6[i]; i++) buf[p++] = h6[i];
        p += UintToStr(buf + p, static_cast<uint32_t>(s.freeBytes));
        const char* h7 = " largest_free=";
        for (int i = 0; h7[i]; i++) buf[p++] = h7[i];
        p += UintToStr(buf + p, s.largestFreeBlock);
        const char* h8 = " poison=";
        for (int i = 0; h8[i]; i++) buf[p++] = h8[i];
        const char* pn = s.poisonEnabled ? "on" : "off";
        for (int i = 0; pn[i]; i++) buf[p++] = pn[i];
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // mem pids — per-PID page counts (PMM)
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "mem exec-cache")) {
        const auto stats=ExecPageCacheGetStats();
        BridgeReply r;r.text("{");r.field("entries",stats.entries);
        r.text(",");r.field("capacity",stats.capacity);
        r.text(",");r.field("hits",stats.hits);
        r.text(",");r.field("misses",stats.misses);
        r.text(",");r.field("admissions",stats.admissions);
        r.text(",");r.field("full",stats.full);
        r.text(",");r.field("collisions",stats.collisions);
        r.text(",");r.field("trimmed",stats.trimmed);
        r.text(",");r.field("full_trims",stats.fullTrims);
        r.text(",");r.field("step_trims",stats.stepTrims);
        r.text(",");r.field("slots_scanned",stats.slotsScanned);r.text("}\n");r.send();
    }
    else if (NetStrEq(cmd, "mem cleanup status")) {
        // Process-exit cleanup costs: exec page cache release trims (bounded
        // steps vs full sweeps, slots visited) and the PMM quarantine drainer
        // (all-CPU TLB barriers, frames per barrier, deferred small batches).
        const auto e=ExecPageCacheGetStats();
        const auto d=PmmReadDrainStats();
        const uint64_t now=ApicTickCount();
        BridgeReply r;r.text("{");r.field("tick_ms",now);
        r.text(",\"exec_cache\":{");r.field("entries",e.entries);
        r.text(",");r.field("full_trims",e.fullTrims);
        r.text(",");r.field("step_trims",e.stepTrims);
        r.text(",");r.field("slots_scanned",e.slotsScanned);
        r.text(",");r.field("trimmed",e.trimmed);
        r.text(",");r.field("step_slots",ExecPageCacheExitTrimSlots);
        r.text("},\"pmm_drain\":{");r.field("barriers",d.barriers);
        r.text(",");r.field("frames_released",d.framesReleased);
        r.text(",");r.field("virtual_batches",d.virtualBatches);
        r.text(",");r.field("deferred",d.deferred);
        r.text(",");r.field("max_batch",d.maxBatch);
        r.text(",");r.field("min_batch",PmmDrainMinBatch);
        r.text("},\"scope\":\"cumulative since boot; diff two reads over a known interval for rates (tick_ms is ms). barriers = all-CPU TLB flush barriers by pmm_drain; frames_released/barriers = pages per barrier; deferred = small batches left for the next nap\"}\n");
        r.send();
    }
    else if (NetStrEq(cmd, "mem vmalloc")) {
        const auto d=VmmArenaReadStatistics();
        BridgeReply r;r.text("{\"scope\":\"vmalloc virtual pages including guards; reserved includes pending retirement; not physical RAM\",");
        r.field("capacity_pages",VMALLOC_SIZE/4096);r.text(",");
        r.field("reserved_pages",d.reservedPages);r.text(",");
        r.field("retired_pages",d.retiredPages);r.text(",");
        r.field("peak_pages",d.peakPages);r.text(",");
        r.field("total_reserved_pages",d.totalReservedPages);r.text(",");
        r.field("total_reclaimed_pages",d.totalReclaimedPages);r.text(",");
        r.field("failed_reservations",d.failedReservations);r.text("}\n");r.send();
    }
    else if (NetStrEq(cmd, "mem drm")) {
        const auto d=DrmBackingDiagnosticsRead();
        BridgeReply r;r.text("{\"scope\":\"rolling cumulative DRM kernel backing mappings; not physical RAM or host VRAM\",");
        r.field("allocated_mappings",d.allocatedMappings);r.text(",");
        r.field("allocated_page_bytes",d.allocatedPageBytes);r.text(",");
        r.field("released_mappings",d.releasedMappings);r.text(",");
        r.field("released_page_bytes",d.releasedPageBytes);r.text(",");
        r.field("gem_close_backing_aliases",d.gemCloseBackingAliases);r.text(",");
        r.field("gem_close_backing_alias_page_bytes",d.gemCloseBackingAliasPageBytes);r.text(",");
        r.field("failed_allocations",d.failedAllocations);r.text(",");
        r.field("failed_requested_bytes",d.failedRequestedBytes);r.text(",");
        r.field("quarantined_resources",d.quarantinedResources);r.text(",");
        r.field("quarantined_page_bytes",d.quarantinedPageBytes);r.text(",");
        r.field("failed_retirements",d.failedRetirements);
        const auto* gpu=GpuAppGet();
        const GpuBlobStatistics blobs=gpu && gpu->BlobStatistics ? gpu->BlobStatistics() : GpuBlobStatistics{};
        r.text(",");r.field("host_blob_resources",blobs.resources);
        r.text(",");r.field("host_aperture_leases",blobs.apertureLeases);
        r.text(",");r.field("host_aperture_bytes",blobs.apertureBytes);
        r.text(",");r.field("host_blob_quarantined",blobs.quarantined);
        r.text("}\n");r.send();
    }
    else if (NetStrEq(cmd, "launcher status")) { DebugLauncherStatus(); }
    else if (NetStrEq(cmd, "taskbar layout")) { DebugTaskbarLayout(); }
    else if (NetStrEq(cmd, "mem breakdown")) { DebugMemoryBreakdown(); }
    else if (NetStrEq(cmd, "mem census")) { DebugMemoryCensus(); }
    else if (NetStrEq(cmd, "mem pids")) {
        PmmDumpPidStats();
        DebugChannelSend("mem pids: written to serial (see kernel log)\n");
    }

    // -----------------------------------------------------------------------
    // uptime — system uptime and wall clock
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "uptime")) {
        uint64_t ticks = ApicTickCount();
        uint32_t sec = static_cast<uint32_t>(ticks / 1000);
        uint32_t min = sec / 60;
        uint32_t hr  = min / 60;

        char buf[128];
        int p = 0;
        const char* h = "uptime: ";
        for (int i = 0; h[i]; i++) buf[p++] = h[i];
        p += UintToStr(buf + p, hr);
        buf[p++] = 'h';
        p += UintToStr(buf + p, min % 60);
        buf[p++] = 'm';
        p += UintToStr(buf + p, sec % 60);
        buf[p++] = 's';

        // Wall clock
        const char* wh = "  wall=";
        for (int i = 0; wh[i]; i++) buf[p++] = wh[i];
        char timeBuf[32];
        RtcFormatTaskbar(timeBuf, RtcNowLocal(), false);
        for (int i = 0; timeBuf[i]; i++) buf[p++] = timeBuf[i];
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // cpus — CPU count
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "cpus")) {
        uint32_t count = SmpGetCpuCount();
        char buf[64];
        int p = 0;
        const char* h = "cpus: ";
        for (int i = 0; h[i]; i++) buf[p++] = h[i];
        p += UintToStr(buf + p, count);
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // log status — show current log levels per category
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "log status") || NetStrEq(cmd, "log")) {
        static const char* const levelNames[] = {"ERROR", "WARN", "INFO", "DEBUG", "TRACE"};

        DebugChannelSend("Log levels:\n");
        for (int i = 0; i < static_cast<int>(LogCat::Count); i++) {
            LogCat cat = static_cast<LogCat>(i);
            LogLevel lvl = KLogGetLevel(cat);
            char buf[64];
            int p = 0;
            const char* pad = "  ";
            for (int j = 0; pad[j]; j++) buf[p++] = pad[j];
            const char* cn = LogCatName(cat);
            while (*cn) buf[p++] = *cn++;
            // Pad to 10 chars
            while (p < 12) buf[p++] = ' ';
            const char* eq = " = ";
            for (int j = 0; eq[j]; j++) buf[p++] = eq[j];
            const char* ln = levelNames[static_cast<int>(lvl)];
            while (*ln) buf[p++] = *ln++;
            buf[p++] = '\n';
            DebugReplySend( buf, static_cast<uint32_t>(p));
        }
        char buf[64];
        int p = 0;
        const char* rs = "Remote stream: ";
        for (int i = 0; rs[i]; i++) buf[p++] = rs[i];
        const char* onoff = KLogRemoteStreamEnabled() ? "ON" : "OFF";
        while (*onoff) buf[p++] = *onoff++;
        buf[p++] = '\n';
        DebugReplySend( buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // log level <cat> <level> — set log level for a category
    // log level all <level> — set for all categories
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "log level ")) {
        const char* args = cmd + 10; // skip "log level "

        if (StrStartsWith(args, "all ")) {
            const char* lvlStr = args + 4;
            LogLevel lvl;
            if (MatchLogLevel(lvlStr, &lvl)) {
                KLogSetGlobalLevel(lvl);
                DebugChannelSend("OK: all categories set\n");
            } else {
                DebugChannelSend("ERR: unknown level (error/warn/info/debug/trace)\n");
            }
        } else {
            // Find space separating cat from level
            const char* sp = args;
            while (*sp && *sp != ' ') sp++;
            if (*sp == ' ') {
                // Null-terminate category name temporarily by copying
                char catBuf[16];
                int ci = 0;
                const char* c = args;
                while (c < sp && ci < 15) catBuf[ci++] = *c++;
                catBuf[ci] = '\0';

                LogCat cat;
                LogLevel lvl;
                if (!MatchLogCat(catBuf, &cat)) {
                    DebugChannelSend("ERR: unknown category\n");
                } else if (!MatchLogLevel(sp + 1, &lvl)) {
                    DebugChannelSend("ERR: unknown level\n");
                } else {
                    KLogSetLevel(cat, lvl);
                    DebugChannelSend("OK\n");
                }
            } else {
                DebugChannelSend("Usage: log level <cat> <level>\n");
            }
        }
    }

    // -----------------------------------------------------------------------
    // log stream on|off — enable/disable remote log streaming
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "log stream ")) {
        const char* val = cmd + 11;
        if (NetStrEq(val, "on")) {
            KLogSetRemoteStream(true);
            DebugChannelSend("OK: log streaming enabled\n");
        } else if (NetStrEq(val, "off")) {
            KLogSetRemoteStream(false);
            DebugChannelSend("OK: log streaming disabled\n");
        } else {
            DebugChannelSend("Usage: log stream on|off\n");
        }
    }

    else if (StrStartsWith(cmd, "prof frame ")) {
        const char* args = cmd + sizeof("prof frame ") - 1;
        uint32_t pid = 0, duration = 0;
        const int pidLength = ParseUint(args, &pid);
        const char* time = args + pidLength;
        if (pidLength > 0 && *time == ' ') ++time;
        const int timeLength = ParseUint(time, &duration);
        const char* dir = time + timeLength;
        const bool hasDirectory = *dir == ' ';
        while (*dir == ' ') ++dir;
        auto snapshot = ProcessSnapshot{};
        int error = -22;
        if (pidLength > 0 && pidLength <= 6 && time > args + pidLength &&
            timeLength > 0 && timeLength <= 6 && (!*dir || hasDirectory) &&
            pid && pid < 0xffffu) {
            error = -3;
            if (SchedulerSnapshotProcess(static_cast<uint16_t>(pid), &snapshot) && !snapshot.kernelThread)
                error = ProfilerStartFrameTrace(duration, snapshot.tgid, snapshot.groupIncarnation,
                                                *dir ? dir : nullptr);
        }
        BridgeReply reply;
        reply.text("{\"started\":");reply.text(error ? "false" : "true");
        reply.text(",");reply.field("errno", error ? -error : 0);
        reply.text(",");reply.field("tgid", snapshot.tgid);
        reply.text(",");reply.field("group_incarnation", snapshot.groupIncarnation);
        reply.text("}\n");reply.send();
    }

    else if (StrStartsWith(cmd, "prof sample ")) {
        const char* p = cmd + sizeof("prof sample ") - 1;
        auto decimal = [&](uint64_t& value) {
            if (*p < '0' || *p > '9') return false;
            while (*p >= '0' && *p <= '9') {
                const uint64_t digit = *p++ - '0';
                if (value > (~uint64_t(0) - digit) / 10) return false;
                value = value * 10 + digit;
            }
            return true;
        };
        uint64_t tid = 0, incarnation = 0;
        const bool validTid = decimal(tid) && tid && tid < 0xffff;
        const bool validInc = !*p || (*p++ == ' ' && decimal(incarnation) && incarnation && !*p);
        if (!validTid || !validInc) {
            DebugChannelSend("{\"error\":\"usage: prof sample TID [INC]\"}\n");
            return;
        }
        auto* snapshot = static_cast<ProcessSnapshot*>(kmalloc(sizeof(ProcessSnapshot)));
        if (!snapshot) {
            DebugChannelSend("{\"errno\":12}\n");
            return;
        }
        const bool valid = SchedulerSnapshotProcess(static_cast<uint16_t>(tid), snapshot) &&
            (!incarnation || snapshot->incarnation == incarnation) &&
            snapshot->state != ProcessState::Terminated;
        if (valid) incarnation = snapshot->incarnation;
        kfree(snapshot);
        ProfilerThreadSample sample{};
        const int err = valid ? ProfilerPollThreadSample(static_cast<uint16_t>(tid), incarnation, sample) : -3;
        BridgeReply reply;
        reply.text("{"); reply.field("errno", -err);
        if (valid) {
            reply.text(","); reply.field("tid", tid);
            reply.text(","); reply.field("incarnation", incarnation);
        }
        if (!err) {
            reply.text(","); reply.field("tick_ms", sample.tick);
            reply.text(","); reply.field("cpu", sample.cpu);
            reply.text(sample.userMode ? ",\"mode\":\"user\"" : ",\"mode\":\"kernel\"");
            reply.text(",\"frames\":[");
            for (uint8_t i = 0; i < sample.depth; ++i) {
                if (i) reply.text(",");
                reply.text("\"0x"); reply.number(sample.frames[i], true); reply.text("\"");
            }
            reply.text("]");
        }
        reply.text("}\n"); reply.send();
    }

    // -----------------------------------------------------------------------
    // prof start [ms] — start profiler
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "prof start")) {
        const char* rest = cmd + 10;
        if (*rest && *rest != ' ') {
            DebugChannelSend("ERR: prof start [ms] [/absolute/dir]\n");
            return;
        }
        while (*rest == ' ') ++rest;
        uint32_t durationMs = 0;
        const char* dir = rest + ParseUint(rest, &durationMs);
        while (*dir == ' ') ++dir;
        const int error = ProfilerStart(durationMs, *dir ? dir : nullptr);
        if (error) {
            BridgeReply reply;
            reply.text("ERR: profiler start failed, ");
            reply.field("errno", -error);
            reply.text("\n");
            reply.send();
            return;
        }
        if (durationMs > 0) {
            char buf[64];
            int p = 0;
            const char* h = "OK: profiler started for ";
            for (int i = 0; h[i]; i++) buf[p++] = h[i];
            p += UintToStr(buf + p, durationMs);
            const char* t = " ms\n";
            for (int i = 0; t[i]; i++) buf[p++] = t[i];
            DebugReplySend( buf, static_cast<uint32_t>(p));
        } else {
            DebugChannelSend("OK: profiler started (indefinite)\n");
        }
    }

    // -----------------------------------------------------------------------
    // prof stop — stop profiler
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "prof stop")) {
        ProfilerStop();
        DebugChannelSend("OK: profiler stopped\n");
    }

    // -----------------------------------------------------------------------
    // prof status — profiler status
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "prof status")) {
        if (ProfilerIsRunning()) {
            DebugChannelSend("Profiler: RUNNING\n");
        } else if (const int error = ProfilerLastError()) {
            BridgeReply reply;
            reply.text("Profiler: IDLE (last capture output failed) ");
            reply.field("errno", -error);
            reply.text("\n");
            reply.send();
        } else {
            DebugChannelSend("Profiler: IDLE\n");
        }
    }

    // -----------------------------------------------------------------------
    // inject — synthetic input event injection for automated testing
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "inject ")) {
        const char* sub = cmd + 7;
#ifndef BROOK_HOST_TEST
        if (SessionLocked()) {
            DebugChannelSend("inject: desktop is locked\n");
            return;
        }
        if (AgentStatusBlocksRemoteInput() && !StrStartsWith(sub, "keyup ")) {
            uint8_t button = 0; bool down = false;
            const bool release = StrStartsWith(sub, "button ") && InjectParseButton(sub + 7, &button, &down) && !down;
            if (!release) {
                DebugChannelSend("inject: local seat owns input or agent is paused\n");
                return;
            }
        }
#endif

        // Lazy-init a virtual input device for injected events
        static InputDevice s_debugInput = {};
        static InputDeviceOps s_debugOps = { "debug_inject", nullptr };
        static bool s_debugRegistered = false;
        static uint8_t s_injectMods = 0; // tracked modifier state for inject
        static uint8_t s_injectButtons = 0; // held injected mouse buttons (bit 0 left, 1 right, 2 middle)
        if (!s_debugRegistered) {
            s_debugInput.ops = &s_debugOps;
            s_debugRegistered = InputRegisterSynthetic(&s_debugInput);
            if (!s_debugRegistered) {
                DebugChannelSend("inject: input device unavailable\n");
                return;
            }
        }

        // inject click X Y — move mouse and click at absolute coordinates
        if (StrStartsWith(sub, "click ")) {
            const char* args = sub + 6;
            uint32_t x = 0, y = 0;
            int consumed = ParseUint(args, &x);
            if (consumed > 0 && args[consumed] == ' ') {
                ParseUint(args + consumed + 1, &y);
            }
            MouseSetPosition(static_cast<int32_t>(x), static_cast<int32_t>(y));

            InputEvent ev = {};
            ev.type = InputEventType::MouseMove;
            InputDevicePush(&s_debugInput, ev);

            ev.type = InputEventType::MouseButtonDown;
            ev.scanCode = 0; // left button
            InputPushManagedPrimary(&s_debugInput,ev);
            InputWakeWaiters();

            // Schedule button-up after a short delay — push it immediately
            // (the compositor will process it on the next poll cycle).
            ev.type = InputEventType::MouseButtonUp;
            ev.scanCode = 0;
            InputPushManagedPrimary(&s_debugInput,ev);
            InputWakeWaiters();

            char resp[64];
            int p = 0;
            const char* h1 = "inject: click at ";
            for (int i = 0; h1[i]; i++) resp[p++] = h1[i];
            p += UintToStr(resp + p, x);
            resp[p++] = ',';
            p += UintToStr(resp + p, y);
            resp[p++] = '\n';
            DebugReplySend( resp, static_cast<uint32_t>(p));
        }

        // inject button B down|up — press or release mouse button B (0 left, 1 right,
        // 2 middle) at the current pointer position (games: right click, BG3 camera)
        else if (StrStartsWith(sub, "button ")) {
            uint8_t button = 0; bool down = false;
            if (!InjectParseButton(sub + 7, &button, &down)) { DebugChannelSend("inject: usage: inject button 0|1|2 down|up\n"); return; }
            if (down) s_injectButtons |= uint8_t(1u << button); else s_injectButtons &= uint8_t(~(1u << button));
            InputEvent ev = {};
            ev.type = down ? InputEventType::MouseButtonDown : InputEventType::MouseButtonUp;
            ev.scanCode = button;
            ev.modifiers = s_injectButtons;
            if (button==0) InputPushManagedPrimary(&s_debugInput,ev);
            else InputDevicePush(&s_debugInput,ev);
            InputWakeWaiters();
            DebugChannelSend(down ? "inject: button down\n" : "inject: button up\n");
        }

        // inject rel DX DY — relative pointer motion (signed), as a USB mouse reports it:
        // the cursor moves and pointer-locked clients (FPS mouse-look) see raw motion
        else if (StrStartsWith(sub, "rel ")) {
            int32_t dx = 0, dy = 0;
            if (!InjectParseRel(sub + 4, &dx, &dy)) { DebugChannelSend("inject: usage: inject rel DX DY (|d| <= 4096)\n"); return; }
            MouseMoveRelative(dx, dy);
            InputEvent ev = {};
            ev.type = InputEventType::MouseRelativeMove;
            ev.scanCode = s_injectButtons;
            ev.deltaX = dx; ev.deltaY = dy;
            InputDevicePush(&s_debugInput, ev);
            InputWakeWaiters();
            DebugChannelSend("inject: rel\n");
        }

        // inject move X Y — move mouse without clicking
        else if (StrStartsWith(sub, "move ")) {
            const char* args = sub + 5;
            uint32_t x = 0, y = 0;
            int consumed = ParseUint(args, &x);
            if (consumed > 0 && args[consumed] == ' ') {
                ParseUint(args + consumed + 1, &y);
            }
            MouseSetPosition(static_cast<int32_t>(x), static_cast<int32_t>(y));

            InputEvent ev = {};
            ev.type = InputEventType::MouseMove;
            InputDevicePush(&s_debugInput, ev);
            InputWakeWaiters();

            DebugChannelSend("inject: moved\n");
        }

        // inject keydown SC — press (no release) a key (for modifiers)
        // inject keyup SC — release a key
        else if (StrStartsWith(sub, "keydown ") || StrStartsWith(sub, "keyup ")) {
            bool isDown = sub[3] == 'd';
            const char* args = sub + (isDown ? 8 : 6);
            uint32_t sc = 0;
            ParseUint(args, &sc);

            // Update tracked modifier state (Ctrl=0x1D, LShift=0x2A, RShift=0x36, Alt=0x38)
            if (sc == 0x1D) { if (isDown) s_injectMods |= INPUT_MOD_CTRL; else s_injectMods &= ~INPUT_MOD_CTRL; }
            if (sc == 0x2A) { if (isDown) s_injectMods |= INPUT_MOD_LSHIFT; else s_injectMods &= ~INPUT_MOD_LSHIFT; }
            if (sc == 0x36) { if (isDown) s_injectMods |= INPUT_MOD_RSHIFT; else s_injectMods &= ~INPUT_MOD_RSHIFT; }
            if (sc == 0x38) { if (isDown) s_injectMods |= INPUT_MOD_ALT; else s_injectMods &= ~INPUT_MOD_ALT; }
            if (sc == SC_LSUPER || sc == SC_RSUPER) { if (isDown) s_injectMods |= INPUT_MOD_SUPER; else s_injectMods &= ~INPUT_MOD_SUPER; }

            InputEvent ev = {};
            ev.type = isDown ? InputEventType::KeyPress : InputEventType::KeyRelease;
            ev.scanCode = static_cast<uint8_t>(sc);
            ev.ascii = 0;
            ev.modifiers = s_injectMods;
            InputDevicePush(&s_debugInput, ev);
            InputWakeWaiters();

            char resp[64];
            int p = 0;
            const char* h1 = isDown ? "inject: keydown sc=" : "inject: keyup sc=";
            for (int i = 0; h1[i]; i++) resp[p++] = h1[i];
            p += UintToStr(resp + p, sc);
            resp[p++] = '\n';
            DebugReplySend( resp, static_cast<uint32_t>(p));
        }

        // inject key SCANCODE [ASCII] — press and release a key
        // e.g. "inject key 28" for Enter (scan code 0x1C = 28 decimal)
        else if (StrStartsWith(sub, "key ")) {
            const char* args = sub + 4;
            uint32_t sc = 0;
            int consumed = ParseUint(args, &sc);
            uint32_t ascii = 0;
            if (consumed > 0 && args[consumed] == ' ') {
                ParseUint(args + consumed + 1, &ascii);
            }

            InputEvent ev = {};
            ev.type = InputEventType::KeyPress;
            ev.scanCode = static_cast<uint8_t>(sc);
            ev.ascii = static_cast<char>(ascii);
            ev.modifiers = s_injectMods;
            InputDevicePush(&s_debugInput, ev);
            InputWakeWaiters();

            ev.type = InputEventType::KeyRelease;
            InputDevicePush(&s_debugInput, ev);
            InputWakeWaiters();

            char resp[64];
            int p = 0;
            const char* h1 = "inject: key sc=";
            for (int i = 0; h1[i]; i++) resp[p++] = h1[i];
            p += UintToStr(resp + p, sc);
            const char* h2 = " ascii=";
            for (int i = 0; h2[i]; i++) resp[p++] = h2[i];
            p += UintToStr(resp + p, ascii);
            resp[p++] = '\n';
            DebugReplySend( resp, static_cast<uint32_t>(p));
        }

        // inject type TEXT — type a string (ASCII only, auto-maps to scan codes)
        else if (StrStartsWith(sub, "type ")) {
            const char* text = sub + 5;
            // ASCII to scan code set 1 lookup (lowercase only)
            static const uint8_t asciiToScan[128] = {
                0,0,0,0,0,0,0,0, 0x0E,0x0F,0x1C,0,0,0x1C,0,0, // \b=0E \t=0F \n=1C \r=1C
                0,0,0,0,0,0,0,0, 0,0,0,0x01,0,0,0,0,           // Esc=01
                0x39,0x02,0x28,0x04,0x05,0x06,0x08,0x28,         // space=39 !=02 "=28 #=04 $=05 %=06 &=08 '=28
                0x0A,0x0B,0x09,0x0D,0x33,0x0C,0x34,0x35,         // (=0A )=0B *=09 +=0D ,=33 -=0C .=34 /=35
                0x0B,0x02,0x03,0x04,0x05,0x06,0x07,0x08,         // 0-7
                0x09,0x0A,0x27,0x27,0x33,0x0D,0x34,0x35,         // 8-9 :=27 ;=27 <=33 ==0D >=34 ?=35
                0x03,0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,         // @=03 A-G
                0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,         // H-O
                0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,         // P-W
                0x2D,0x15,0x2C,0x1A,0x2B,0x1B,0x07,0x0C,         // X-Z [=1A \=2B ]=1B ^=07 _=0C
                0x29,0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,         // `=29 a-g
                0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,         // h-o
                0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,         // p-w
                0x2D,0x15,0x2C,0x1A,0x2B,0x1B,0x29,0,            // x-z {=1A |=2B }=1B ~=29
            };
            bool needsShift[128] = {};
            // Characters that need shift
            for (const char* s = "!@#$%^&*()_+{}|:\"<>?~ABCDEFGHIJKLMNOPQRSTUVWXYZ"; *s; s++)
                needsShift[static_cast<uint8_t>(*s)] = true;

            for (int i = 0; text[i]; i++) {
#ifndef BROOK_HOST_TEST
                if (SessionLocked() || AgentStatusBlocksRemoteInput()) {
                    DebugChannelSend("inject: local seat owns input or agent is paused\n");
                    return;
                }
#endif
                uint8_t ch = static_cast<uint8_t>(text[i]);
                if (ch >= 128) continue;
                uint8_t sc = asciiToScan[ch];
                if (sc == 0 && ch != 0) continue; // unmapped

                if (needsShift[ch]) {
                    s_injectMods |= INPUT_MOD_LSHIFT;
                    InputEvent shift = {};
                    shift.type = InputEventType::KeyPress;
                    shift.scanCode = 0x2A; // left shift
                    shift.modifiers = s_injectMods;
                    InputDevicePush(&s_debugInput, shift);
                }

                InputEvent ev = {};
                ev.type = InputEventType::KeyPress;
                ev.scanCode = sc;
                ev.ascii = static_cast<char>(ch);
                ev.modifiers = s_injectMods;
                InputDevicePush(&s_debugInput, ev);

                ev.type = InputEventType::KeyRelease;
                InputDevicePush(&s_debugInput, ev);

                if (needsShift[ch]) {
                    s_injectMods &= ~INPUT_MOD_LSHIFT;
                    InputEvent shift = {};
                    shift.type = InputEventType::KeyRelease;
                    shift.scanCode = 0x2A;
                    shift.modifiers = s_injectMods;
                    InputDevicePush(&s_debugInput, shift);
                }
            }
            InputWakeWaiters();

            char resp[64];
            int p = 0;
            const char* h1 = "inject: typed ";
            for (int i = 0; h1[i]; i++) resp[p++] = h1[i];
            int tlen = 0;
            while (text[tlen]) tlen++;
            p += UintToStr(resp + p, static_cast<uint32_t>(tlen));
            const char* h2 = " chars\n";
            for (int i = 0; h2[i]; i++) resp[p++] = h2[i];
            DebugReplySend( resp, static_cast<uint32_t>(p));
        }

        // inject sleep MS — pause for MS milliseconds (for automation scripts)
        else if (StrStartsWith(sub, "sleep ")) {
            uint32_t ms = 0;
            ParseUint(sub + 6, &ms);
            if (ms > 10000) ms = 10000; // cap at 10 seconds

            Process* self = ProcessCurrent();
            if (self && ms > 0) {
                self->wakeupTick = ApicTickCount() + ms;
                SchedulerBlock(self);
            }
            DebugChannelSend("inject: sleep done\n");
        }

        // inject combo MODKEY+KEY — press modifier combo (e.g. "inject combo ctrl+a")
        else if (StrStartsWith(sub, "combo ")) {
            const char* args = sub + 6;
            // Parse modifier+key format
            uint8_t modSc = 0;
            uint8_t keySc = 0;
            uint8_t keyAscii = 0;
            uint8_t modBit = 0;

            if (StrStartsWith(args, "ctrl+")) {
                modSc = 0x1D; modBit = INPUT_MOD_CTRL; args += 5;
            } else if (StrStartsWith(args, "alt+")) {
                modSc = 0x38; modBit = INPUT_MOD_ALT; args += 4;
            } else if (StrStartsWith(args, "shift+")) {
                modSc = 0x2A; modBit = INPUT_MOD_LSHIFT; args += 6;
            }

            if (modSc && args[0] && !args[1]) {
                // Single ASCII char — look up scan code
                uint8_t ch = static_cast<uint8_t>(args[0]);
                // Simple a-z mapping
                static const uint8_t letterScan[26] = {
                    0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,
                    0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,
                    0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,
                    0x15,0x2C
                };
                if (ch >= 'a' && ch <= 'z') {
                    keySc = letterScan[ch - 'a'];
                    keyAscii = ch;
                } else if (ch >= 'A' && ch <= 'Z') {
                    keySc = letterScan[ch - 'A'];
                    keyAscii = static_cast<uint8_t>(ch - 'A' + 'a');
                }
            }

            if (modSc && keySc) {
                // Press modifier
                s_injectMods |= modBit;
                InputEvent ev = {};
                ev.type = InputEventType::KeyPress;
                ev.scanCode = modSc;
                ev.modifiers = s_injectMods;
                InputDevicePush(&s_debugInput, ev);

                // Press+release key
                ev.scanCode = keySc;
                ev.ascii = static_cast<char>(keyAscii);
                InputDevicePush(&s_debugInput, ev);
                ev.type = InputEventType::KeyRelease;
                InputDevicePush(&s_debugInput, ev);

                // Release modifier
                s_injectMods &= ~modBit;
                ev.scanCode = modSc;
                ev.ascii = 0;
                ev.modifiers = s_injectMods;
                InputDevicePush(&s_debugInput, ev);
                InputWakeWaiters();

                char resp[64];
                int p = 0;
                const char* h1 = "inject: combo done\n";
                for (int j = 0; h1[j]; j++) resp[p++] = h1[j];
                DebugReplySend( resp, static_cast<uint32_t>(p));
            } else {
                DebugChannelSend("inject combo: usage: inject combo ctrl+a\n");
            }
        }

        else {
            DebugChannelSend("inject commands: click X Y, move X Y, key SC [ASCII], keydown SC, keyup SC, type TEXT, sleep MS, combo MOD+KEY\n");
        }
    }

    // -----------------------------------------------------------------------
    // wm — window manager query commands
    // -----------------------------------------------------------------------
    else if (NetStrEq(cmd, "wm") || NetStrEq(cmd, "wm list")) {
        char buf[256];
        uint32_t count = WmWindowCount();
        for (uint32_t i = 0; i < WM_MAX_WINDOWS; i++) {
            Window* w = WmGetWindow(static_cast<int>(i));
            if (!w || !w->proc) continue;

            int p = 0;
            const char* h = "  wm[";
            for (int j = 0; h[j]; j++) buf[p++] = h[j];
            p += UintToStr(buf + p, i);
            const char* h2 = "] pid=";
            for (int j = 0; h2[j]; j++) buf[p++] = h2[j];
            p += UintToStr(buf + p, w->proc->pid);
            const char* h3 = " \"";
            for (int j = 0; h3[j]; j++) buf[p++] = h3[j];
            for (int j = 0; w->title[j] && p < 200; j++) buf[p++] = w->title[j];
            const char* h4 = "\" pos=";
            for (int j = 0; h4[j]; j++) buf[p++] = h4[j];
            p += IntToStr(buf + p, w->x);
            buf[p++] = ',';
            p += IntToStr(buf + p, w->y);
            const char* h5 = " size=";
            for (int j = 0; h5[j]; j++) buf[p++] = h5[j];
            p += UintToStr(buf + p, w->clientW);
            buf[p++] = 'x';
            p += UintToStr(buf + p, w->clientH);
            if (w->focused) {
                const char* f = " [focused]";
                for (int j = 0; f[j]; j++) buf[p++] = f[j];
            }
            if (w->minimized) {
                const char* f = " [min]";
                for (int j = 0; f[j]; j++) buf[p++] = f[j];
            }
            if (w->noChrome) {
                const char* f = w->captionOverlay ? " [csd+captions]" : " [csd]";
                for (int j = 0; f[j]; j++) buf[p++] = f[j];
            }
            buf[p++] = '\n';
            DebugReplySend( buf, static_cast<uint32_t>(p));
        }
        if (count == 0) {
            DebugChannelSend("wm: no windows\n");
        }
    }

    else if (StrStartsWith(cmd, "wm focus ")) {
        uint32_t idx = 0;
        ParseUint(cmd + 9, &idx);
        Window* w = WmGetWindow(static_cast<int>(idx));
        if (w && w->proc) {
            WmSetFocus(static_cast<int>(idx));
            DebugChannelSend("wm: focused\n");
        } else {
            DebugChannelSend("wm: invalid window index\n");
        }
    }

    // -----------------------------------------------------------------------
    // wm dock — drive the side dock without a keyboard (bridge testing)
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "wm dock")) {
        const char* arg = cmd + 7;
        while (*arg == ' ') arg++;
        uint32_t n = 0;
        bool ok = true;
        if (NetStrEq(arg, "toggle")) WmDockToggle();
        else if (NetStrEq(arg, "focused")) WmDockFocusedWindow();
        else if (NetStrEq(arg, "dismiss")) ok = WmDockDismiss();
        else if (NetStrEq(arg, "pin on")) WmDockSetPinned(true);
        else if (NetStrEq(arg, "pin off")) WmDockSetPinned(false);
        else if (StrStartsWith(arg, "select ")) { ParseUint(arg + 7, &n); ok = WmDockSelect(static_cast<int>(n)); }
        else if (StrStartsWith(arg, "return ")) { ParseUint(arg + 7, &n); ok = WmDockReturnWindow(static_cast<int>(n)); }
        else if (StrStartsWith(arg, "window ")) { ParseUint(arg + 7, &n); ok = WmDockWindow(static_cast<int>(n)); }
        else if (NetStrEq(arg, "side left")) WmDockSetRight(false);
        else if (NetStrEq(arg, "side right")) WmDockSetRight(true);
        else if (StrStartsWith(arg, "width ")) { ParseUint(arg + 6, &n); WmDockSetWidth(static_cast<int>(n)); }
        else if (*arg && !NetStrEq(arg, "status")) ok = false;
        CompositorMarkDirty();
        char buf[160];
        int p = 0;
        const char* head = ok ? "dock: ok entries=" : "dock: failed entries=";
        for (int j = 0; head[j]; j++) buf[p++] = head[j];
        p += UintToStr(buf + p, WmDockEntryCount());
        const char* o = WmDockOpen() ? " open" : " closed";
        for (int j = 0; o[j]; j++) buf[p++] = o[j];
        const char* pin = WmDockPinned() ? " pinned" : " unpinned";
        for (int j = 0; pin[j]; j++) buf[p++] = pin[j];
        const char* side = WmDockRight() ? " right width=" : " left width=";
        for (int j = 0; side[j]; j++) buf[p++] = side[j];
        p += UintToStr(buf + p, static_cast<uint32_t>(WmDockWidth()));
        for (uint32_t e = 0; e < WmDockEntryCount() && p < 140; e++) {
            buf[p++] = ' '; buf[p++] = 'w';
            p += IntToStr(buf + p, WmDockEntryWindow(e));
        }
        buf[p++] = '\n';
        DebugReplySend(buf, static_cast<uint32_t>(p));
    }

    // -----------------------------------------------------------------------
    // exec <path> — execute a shell script by path
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "exec ")) {
        const char* path = cmd + 5;
        while (*path == ' ') path++;
        if (*path) {
            char resp[256];
            int p = 0;
            const char* h = "exec: running '";
            for (int i = 0; h[i]; i++) resp[p++] = h[i];
            for (int i = 0; path[i] && p < 240; i++) resp[p++] = path[i];
            resp[p++] = '\''; resp[p++] = '\n'; resp[p] = '\0';
            DebugChannelSend(resp);
            ShellExecScript(path);
        } else {
            DebugChannelSend("Usage: exec <script-path>\n");
        }
    }
    // -----------------------------------------------------------------------
    // strace — per-process syscall tracing
    // -----------------------------------------------------------------------
    else if (StrStartsWith(cmd, "strace ")) {
        const char* arg = cmd + 7;
        while (*arg == ' ') arg++;

        // "strace off <pid|all>" — disable
        bool enable = true;
        if (StrStartsWith(arg, "off ")) {
            enable = false;
            arg += 4;
            while (*arg == ' ') arg++;
        }

        // Parse target (all, pid, or name) — stop at space
        char target[64];
        int ti2 = 0;
        const char* ap = arg;
        while (*ap && *ap != ' ' && ti2 < 63) target[ti2++] = *ap++;
        target[ti2] = '\0';
        while (*ap == ' ') ap++;

        // Parse optional filter: net, file, mem, proc, sig, io, other
        uint32_t filter = 0;
        while (*ap) {
            if (StrStartsWith(ap, "net"))  { filter |= 1; ap += 3; }
            else if (StrStartsWith(ap, "file")) { filter |= 2; ap += 4; }
            else if (StrStartsWith(ap, "mem"))  { filter |= 4; ap += 3; }
            else if (StrStartsWith(ap, "proc")) { filter |= 8; ap += 4; }
            else if (StrStartsWith(ap, "sig"))  { filter |= 16; ap += 3; }
            else if (StrStartsWith(ap, "io"))   { filter |= 32; ap += 2; }
            else if (StrStartsWith(ap, "other")) { filter |= 64; ap += 5; }
            else if (StrStartsWith(ap, "klog")) { filter |= 128; ap += 4; } // to the kernel log ring, 200 lines/s
            else break;
            while (*ap == ' ' || *ap == ',') ap++;
        }

        char resp[128];
        int p = 0;

        if (NetStrEq(target, "all")) {
            StraceEnableAll(enable, filter);
            const char* h = enable ? "strace: enabled for all processes"
                                   : "strace: disabled for all processes";
            for (int i = 0; h[i]; i++) resp[p++] = h[i];
            if (filter) {
                const char* fh = " (filtered)";
                for (int i = 0; fh[i]; i++) resp[p++] = fh[i];
            }
            resp[p++] = '\n';
        } else {
            // Try as PID first
            uint32_t pid = 0;
            const char* s = target;
            while (*s >= '0' && *s <= '9') pid = pid * 10 + (*s++ - '0');

            if (*s == '\0' && pid > 0) {
                if (StraceEnablePid(pid, enable, filter)) {
                    const char* h = enable ? "strace: enabled pid " : "strace: disabled pid ";
                    for (int i = 0; h[i]; i++) resp[p++] = h[i];
                    char tmp[11]; int txi = 10; tmp[txi] = 0;
                    uint32_t v = pid;
                    if (v == 0) tmp[--txi] = '0';
                    else while (v > 0) { tmp[--txi] = '0' + (v % 10); v /= 10; }
                    for (const char* t = &tmp[txi]; *t; t++) resp[p++] = *t;
                    resp[p++] = '\n';
                } else {
                    const char* h = "strace: pid not found\n";
                    for (int i = 0; h[i]; i++) resp[p++] = h[i];
                }
            } else {
                int count = StraceEnableName(target, enable, filter);
                const char* h = enable ? "strace: enabled for " : "strace: disabled for ";
                for (int i = 0; h[i]; i++) resp[p++] = h[i];
                char tmp[11]; int txi = 10; tmp[txi] = 0;
                uint32_t v = static_cast<uint32_t>(count);
                if (v == 0) tmp[--txi] = '0';
                else while (v > 0) { tmp[--txi] = '0' + (v % 10); v /= 10; }
                for (const char* t = &tmp[txi]; *t; t++) resp[p++] = *t;
                const char* h2 = " process(es)\n";
                for (int i = 0; h2[i]; i++) resp[p++] = h2[i];
            }
        }
        resp[p] = '\0';
        DebugChannelSend(resp);
    }

    // -----------------------------------------------------------------------
    // Unknown command
    // -----------------------------------------------------------------------
    else {
        DebugChannelSend("Unknown command. Type 'help' for list.\n");
    }
}

} // namespace brook
