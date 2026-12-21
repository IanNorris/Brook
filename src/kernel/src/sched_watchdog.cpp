#include "sched_watchdog.h"
#include "hard_lockup_model.h"
#include "apic.h"
#include "process.h"
#include "scheduler.h"
#include "smp.h"
#include "tsc_clock.h"
#include "last_gasp.h"
#include "stall_record.h"
#include "serial.h"
#include "build_info.h"
#include "platform_power.h"
#include "panic.h"
#include "fw_cfg.h"
#include "kprintf.h"
#include "lastlog.h"

extern "C" uint8_t g_schedWatchdogNmiActive;
uint8_t g_schedWatchdogNmiActive;

namespace brook {
void SchedulerLockBusy(bool* readyLock, bool* allProcLock);  // scheduler.cpp

namespace {
using namespace schedwd;

// Written by its own CPU, except reportedNs/nmiSlot (detector claims) and the
// NMI capture slot, which the stuck CPU's NMI consumes.
struct alignas(64) CpuState {
    uint64_t progressNs;      // last progress stamp (0: none yet in this enable epoch)
    uint64_t lastTickNs;      // this CPU's previous timer tick
    uint64_t lastScanNs;      // this CPU's previous detection scan
    uint64_t tickRip;         // last timer-interrupted RIP
    uint64_t reportedNs;      // progress stamp already recorded as a stall
    uint64_t openSequence;    // event to close at the next progress (0: none)
    uint64_t nmiSequence;     // event the next NMI on this CPU fills (0: none)
    uint64_t stackBase, stackTop;
    uint64_t longReported;    // open event already logged as long (detector claim)
    uint32_t pid;             // this CPU's task at its last tick (own CPU writes)
    char comm[CommBytes];
    uint8_t idle;
};

CpuState g_cpu[MAX_CPUS];
SchedWatchdogEvent g_ring[RingSize];
uint32_t g_enabled;
uint32_t g_thresholdMs = DefaultThresholdMs;
uint64_t g_sequence;  // events recorded (last sequence)
uint64_t g_nmiSent, g_nmiCaptured, g_nmiFailed;
// Hard-stall escalation (stall_record_model.h IsHardStall) and the RAM record.
uint32_t g_hardMs = stallrec::DefaultHardMs;
uint8_t g_hardAction = uint8_t(SchedWatchdogHardAction::Reset);
uint32_t g_hardFired;
uint64_t g_hardPendingNs;  // first detection at the hard threshold (grace start)
uint32_t g_recordEnabled = 1;
uint64_t g_lastRecordNs;
uint64_t g_lastRecordEvents;
uint64_t g_recordsWritten, g_recordsSkipped;

// One diagnostic line through the lock-free serial tail (SerialFaultPutChar):
// timer and NMI context must not take the serial lock, which a stuck CPU may
// hold. lastlog persists the tail, so non-fatal stalls reach disk this way.
struct Line {
    char buf[384];
    uint32_t n = 0;
    void ch(char c) { if (n + 1 < sizeof(buf)) buf[n++] = c; }
    void str(const char* t) { while (t && *t) ch(*t++); }
    void num(uint64_t v) {
        char d[20]; int i = 0;
        do { d[i++] = char('0' + v % 10); v /= 10; } while (v);
        while (i) ch(d[--i]);
    }
    void hex(uint64_t v) {
        str("0x");
        char d[16]; int i = 0;
        do { d[i++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
        while (i) ch(d[--i]);
    }
    void kv(const char* k, uint64_t v) { ch(' '); str(k); ch('='); num(v); }
    void kx(const char* k, uint64_t v) { ch(' '); str(k); ch('='); hex(v); }
    void emit() { ch('\n'); for (uint32_t i = 0; i < n; ++i) SerialFaultPutChar(buf[i]); n = 0; }
};

const char* HardActionName(uint8_t a)
{
    switch (SchedWatchdogHardAction(a)) {
    case SchedWatchdogHardAction::Record: return "record";
    case SchedWatchdogHardAction::Panic: return "panic";
    case SchedWatchdogHardAction::Reset: return "reset";
    }
    return "?";
}

// KVM pvclock, invariant TSC, else delivered ticks (ms): all lock-free. Under
// QEMU the tick count can stop with the very CPU under test, so prefer pvclock.
uint64_t NowNs() { return ElapsedClockNs(); }

template<class T> T Load(const T& v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
template<class T> void Store(T& v, T x) { __atomic_store_n(&v, x, __ATOMIC_RELAXED); }

void Stamp(CpuState& s, uint64_t now)
{
    Store(s.progressNs, now);
    const uint64_t open = Load(s.openSequence);
    if (!open) return;
    Store(s.openSequence, uint64_t(0));
    auto& event = g_ring[RingSlot(open - 1)];
    if (Load(event.sequence) != open) return;
    Store(event.endNs, now);
    Line l;
    l.str("SCHED_WATCHDOG end"); l.kv("event", open); l.kv("cpu", event.cpu);
    l.kv("duration_ms", now > event.progressNs ? (now - event.progressNs) / NsPerMs : 0);
    const uint8_t nmi = __atomic_load_n(&event.nmi, __ATOMIC_ACQUIRE);
    l.kv("nmi", nmi);
    if (nmi == 2) {
        l.kx("rip", event.rip); l.kv("irqs_off", (event.flags & 0x200) ? 0 : 1);
        l.str(" stack=");
        for (uint32_t i = 0; i < event.frames && i < MaxFrames; ++i) { if (i) l.ch(','); l.hex(event.trace[i]); }
    } else {
        l.kx("tick_rip", event.tickRip);
    }
    l.emit();
}

void Record(uint32_t detector, uint32_t cpu, CpuState& s, uint64_t progress, uint64_t now, uint64_t detectorGap)
{
    const uint64_t sequence = __atomic_add_fetch(&g_sequence, 1, __ATOMIC_ACQ_REL);
    auto& e = g_ring[RingSlot(sequence - 1)];
    Store(e.sequence, uint64_t(0));  // readers skip the slot while it is rewritten
    __atomic_thread_fence(__ATOMIC_RELEASE);
    e.cpu = cpu; e.detector = detector; e.progressNs = progress; e.detectNs = now; e.endNs = 0;
    e.detectorGapNs = detectorGap; e.tickRip = Load(s.tickRip);
    e.pid = e.tgid = 0; e.comm[0] = 0;
    e.rip = e.rsp = e.flags = e.cs = 0; e.frames = 0; e.nmi = 0;
    bool ready = false, allProc = false;
    SchedulerLockBusy(&ready, &allProc);
    e.readyLockBusy = ready; e.allProcLockBusy = allProc;
    const Process* p = SchedulerGetCpuProcess(cpu);
    // The stuck CPU keeps running this task, so it cannot be retired meanwhile.
    if (p && p->magic == PROCESS_MAGIC) {
        e.pid = p->pid; e.tgid = p->tgid;
        unsigned i = 0;
        for (; i + 1 < CommBytes && p->name[i]; ++i) e.comm[i] = p->name[i];
        e.comm[i] = 0;
        Store(s.stackBase, p->kernelStackBase);
        Store(s.stackTop, p->kernelStackTop);
    } else {
        Store(s.stackBase, uint64_t(0));
        Store(s.stackTop, uint64_t(0));
    }
    __atomic_store_n(&e.sequence, sequence, __ATOMIC_RELEASE);
    Store(s.openSequence, sequence);
    {
        Line l;
        l.str("SCHED_WATCHDOG stall"); l.kv("event", sequence); l.kv("cpu", cpu); l.kv("detector", detector);
        l.kv("pid", e.pid); l.str(" comm="); l.str(e.comm[0] ? e.comm : "-");
        l.kv("stuck_ms", now > progress ? (now - progress) / NsPerMs : 0);
        l.kx("tick_rip", e.tickRip); l.kv("ready_lock_busy", ready); l.kv("all_proc_lock_busy", allProc);
        l.kv("detector_gap_us", detectorGap / 1000);
        l.emit();
    }
    const auto* info = SmpGetCpu(cpu);
    if (!info || !info->online) { e.nmi = 3; __atomic_add_fetch(&g_nmiFailed, 1, __ATOMIC_RELAXED); return; }
    __atomic_store_n(&e.nmi, uint8_t(1), __ATOMIC_RELAXED);
    __atomic_store_n(&s.nmiSequence, sequence, __ATOMIC_RELEASE);
    if (ApicSendNmiBounded(info->apicId)) {
        __atomic_add_fetch(&g_nmiSent, 1, __ATOMIC_RELAXED);
    } else {
        // Withdraw the request unless the NMI already claimed it.
        uint64_t expected = sequence;
        if (__atomic_compare_exchange_n(&s.nmiSequence, &expected, uint64_t(0), false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) __atomic_store_n(&e.nmi, uint8_t(3), __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_nmiFailed, 1, __ATOMIC_RELAXED);
    }
}

void Scan(uint32_t self, uint64_t now, uint64_t detectorGap)
{
    const uint64_t threshold = uint64_t(Load(g_thresholdMs)) * NsPerMs;
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
        if (c == self) continue;
        auto& s = g_cpu[c];
        const uint64_t progress = __atomic_load_n(&s.progressNs, __ATOMIC_ACQUIRE);
        const uint64_t reported = Load(s.reportedNs);
        if (!IsNewStall(now, progress, Load(s.idle) != 0, reported, threshold)) continue;
        // One detector per episode.
        uint64_t expected = reported;
        if (!__atomic_compare_exchange_n(&s.reportedNs, &expected, progress, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        Record(self, c, s, progress, now, detectorGap);
    }
}
// Fill a stall record payload (layout in sched_watchdog.h). `halted` means
// SmpHaltAllAPs has parked every other CPU and captured its live RIP; only
// then are their kernel stacks walked. Returns bytes used.
uint32_t BuildRecord(uint8_t* out, uint32_t triggerCpu, uint32_t stuckCpu, bool halted, uint32_t haltedCount)
{
    constexpr uint64_t Room = stallrec::PayloadMax;
    auto* sum = reinterpret_cast<SchedWatchdogRecordSummary*>(out);
    __builtin_memset(sum, 0, sizeof(*sum));
    uint32_t cpus = SmpGetCpuCount();
    if (cpus > MAX_CPUS) cpus = MAX_CPUS;
    sum->eventBytes = uint16_t(sizeof(SchedWatchdogEvent));
    sum->cpuBytes = uint16_t(sizeof(SchedWatchdogRecordCpu));
    sum->cpuCount = cpus;
    sum->ringSize = RingSize;
    sum->thresholdMs = Load(g_thresholdMs);
    sum->hardMs = Load(g_hardMs);
    sum->triggerCpu = triggerCpu;
    sum->stuckCpu = stuckCpu;
    sum->haltedCount = haltedCount;
    bool ready = false, allProc = false;
    SchedulerLockBusy(&ready, &allProc);
    sum->readyLockBusy = ready; sum->allProcLockBusy = allProc;
    sum->enabled = uint8_t(Load(g_enabled) != 0);
    sum->hardAction = Load(g_hardAction);
    sum->events = __atomic_load_n(&g_sequence, __ATOMIC_ACQUIRE);
    sum->nmiSent = Load(g_nmiSent); sum->nmiCaptured = Load(g_nmiCaptured); sum->nmiFailed = Load(g_nmiFailed);
    sum->nowNs = NowNs();
    sum->uptimeMs = ApicTickCount();
    sum->serialTotal = SerialTailTotal();
    const char* build = BuildGitHash();
    for (unsigned i = 0; build && i + 1 < sizeof(sum->build) && build[i]; ++i) sum->build[i] = build[i];
    uint64_t used = (sizeof(*sum) + 7) & ~uint64_t(7);
    // Events: a raw copy; the reader keeps only slots whose sequence matches.
    __builtin_memcpy(out + used, g_ring, sizeof(g_ring));
    used += sizeof(g_ring);
    for (uint32_t c = 0; c < cpus; ++c) {
        SchedWatchdogRecordCpu r{};
        const auto& s = g_cpu[c];
        r.progressNs = Load(s.progressNs); r.lastTickNs = Load(s.lastTickNs); r.tickRip = Load(s.tickRip);
        r.pid = Load(s.pid); r.idle = Load(s.idle);
        for (unsigned i = 0; i < CommBytes; ++i) r.comm[i] = Load(s.comm[i]);
        r.comm[CommBytes - 1] = 0;
        const auto* info = SmpGetCpu(c);
        r.online = info && info->online;
        const CpuHaltedState* hs = halted ? SmpGetHaltedState(c) : nullptr;
        if (hs && hs->halted && c != triggerCpu) {
            r.halted = 1; r.haltRip = hs->rip; r.haltRsp = hs->rsp;
            // The CPU is parked, so its current task and stack cannot change.
            const Process* p = SchedulerGetCpuProcess(c);
            const uint64_t pv = reinterpret_cast<uint64_t>(p);
            if (pv >= KernelHalf && !(pv & 7) && p->magic == PROCESS_MAGIC && hs->rip >= KernelHalf) {
                uint64_t rbp = hs->rbp;
                uint32_t count = 0;
                while (count < MaxFrames &&
                       hardlockup::FrameInsideStack(rbp, hs->rsp, p->kernelStackBase, p->kernelStackTop)) {
                    const auto* onStack = reinterpret_cast<const uint64_t*>(rbp);
                    if (onStack[1] < 0xffffffff80000000ull) break;  // kernel text only
                    r.trace[count++] = onStack[1];
                    if (onStack[0] <= rbp) break;
                    rbp = onStack[0];
                }
                r.frames = uint8_t(count);
            }
        }
        if (used + sizeof(r) > Room) break;
        __builtin_memcpy(out + used, &r, sizeof(r));
        used += sizeof(r);
    }
    const uint32_t serial = used < Room ? SerialTailSnapshot(reinterpret_cast<char*>(out + used), uint32_t(Room - used)) : 0;
    sum->serialBytes = serial;
    used += serial;
    return uint32_t(used);
}

bool WriteRecord(stallrec::Reason reason, uint32_t triggerCpu, uint32_t stuckCpu, bool halted, uint32_t haltedCount)
{
    uint8_t* out = StallRecordBegin(halted);
    if (!out) { __atomic_add_fetch(&g_recordsSkipped, 1, __ATOMIC_RELAXED); return false; }
    const uint32_t bytes = BuildRecord(out, triggerCpu, stuckCpu, halted, haltedCount);
    StallRecordCommit(reason, bytes);
    __atomic_add_fetch(&g_recordsWritten, 1, __ATOMIC_RELAXED);
    return true;
}

// Detector side, timer interrupt (IF=0). A CPU stuck past the hard threshold
// gets one escalation per boot: record, then (by action) halt every other CPU
// to capture where it is, persist that, and reset or panic. The record goes to
// RAM first so a hang later in this path (reset quiesce hooks, panic display)
// still leaves it for the next boot.
__attribute__((noinline)) void Escalate(uint32_t self, uint32_t cpu, uint64_t progress, uint64_t now)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_hardFired, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    const uint8_t action = Load(g_hardAction);
    const uint64_t stuckMs = (now - progress) / NsPerMs;
    {
        Line l;
        l.str("SCHED_WATCHDOG hard"); l.kv("cpu", cpu); l.kv("detector", self); l.kv("stuck_ms", stuckMs);
        l.kv("pid", Load(g_cpu[cpu].pid)); l.str(" comm="); l.str(g_cpu[cpu].comm[0] ? g_cpu[cpu].comm : "-");
        l.str(" action="); l.str(HardActionName(action));
        l.kx("record_base", StallRecordPhysBase());
        l.emit();
    }
    if (action == uint8_t(SchedWatchdogHardAction::Record)) {
        WriteRecord(stallrec::Reason::HardStall, self, cpu, false, 0);
        return;
    }
    // Same NMI capture as the panic path; the parked CPUs never resume.
    const uint32_t halted = SmpHaltAllAPs();
    const bool written = WriteRecord(stallrec::Reason::HardStall, self, cpu, true, halted);
    {
        Line l;
        l.str("SCHED_WATCHDOG hard record"); l.kv("written", written); l.kv("halted", halted);
        l.emit();
    }
    const uint32_t pid = Load(g_cpu[cpu].pid);
    // Survives the reset only if DRAM does (last_gasp.h); detail = stuck CPU | pid << 8.
    LastGaspSetState(action == uint8_t(SchedWatchdogHardAction::Reset) ? lastgasp::State::WatchdogReset
                                                                       : lastgasp::State::Panic,
                     (cpu & 0xff) | (pid << 8));
    if (action == uint8_t(SchedWatchdogHardAction::Reset)) {
        // The serial lock may belong to a parked CPU: stop normal serial
        // output (as the panic path does) before the reset path logs.
        SerialPanicBegin();
        SerialPanicPuts("SCHED_WATCHDOG hard stall: resetting (record in RAM)\n");
        (void)PlatformPowerIssue(true);
        SerialPanicPuts("SCHED_WATCHDOG reset returned\n");
    }
    KernelPanic("sched watchdog: cpu %u made no scheduling progress for %lu ms (pid %u); stall record %s\n",
                cpu, (unsigned long)stuckMs, pid, written ? "written to RAM" : "NOT written");
}

// Every CPU's last tick RIP, task and ages, one line each (detector context).
void EmitCpuLines(uint64_t now)
{
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
        const auto& s = g_cpu[c];
        const uint64_t progress = Load(s.progressNs), tick = Load(s.lastTickNs);
        Line l;
        l.str("SCHED_WATCHDOG cpu"); l.kv("n", c); l.kv("idle", Load(s.idle)); l.kv("open", Load(s.openSequence));
        l.kv("since_progress_ms", progress && now > progress ? (now - progress) / NsPerMs : 0);
        l.kv("since_tick_ms", tick && now > tick ? (now - tick) / NsPerMs : 0);
        l.kv("pid", Load(s.pid)); l.str(" comm="); l.str(s.comm[0] ? s.comm : "-"); l.kx("tick_rip", Load(s.tickRip));
        l.emit();
    }
}

// A stall past LongStallMs: log the NMI capture now (the "end" line never
// comes if the CPU stays stuck) plus every CPU's state, and ask lastlog to
// write, so a hang that later needs a manual reset still leaves its RIPs on
// disk. The RAM record does not survive the RTX's CF9 0x6 reset (T31, 17 Dec).
constexpr uint64_t LongStallMs = 1000;
void ReportLong(uint32_t self, uint64_t now)
{
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
        if (c == self) continue;
        auto& s = g_cpu[c];
        const uint64_t open = Load(s.openSequence);
        const uint64_t progress = Load(s.progressNs);
        if (!open || Load(s.longReported) == open || !progress || now < progress + LongStallMs * NsPerMs) continue;
        uint64_t expected = Load(s.longReported);
        if (!__atomic_compare_exchange_n(&s.longReported, &expected, open, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        const auto& e = g_ring[RingSlot(open - 1)];
        if (Load(e.sequence) != open) continue;
        Line l;
        l.str("SCHED_WATCHDOG long"); l.kv("event", open); l.kv("cpu", c); l.kv("stuck_ms", (now - progress) / NsPerMs);
        l.kv("pid", e.pid); l.str(" comm="); l.str(e.comm[0] ? e.comm : "-");
        const uint8_t nmi = __atomic_load_n(&e.nmi, __ATOMIC_ACQUIRE);
        l.kv("nmi", nmi);
        if (nmi == 2) {
            l.kx("rip", e.rip); l.kv("irqs_off", (e.flags & 0x200) ? 0 : 1); l.str(" stack=");
            for (uint32_t i = 0; i < e.frames && i < MaxFrames; ++i) { if (i) l.ch(','); l.hex(e.trace[i]); }
        } else {
            l.kx("tick_rip", e.tickRip);
        }
        bool ready = false, allProc = false;
        SchedulerLockBusy(&ready, &allProc);
        l.kv("ready_lock_busy", ready); l.kv("all_proc_lock_busy", allProc);
        l.emit();
        EmitCpuLines(now);
        LastLogRequestFlush();
    }
}

// Grace between reaching the hard threshold and acting on it: the "long"
// lines and a lastlog write (250 ms poll + one fsync) get to disk first.
constexpr uint64_t HardGraceNs = 3000 * NsPerMs;
void CheckHard(uint32_t self, uint64_t now)
{
    const uint32_t hardMs = Load(g_hardMs);
    if (!hardMs || Load(g_hardFired)) return;
    const uint32_t cpus = SmpGetCpuCount();
    bool selfHard = false;
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
        const auto& s = g_cpu[c];
        const uint64_t progress = __atomic_load_n(&s.progressNs, __ATOMIC_ACQUIRE);
        if (!stallrec::IsHardStall(now, progress, Load(s.openSequence) != 0, hardMs)) continue;
        // The stuck CPU's own late ticks see itself; only another CPU acts,
        // but this must not cancel the pending grace either.
        if (c == self) { selfHard = true; continue; }
        {
            uint64_t pending = Load(g_hardPendingNs);
            if (!pending) {
                if (__atomic_compare_exchange_n(&g_hardPendingNs, &pending, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    Line l;
                    l.str("SCHED_WATCHDOG hard pending"); l.kv("cpu", c); l.kv("stuck_ms", (now - progress) / NsPerMs);
                    l.str(" action="); l.str(HardActionName(Load(g_hardAction))); l.kv("grace_ms", HardGraceNs / NsPerMs);
                    l.emit();
                    EmitCpuLines(now);
                    LastLogRequestFlush();
                }
                return;
            }
            if (now - pending < HardGraceNs) return;
            Escalate(self, c, progress, now);
            return;
        }
    }
    // The stall ended inside the grace period: re-arm.
    if (!selfHard && Load(g_hardPendingNs)) Store(g_hardPendingNs, uint64_t(0));
}

void MaybeRefresh(uint32_t self, uint64_t now)
{
    if (!Load(g_recordEnabled)) return;
    uint64_t last = Load(g_lastRecordNs);
    if (!stallrec::RefreshDue(now, last)) return;
    if (!__atomic_compare_exchange_n(&g_lastRecordNs, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    const uint64_t events = __atomic_load_n(&g_sequence, __ATOMIC_ACQUIRE);
    const bool fresh = events != Load(g_lastRecordEvents);
    if (WriteRecord(fresh ? stallrec::Reason::Event : stallrec::Reason::Periodic, self, ~0u, false, 0))
        Store(g_lastRecordEvents, events);
}

} // namespace

void SchedWatchdogTick(uint64_t interruptedRip, uint64_t interruptedCs)
{
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_CPUS) return;
    auto& s = g_cpu[cpu];
    const uint64_t now = NowNs();
    const uint64_t previousTick = Load(s.lastTickNs);
    Store(s.lastTickNs, now);
    Store(s.tickRip, interruptedRip);
    // s.idle covers the idle wait itself (SchedWatchdogIdle).
    if (TickIsProgress(interruptedRip, interruptedCs, Load(s.idle) != 0) || !Load(s.progressNs)) Stamp(s, now);
    // This CPU's own task cannot be retired under it: safe to copy here, and
    // the record reads these copies instead of other CPUs' Process objects.
    if (const Process* p = SchedulerGetCpuProcess(cpu); p && p->magic == PROCESS_MAGIC) {
        if (Load(s.pid) != p->pid || !s.comm[0]) {
            unsigned i = 0;
            for (; i + 1 < CommBytes && p->name[i]; ++i) Store(s.comm[i], p->name[i]);
            Store(s.comm[i], char(0));
            Store(s.pid, uint32_t(p->pid));
        }
    }
    if (now - Load(s.lastScanNs) < ScanIntervalNs) return;
    Store(s.lastScanNs, now);
    Scan(cpu, now, previousTick && now > previousTick ? now - previousTick : 0);
    ReportLong(cpu, now);
    CheckHard(cpu, now);
    MaybeRefresh(cpu, now);
}

void SchedWatchdogProgress()
{
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_CPUS) return;
    auto& s = g_cpu[cpu];
    Stamp(s, NowNs());
    // A wakeup interrupt can switch straight from the idle wait to a task
    // without returning through the idle loop, which would leave this CPU
    // marked idle (and never checked) while the task runs. The idle loop
    // marks it again before its next wait.
    __atomic_store_n(&s.idle, uint8_t(0), __ATOMIC_RELEASE);
}

void SchedWatchdogIdle(bool entering)
{
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_CPUS) return;
    auto& s = g_cpu[cpu];
    Stamp(s, NowNs());
    __atomic_store_n(&s.idle, uint8_t(entering), __ATOMIC_RELEASE);
}

void SchedWatchdogControl(int mode, bool reset)
{
    if (reset || mode == 1) {
        // Fresh epoch: stale stamps from a previous enable must not look like stalls.
        for (auto& s : g_cpu) {
            Store(s.progressNs, uint64_t(0)); Store(s.reportedNs, uint64_t(0));
            Store(s.openSequence, uint64_t(0)); Store(s.lastScanNs, uint64_t(0));
            Store(s.lastTickNs, uint64_t(0));
        }
    }
    if (reset) {
        for (auto& e : g_ring) Store(e.sequence, uint64_t(0));
        __atomic_store_n(&g_sequence, uint64_t(0), __ATOMIC_RELEASE);
        Store(g_nmiSent, uint64_t(0)); Store(g_nmiCaptured, uint64_t(0)); Store(g_nmiFailed, uint64_t(0));
    }
    if (mode == 1) {
        __atomic_store_n(&g_schedWatchdogNmiActive, uint8_t(1), __ATOMIC_RELEASE);
        __atomic_store_n(&g_enabled, 1u, __ATOMIC_RELEASE);
    } else if (mode == 0) {
        __atomic_store_n(&g_enabled, 0u, __ATOMIC_RELEASE);
        // Leave the NMI route open: a request already sent must not hit an
        // unclaimed NMI path. Requests carry their own per-CPU sequence.
    }
}

bool SchedWatchdogSetThresholdMs(uint32_t ms)
{
    if (ms < MinThresholdMs || ms > MaxThresholdMs) return false;
    __atomic_store_n(&g_thresholdMs, ms, __ATOMIC_RELEASE);
    return true;
}

SchedWatchdogStatus SchedWatchdogReadStatus()
{
    SchedWatchdogStatus st{};
    st.enabled = __atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE) != 0;
    st.thresholdMs = Load(g_thresholdMs);
    st.events = __atomic_load_n(&g_sequence, __ATOMIC_ACQUIRE);
    st.nmiSent = Load(g_nmiSent); st.nmiCaptured = Load(g_nmiCaptured); st.nmiFailed = Load(g_nmiFailed);
    st.hardMs = Load(g_hardMs);
    st.hardAction = SchedWatchdogHardAction(Load(g_hardAction));
    st.recordEnabled = Load(g_recordEnabled) != 0;
    st.recordsWritten = Load(g_recordsWritten); st.recordsSkipped = Load(g_recordsSkipped);
    return st;
}

bool SchedWatchdogSetHard(uint32_t ms, SchedWatchdogHardAction action)
{
    if (ms && (ms < stallrec::MinHardMs || ms > stallrec::MaxHardMs)) return false;
    __atomic_store_n(&g_hardAction, uint8_t(action), __ATOMIC_RELEASE);
    __atomic_store_n(&g_hardMs, ms, __ATOMIC_RELEASE);
    return true;
}

void SchedWatchdogSetRecord(bool enabled) { __atomic_store_n(&g_recordEnabled, uint32_t(enabled), __ATOMIC_RELEASE); }

bool SchedWatchdogRecordNow()
{
    const uint32_t cpu = SmpCurrentCpuIndex();
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    const bool ok = WriteRecord(stallrec::Reason::Test, cpu, ~0u, false, 0);
    __asm__ volatile("push %0; popfq" :: "r"(flags) : "memory");
    return ok;
}

void SchedWatchdogTestStall(uint32_t ms)
{
    // Needs a clock that advances with this CPU's interrupts off.
    if (ms > MaxThresholdMs || !ElapsedClockNsResolution()) return;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    const uint64_t end = ElapsedClockNs() + uint64_t(ms) * NsPerMs;
    while (ElapsedClockNs() < end) __asm__ volatile("pause" ::: "memory");
    __asm__ volatile("push %0; popfq" :: "r"(flags) : "memory");
}

namespace {
// QEMU-only self-test (fw_cfg opt/brook/sched-watchdog-test=hard): stall one
// CPU past the hard threshold once, so the escalation, the RAM record and the
// next boot's read-back can be proven without hardware. A boot that found a
// hard-stall record from its predecessor does not stall again.
// Past the hard threshold by the grace period plus 3 s of margin.
constexpr uint32_t SelfTestOverMs = uint32_t(HardGraceNs / NsPerMs) + 3000;
void SelfTestThread(void*)
{
    SchedulerSleepMs(5000);
    stallrec::Header h{};
    const uint8_t* payload = nullptr;
    if (StallRecordPrevious(h, payload) && h.reason == uint32_t(stallrec::Reason::HardStall)) {
        KPrintf("SCHED_WATCHDOG_SELFTEST previous hard record present; not stalling again\n");
        return;
    }
    const uint32_t hardMs = Load(g_hardMs);
    KPrintf("SCHED_WATCHDOG_SELFTEST stalling cpu %u for %u ms (hard %u ms)\n",
            SmpCurrentCpuIndex(), hardMs + SelfTestOverMs, hardMs);
    const uint64_t before = NowNs();
    SchedWatchdogTestStall(hardMs + SelfTestOverMs);
    const uint64_t after = NowNs();
    KPrintf("SCHED_WATCHDOG_SELFTEST stall returned after %lu ms (no escalation), events %lu\n",
            (unsigned long)((after - before) / NsPerMs), (unsigned long)__atomic_load_n(&g_sequence, __ATOMIC_ACQUIRE));
    for (uint32_t c = 0; c < SmpGetCpuCount() && c < MAX_CPUS; ++c) {
        const auto& st = g_cpu[c];
        KPrintf("SCHED_WATCHDOG_SELFTEST cpu %u idle %u progress_age_ms %lu tick_age_ms %lu scan_age_ms %lu reported %lu\n",
                c, unsigned(Load(st.idle)), (unsigned long)((after - Load(st.progressNs)) / NsPerMs),
                (unsigned long)((after - Load(st.lastTickNs)) / NsPerMs),
                (unsigned long)((after - Load(st.lastScanNs)) / NsPerMs), (unsigned long)Load(st.reportedNs));
    }
}
} // namespace

void SchedWatchdogBootStart()
{
    SchedWatchdogControl(1, true);
    const auto st = SchedWatchdogReadStatus();
    KPrintf("sched watchdog: on, threshold %u ms, hard %u ms action %s, record %s\n", st.thresholdMs, st.hardMs,
            HardActionName(uint8_t(st.hardAction)), StallRecordAvailable() ? "ram" : "unavailable");
    // The previous boot's record, one klog line per row: serial and lastlog
    // (whose own section repeats it) then hold it even without the bridge.
    static char previous[8192];
    const uint32_t n = SchedWatchdogFormatPrevious(previous, sizeof(previous));
    for (uint32_t start = 0, i = 0; i < n; ++i) {
        if (previous[i] != '\n') continue;
        previous[i] = 0;
        KPrintf("stall-record: %s\n", previous + start);
        start = i + 1;
    }
    char request[8]{};
    if (FwCfgReadFile("opt/brook/sched-watchdog-test", request, sizeof(request)) == 4 &&
        __builtin_memcmp(request, "hard", 4) == 0) {
        SchedWatchdogSetHard(2000, SchedWatchdogHardAction::Reset);
        if (Process* t = KernelThreadCreate("schedwd_test", SelfTestThread, nullptr, 2)) SchedulerAddProcess(t);
    }
}

bool SchedWatchdogPreviousSerial(const char*& text, uint32_t& bytes)
{
    stallrec::Header h{};
    const uint8_t* payload = nullptr;
    if (!StallRecordPrevious(h, payload)) return false;
    const auto* sum = reinterpret_cast<const SchedWatchdogRecordSummary*>(payload);
    if (sum->eventBytes != sizeof(SchedWatchdogEvent) || sum->cpuBytes != sizeof(SchedWatchdogRecordCpu) ||
        sum->cpuCount > MAX_CPUS) return false;
    const uint64_t at = ((sizeof(*sum) + 7) & ~uint64_t(7)) + sizeof(g_ring) +
                        uint64_t(sum->cpuCount) * sizeof(SchedWatchdogRecordCpu);
    if (at + sum->serialBytes > h.payloadBytes) return false;
    text = reinterpret_cast<const char*>(payload + at);
    bytes = sum->serialBytes;
    return true;
}

// lastlog: the previous boot's record as text (header, summary, events, CPUs;
// the serial tail is left to `sched watchdog previous`).
uint32_t SchedWatchdogFormatPrevious(char* out, uint32_t capacity)
{
    stallrec::Header h{};
    const uint8_t* payload = nullptr;
    if (!out || capacity < 2 || !StallRecordPrevious(h, payload)) return 0;
    uint32_t n = 0;
    auto put = [&](const Line& l) { for (uint32_t i = 0; i < l.n && n + 1 < capacity; ++i) out[n++] = l.buf[i]; };
    const auto* sum = reinterpret_cast<const SchedWatchdogRecordSummary*>(payload);
    Line l;
    l.str("previous boot stall record:"); l.kv("reason", h.reason); l.kv("sequence", h.sequence);
    l.kv("bytes", h.payloadBytes); l.kv("written_ms", h.writtenNs / NsPerMs);
    if (sum->eventBytes != sizeof(SchedWatchdogEvent) || sum->cpuBytes != sizeof(SchedWatchdogRecordCpu)) {
        l.str(" layout=foreign\n"); put(l); out[n] = 0; return n;
    }
    l.str(" build="); for (unsigned i = 0; i < sizeof(sum->build) && sum->build[i]; ++i) l.ch(sum->build[i]);
    l.kv("uptime_ms", sum->uptimeMs); l.kv("events", sum->events); l.kv("trigger_cpu", sum->triggerCpu);
    l.kv("stuck_cpu", sum->stuckCpu); l.kv("halted", sum->haltedCount); l.kv("ready_lock_busy", sum->readyLockBusy);
    l.kv("all_proc_lock_busy", sum->allProcLockBusy); l.kv("serial_bytes", sum->serialBytes);
    l.ch('\n'); put(l); l.n = 0;
    const uint64_t eventsAt = (sizeof(*sum) + 7) & ~uint64_t(7);
    const auto* events = reinterpret_cast<const SchedWatchdogEvent*>(payload + eventsAt);
    const uint64_t first = sum->events > RingSize ? sum->events - RingSize + 1 : 1;
    for (uint64_t seq = first; seq <= sum->events; ++seq) {
        const auto& e = events[RingSlot(seq - 1)];
        if (e.sequence != seq) continue;
        l.str("  event"); l.kv("n", seq); l.kv("cpu", e.cpu); l.kv("pid", e.pid);
        l.str(" comm="); for (unsigned i = 0; i < CommBytes && e.comm[i]; ++i) l.ch(e.comm[i]);
        const uint64_t end = e.endNs ? e.endNs : sum->nowNs;
        l.kv("ms", end > e.progressNs ? (end - e.progressNs) / NsPerMs : 0); l.kv("open", e.endNs == 0);
        l.kv("nmi", e.nmi); l.kx("rip", e.nmi == 2 ? e.rip : e.tickRip);
        if (e.nmi == 2) l.kv("irqs_off", (e.flags & 0x200) ? 0 : 1);
        l.str(" stack=");
        for (uint32_t i = 0; i < e.frames && i < MaxFrames; ++i) { if (i) l.ch(','); l.hex(e.trace[i]); }
        l.ch('\n'); put(l); l.n = 0;
    }
    const auto* cpus = reinterpret_cast<const SchedWatchdogRecordCpu*>(payload + eventsAt + RingSize * sizeof(SchedWatchdogEvent));
    for (uint32_t c = 0; c < sum->cpuCount && c < MAX_CPUS; ++c) {
        const auto& r = cpus[c];
        l.str("  cpu"); l.kv("n", c); l.kv("online", r.online); l.kv("idle", r.idle);
        l.kv("since_progress_ms", sum->nowNs > r.progressNs && r.progressNs ? (sum->nowNs - r.progressNs) / NsPerMs : 0);
        l.kv("since_tick_ms", sum->nowNs > r.lastTickNs && r.lastTickNs ? (sum->nowNs - r.lastTickNs) / NsPerMs : 0);
        l.kv("pid", r.pid); l.str(" comm="); for (unsigned i = 0; i < CommBytes && r.comm[i]; ++i) l.ch(r.comm[i]);
        l.kx("tick_rip", r.tickRip);
        if (r.halted) {
            l.kx("live_rip", r.haltRip); l.str(" stack=");
            for (uint32_t i = 0; i < r.frames && i < MaxFrames; ++i) { if (i) l.ch(','); l.hex(r.trace[i]); }
        }
        l.ch('\n'); put(l); l.n = 0;
    }
    out[n] = 0;
    return n;
}

bool SchedWatchdogRead(uint64_t sequence, SchedWatchdogEvent& out)
{
    if (!sequence) return false;
    const auto& e = g_ring[RingSlot(sequence - 1)];
    if (__atomic_load_n(&e.sequence, __ATOMIC_ACQUIRE) != sequence) return false;
    __builtin_memcpy(&out, &e, sizeof(out));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    // Re-read: a newer event may have reused the slot during the copy. Fields
    // the NMI or the stuck CPU fill later (capture, endNs) may still be racing.
    return __atomic_load_n(&e.sequence, __ATOMIC_RELAXED) == sequence;
}

} // namespace brook

// NMI context: plain stores only. Walks the RBP chain only inside the stuck
// task's kernel stack page that holds RSP (hard_lockup_model.h).
extern "C" void SchedWatchdogNmi(uint64_t cpu, const uint64_t* frame, uint64_t rbp)
{
    using namespace brook;
    using namespace brook::schedwd;
    if (cpu >= MAX_CPUS) return;
    auto& s = g_cpu[cpu];
    const uint64_t sequence = __atomic_exchange_n(&s.nmiSequence, uint64_t(0), __ATOMIC_ACQ_REL);
    if (!sequence) return;
    auto& e = g_ring[RingSlot(sequence - 1)];
    if (__atomic_load_n(&e.sequence, __ATOMIC_ACQUIRE) != sequence) return;
    e.rip = frame[0]; e.cs = frame[1]; e.flags = frame[2]; e.rsp = frame[3];
    uint32_t count = 0;
    if ((frame[1] & 3) == 0) {
        const uint64_t base = Load(s.stackBase), top = Load(s.stackTop);
        while (count < MaxFrames && hardlockup::FrameInsideStack(rbp, frame[3], base, top)) {
            const auto* onStack = reinterpret_cast<const uint64_t*>(rbp);
            if (onStack[1] < 0xffffffff80000000ull) break;  // kernel text only
            e.trace[count++] = onStack[1];
            if (onStack[0] <= rbp) break;
            rbp = onStack[0];
        }
    }
    e.frames = count;
    __atomic_store_n(&e.nmi, uint8_t(2), __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_nmiCaptured, 1, __ATOMIC_RELAXED);
}
