#include "fault_signal_log.h"

#include "apic.h"
#include "core_dump.h"
#include "fault_dump_policy.h"
#include "kprintf.h"
#include "process.h"
#include "scheduler.h"
#include "vfs.h"

namespace brook {
namespace {

constexpr unsigned QueueCapacity = 64;
constexpr unsigned GroupBurst = FaultDumpLimits::SignalBurst;
constexpr uint64_t WindowTicks = FaultDumpLimits::WindowMs; // scheduler/monotonic ticks are milliseconds

struct Report {
    uint64_t id, rip, address, offset;
    uint16_t pid, tid;
    int32_t code;
    uint8_t signal;
    FaultSignalSource source;
    bool handler, altstack;
    uint32_t suppressed; // this group's reports refused in its previous window
    char comm[25], module[49];
};

IrqSpinLock logLock;
FaultRateWindow rates[MAX_PROCESSES];
FaultRateWindow fatalRate;
uint64_t signalLogged, signalSuppressed, queueLost, fatalSummaries, fatalSuppressed;
bool verboseDumps;
Report reports[QueueCapacity];
unsigned head, length;
uint64_t nextId, lost;
bool sleeping;
Process* printer;

void CopyLogName(char* out, unsigned capacity, const char* text, unsigned limit, bool basename)
{
    if (!text) return;
    const char* begin = text;
    const char* end = text;
    while (static_cast<unsigned>(end - text) < limit && *end) {
        if (basename && *end == '/') begin = end + 1;
        ++end;
    }
    unsigned count = 0;
    for (; begin < end && count + 1 < capacity; ++begin) {
        const auto byte = static_cast<unsigned char>(*begin);
        out[count++] = byte >= 33 && byte <= 126 ? *begin : '_';
    }
    out[count] = 0;
}

bool Admit(const Process& task, uint32_t& suppressedBefore)
{
    if (task.tgid >= MAX_PROCESSES) return false;
    const uint64_t identity = task.isThread ? task.leaderIncarnation : task.incarnation;
    const uint64_t now = ApicTickCount();
    const auto flags = IrqSpinLockAcquire(&logLock);
    const auto decision = rates[task.tgid].Admit(identity, now, GroupBurst, WindowTicks);
    ++(decision.admitted ? signalLogged : signalSuppressed);
    IrqSpinLockRelease(&logLock, flags);
    suppressedBefore = decision.suppressedBefore;
    return decision.admitted;
}

void ResolveModule(const Process& task, Report& report)
{
    // Only inspect the current image. The target of a cross-task SIGABRT may
    // exec concurrently. Exception delivery cannot wait for its mapping lock.
    if (&task != ProcessCurrent() || !report.rip) return;
    auto* space = task.addressSpace;
    if (!space || !KRwLockTryWriteLock(&space->mutation)) return;
    const auto* range = MappingRangeFind(space->ranges, report.rip);
    if (range && !(range->dumpFlags & MappingSecret)) {
        const uint64_t relative = report.rip - range->begin;
        if (range->kind == MappingKind::File && range->backing && range->backing->fileVnode &&
            range->offset <= ~uint64_t{0} - relative) {
            const auto* file = range->backing->fileVnode;
            CopyLogName(report.module, sizeof(report.module), file->directoryPath, PathMax, true);
            report.offset = range->offset + relative;
        } else if (range->kind == MappingKind::Image && task.elf.baseAddress &&
                   report.rip >= task.elf.baseAddress &&
                   report.rip - task.elf.baseAddress < task.elf.allocatedSize) {
            const char* path = task.exePath[0] ? task.exePath : task.name;
            CopyLogName(report.module, sizeof(report.module), path, PathMax, true);
            report.offset = report.rip - task.elf.baseAddress;
        }
    }
    KRwLockWriteUnlock(&space->mutation);
}

const char* SourceName(FaultSignalSource source)
{
    switch (source) {
        case FaultSignalSource::Exception: return "fault";
        case FaultSignalSource::LegacyException: return "legacy";
        case FaultSignalSource::Delivery: return "return";
        case FaultSignalSource::DefaultSelf: return "default";
        case FaultSignalSource::DefaultSample: return "sample";
    }
    return "unknown";
}

void Worker(void*)
{
    auto* self = ProcessCurrent();
    for (;;) {
        const auto flags = IrqSpinLockAcquire(&logLock);
        if (!length) {
            sleeping = true;
            __atomic_store_n(&self->pendingWakeup, 0, __ATOMIC_RELEASE);
            IrqSpinLockRelease(&logLock, flags);
            SchedulerBlock(self);
            continue;
        }
        const Report report = reports[head];
        const uint64_t dropped = lost;
        lost = 0;
        --length;
        head = (head + 1) % QueueCapacity;
        IrqSpinLockRelease(&logLock, flags);
        if (dropped) KPrintf("FAULT_SIG_LOST queue=%lu\n", dropped);
        if (report.suppressed)
            KPrintf("FAULT_SIG_SUPPRESSED pid=%u count=%u window_ms=%lu\n", unsigned(report.pid),
                    unsigned(report.suppressed), WindowTicks);
        // Two bounded lines fit the 160-column kernel log ring independently.
        KPrintf("FAULT_SIG id=%lu pid=%u tid=%u sig=%u code=%d rip=0x%lx addr=0x%lx handler=%u altstack=%u via=%s\n",
                report.id, unsigned(report.pid), unsigned(report.tid), unsigned(report.signal), report.code,
                report.rip, report.address, unsigned(report.handler), unsigned(report.altstack), SourceName(report.source));
        KPrintf("FAULT_SIG_IMAGE id=%lu comm=%s module=%s offset=0x%lx\n", report.id,
                report.comm[0] ? report.comm : "unknown", report.module[0] ? report.module : "unknown", report.offset);
    }
}

} // namespace

void QueueFaultSignalLog(Process* task, int signal, int32_t code, uint64_t rip, uint64_t address,
                         bool handler, bool altstack, FaultSignalSource source)
{
    uint32_t suppressed = 0;
    if (!task || task->isKernelThread || (signal != 6 && !IsFaultClassSignal(signal)) || !Admit(*task, suppressed))
        return;
    Report report{};
    report.suppressed = suppressed;
    report.rip = rip;
    report.address = address;
    report.pid = task->tgid;
    report.tid = task->pid;
    report.code = code;
    report.signal = static_cast<uint8_t>(signal);
    report.source = source;
    report.handler = handler;
    report.altstack = altstack;
    if (task == ProcessCurrent()) {
        CopyLogName(report.comm, sizeof(report.comm), task->name, sizeof(task->name), false);
        ResolveModule(*task, report);
    } else {
        // Names may change across a concurrent exec. Read
        // bounded characters and sanitize them like other user-origin metadata.
        char name[sizeof(task->name)]{};
        for (unsigned i = 0; i < sizeof(name); ++i)
            name[i] = __atomic_load_n(task->name + i, __ATOMIC_RELAXED);
        CopyLogName(report.comm, sizeof(report.comm), name, sizeof(name), false);
    }

    const auto flags = IrqSpinLockAcquire(&logLock);
    Process* wake = nullptr;
    if (length == QueueCapacity) {
        ++lost;
        ++queueLost;
    } else {
        report.id = ++nextId;
        reports[(head + length) % QueueCapacity] = report;
        ++length;
        if (sleeping) {
            sleeping = false;
            wake = printer;
        }
    }
    IrqSpinLockRelease(&logLock, flags);
    if (wake) SchedulerUnblock(wake);
}

void QueueDefaultAbortLog(Process* task, int32_t code)
{
    const uint64_t space = __atomic_load_n(&task->coreRegisters.addressSpace, __ATOMIC_ACQUIRE);
    CoreRegisters registers{};
    const uint64_t rip = space && CoreDumpReadRegisters(task, space, registers) ? registers.rip : 0;
    QueueFaultSignalLog(task, 6, code, rip, 0, false, false,
        task == ProcessCurrent() ? FaultSignalSource::DefaultSelf : FaultSignalSource::DefaultSample);
}

bool FaultDumpVerbose() { return __atomic_load_n(&verboseDumps, __ATOMIC_RELAXED); }
void FaultDumpSetVerbose(bool on) { __atomic_store_n(&verboseDumps, on, __ATOMIC_RELAXED); }

FaultSummaryAdmission FaultFatalSummaryAdmit()
{
    const uint64_t now = ApicTickCount();
    const auto flags = IrqSpinLockAcquire(&logLock);
    const auto decision = fatalRate.Admit(1, now, FaultDumpLimits::FatalBurst, FaultDumpLimits::WindowMs);
    ++(decision.admitted ? fatalSummaries : fatalSuppressed);
    IrqSpinLockRelease(&logLock, flags);
    return {decision.admitted, decision.suppressedBefore};
}

FaultDumpStatus FaultDumpStatusRead()
{
    const auto flags = IrqSpinLockAcquire(&logLock);
    const FaultDumpStatus status{FaultDumpVerbose(), signalLogged, signalSuppressed, queueLost,
                                 fatalSummaries, fatalSuppressed};
    IrqSpinLockRelease(&logLock, flags);
    return status;
}

void StartFaultSignalLog()
{
    printer = KernelThreadCreate("fault_log", Worker, nullptr, 2);
    if (printer) SchedulerAddProcess(printer);
}

} // namespace brook
