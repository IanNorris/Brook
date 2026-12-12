#include "hard_lockup.h"
#include "hard_lockup_model.h"
#include "kernel_constinit.h"
#include "apic.h"
#include "boot_features.h"
#include "kprintf.h"
#include "process.h"
#include "scheduler.h"
#include "smp.h"
#if defined(BROOK_REGISTER_TEST_HOOKS)
#include "fw_cfg.h"
#include "kvmclock.h"
#endif

extern "C" {
uint8_t g_hardLockupNmiRequested;
bool HardLockupProbeRead(uint32_t msr, uint64_t* value);
bool HardLockupProbeWrite(uint32_t msr, uint64_t value);
extern char HardLockupReadInstruction, HardLockupWriteInstruction, HardLockupProbeFailed;
}

// Recover only at these exact, supervisor-only boot admission instructions.
// The NMI uses verified MSRs directly: a nested exception's IRET would unblock
// NMI while the outer invocation still occupies its IST stack.
__asm__(
    ".global HardLockupProbeRead, HardLockupReadInstruction\n"
    "HardLockupProbeRead:\n"
    "  movl %edi, %ecx\n"
    "HardLockupReadInstruction:\n"
    "  rdmsr\n"
    "  shlq $32, %rdx\n"
    "  orq %rdx, %rax\n"
    "  movq %rax, (%rsi)\n"
    "  movl $1, %eax\n"
    "  retq\n"
    ".global HardLockupProbeWrite, HardLockupWriteInstruction\n"
    "HardLockupProbeWrite:\n"
    "  movl %edi, %ecx\n"
    "  movq %rsi, %rdx\n"
    "  shrq $32, %rdx\n"
    "  movl %esi, %eax\n"
    "HardLockupWriteInstruction:\n"
    "  wrmsr\n"
    "  movl $1, %eax\n"
    "  retq\n"
    ".global HardLockupProbeFailed\n"
    "HardLockupProbeFailed:\n"
    "  xorl %eax, %eax\n"
    "  retq\n");

namespace brook {
namespace {
using namespace hardlockup;
constexpr uint32_t FixedCounterMsr = 0x309 + FixedCounter;
constexpr uint32_t FixedCtrlMsr = 0x38d, GlobalStatusMsr = 0x38e;
constexpr uint32_t GlobalCtrlMsr = 0x38f, GlobalClearMsr = 0x390;

enum class Admission : uint8_t { Pending, Declined, Armed };
struct alignas(64) State {
    uint64_t ticks, reload, stackBase, stackTop, savedCounter;
    uint32_t savedLvt;
    uint64_t consumed;
    uint8_t admission;
    bool reported;
    Heartbeat heartbeat;
    HardLockupSnapshot record;
};
BROOK_CONSTINIT State g_watchdog[MAX_CPUS]{};
bool g_admissionFailed, g_allArmed;
#if defined(BROOK_REGISTER_TEST_HOOKS)
bool g_testPending;
bool g_testRoute;
#endif

void Cpuid(uint32_t leaf, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d)
{
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
}

uint64_t ReadMsr(uint32_t reg)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(reg));
    return uint64_t(high) << 32 | low;
}

void WriteMsr(uint32_t reg, uint64_t value)
{
    __asm__ volatile("wrmsr" :: "c"(reg), "a"(uint32_t(value)), "d"(uint32_t(value >> 32)) : "memory");
}

