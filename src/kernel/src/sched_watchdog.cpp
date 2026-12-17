#include "sched_watchdog.h"
#include "hard_lockup_model.h"
#include "apic.h"
#include "process.h"
#include "scheduler.h"
#include "smp.h"
#include "tsc_clock.h"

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
    uint8_t idle;
};

CpuState g_cpu[MAX_CPUS];
SchedWatchdogEvent g_ring[RingSize];
uint32_t g_enabled;
uint32_t g_thresholdMs = DefaultThresholdMs;
uint64_t g_sequence;  // events recorded (last sequence)
uint64_t g_nmiSent, g_nmiCaptured, g_nmiFailed;

uint64_t NowNs() { return TscClockAvailable() ? TscClockReadNs() : ApicTickCount() * NsPerMs; }

template<class T> T Load(const T& v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
template<class T> void Store(T& v, T x) { __atomic_store_n(&v, x, __ATOMIC_RELAXED); }

void Stamp(CpuState& s, uint64_t now)
{
    Store(s.progressNs, now);
    const uint64_t open = Load(s.openSequence);
    if (!open) return;
    Store(s.openSequence, uint64_t(0));
    auto& event = g_ring[RingSlot(open - 1)];
    if (Load(event.sequence) == open) Store(event.endNs, now);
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
    if (now - Load(s.lastScanNs) < ScanIntervalNs) return;
    Store(s.lastScanNs, now);
    Scan(cpu, now, previousTick && now > previousTick ? now - previousTick : 0);
}

void SchedWatchdogProgress()
{
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu < MAX_CPUS) Stamp(g_cpu[cpu], NowNs());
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
    return {__atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE) != 0, Load(g_thresholdMs),
            __atomic_load_n(&g_sequence, __ATOMIC_ACQUIRE), Load(g_nmiSent), Load(g_nmiCaptured), Load(g_nmiFailed)};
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
