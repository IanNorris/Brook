#include "flight_recorder_runtime.h"
#include "kernel_constinit.h"
#include "apic.h"
// profiler.cpp — Sampling profiler implementation
//
// See profiler.h for overview.  The hot path (ProfilerSample) runs in ISR
// context on every CPU and must be lock-free and SSE-free.
//
// Design: per-CPU ring buffers accumulate events during profiling.
// When profiling stops, the drain thread dumps ALL events to the serial
// port in a parseable text format:
//   PROF_BEGIN <cpuCount> <startTick>
//   P  <tick> <pid_hex> <cpu> <flags> <rip_hex>   (sample)
//   CS <tick> <cpu> <old_pid_hex> <new_pid_hex>   (context switch)
//   ...
//   PROF_END <totalRecords> <dropped>
// A host-side script (profiler_to_speedscope.py) extracts these lines from
// the serial log and converts to Speedscope JSON.

#include "profiler.h"
#include "profiler_write_all.h"
#include "profiler_output_dir.h"
#include "profiler_drain_stats.h"
#include "profiler_stack_walk.h"
#include "gdt.h"
#include "memory/virtual_memory.h"

#include "process.h"
#include "scheduler.h"
#include "smp.h"
#include "serial.h"
#include "vfs_path.h"
#include "kprintf.h"
#include "rtc.h"
#include "memory/heap.h"
#include "native_tsc_observe.h"
#include "tsc_clock.h"
#include "kvmclock.h"
#include "writable_desktop.h"

extern "C" uint8_t __text_start[], __text_end[];

// LAPIC tick counter (defined in apic.cpp).