bool Arm(State& state)
{
    uint32_t a, b, c, d;
    Cpuid(0, a, b, c, d);
    const bool intel = b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e;
    if (!intel || a < 0x0a) return false;
    Cpuid(1, a, b, c, d);
    if ((c & (1u << 31)) || !(d & (1u << 5))) return false; // no unqualified vPMU
    Cpuid(0x0a, a, b, c, d);
    const auto width = uint8_t((d >> 5) & 0xff);
    const auto counters = uint8_t(d & 31);
    const auto version = uint8_t(a & 0xff);
    const uint64_t cycles = uint64_t(ApicGetTscKhz()) * 1000;
    const auto maxLvt = ApicWatchdogMaxLvt();
    if (maxLvt < 4 || version < 2 || counters <= FixedCounter || width < 32 || width > 63)
        return false;
    const auto lvt = ApicWatchdogLvt();
    uint64_t global, fixed, overflow, previous;
    if (!(lvt & ApicMask) || !HardLockupProbeRead(GlobalCtrlMsr, &global) ||
        !HardLockupProbeRead(FixedCtrlMsr, &fixed) || !HardLockupProbeRead(GlobalStatusMsr, &overflow) ||
        !CanClaim(version, counters, width, maxLvt, intel, cycles, global, fixed, overflow, lvt) ||
        !HardLockupProbeRead(FixedCounterMsr, &previous)) return false;

    state.reload = ReloadValue(width, cycles);
    state.savedLvt = lvt;
    state.savedCounter = previous;
    // While the LVT is masked, prove all write sites that will be used in NMI.
    if (!HardLockupProbeWrite(GlobalClearMsr, FixedEnable) ||
        !HardLockupProbeWrite(FixedCounterMsr, state.reload)) return false;
    if (!HardLockupProbeWrite(FixedCtrlMsr, FixedControl)) {
        HardLockupProbeWrite(FixedCounterMsr, previous);
        return false;
    }
    if (!HardLockupProbeWrite(GlobalCtrlMsr, FixedEnable)) {
        HardLockupProbeWrite(FixedCtrlMsr, fixed);
        HardLockupProbeWrite(FixedCounterMsr, previous);
        return false;
    }
    state.heartbeat.latched = __atomic_load_n(&state.ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&state.admission, uint8_t(Admission::Armed), __ATOMIC_RELEASE);
    ApicSetWatchdogLvt(ApicNmi);
    return true;
}

void Disarm(State& state)
{
    // Publish non-ownership first, so a pending PMI cannot race restoration.
    __atomic_store_n(&state.admission, uint8_t(Admission::Declined), __ATOMIC_RELEASE);
    WriteMsr(GlobalCtrlMsr, 0);
    WriteMsr(FixedCtrlMsr, 0);
    WriteMsr(FixedCounterMsr, state.savedCounter);
    WriteMsr(GlobalClearMsr, FixedEnable);
    ApicSetWatchdogLvt(state.savedLvt);
}

void Capture(State& state, const uint64_t* frame, uint64_t rbp)
{
    auto& r = state.record;
    const uint64_t seq = __atomic_load_n(&r.sequence, __ATOMIC_RELAXED);
    __atomic_store_n(&r.sequence, seq + 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&r.rip, frame[0], __ATOMIC_RELAXED);
    __atomic_store_n(&r.rsp, frame[3], __ATOMIC_RELAXED);
    __atomic_store_n(&r.rbp, rbp, __ATOMIC_RELAXED);
    __atomic_store_n(&r.flags, frame[2], __ATOMIC_RELAXED);
    __atomic_store_n(&r.ticks, state.heartbeat.latched, __ATOMIC_RELAXED);
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    __atomic_store_n(&r.tsc, uint64_t(hi) << 32 | lo, __ATOMIC_RELAXED);
    uint32_t count = 0;
    if ((frame[1] & 3) == 0) {
        const auto base = __atomic_load_n(&state.stackBase, __ATOMIC_RELAXED);
        const auto top = __atomic_load_n(&state.stackTop, __ATOMIC_RELAXED);
        while (count < MaxFrames && FrameInsideStack(rbp, frame[3], base, top)) {
            const auto* onStack = reinterpret_cast<const uint64_t*>(rbp);
            if (onStack[1] < 0xffffffff80000000ull) break; // kernel text only
            __atomic_store_n(&r.trace[count++], onStack[1], __ATOMIC_RELAXED);
            if (onStack[0] <= rbp) break;
            rbp = onStack[0];
        }
    }
    __atomic_store_n(&r.frames, count, __ATOMIC_RELAXED);
    __atomic_store_n(&r.sequence, seq + 2, __ATOMIC_RELEASE);
}
} // namespace

bool HardLockupProbeFault(uint64_t rip, uint64_t& fixup)
{
    if (rip != reinterpret_cast<uint64_t>(&HardLockupReadInstruction) &&
        rip != reinterpret_cast<uint64_t>(&HardLockupWriteInstruction)) return false;
    fixup = reinterpret_cast<uint64_t>(&HardLockupProbeFailed);
    return true;
}

void HardLockupConfigure(bool requested)
{
    __atomic_store_n(&g_hardLockupNmiRequested, uint8_t(requested), __ATOMIC_RELEASE);
}

void HardLockupTick()
{
    if (!__atomic_load_n(&g_hardLockupNmiRequested, __ATOMIC_RELAXED) || !SchedulerIsRunning()) return;
#if defined(BROOK_REGISTER_TEST_HOOKS)
    if (__atomic_load_n(&g_testRoute, __ATOMIC_ACQUIRE)) return;
#endif
    const uint32_t cpu = SmpCurrentCpuIndex();
    if (cpu >= MAX_CPUS) return;
    auto& state = g_watchdog[cpu];
    auto admission = Admission(__atomic_load_n(&state.admission, __ATOMIC_RELAXED));
    if (__atomic_load_n(&g_admissionFailed, __ATOMIC_ACQUIRE)) {
        if (admission == Admission::Armed) Disarm(state);
        else __atomic_store_n(&state.admission, uint8_t(Admission::Declined), __ATOMIC_RELEASE);
        return;
    }
    if (admission == Admission::Pending) {
        if (!Arm(state)) {
            __atomic_store_n(&g_admissionFailed, true, __ATOMIC_RELEASE);
            __atomic_store_n(&state.admission, uint8_t(Admission::Declined), __ATOMIC_RELEASE);
            return;
        }
        admission = Admission::Armed;
    }
    if (admission != Admission::Armed) return;
    auto* task = SchedulerGetCpuProcess(cpu);
    __atomic_store_n(&state.stackBase, task ? task->kernelStackBase : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&state.stackTop, task ? task->kernelStackTop : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&state.ticks, state.ticks + 1, __ATOMIC_RELEASE);
}

extern "C" void HardLockupNmi(uint64_t cpu, const uint64_t* frame, uint64_t rbp)
{
    if (cpu >= MAX_CPUS) return;
    auto& state = g_watchdog[cpu];
#if defined(BROOK_REGISTER_TEST_HOOKS)
    if (cpu == 0 && __atomic_exchange_n(&g_testPending, false, __ATOMIC_ACQ_REL)) {
        Capture(state, frame, rbp);
        return;
    }
#endif
    if (Admission(__atomic_load_n(&state.admission, __ATOMIC_ACQUIRE)) != Admission::Armed ||
        !(ReadMsr(GlobalStatusMsr) & FixedEnable)) return;
    if (__atomic_load_n(&g_admissionFailed, __ATOMIC_ACQUIRE)) {
        Disarm(state);
        return;
    }
    if (__atomic_load_n(&g_allArmed, __ATOMIC_ACQUIRE) &&
        state.heartbeat.Observe(__atomic_load_n(&state.ticks, __ATOMIC_ACQUIRE)))
        Capture(state, frame, rbp);
    WriteMsr(GlobalCtrlMsr, 0);
    WriteMsr(FixedCounterMsr, state.reload);
    WriteMsr(GlobalClearMsr, FixedEnable);
    // The performance-counter LVT masks itself on delivery. Do this after
    // sealing the record in case LAPIC access also stalls.
    ApicSetWatchdogLvt(ApicNmi);
    WriteMsr(GlobalCtrlMsr, FixedEnable);
}

bool HardLockupRead(uint32_t cpu, HardLockupSnapshot& sample)
{
    if (cpu >= MAX_CPUS) return false;
    const auto& record = g_watchdog[cpu].record;
    const auto seq = __atomic_load_n(&record.sequence, __ATOMIC_ACQUIRE);
    if (!seq || (seq & 1)) return false;
    sample.sequence = seq;
    sample.rip = __atomic_load_n(&record.rip, __ATOMIC_RELAXED);
    sample.rsp = __atomic_load_n(&record.rsp, __ATOMIC_RELAXED);
    sample.rbp = __atomic_load_n(&record.rbp, __ATOMIC_RELAXED);
    sample.flags = __atomic_load_n(&record.flags, __ATOMIC_RELAXED);
    sample.tsc = __atomic_load_n(&record.tsc, __ATOMIC_RELAXED);
    sample.ticks = __atomic_load_n(&record.ticks, __ATOMIC_RELAXED);
    sample.frames = __atomic_load_n(&record.frames, __ATOMIC_RELAXED);
    if (sample.frames > MaxFrames) return false;
    for (unsigned i = 0; i < sample.frames; ++i)
        sample.trace[i] = __atomic_load_n(&record.trace[i], __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&record.sequence, __ATOMIC_RELAXED) == seq;
}