namespace brook {

// Both callers run with IRQs disabled, on storage owned by the outgoing task
// or permanent per-CPU stacks. Never infer readable stack memory from code VA.
static uint8_t CaptureCallers(uint32_t cpu, uint64_t rbp, uint64_t base,
                              uint64_t end, uint64_t* output, uint8_t capacity,
                              bool skipFirstReturn)
{
    ProfilerStackBounds bounds{base, end};
    if (!bounds.ContainsFrame(rbp)) {
        if (GdtProfilerStackBounds(cpu, rbp, base, end)) {
            bounds = {base, end};
        } else if (SmpBootstrapStackBounds(cpu, base, end)) {
            bounds = {base, end};
        } else {
            return 0;
        }
    }
    return ProfilerWalkFrames(rbp, bounds, output, capacity, skipFirstReturn,
        [](uint64_t address, uint64_t& next, uint64_t& pc) {
            const auto* frame = reinterpret_cast<const uint64_t*>(address);
            next = frame[0];
            pc = frame[1];
        }, [](uint64_t pc) {
            return ProfilerReturnAddress(pc,
                reinterpret_cast<uint64_t>(__text_start),
                reinterpret_cast<uint64_t>(__text_end),
                MODULE_BASE, MODULE_BASE + MODULE_SIZE);
        });
}

// ---------------------------------------------------------------------------
// Event record — either a sample (P) or context-switch (CS)
// ---------------------------------------------------------------------------

static constexpr uint32_t MAX_STACK_DEPTH = 8;

struct ProfileSample {
    ProfileEventType type;
    uint32_t tick;                     // relative to profiler start
    uint16_t pid;
    uint8_t  cpu;
    uint8_t  flags;                    // bit 0: ring (0=kernel, 1=user)
    uint64_t rip[MAX_STACK_DEPTH];     // [0] = leaf, [1..] = callers via RBP chain
    uint8_t  depth;                    // number of valid frames
    // Used only for ContextSwitch events:
    uint16_t newPid;
    uint64_t timestamp;
};
static_assert(sizeof(ProfileSample) == 96);

// ---------------------------------------------------------------------------
// Per-CPU lock-free ring buffer (single-producer ISR, single-consumer thread)
// ---------------------------------------------------------------------------
// Writers drop an event if the consumer has not freed enough space. The
// ordinary file capture drains every 250 ms; the short frame trace keeps its
// separate deferred-drain behavior so profile I/O is outside the trace.
static constexpr uint32_t kSamplePeriodMs = 1;
static constexpr uint32_t kProfileDrainMs = 250;
static constexpr uint32_t kProfileSyncMs = 5000;

static constexpr uint32_t kSamplesPerCpu = 4096;
static constexpr uint32_t kFrameEventsPerCpu = 65536;

struct PerCpuBuffer {
    ProfileSample* samples;
    uint32_t          capacity;
    uint32_t          writeIdx;   // producer publishes with release ordering
    uint32_t          readIdx;    // consumer publishes with release ordering
    ProfilerRingStats stats;        // producer-owned until the final drain
};

// Cover the 12-thread RTX desktop. Cap the trace allocation and report the
// actual captured CPU count in PROF_BEGIN.
static constexpr uint32_t MAX_PROFILER_CPUS = 16;
static uint32_t ProfileCpuCount()
{
    const auto count = SmpGetCpuCount();
    return count < MAX_PROFILER_CPUS ? count : MAX_PROFILER_CPUS;
}
static ProfileSample g_sampleEvents[MAX_PROFILER_CPUS][kSamplesPerCpu];
BROOK_CONSTINIT static PerCpuBuffer g_cpuBuf[MAX_PROFILER_CPUS]{};
BROOK_CONSTINIT static PerCpuBuffer g_frameBuf[MAX_PROFILER_CPUS]{};

static void ReleaseFrameBuffers()
{
    for (auto& buf : g_frameBuf) {
        if (buf.samples) kfree(buf.samples);
        buf = {};
    }
}

static bool PrepareFrameBuffers()
{
    for (uint32_t cpu = 0; cpu < ProfileCpuCount(); ++cpu) {
        auto& buf = g_frameBuf[cpu];
        buf.samples = static_cast<ProfileSample*>(kmalloc(kFrameEventsPerCpu * sizeof(ProfileSample)));
        if (!buf.samples) {
            ReleaseFrameBuffers();
            return false;
        }
        buf.capacity = kFrameEventsPerCpu;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Global profiler state
// ---------------------------------------------------------------------------

static volatile bool     g_profilerEnabled  = false;
static volatile uint64_t g_profilerStartTick = 0;
static volatile uint64_t g_profilerEndTick   = 0;  // 0 = no auto-stop
static volatile bool     g_profilerFlushReq  = false;
static volatile bool     g_profilerFlushing  = false; // true while drain/close in progress
static volatile int      g_profilerLastError = 0;
static Process*          g_profilerThread    = nullptr;
static bool              g_profilerStartClaim = false;
// Odd tickets admit writes. A stop claims the exact active capture by
// advancing its ticket to even before handing work back to the drain thread.
static uint64_t g_profileTicket;
struct alignas(64) ProfileWriters { uint32_t count; };
static ProfileWriters g_profileWriters[MAX_PROFILER_CPUS];

static uint64_t ActiveProfileTicket()
{
    const auto ticket = __atomic_load_n(&g_profileTicket, __ATOMIC_SEQ_CST);
    return (ticket & 1) && __atomic_load_n(&g_profilerEnabled, __ATOMIC_ACQUIRE) ? ticket : 0;
}

static bool DisableProfile(uint64_t ticket)
{
    if (!ticket || !__atomic_compare_exchange_n(&g_profileTicket, &ticket, ticket + 1,
                                                 false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        return false;
    // The worker owes a final drain before a new start may reuse the rings.
    __atomic_store_n(&g_profilerFlushReq, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_profilerEnabled, false, __ATOMIC_RELEASE);
    return true;
}

static void QuiesceProfileWriters()
{
    for (const auto& cpu : g_profileWriters) {
        while (__atomic_load_n(&cpu.count, __ATOMIC_SEQ_CST))
            __asm__ volatile("pause" ::: "memory");
    }
}

// Serialize capture admission across the debug command and the user profiler
// syscall. The worker owns output until its final flush state is cleared.
struct ProfileStartClaim {
    bool acquired = !__atomic_exchange_n(&g_profilerStartClaim, true, __ATOMIC_ACQUIRE);
    ~ProfileStartClaim() {
        if (acquired) __atomic_store_n(&g_profilerStartClaim, false, __ATOMIC_RELEASE);
    }
};

static uint16_t g_traceTgid;
static uint64_t g_traceIncarnation;

static uint16_t TraceTgid()
{
    return __atomic_load_n(&g_traceTgid, __ATOMIC_RELAXED);
}
static uint64_t g_traceStart;
static uint32_t g_traceClockKhz;
static bool g_tracePvclock;
static uint64_t TraceTime(uint64_t observedTsc = 0)
{
    if (g_tracePvclock) {
        uint64_t value = 0;
        return KvmClockReadStableNs(&value) ? value : 0;
    }
    if (observedTsc) return observedTsc;
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (uint64_t{hi} << 32) | lo;
}

static bool TraceName(const char* name, const char* expected)
{
    for (; *expected; ++expected, ++name)
        if (*name != *expected) return false;
    return !*name;
}

static bool TraceWatchesClient(const Process* process)
{
    if (!process || process->tgid != TraceTgid()) return false;
    const uint64_t incarnation = process->pid == process->tgid
        ? process->incarnation : process->leaderIncarnation;
    return incarnation == __atomic_load_n(&g_traceIncarnation, __ATOMIC_RELAXED);
}

static bool TraceWatches(const Process* process)
{
    return process && (TraceWatchesClient(process) ||
        TraceName(process->name, "compositor") ||
        TraceName(process->name, "gpu-submit") ||
        TraceName(process->name, "INTLWL.ELF") ||
        TraceName(process->name, "VKRENDER.ELF") ||
        TraceName(process->name, "VKSUP.ELF"));
}

// Pin the CPU while reserving its writer count and publishing an event.
// A writer delayed before pinning must recheck its ticket before touching
// the ring. The final drain waits for the writers admitted by the old ticket.
struct CaptureWriter {
    uint64_t flags = 0;
    uint64_t ticket = 0;
    uint32_t cpu = MAX_PROFILER_CPUS;
    bool pinned = false;
    bool enabled = false;
    bool trace = false;
    explicit CaptureWriter(bool traceOnly = true)
    {
        ticket = ActiveProfileTicket();
        if (!ticket || (traceOnly && !TraceTgid())) return;
        __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        pinned = true;
        cpu = SmpCurrentCpuIndex();
        if (cpu >= MAX_PROFILER_CPUS) return;
        __atomic_add_fetch(&g_profileWriters[cpu].count, 1, __ATOMIC_SEQ_CST);
        trace = TraceTgid() != 0;
        enabled = ActiveProfileTicket() == ticket && (!traceOnly || trace);
    }
    ~CaptureWriter()
    {
        if (!pinned) return;
        if (cpu < MAX_PROFILER_CPUS)
            __atomic_sub_fetch(&g_profileWriters[cpu].count, 1, __ATOMIC_SEQ_CST);
        if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    }
};

static void TracePoint(unsigned kind, uint16_t pid, uint16_t peer,
                       uint64_t id, uint64_t value, uint64_t timestamp)
{
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_PROFILER_CPUS) return;
    auto& buf = g_frameBuf[cpu];
    const uint32_t wi = buf.writeIdx;
    const uint32_t next = (wi + 1) & (buf.capacity - 1);
    const uint32_t read = __atomic_load_n(&buf.readIdx, __ATOMIC_ACQUIRE);
    if (next == read) {
        buf.stats.DropFull(ProfileEventType::TracePoint);
        return;
    }
    const uint64_t recorded = TraceTime(timestamp);
    if (!recorded) {
        buf.stats.DropClock(ProfileEventType::TracePoint);
        return;
    }
    auto& row = buf.samples[wi];
    row.type = ProfileEventType::TracePoint;
    row.cpu = static_cast<uint8_t>(cpu);
    row.flags = static_cast<uint8_t>(kind);
    row.pid = pid;
    row.newPid = peer;
    row.timestamp = recorded;
    row.rip[0] = id;
    row.rip[1] = value;
    buf.stats.Published(ProfilerPublishedOccupancy(next, read, buf.capacity));
    __atomic_store_n(&buf.writeIdx, next, __ATOMIC_RELEASE);
}

void ProfilerTraceReady(const Process* process)
{
    CaptureWriter writer;
    if (writer.enabled && TraceWatches(process)) {
        const auto* waker = ProcessCurrent();
        TracePoint(1, process->pid, waker ? waker->pid : 0, process->incarnation, 0, 0);
    }
}

void ProfilerTraceMutex(const Process* waiter, const Process* holder,
                        const void* mutex, bool granted)
{
    CaptureWriter writer;
    if (writer.enabled && TraceWatches(waiter))
        TracePoint(granted ? 3 : 2, waiter->pid, holder ? holder->pid : 0,
                   reinterpret_cast<uint64_t>(mutex), waiter->incarnation, 0);
}

bool ProfilerFrameTraceActive()
{
    return __atomic_load_n(&g_profilerEnabled, __ATOMIC_ACQUIRE) && TraceTgid();
}

bool ProfilerFrameTraceWatchesClient()
{
    return ProfilerFrameTraceActive() && TraceWatchesClient(ProcessCurrent());
}

void ProfilerTraceClientWait(const Process* task, FrameWaitStage stage,
                             uint64_t id, uint64_t value)
{
    CaptureWriter writer;
    if (writer.enabled && TraceWatchesClient(task)) {
        const auto* current = ProcessCurrent();
        TracePoint(stage, task->pid, current ? current->pid : 0, id, value, 0);
    }
}

void ProfilerTraceCurrentWait(FrameWaitStage stage, uint64_t id, uint64_t value)
{
    if (ProfilerFrameTraceActive()) ProfilerTraceClientWait(ProcessCurrent(), stage, id, value);
}

void ProfilerTraceFencePublished(uint64_t id, uint32_t state)
{
    CaptureWriter writer;
    if (writer.enabled) {
        const auto* current = ProcessCurrent();
        TracePoint(FrameFencePublished, current ? current->pid : 0, 0, id, state, 0);
    }
}

void ProfilerTraceGpu(uint16_t origin, unsigned stage, uint64_t id,
                      uint64_t value, uint64_t timestamp)
{
    CaptureWriter writer;
    if (writer.enabled && origin) {
        const auto* current = ProcessCurrent();
        TracePoint(16 + stage, origin, current ? current->pid : 0, id, value, timestamp);
    }
}

// ---------------------------------------------------------------------------
// ISR hot path — called from LAPIC timer handler on every CPU
// ---------------------------------------------------------------------------

// A single opt-in sample. Readers reserve control independently of the ISR.
// Armed -> Writing is the ISR's sole ownership transfer. While Writing, the
// command cannot replace the target or read the payload. No remote stack is
// read and a writer never waits for a reader.
enum ThreadSamplePhase : uint8_t { Idle, Armed, Writing, Ready, Expired };
static uint8_t g_threadSamplePhase = ThreadSamplePhase::Idle;
static bool g_threadSampleControl;
static uint16_t g_threadSampleTid;
static uint64_t g_threadSampleIncarnation;
static uint64_t g_threadSampleDeadline;
static constexpr uint64_t ThreadSampleTimeoutMs = 250;
static ProfilerThreadSample g_threadSample;

static bool ThreadSampleMatches(const Process* task)
{
    return task &&
        task->pid == __atomic_load_n(&g_threadSampleTid, __ATOMIC_RELAXED) &&
        task->incarnation == __atomic_load_n(&g_threadSampleIncarnation, __ATOMIC_RELAXED);
}

static void SampleWatchedThread(uint64_t rip, uint64_t cs, uint64_t rbp)
{
    if (__atomic_load_n(&g_threadSamplePhase, __ATOMIC_ACQUIRE) != ThreadSamplePhase::Armed)
        return;
    const auto* task = ProcessCurrent();
    if (!ThreadSampleMatches(task)) return;
    uint8_t expected = ThreadSamplePhase::Armed;
    if (!__atomic_compare_exchange_n(&g_threadSamplePhase, &expected, ThreadSamplePhase::Writing,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    // Rearming can race the preliminary match. Verify the stable target now
    // that the writer owns it, and never publish a sample taken after expiry.
    const uint64_t now = ApicTickCount();
    if (!ThreadSampleMatches(task) || now >= g_threadSampleDeadline) {
        __atomic_store_n(&g_threadSamplePhase,
                         now >= g_threadSampleDeadline ? ThreadSamplePhase::Expired : ThreadSamplePhase::Armed,
                         __ATOMIC_RELEASE);
        return;
    }
    auto& sample = g_threadSample;
    sample.tick = now;
    sample.cpu = SmpCurrentCpuIndex();
    sample.userMode = (cs & 3) != 0;
    sample.frames[0] = rip;
    sample.depth = 1;
    if (!sample.userMode && rbp) {
        sample.depth += CaptureCallers(sample.cpu, rbp, task->kernelStackBase, task->kernelStackTop,
                                     sample.frames + 1, ProfilerThreadSample::MaxFrames - 1, false);
    }
    __atomic_store_n(&g_threadSamplePhase, ThreadSamplePhase::Ready, __ATOMIC_RELEASE);
}

int ProfilerPollThreadSample(uint16_t tid, uint64_t incarnation, ProfilerThreadSample& out)
{
    if (!tid || !incarnation) return -22;
    if (__atomic_exchange_n(&g_threadSampleControl, true, __ATOMIC_ACQUIRE)) return -16;
    struct ReleaseControl {
        ~ReleaseControl() { __atomic_store_n(&g_threadSampleControl, false, __ATOMIC_RELEASE); }
    } control;

    auto phase = __atomic_load_n(&g_threadSamplePhase, __ATOMIC_ACQUIRE);
    if (phase == ThreadSamplePhase::Writing) return -16;
    const uint64_t now = ApicTickCount();
    const bool same = tid == g_threadSampleTid && incarnation == g_threadSampleIncarnation;
    const bool expired = now >= g_threadSampleDeadline;
    if (phase == ThreadSamplePhase::Ready && same) {
        out = g_threadSample;
        __atomic_store_n(&g_threadSamplePhase, ThreadSamplePhase::Idle, __ATOMIC_RELEASE);
        return 0;
    }
    if (phase == ThreadSamplePhase::Armed && !expired) return same ? -11 : -16;
    if (phase != ThreadSamplePhase::Idle) {
        if (!__atomic_compare_exchange_n(&g_threadSamplePhase, &phase, ThreadSamplePhase::Idle,
                                         false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return -16;
        if (same && (phase == ThreadSamplePhase::Expired || (expired && phase == ThreadSamplePhase::Armed))) return -110;
    }
    __atomic_store_n(&g_threadSampleTid, tid, __ATOMIC_RELAXED);
    __atomic_store_n(&g_threadSampleIncarnation, incarnation, __ATOMIC_RELAXED);
    g_threadSampleDeadline = now + ThreadSampleTimeoutMs;
    __atomic_store_n(&g_threadSamplePhase, ThreadSamplePhase::Armed, __ATOMIC_RELEASE);
    return -11;
}

void ProfilerSample(uint64_t interruptedRip, uint64_t interruptedCs, uint64_t interruptedRbp)
{
    if (FlightRecorderActive()) FlightRecorderSample(interruptedRip, (interruptedCs & 3) != 0);
    SampleWatchedThread(interruptedRip, interruptedCs, interruptedRbp);
    CaptureWriter writer(false);
    if (!writer.enabled) return;

    // Auto-stop after duration
    uint64_t now = ApicTickCount();
    if (g_profilerEndTick != 0 && now >= g_profilerEndTick) {
        if (!DisableProfile(writer.ticket)) return;
        // Wake the profiler thread promptly via pendingWakeup — we can't call
        // SchedulerUnblock from ISR context (it acquires g_readyLock), but
        // CheckBlockedWakeups checks pendingWakeup on the next timer tick.
        if (g_profilerThread)
            __atomic_store_n(&g_profilerThread->pendingWakeup, 1, __ATOMIC_RELEASE);
        return;
    }

    uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_PROFILER_CPUS) return;

    Process* proc = ProcessCurrent();
    if (writer.trace && !TraceWatches(proc)) return;
    PerCpuBuffer& buf = writer.trace ? g_frameBuf[cpu] : g_cpuBuf[cpu];

    // Check if buffer is full (leave 1 slot gap for SPSC safety)
    uint32_t wi = buf.writeIdx;
    uint32_t nextWi = (wi + 1) & (buf.capacity - 1);
    const uint32_t read = __atomic_load_n(&buf.readIdx, __ATOMIC_ACQUIRE);
    if (nextWi == read) {
        buf.stats.DropFull(ProfileEventType::Sample);
        return;
    }

    uint16_t pid = proc ? proc->pid : 0xFFFF;
    bool userMode = (interruptedCs & 3) != 0;

    ProfileSample& s = buf.samples[wi];
    s.type  = ProfileEventType::Sample;
    s.tick  = static_cast<uint32_t>(now - g_profilerStartTick);
    s.pid   = pid;
    s.cpu   = static_cast<uint8_t>(cpu);
    s.flags = userMode ? 1 : 0;
    s.timestamp = writer.trace ? TraceTime() : 0;
    if (writer.trace && !s.timestamp) {
        buf.stats.DropClock(ProfileEventType::Sample);
        return;
    }

    // Frame 0 = leaf (interrupted RIP)
    s.rip[0] = interruptedRip;
    uint8_t depth = 1;

    // Do not dereference a user RBP or any unproven kernel stack storage.
    if (!userMode && interruptedRbp != 0) {
        depth += CaptureCallers(cpu, interruptedRbp,
            proc ? proc->kernelStackBase : 0, proc ? proc->kernelStackTop : 0,
            s.rip + depth, MAX_STACK_DEPTH - depth, false);
    }
    s.depth = depth;

    // Release store ensures sample data is visible before advancing writeIdx
    buf.stats.Published(ProfilerPublishedOccupancy(nextWi, read, buf.capacity));
    __atomic_store_n(&buf.writeIdx, nextWi, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Hex digit table for serial output
// ---------------------------------------------------------------------------

static const char kHexDigits[] = "0123456789abcdef";

// ---------------------------------------------------------------------------
// Context-switch hook — emits a CS event into the calling CPU's ring buffer
// ---------------------------------------------------------------------------

void ProfilerContextSwitch(const Process* outgoing, const Process* incoming)
{
    if (FlightRecorderActive()) FlightRecorderSwitch(outgoing, incoming);
    if (!g_profilerEnabled || outgoing->pid == incoming->pid) return;
    CaptureWriter writer(false);
    if (!writer.enabled || (writer.trace &&
        !TraceWatches(outgoing) && !TraceWatches(incoming))) return;

    uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_PROFILER_CPUS) return;

    PerCpuBuffer& buf = writer.trace ? g_frameBuf[cpu] : g_cpuBuf[cpu];

    uint32_t wi = buf.writeIdx;
    uint32_t nextWi = (wi + 1) & (buf.capacity - 1);
    const uint32_t read = __atomic_load_n(&buf.readIdx, __ATOMIC_ACQUIRE);
    if (nextWi == read) {
        buf.stats.DropFull(ProfileEventType::ContextSwitch);
        return;
    }

    uint64_t now = ApicTickCount();

    ProfileSample& s = buf.samples[wi];
    s.type   = ProfileEventType::ContextSwitch;
    s.tick   = static_cast<uint32_t>(now - g_profilerStartTick);
    s.cpu    = static_cast<uint8_t>(cpu);
    s.pid    = outgoing->pid;
    s.newPid = incoming->pid;
    s.timestamp = writer.trace ? TraceTime() : 0;
    if (writer.trace && !s.timestamp) {
        buf.stats.DropClock(ProfileEventType::ContextSwitch);
        return;
    }
    s.flags = static_cast<uint8_t>(outgoing->state);

    // Capture the outgoing process's kernel stack at the CS point. This is
    // the most useful piece of data when investigating why a PID is stuck:
    // the call chain shows which blocking primitive (KMutex, FutexWait,
    // SchedulerBlock, VirtioBlk poll, etc.) the process is yielding into.
    // Walks the same RBP frame chain as ProfilerSample's kernel path.
    uint64_t rbp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
    uint64_t leafRip = reinterpret_cast<uint64_t>(__builtin_return_address(0));
    s.rip[0] = leafRip;
    uint8_t depth = 1;

    depth += CaptureCallers(cpu, rbp, outgoing->kernelStackBase, outgoing->kernelStackTop,
                            s.rip + depth, MAX_STACK_DEPTH - depth, true);
    s.depth = depth;

    buf.stats.Published(ProfilerPublishedOccupancy(nextWi, read, buf.capacity));
    __atomic_store_n(&buf.writeIdx, nextWi, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Drain samples to serial in parseable text format
// ---------------------------------------------------------------------------
// Output format (one line per sample, stack frames separated by semicolons):
//   P <tick_dec> <pid_hex> <cpu> <flags> <rip0_hex>;<rip1_hex>;...
// Delimited by PROF_BEGIN / PROF_END markers.

// ---------------------------------------------------------------------------
// Drain samples — format each event to a stack buffer, enqueue via
// SerialWriterEnqueue.  No serial lock held, no UART busy-wait here.
// ---------------------------------------------------------------------------

// Format helpers that write into a caller-supplied char buffer.
static uint32_t AppendHexDigit(char* buf, uint32_t pos, uint8_t v)
{
    buf[pos] = kHexDigits[v & 0xF];
    return pos + 1;
}

static uint32_t AppendHex4(char* buf, uint32_t pos, uint16_t v)
{
    pos = AppendHexDigit(buf, pos, (v >> 12) & 0xF);
    pos = AppendHexDigit(buf, pos, (v >>  8) & 0xF);
    pos = AppendHexDigit(buf, pos, (v >>  4) & 0xF);
    pos = AppendHexDigit(buf, pos, (v >>  0) & 0xF);
    return pos;
}

static uint32_t AppendHex16(char* buf, uint32_t pos, uint64_t v)
{
    for (int i = 15; i >= 0; --i)
        pos = AppendHexDigit(buf, pos, (v >> (i * 4)) & 0xF);
    return pos;
}

template <typename Integer>
static uint32_t AppendDec(char* buf, uint32_t pos, Integer v)
{
    char tmp[sizeof(Integer) > sizeof(uint32_t) ? 21 : 11];
    int ti = sizeof(tmp) - 1; tmp[ti] = '\0';
    if (v == 0) { tmp[--ti] = '0'; }
    else { while (v > 0) { tmp[--ti] = '0' + (v % 10); v /= 10; } }
    for (const char* p = &tmp[ti]; *p; ++p)
        buf[pos++] = *p;
    return pos;
}

// Format one ProfileSample into `buf` (must be ≥ 300 bytes).
// Returns number of characters written (no NUL terminator).
static uint32_t FormatEvent(const ProfileSample& s, char* buf)
{
    uint32_t p = 0;

    if (s.timestamp) {
        // T <tsc_hex> <cpu> <kind> <pid_hex> <peer_hex> <flags> <data_hex...>
        buf[p++] = 'T'; buf[p++] = ' ';
        p = AppendHex16(buf, p, s.timestamp);
        buf[p++] = ' ';
        p = AppendDec(buf, p, s.cpu);
        buf[p++] = ' ';
        p = AppendDec(buf, p, s.type == ProfileEventType::TracePoint ? s.flags :
                     s.type == ProfileEventType::ContextSwitch ? 0 : 4);
        buf[p++] = ' ';
        p = AppendHex4(buf, p, s.pid);
        buf[p++] = ' ';
        p = AppendHex4(buf, p, s.type == ProfileEventType::Sample ? 0 : s.newPid);
        buf[p++] = ' ';
        p = AppendDec(buf, p, s.type == ProfileEventType::TracePoint ? 0 : s.flags);
        const unsigned count = s.type == ProfileEventType::TracePoint ? 2 : s.depth;
        for (unsigned i = 0; i < count; ++i) {
            buf[p++] = ' ';
            p = AppendHex16(buf, p, s.rip[i]);
        }
        buf[p++] = '\n';
        return p;
    }
    if (s.type == ProfileEventType::ContextSwitch) {
        // CS <tick> <cpu> <old_pid_hex> <new_pid_hex> [<rip0>;<rip1>;...]
        // Stack frames are the OUTGOING process's kernel callstack at the
        // point where it yielded — invaluable for diagnosing softlocks
        // (shows which blocking primitive each process is parked on).
        buf[p++] = 'C'; buf[p++] = 'S'; buf[p++] = ' ';
        p = AppendDec(buf, p, s.tick);
        buf[p++] = ' ';
        p = AppendDec(buf, p, s.cpu);
        buf[p++] = ' ';
        p = AppendHex4(buf, p, s.pid);
        buf[p++] = ' ';
        p = AppendHex4(buf, p, s.newPid);
        if (s.depth > 0) {
            buf[p++] = ' ';
            for (uint8_t d = 0; d < s.depth; ++d) {
                if (d > 0) buf[p++] = ';';
                p = AppendHex16(buf, p, s.rip[d]);
            }
        }
        buf[p++] = '\n';
    } else {
        // P <tick> <pid_hex> <cpu> <flags> <rip0>;...;<ripN>
        buf[p++] = 'P'; buf[p++] = ' ';
        p = AppendDec(buf, p, s.tick);
        buf[p++] = ' ';
        p = AppendHex4(buf, p, s.pid);
        buf[p++] = ' ';
        p = AppendDec(buf, p, s.cpu);
        buf[p++] = ' ';
        buf[p++] = '0' + s.flags;
        buf[p++] = ' ';
        for (uint8_t d = 0; d < s.depth; ++d) {
            if (d > 0) buf[p++] = ';';
            p = AppendHex16(buf, p, s.rip[d]);
        }
        buf[p++] = '\n';
    }
    return p;
}

static uint32_t AppendStr(char* buf, uint32_t pos, const char* str)
{
    while (*str) buf[pos++] = *str++;
    return pos;
}

// ---------------------------------------------------------------------------
// Incremental profile file writer
//
// Usage:
//   ProfileWriter pw;
//   if (ProfileWriterOpen(&pw)) {
//       while (recording) { ProfileWriterDrain(&pw); sleep(1s); }
//       ProfileWriterClose(&pw);
//   }
//
// Extract after QEMU exits (filenames are timestamped PROF_YYYYMMDD_HHMMSS.TXT):
//   mcopy -i build/release/brook_disk.img '::PROF_*.TXT' ./
// then:
//   python3 scripts/profiler_to_speedscope.py PROF_20260511_143022.TXT
// ---------------------------------------------------------------------------

static constexpr uint32_t kProfBufSize = 16384;

// Start publishes one owned directory to the drain worker. Only the worker
// creates the profile file. Its VFS leaf lookup never reopens an untrusted
// replacement of the selected directory by name.
static char g_profileDir[ProfilerOutputDirCapacity];
static VfsPath g_profileDirectory{};

static int ProfilePrepareOutput(const char* requested)
{
    if (int error = ProfilerOutputDir(requested, g_profileDir)) return error;
    if (!requested && !WritableDesktopRead().ready) return -19;
    VfsPath root{}, directory{};
    int error = VfsPathRoot(&root);
    if (!error) error = ProfilerResolveOutputDir(requested != nullptr, [&] {
        return VfsPathResolve(root, root, g_profileDir, &directory, requested != nullptr);
    }, [&] {
        return VfsMkdirAt(root, root, g_profileDir, 0755, 0);
    });

    if (!error && !requested) {
        VfsPath backing{};
        error = VfsPathResolve(root, root, "/nix/home/brook", &backing, false);
        if (!error && !VfsPathSameObject(directory, backing)) error = -18;
        VfsPathRelease(backing);
    }
    VnodeStat stat{};
    if (!error) error = VfsPathStat(directory, &stat);
    if (!error && !stat.isDir) error = -20;
    if (!error) error = VfsPathAccess(directory, 3);
    VfsPathRelease(root);
    if (error) VfsPathRelease(directory);
    else g_profileDirectory = directory;
    return error;
}

// Generate a timestamped profile path: <dir>/PROF_YYYYMMDD_HHMMSS.TXT
// Falls back to <dir>/profile.txt if RTC is unavailable.
static void BuildProfilePath(char* out, uint32_t outLen)
{
    uint32_t i = 0;
    for (const char* p = g_profileDir; *p && i + 1 < outLen; p++) out[i++] = *p;
    // '/' already includes the separator for a root-level capture.
    if (i == 1 && out[0] == '/') i = 0;
    uint64_t epoch = RtcNow();
    if (epoch == 0 || outLen < i + 40)
    {
        const char* fb = "/profile.txt";
        for (uint32_t k = 0; fb[k] && i + 1 < outLen; ++k) out[i++] = fb[k];
        out[i] = '\0';
        return;
    }

    // Break epoch into date/time components
    uint64_t rem = epoch;
    uint32_t sec  = static_cast<uint32_t>(rem % 60); rem /= 60;
    uint32_t min  = static_cast<uint32_t>(rem % 60); rem /= 60;
    uint32_t hr   = static_cast<uint32_t>(rem % 24); rem /= 24;
    uint64_t days = rem;
    uint32_t yr   = 1970;
    while (true)
    {
        bool leap = (yr % 4 == 0 && (yr % 100 != 0 || yr % 400 == 0));
        uint32_t diy = leap ? 366 : 365;
        if (days < diy) break;
        days -= diy;
        yr++;
    }
    static const uint32_t dpm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = (yr % 4 == 0 && (yr % 100 != 0 || yr % 400 == 0));
    uint32_t mon = 1;
    for (uint32_t m = 0; m < 12; m++)
    {
        uint32_t d = dpm[m];
        if (m == 1 && leap) d = 29;
        if (days < d) { mon = m + 1; break; }
        days -= d;
    }
    uint32_t day = static_cast<uint32_t>(days) + 1;

    // Format: <dir>/PROF_YYYYMMDD_HHMMSS.TXT
    auto d2 = [](char* p, uint32_t v) { p[0] = '0' + (v / 10); p[1] = '0' + (v % 10); };
    auto d4 = [](char* p, uint32_t v) {
        p[0] = '0' + (v / 1000) % 10;
        p[1] = '0' + (v / 100) % 10;
        p[2] = '0' + (v / 10) % 10;
        p[3] = '0' + v % 10;
    };
    //           <dir>/PROF_YYYYMMDD_HHMMSS.TXT
    const char prefix[] = "/PROF_";
    for (const char* p = prefix; *p; p++) out[i++] = *p;
    d4(out + i, yr);     i += 4;
    d2(out + i, mon);    i += 2;
    d2(out + i, day);    i += 2;
    out[i++] = '_';
    d2(out + i, hr);     i += 2;
    d2(out + i, min);    i += 2;
    d2(out + i, sec);    i += 2;
    const char suffix[] = ".TXT";
    for (const char* p = suffix; *p; p++) out[i++] = *p;
    out[i] = '\0';
}

struct ProfileWriter {
    Vnode*   file;
    char*    buf;
    uint64_t fileOff;
    uint32_t bufPos;
    uint64_t written;   // total sample, switch and trace lines accepted
    int      error;
    char     path[ProfilerOutputDirCapacity + 48];
    ProfilerTiming open, drain, write, sync, wakeLate;
};

struct ProfileTimingScope {
    ProfilerTiming& stats;
    uint64_t start = ElapsedClockNs();
    ~ProfileTimingScope() { stats.Observe(start, ElapsedClockNs()); }
};

static void ProfileWriterFlush(ProfileWriter& pw)
{
    if (pw.bufPos > 0 && !pw.error) {
        {
            ProfileTimingScope timing{pw.write};
            pw.error = ProfilerWriteAll([&pw](const char* data, uint32_t length) {
                return VfsWrite(pw.file, data, length, &pw.fileOff);
            }, pw.buf, pw.bufPos);
        }
        if (pw.error)
            KPrintf("PROFILER: write %s failed (%d) at %lu bytes\n", pw.path, pw.error, pw.fileOff);
        pw.bufPos = 0;
    }
}

static void ProfileWriterAppend(ProfileWriter& pw, const char* src, uint32_t len)
{
    while (len > 0) {
        if(pw.error)return;
        uint32_t avail = kProfBufSize - pw.bufPos;
        if (avail == 0) { ProfileWriterFlush(pw); if(pw.error)return; avail = kProfBufSize; }
        uint32_t n = len < avail ? len : avail;
        __builtin_memcpy(pw.buf + pw.bufPos, src, n);
        pw.bufPos += n;
        src += n;
        len -= n;
    }
}

// Open the profile file and write the PROF_BEGIN header.
static bool ProfileWriterOpen(ProfileWriter& pw)
{
    pw = {};
    ProfileTimingScope timing{pw.open};
    BuildProfilePath(pw.path, sizeof(pw.path));
    pw.buf = static_cast<char*>(kmalloc(kProfBufSize));
    if (!pw.buf) {
        pw.error = -12;
        VfsPathRelease(g_profileDirectory);
        g_profileDirectory = {};
        KPrintf("PROFILER: buffer allocation for %s failed (%d)\n", pw.path, pw.error);
        return false;
    }

    // Use the same retained object walk as openat(2). If the output name
    // has moved, report a stale target instead of logging a misleading path.
    VfsPath root{}, named{};
    pw.error = VfsPathRoot(&root);
    if (!pw.error) pw.error = VfsPathResolve(root, root, g_profileDir, &named);
    if (!pw.error && !VfsPathSame(named, g_profileDirectory)) pw.error = -116;
    if (!pw.error) {
        const char* leaf = pw.path;
        for (const char* p = pw.path; *p; ++p) if (*p == '/') leaf = p + 1;
        pw.file = VfsOpenAt(root, g_profileDirectory, leaf,
            VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL, 0644, 0, &pw.error);
    }
    VfsPathRelease(named);
    VfsPathRelease(root);
    VfsPathRelease(g_profileDirectory);
    g_profileDirectory = {};
    if (!pw.file) {
        if (!pw.error) pw.error = -5;
        kfree(pw.buf);
        pw.buf = nullptr;
        KPrintf("PROFILER: create %s failed (%d)\n", pw.path, pw.error);
        return false;
    }
    KPrintf("PROFILER: writing to %s\n", pw.path);

    uint32_t cpuCount = ProfileCpuCount();
    char hdr[80]; uint32_t p = 0;
    p = AppendStr(hdr, p, "PROF_BEGIN ");
    p = AppendDec(hdr, p, cpuCount);
    hdr[p++] = ' ';
    p = AppendDec(hdr, p, static_cast<uint32_t>(g_profilerStartTick));
    hdr[p++] = ' ';
    p = AppendDec(hdr, p, kSamplePeriodMs);
    hdr[p++] = '\n';
    ProfileWriterAppend(pw, hdr, p);
    if (TraceTgid()) {
        p = AppendStr(hdr, 0, "FRAME_CLOCK ");
        p = AppendHex16(hdr, p, g_traceStart);
        hdr[p++] = ' ';
        p = AppendDec(hdr, p, g_traceClockKhz);
        hdr[p++] = ' ';
        p = AppendDec(hdr, p, TraceTgid());
        hdr[p++] = '\n';
        ProfileWriterAppend(pw, hdr, p);
    }
    return true;
}

// Drain all CPU ring buffers into the open file. Safe to call repeatedly.
static void ProfileWriterDrain(ProfileWriter& pw)
{
    if (!pw.file || pw.error) return;
    ProfileTimingScope timing{pw.drain};
    uint32_t cpuCount = ProfileCpuCount();
    char lineBuf[300];
    for (uint32_t c = 0; c < cpuCount; c++) {
        PerCpuBuffer& buf = TraceTgid() ? g_frameBuf[c] : g_cpuBuf[c];
        uint32_t ri = buf.readIdx;
        uint32_t wi = __atomic_load_n(&buf.writeIdx, __ATOMIC_ACQUIRE);
        while (ri != wi) {
            uint32_t len = FormatEvent(buf.samples[ri], lineBuf);
            ri = (ri + 1) & (buf.capacity - 1);
            // The row is now on the worker stack. Release the slot before
            // formatting output can block on a write to the backing file.
            __atomic_store_n(&buf.readIdx, ri, __ATOMIC_RELEASE);
            ProfileWriterAppend(pw, lineBuf, len);
            if (pw.error) return;
            pw.written++;
        }
    }
    // Don't force-flush here — let the write buffer fill naturally.
    // ProfileWriterAppend flushes at 16KB boundaries; forcing a flush
    // after every drain caused a virtio-blk write every drain cycle
    // (~16% of a CPU on steady-state workloads like Q2).  Durability is
    // handled separately by ProfileWriterSync on a coarser cadence.
}

// Flush the in-memory buffer to the file and fsync it, persisting both the
// sample data and the on-disk directory-entry size.  Called periodically so a
// long indefinite capture survives an abrupt poweroff before close.
static void ProfileWriterSync(ProfileWriter& pw)
{
    if (!pw.file) return;
    ProfileWriterFlush(pw);
    if (!pw.error) {
        {
            ProfileTimingScope timing{pw.sync};
            pw.error = VfsFsync(pw.file);
        }
        if (pw.error)
            KPrintf("PROFILER: fsync %s failed (%d)\n", pw.path, pw.error);
    }
}

// Write PROF_END, flush and close the file.
static void ProfileWriterClose(ProfileWriter& pw)
{
    if (!pw.file) return;

    uint64_t dropped = 0;
    const auto* buffers = TraceTgid() ? g_frameBuf : g_cpuBuf;
    for (uint32_t c = 0; c < ProfileCpuCount(); ++c) dropped += buffers[c].stats.Dropped();

    char ftr[80]; uint32_t p = 0;
    p = AppendStr(ftr, p, "PROF_END ");
    p = AppendDec(ftr, p, pw.written);
    ftr[p++] = ' ';
    p = AppendDec(ftr, p, dropped);
    ftr[p++] = '\n';
    ProfileWriterAppend(pw, ftr, p);

    ProfileWriterSync(pw);
    kfree(pw.buf);
    VfsClose(pw.file);
    pw.file = nullptr;
    pw.buf  = nullptr;
}

// Called after quiescing writers and closing output, so logs cannot
// contend with active capture. Counts remain useful if the file failed.
static void ProfileReportStats(const ProfileWriter& pw, const PerCpuBuffer* buffers, bool frame)
{
    const char* mode = frame ? "frame" : "sample";
    for (uint32_t cpu = 0; cpu < ProfileCpuCount(); ++cpu) {
        const auto& buffer = buffers[cpu];
        const auto& stats = buffer.stats;
        SerialPrintf("PROF_RING mode=%s cpu=%u slots=%u peak=%u full_sample=%lu full_switch=%lu "
                     "full_trace=%lu clock_sample=%lu clock_switch=%lu clock_trace=%lu\n",
                     mode, cpu, buffer.capacity - 1, stats.highWater,
                     stats.full[0], stats.full[1], stats.full[2], stats.clock[0], stats.clock[1], stats.clock[2]);
    }
    const auto report = [mode](const char* phase, const ProfilerTiming& stats) {
        SerialPrintf("PROF_IO mode=%s phase=%s count=%lu total_us=%lu max_us=%lu\n",
                     mode, phase, stats.count, stats.totalNs / 1000, stats.maxNs / 1000);
    };
    report("open", pw.open);
    report("wake_late", pw.wakeLate);
    report("drain", pw.drain);
    report("write", pw.write);
    report("fsync", pw.sync);
}

// ---------------------------------------------------------------------------
// Profiler kernel thread — waits for profiling to complete, dumps to serial
// ---------------------------------------------------------------------------

static void ProfilerThreadFn(void* /*arg*/)
{
    SerialPrintf("PROFILER: thread started\n");

    for (;;) {
        // Sleep indefinitely until profiling starts.  Previously this used a
        // 100-tick timed self-sleep to poll g_profilerEnabled, which exercised
        // CheckBlockedWakeups → SchedulerUnblock churn from boot onward.  That
        // pattern was implicated in an SMP wakeup hang where userspace
        // processes failed to dispatch (~36% of boots).  Now ProfilerStart()
        // explicitly unblocks us via SchedulerUnblock; ProfilerStop sets
        // pendingWakeup the same way.
        while (!g_profilerEnabled && !g_profilerFlushReq) {
            Process* self = ProcessCurrent();
            if (self) {
                self->wakeupTick = 0; // no timed wake — wait for explicit unblock
                SchedulerBlock(self);
            }
        }

        if (TraceTgid()) {
            while (__atomic_load_n(&g_profilerEnabled, __ATOMIC_ACQUIRE)) {
                Process* self = ProcessCurrent();
                self->wakeupTick = ApicTickCount() + 1000;
                SchedulerBlock(self);
            }
            __atomic_store_n(&g_profilerFlushing, true, __ATOMIC_RELEASE);
            QuiesceProfileWriters();
            ProfileWriter pw;
            if (ProfileWriterOpen(pw)) {
                ProfileWriterDrain(pw);
                ProfileWriterClose(pw);
            }
            __atomic_store_n(&g_profilerLastError, pw.error, __ATOMIC_RELEASE);
            ProfileReportStats(pw, g_frameBuf, true);
            ReleaseFrameBuffers();
            __atomic_store_n(&g_traceTgid, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_traceIncarnation, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_profilerFlushReq, false, __ATOMIC_RELEASE);
            __atomic_store_n(&g_profilerFlushing, false, __ATOMIC_RELEASE);
            continue;
        }
        if (g_profilerEnabled || g_profilerFlushReq) {
            // Open even if a short capture stopped before this worker ran.
            // Periodic drains keep space free while recording.
            ProfileWriter pw;
            bool fileOk = ProfileWriterOpen(pw);
            if(!fileOk) {
                __atomic_store_n(&g_profilerLastError,pw.error,__ATOMIC_RELEASE);
                DisableProfile(ActiveProfileTicket());
            }

            uint32_t cpuCount = ProfileCpuCount();
            uint64_t nextSync = g_profilerStartTick + kProfileSyncMs;
            uint64_t nextProgress = g_profilerStartTick + 10000;
            while (g_profilerEnabled) {
                Process* self = ProcessCurrent();
                if (self) {
                    const uint64_t deadline = ApicTickCount() + kProfileDrainMs;
                    self->wakeupTick = deadline;
                    SchedulerBlock(self);
                    const uint64_t resumed = ApicTickCount();
                    // A stop can wake us before the normal drain deadline.
                    if (resumed >= deadline) pw.wakeLate.Observe(0, (resumed - deadline) * 1000000);
                }
                const uint64_t now = ApicTickCount();
                if (now >= nextProgress) {
                    const auto elapsed = static_cast<uint32_t>((now - g_profilerStartTick) / 1000);
                    SerialPrintf("PROFILER: recording (%u s)\n", elapsed);
                    nextProgress = g_profilerStartTick + (elapsed / 10 + 1) * 10000ULL;
                }

                if (fileOk) {
                    ProfileWriterDrain(pw);
                    // Keep the FAT dirent durable on the same five-second
                    // schedule even though ring drains are more frequent.
                    if (now >= nextSync) {
                        ProfileWriterSync(pw);
                        nextSync = now + kProfileSyncMs;
                    }
                    if(pw.error) {
                        DisableProfile(ActiveProfileTicket());
                    }
                }
            }

            // Fence any writers that entered before the stop was claimed.
            __atomic_store_n(&g_profilerFlushing, true, __ATOMIC_RELEASE);
            QuiesceProfileWriters();
            if (fileOk)
                ProfileWriterDrain(pw);

            uint64_t totalDropped = 0;
            for (uint32_t c = 0; c < cpuCount; c++)
                totalDropped += g_cpuBuf[c].stats.Dropped();

            if (fileOk) {
                ProfileWriterClose(pw);
                if(pw.error) {
                    __atomic_store_n(&g_profilerLastError,pw.error,__ATOMIC_RELEASE);
                    SerialPrintf("PROFILER: incomplete — output error %d\n",pw.error);
                } else SerialPrintf("PROFILER: done — %lu records, %lu dropped\n",
                                    pw.written, totalDropped);
            } else {
                SerialPrintf("PROFILER: done — file open failed, %lu dropped\n",
                             totalDropped);
            }

            ProfileReportStats(pw, g_cpuBuf, false);
            g_profilerFlushReq = false;

            // Reset buffers for next run
            for (uint32_t c = 0; c < cpuCount; c++) {
                g_cpuBuf[c].writeIdx = 0;
                g_cpuBuf[c].readIdx  = 0;
                g_cpuBuf[c].stats    = {};
            }
            __atomic_store_n(&g_profilerFlushing, false, __ATOMIC_RELEASE);
        }
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void ProfilerInit()
{
    for (uint32_t c = 0; c < MAX_PROFILER_CPUS; ++c) {
        g_cpuBuf[c] = {g_sampleEvents[c], kSamplesPerCpu, 0, 0, {}};
    }

    g_profilerThread = KernelThreadCreate("profiler", ProfilerThreadFn, nullptr, 3 /* low prio */);
    if (g_profilerThread) {
        SchedulerAddProcess(g_profilerThread);
        SerialPrintf("PROFILER: thread created pid=%u\n", g_profilerThread->pid);
    }
}

static void StartProfile(uint32_t durationMs)
{
    g_profilerStartTick = ApicTickCount();
    __atomic_store_n(&g_profilerLastError,0,__ATOMIC_RELEASE);
    g_profilerEndTick   = durationMs > 0 ? (g_profilerStartTick + durationMs) : 0;
    g_profilerFlushReq  = false;

    // Publish the next capture ticket before enabling its writers.
    __atomic_add_fetch(&g_profileTicket, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_profilerEnabled, true, __ATOMIC_RELEASE);

    // Wake the profiler thread (it sleeps indefinitely on the disabled flag)
    __atomic_store_n(&g_profilerThread->pendingWakeup, 1, __ATOMIC_RELEASE);
    SchedulerUnblock(g_profilerThread);

    SerialPrintf("PROFILER: recording started (%u ms, %u CPUs)\n",
                 durationMs, SmpGetCpuCount());
}

int ProfilerStart(uint32_t durationMs, const char* outputDir)
{
    ProfileStartClaim claim;
    if (!g_profilerThread) return -19;
    if (!claim.acquired || ProfilerIsRunning()) return -16;
    if (int error = ProfilePrepareOutput(outputDir)) return error;
    StartProfile(durationMs);
    return 0;
}

int ProfilerStartFrameTrace(uint32_t durationMs, uint16_t group, uint64_t incarnation,
                            const char* outputDir)
{
    if (!group || !incarnation || !durationMs || durationMs > 4000) return -22;
    ProfileStartClaim claim;
    if (!g_profilerThread) return -19;
    if (!claim.acquired || ProfilerIsRunning()) return -16;

    const auto& observed = NativeTscObserveRead();
    g_traceClockKhz = TscClockAvailable() ? TscClockReadStatus().khz :
                      (observed.capable && observed.consistent ? observed.khz : 0);
    g_tracePvclock = !g_traceClockKhz && KvmClockStableAvailable();
    if (g_tracePvclock) g_traceClockKhz = 1000000; // nanosecond timestamps
    if (!g_traceClockKhz) return -95;
    if (!PrepareFrameBuffers()) return -12;
    if (int error = ProfilePrepareOutput(outputDir)) {
        ReleaseFrameBuffers();
        return error;
    }
    g_traceStart = TraceTime();
    if (!g_traceStart) {
        VfsPathRelease(g_profileDirectory);
        g_profileDirectory = {};
        ReleaseFrameBuffers();
        return -95;
    }
    __atomic_store_n(&g_traceIncarnation, incarnation, __ATOMIC_RELAXED);
    __atomic_store_n(&g_traceTgid, group, __ATOMIC_RELAXED);
    StartProfile(durationMs);
    return 0;
}

int ProfilerStartFrameTrace(uint32_t durationMs, const Process* application)
{
    if (!application) return -22;
    const uint64_t incarnation = application->pid == application->tgid
        ? application->incarnation : application->leaderIncarnation;
    return ProfilerStartFrameTrace(durationMs, application->tgid, incarnation, nullptr);
}

void ProfilerStop()
{
    if (!DisableProfile(ActiveProfileTicket())) return;
    if (g_profilerThread)
        SchedulerUnblock(g_profilerThread);
    SerialPrintf("PROFILER: stop requested\n");
}

bool ProfilerIsRunning()
{
    return __atomic_load_n(&g_profilerEnabled,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_profilerFlushReq,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_profilerFlushing,__ATOMIC_ACQUIRE);
}

int ProfilerLastError() { return __atomic_load_n(&g_profilerLastError,__ATOMIC_ACQUIRE); }

} // namespace brook