void HardLockupHarvest()
{
    if (!__atomic_load_n(&g_hardLockupNmiRequested, __ATOMIC_ACQUIRE)) return;
    const uint32_t expected = SmpGetCpuCount();
    uint32_t armed = 0;
    for (unsigned cpu = 0; cpu < expected && cpu < MAX_CPUS; ++cpu) {
        auto& state = g_watchdog[cpu];
        const auto admission = Admission(__atomic_load_n(&state.admission, __ATOMIC_ACQUIRE));
        if (admission == Admission::Armed) ++armed;
        if (!state.reported && admission != Admission::Pending) {
            state.reported = true;
            KPrintf("hard-lockup: cpu=%u %s\n", cpu,
                    admission == Admission::Armed ? "PMU NMI armed" : "PMU NMI unavailable or occupied");
        }
        HardLockupSnapshot sample{};
        if (!HardLockupRead(cpu, sample) || sample.sequence == state.consumed) continue;
        state.consumed = sample.sequence;
        KPrintf("hard-lockup: cpu=%u rip=%lx rsp=%lx rbp=%lx flags=%lx tsc=%lu ticks=%lu frames=%u\n",
                cpu, sample.rip, sample.rsp, sample.rbp, sample.flags, sample.tsc, sample.ticks, sample.frames);
        for (unsigned i = 0; i < sample.frames; ++i)
            KPrintf("hard-lockup: cpu=%u frame=%u rip=%lx\n", cpu, i, sample.trace[i]);
    }
    if (expected && armed == expected && !__atomic_load_n(&g_admissionFailed, __ATOMIC_ACQUIRE) &&
        !__atomic_exchange_n(&g_allArmed, true, __ATOMIC_ACQ_REL)) {
        BootFeatureApplied("nmi-hard-lockup");
        KPrintf("hard-lockup: admitted %u CPUs (one reference-cycle sample/active second)\n", armed);
    }
}
#if defined(BROOK_REGISTER_TEST_HOOKS)
namespace {
uint64_t TestReadTsc()
{
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high));
    return uint64_t(high) << 32 | low;
}

[[gnu::noinline]] void SendFixtureNmi(void*)
{
    const auto* cpu = SmpGetCpu(0);
    if (!cpu || !cpu->online || SmpCurrentCpuIndex() != 0) return;
    auto& state = g_watchdog[0];
    const auto* task = SchedulerGetCpuProcess(0);
    state.stackBase = task->kernelStackBase;
    state.stackTop = task->kernelStackTop;
    const uint64_t limit = uint64_t(ApicGetTscKhz()) * 5;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    __atomic_store_n(&g_testPending, true, __ATOMIC_RELEASE);
    const bool sent = ApicSendNmiBounded(cpu->apicId);
    const uint64_t started = TestReadTsc();
    while (sent && __atomic_load_n(&g_testPending, __ATOMIC_ACQUIRE) && TestReadTsc() - started < limit)
        __asm__ volatile("pause");
    __atomic_store_n(&g_testPending, false, __ATOMIC_RELEASE);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    HardLockupSnapshot snapshot{};
    const bool recorded = HardLockupRead(0, snapshot);
    const bool valid = sent && recorded && snapshot.rip && snapshot.rsp && snapshot.frames && !(snapshot.flags & 0x200);
    KPrintf("HARD_LOCKUP_QEMU_%s cpu=0 if=%u frames=%u vpmu=excluded\n",
            valid ? "PASS" : "FAIL", unsigned((snapshot.flags >> 9) & 1), snapshot.frames);
}
}

void HardLockupQemuSelfTestStart()
{
    char enabled[2]{};
    if (!KvmClockAvailable() || !ApicGetTscKhz() ||
        FwCfgReadFile("opt/nmi-hard-lockup-selftest", enabled, sizeof(enabled)) != 1 || enabled[0] != '1') return;
    auto* task = KernelThreadCreate("hard-lockup-test", SendFixtureNmi, nullptr);
    if (!task) return;
    task->cpuAffinity = 0;
    // This VM fixture routes only the test NMI; it never arms PMU registers.
    // Publish the route before enabling the common NMI handler and thread.
    __atomic_store_n(&g_testRoute, true, __ATOMIC_RELEASE);
    HardLockupConfigure(true);
    SchedulerAddProcess(task);
}
#endif
} // namespace brook
