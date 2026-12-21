// fault_guard.cpp -- triple-fault hardening and breadcrumbs (fault_guard.h,
// fault_guard_model.h). Built -mgeneral-regs-only: the #DF/#MC handlers and
// the LAPIC timer call into this file.
#include "fault_guard.h"
#include "compat_census.h"
#include "fw_cfg.h"
#include "gdt.h"
#include "idt.h"
#include "kprintf.h"
#include "last_gasp.h"
#include "lastlog.h"
#include "net.h"
#include "panic.h"
#include "process.h"
#include "sched_watchdog.h"
#include "scheduler.h"
#include "serial.h"
#include "shell.h"
#include "smp.h"
#include "string.h"
#include "tsc_clock.h"
#include "memory/address_space.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"

namespace brook {

void TlbEpochFlushLocal();  // apic.cpp: service the PMM-drain TLB epoch while spinning

using namespace faultguard;

namespace {

constexpr uint64_t NsPerMs = 1000000ull;
constexpr uint64_t CheckIntervalNs = 1000ull * NsPerMs;
constexpr uint32_t MaxSpaceFindings = 4;
constexpr uint32_t IdtrBad = 1u << 11;  // next to the GdtIntegrityBit values

CrumbRing g_rings[MAX_CPUS];
volatile uint8_t g_ready;        // FaultGuardBootStart done
volatile uint8_t g_enabled = 1;  // CR3 guard and periodic checks (crumbs are always on)
uint64_t g_kernelRoot;

// Master kernel-half snapshot, double-buffered: the global pass writes the
// inactive copy and publishes it; readers (context switch) use the active one.
KernelSlots g_slotBuffers[2];
volatile uint32_t g_slotActive;
const KernelSlots& ActiveSlots() { return g_slotBuffers[__atomic_load_n(&g_slotActive, __ATOMIC_ACQUIRE) & 1]; }

struct Counters {
    uint64_t cr3Checks, cr3Rejects, rootFrees, passes, cpuFindings, idtRepairs,
             masterChanges, spaceRepairs, spaceSkips, mcEvents;
} g_count;
void Bump(uint64_t& c, uint64_t n = 1) { __atomic_add_fetch(&c, n, __ATOMIC_RELAXED); }
uint64_t Read(const uint64_t& c) { return __atomic_load_n(&c, __ATOMIC_RELAXED); }

uint64_t g_cpuCheckNs[MAX_CPUS];
uint32_t g_cpuBits[MAX_CPUS];
uint64_t g_globalNs;
volatile uint32_t g_mcOwner;  // cpu + 1 of the CPU that halted for a fatal #MC

uint64_t ReadCr3() { uint64_t v; __asm__ volatile("mov %%cr3, %0" : "=r"(v)); return v; }

uint64_t Rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t(hi) << 32) | lo;
}
void Wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" :: "c"(msr), "a"(uint32_t(v)), "d"(uint32_t(v >> 32)));
}

const volatile uint64_t* RootView(uint64_t root)
{
    const uint64_t frame = root & Cr3FrameMask;
    const uint64_t end = VmmDirectMapEnd();
    if (!frame || (end && frame >= end)) return nullptr;
    return reinterpret_cast<const volatile uint64_t*>(PhysToVirt(PhysicalAddress(frame)).raw());
}

void CrumbLine(CompatText& t, uint32_t cpu, const CrumbEntry& e, uint64_t now)
{
    t.str("crumb cpu="); t.num(cpu);
    t.str(" t_ms="); if (e.ns) t.num(e.ns / NsPerMs); else t.str("?");
    if (now && e.ns && now >= e.ns) { t.str(" age_ms="); t.num((now - e.ns) / NsPerMs); }
    t.str(" kind="); t.str(CrumbName(e.kind));
    t.str(" pid="); t.num(e.pid); t.str(" other="); t.num(e.otherPid);
    t.str(" a="); t.num(e.a, true); t.str(" b="); t.num(e.b, true); t.str("\n");
}

void SerialPutsLine(const char* s) { SerialPuts(s); }

// Spin until lastlog has a record cut after `target`, at most FlushWaitNs.
bool WaitForLastLog(uint64_t target)
{
    if (!LastLogReady()) return false;
    const uint64_t start = ElapsedClockNs();
    while (ElapsedClockNs() - start < FlushWaitNs) {
        if (FlushDone(LastLogPersistedSerial(), target)) return true;
        TlbEpochFlushLocal();
        __asm__ volatile("pause" ::: "memory");
    }
    return FlushDone(LastLogPersistedSerial(), target);
}

[[noreturn]] void Cr3Reject(uint32_t cpu, const Process* from, const Process* to, uint64_t cr3,
                            uint64_t taskRoot, Cr3Verdict verdict, int slot)
{
    Bump(g_count.cr3Rejects);
    FaultGuardCrumb(cpu, Crumb::Cr3Reject, to->pid, from ? from->pid : 0, cr3, uint64_t(verdict));
    const auto& slots = ActiveSlots();
    const auto* view = RootView(cr3);
    const int index = slot >= 0 ? int(slots.slot[slot].index) : -1;  // PML4 index, -1: none
    SerialPrintf("FAULT_GUARD cr3_reject cpu=%u verdict=%s cr3=0x%lx task_root=0x%lx kernel_root=0x%lx "
                 "tag=%u pid=%u comm=%s from_pid=%u slot=%d entry=0x%lx master=0x%lx\n",
                 cpu, Cr3VerdictName(verdict), cr3, taskRoot, g_kernelRoot,
                 unsigned(PmmGetTag(PhysicalAddress(cr3 & Cr3FrameMask))), unsigned(to->pid), to->name,
                 from ? unsigned(from->pid) : 0u, index,
                 view && index >= 0 ? uint64_t(view[index]) : 0ull,
                 slot >= 0 ? slots.slot[slot].value : 0ull);
    FaultGuardFatal("refused to load a page-table root that would fault (see cr3_reject)");
}

// ---- periodic check -------------------------------------------------------

struct SpaceScan {
    const KernelSlots* slots;
    const volatile uint64_t* master;
    uint32_t spaces, repairs, reported;
    struct Finding { uint64_t identity, root, entry, master; uint16_t pid, index; } findings[MaxSpaceFindings];
};

void ScanSpace(AddressSpaceState* space, void* context)
{
    auto& scan = *static_cast<SpaceScan*>(context);
    if (space->kernel) return;
    ++scan.spaces;
    auto* pml4 = const_cast<volatile uint64_t*>(RootView(space->pageTable.pml4.raw()));
    if (!pml4) return;
    for (uint32_t i = 0; i < scan.slots->count; ++i) {
        const uint16_t index = scan.slots->slot[i].index;
        const uint64_t master = scan.master[index];
        const uint64_t entry = pml4[index];
        if (!((entry ^ master) & Pml4CompareMask)) continue;
        if (scan.reported < MaxSpaceFindings)
            scan.findings[scan.reported++] = {space->identity, space->pageTable.pml4.raw(), entry, master,
                                              space->allocationPid, index};
        // The kernel half is shared and supervisor-only: restoring the master
        // entry cannot widen any access; leaving it wrong faults the next
        // kernel access in this address space (with luck a #PF, at worst a
        // triple fault while delivering one).
        pml4[index] = master;
        ++scan.repairs;
    }
}

void ReportCpu(uint32_t cpu, uint32_t bits)
{
    Bump(g_count.cpuFindings);
    FaultGuardCrumb(cpu, Crumb::Integrity, 0, 0, 1, bits);
    SerialPrintf("FAULT_GUARD integrity cpu=%u bits=0x%x%s%s%s%s%s%s%s%s%s%s%s%s\n", cpu, bits,
                 bits & GdtBadIstDoubleFault ? " tss_ist_df" : "", bits & GdtBadIstNmi ? " tss_ist_nmi" : "",
                 bits & GdtBadIstMachineCheck ? " tss_ist_mc" : "", bits & GdtCanaryDoubleFault ? " canary_df" : "",
                 bits & GdtCanaryNmi ? " canary_nmi" : "", bits & GdtCanaryMachineCheck ? " canary_mc" : "",
                 bits & GdtCanaryBootStack ? " canary_boot_stack" : "",
                 bits & GdtBadKernelSegments ? " gdt_kernel_segments" : "",
                 bits & GdtBadTssDescriptor ? " gdt_tss_descriptor" : "", bits & GdtBadGdtr ? " gdtr" : "",
                 bits & GdtBadTr ? " tr" : "", bits & IdtrBad ? " idtr" : "");
}

void GlobalPass(uint32_t cpu)
{
    Bump(g_count.passes);
    bool finding = false;
    uint32_t first = 0;
    if (const uint32_t bad = IdtIntegrityCheck(true, &first)) {
        Bump(g_count.idtRepairs, bad);
        FaultGuardCrumb(cpu, Crumb::Integrity, 0, 0, 2, first);
        SerialPrintf("FAULT_GUARD integrity idt entries=%u first_vector=%u repaired_from_shadow=1\n", bad, first);
        finding = true;
    }
    const auto* master = RootView(g_kernelRoot);
    if (!master) return;
    KernelSlots current{};
    KernelSlotsBuild(master, current);
    const uint32_t active = __atomic_load_n(&g_slotActive, __ATOMIC_ACQUIRE) & 1;
    const KernelSlots& previous = g_slotBuffers[active];
    if (!KernelSlotsEqual(current, previous)) {
        // New present entries are legitimate (a kernel mapping in a fresh
        // 512 GiB slot) but are missing from every address space created
        // before them; a changed or vanished entry is corruption.
        Bump(g_count.masterChanges);
        FaultGuardCrumb(cpu, Crumb::Integrity, 0, 0, 3, current.count);
        SerialPrintf("FAULT_GUARD integrity kernel_pml4 slots %u->%u overflow=%u\n",
                     previous.count, current.count, unsigned(current.overflow));
        for (uint32_t i = 0; i < current.count; ++i) {
            uint64_t before = 0;
            for (uint32_t j = 0; j < previous.count; ++j)
                if (previous.slot[j].index == current.slot[i].index) before = previous.slot[j].value;
            if ((before ^ current.slot[i].value) & Pml4CompareMask)
                SerialPrintf("FAULT_GUARD integrity kernel_pml4 slot=%u old=0x%lx new=0x%lx\n",
                             unsigned(current.slot[i].index), before, current.slot[i].value);
        }
        g_slotBuffers[active ^ 1] = current;
        __atomic_store_n(&g_slotActive, active ^ 1, __ATOMIC_RELEASE);
        finding = true;
    }
    SpaceScan scan{};
    scan.slots = &ActiveSlots();
    scan.master = master;
    if (!AddressSpaceVisitPublished(ScanSpace, &scan)) {
        Bump(g_count.spaceSkips);
    } else if (scan.repairs) {
        Bump(g_count.spaceRepairs, scan.repairs);
        FaultGuardCrumb(cpu, Crumb::Integrity, 0, 0, 4, scan.repairs);
        SerialPrintf("FAULT_GUARD integrity user_kernel_half repaired=%u spaces=%u\n", scan.repairs, scan.spaces);
        for (uint32_t i = 0; i < scan.reported; ++i) {
            const auto& f = scan.findings[i];
            SerialPrintf("FAULT_GUARD integrity user_kernel_half identity=%lu pid=%u root=0x%lx slot=%u "
                         "entry=0x%lx master=0x%lx\n", f.identity, unsigned(f.pid), f.root, unsigned(f.index),
                         f.entry, f.master);
        }
        finding = true;
    }
    if (finding) LastLogRequestFlush();
}

// ---- self-tests (QEMU, fw_cfg opt/brook/fault-guard-test) -------------------

char g_testMode[16];

// Self-test only: recurses until the guard page (the stop condition is never
// met in practice; it keeps the compiler from proving infinite recursion).
volatile uint32_t g_recurseLimit = ~0u;
__attribute__((noinline)) void Recurse(volatile uint32_t depth)
{
    volatile char pad[2048];
    pad[0] = static_cast<char>(depth);
    if (depth < g_recurseLimit) Recurse(depth + 1);
    pad[1] = pad[0];
}

// Returns the number of fault lines the previous boot's RAM record carried.
uint32_t ReportPreviousBoot()
{
    const char* text = nullptr;
    uint32_t bytes = 0;
    if (!SchedWatchdogPreviousSerial(text, bytes)) return 0;
    uint32_t shown = 0;
    for (uint32_t start = 0, i = 0; i < bytes && shown < 48; ++i) {
        if (text[i] != '\n') continue;
        const char* line = text + start;
        const uint32_t length = i - start;
        start = i + 1;
        auto has = [&](const char* needle) {
            const uint32_t n = static_cast<uint32_t>(strlen(needle));
            for (uint32_t k = 0; k + n <= length; ++k)
                if (!memcmp(line + k, needle, n)) return true;
            return false;
        };
        if (has("fault guard: previous boot")) continue;  // our own report of the boot before
        if (!has("FAULT_GUARD") && !has("#DF") && !has("Machine Check") && !has("crumb cpu=")) continue;
        char copy[200];
        const uint32_t n = length < sizeof(copy) - 1 ? length : uint32_t(sizeof(copy) - 1);
        memcpy(copy, line, n);
        copy[n] = 0;
        KPrintf("fault guard: previous boot: %s\n", copy);
        ++shown;
    }
    KPrintf("fault guard: previous boot record carried %u fault lines\n", shown);
    return shown;
}

void StressScript(uint32_t round)
{
    // Process churn: fork/exec/exit, background children killed mid-flight,
    // and nested subshells whose whole group is killed.
    static const char* const Scripts[] = {
        "run /boot/bin/busybox sh -c \"i=0; while [ $i -lt 400 ]; do /boot/bin/busybox true; i=$((i+1)); done\"",
        "run /boot/bin/busybox sh -c \"i=0; while [ $i -lt 150 ]; do /boot/bin/busybox sleep 5 & p=$!; "
        "/boot/bin/busybox sleep 0; kill -9 $p; i=$((i+1)); done; wait\"",
        "run /boot/bin/busybox sh -c \"i=0; while [ $i -lt 100 ]; do ( /boot/bin/busybox sleep 5 & "
        "/boot/bin/busybox sleep 5 & /boot/bin/busybox sleep 5 & wait ) & p=$!; kill -9 $p; i=$((i+1)); done; wait\"",
    };
    const char* script = Scripts[round % (sizeof(Scripts) / sizeof(Scripts[0]))];
    const int pid = ShellLaunchCommand(script);
    if (pid <= 0) { KPrintf("FAULT_GUARD_SELFTEST stress round %u launch failed %d\n", round, pid); return; }
    const uint64_t start = ElapsedClockNs();
    while (ProcessFindByPid(static_cast<uint16_t>(pid)) && ElapsedClockNs() - start < 600ull * 1000 * NsPerMs)
        SchedulerSleepMs(200);
    KPrintf("FAULT_GUARD_SELFTEST stress round %u pid %d done in %lu ms\n", round, pid,
            (unsigned long)((ElapsedClockNs() - start) / NsPerMs));
}

void SelfTestThread(void*)
{
    SchedulerSleepMs(4000);
    const char* mode = g_testMode;
    KPrintf("FAULT_GUARD_SELFTEST mode=%s cpu=%u\n", mode, SmpCurrentCpuIndex());
    if (!strcmp(mode, "df")) {
        // Overflow this thread's kernel stack into its guard page: the #PF
        // cannot be pushed, so the CPU raises #DF on IST1.
        Recurse(0);
    } else if (!strcmp(mode, "rsp")) {
        // A kernel RSP that cannot be pushed to: the #UD below cannot be
        // delivered (#SS -> #SS) and the CPU raises #DF on IST1.
        __asm__ volatile("cli; movabs $0x8000000000001000, %%rax; mov %%rax, %%rsp; ud2" ::: "rax", "memory");
    } else if (!strcmp(mode, "sysret")) {
        // The Intel SYSRET hazard: a non-canonical RCX makes SYSRET #GP at
        // CPL0 on whatever RSP is loaded, here the user RSP (the syscall
        // exit path refuses such an RCX; this is what it guards). The user
        // RSP is an address no kernel root maps (the kernel root keeps the
        // low identity map, so a low RSP would just be written through), so
        // the #GP push faults and the CPU raises #DF on IST1. On AMD the
        // #GP is taken at CPL3 instead and kills this kernel thread.
        __asm__ volatile("cli; movabs $0x00007ff000001000, %%rax; mov %%rax, %%rsp; "
                         "movabs $0x0000800000000000, %%rcx; mov $0x2, %%r11; sysretq"
                         ::: "rax", "rcx", "r11", "memory");
    } else if (!strcmp(mode, "triple")) {
        // A real triple fault: an empty IDT makes int3 #GP, the #GP #DF, the
        // #DF a shutdown. No handler runs; only the last-gasp ring survives.
        if (LastGaspPreviousClass() == lastgasp::ResetClass::Silent) {
            KPrintf("FAULT_GUARD_SELFTEST triple already ran (previous boot silent); not repeating\n");
            return;
        }
        LastGaspEvent(SmpCurrentCpuIndex(), lastgasp::Event::Test, 0, 0, 0x7121e, 0);
        SchedulerSleepMs(50);  // a few more ticks into the ring
        struct __attribute__((packed)) { uint16_t limit; uint64_t base; } empty{0, 0};
        __asm__ volatile("cli; lidt %0; int3" :: "m"(empty) : "memory");
    } else if (!strcmp(mode, "mc")) {
        // Software #MC (MCIP clear): runs the real handler on IST3.
        __asm__ volatile("int $18");
        KPrintf("FAULT_GUARD_SELFTEST mc returned (unexpected)\n");
    } else if (!strcmp(mode, "cr3")) {
        // A frame that is not a page table, offered as a root to load: the
        // same decision and reject path a context switch takes.
        const uint64_t bogus = PmmAllocPage(MemTag::KernelData, KernelPid).raw();
        const Process* self = ProcessCurrent();
        const uint64_t taskRoot = self->addressSpace ? self->addressSpace->pageTable.pml4.raw() : 0;
        const Cr3Inputs in{bogus, g_kernelRoot, taskRoot,
                           PmmGetTag(PhysicalAddress(bogus)) == MemTag::PageTable, RootView(bogus)};
        int slot = -1;
        const Cr3Verdict verdict = Cr3Check(in, ActiveSlots(), &slot);
        KPrintf("FAULT_GUARD_SELFTEST cr3 verdict=%s\n", Cr3VerdictName(verdict));
        __asm__ volatile("cli");
        if (verdict != Cr3Verdict::Ok) Cr3Reject(SmpCurrentCpuIndex(), self, self, bogus, taskRoot, verdict, slot);
        __asm__ volatile("sti");
        KPrintf("FAULT_GUARD_SELFTEST cr3 not rejected (unexpected)\n");
    } else if (!strcmp(mode, "free")) {
        // Every CPU running a kernel thread has this root loaded.
        FaultGuardRootFree(g_kernelRoot);
        KPrintf("FAULT_GUARD_SELFTEST free not rejected (unexpected)\n");
    } else if (!strcmp(mode, "idt")) {
        IdtFaultGuardTestCorrupt(47);                              // spurious vector, never raised
        if (Tss64* tss = GdtGetTss(0)) tss->ist[IST_MACHINE_CHECK - 1] ^= 0x1000;  // repaired within 1 s
        if (SmpGetCpuCount() > 1) {
            uint64_t base = 0, end = 0;
            (void)GdtMachineCheckStackBounds(1, base, end);
            reinterpret_cast<volatile uint64_t*>(base)[0] ^= 1;   // canary only
        }
        SchedulerSleepMs(3000);
        KPrintf("FAULT_GUARD_SELFTEST idt passes=%lu cpu_findings=%lu idt_repairs=%lu\n",
                (unsigned long)Read(g_count.passes), (unsigned long)Read(g_count.cpuFindings),
                (unsigned long)Read(g_count.idtRepairs));
    } else if (!strcmp(mode, "stress")) {
        for (uint32_t round = 0; round < 24; ++round) StressScript(round);
        KPrintf("FAULT_GUARD_SELFTEST stress complete cr3_checks=%lu rejects=%lu root_frees=%lu passes=%lu "
                "space_repairs=%lu skips=%lu\n",
                (unsigned long)Read(g_count.cr3Checks), (unsigned long)Read(g_count.cr3Rejects),
                (unsigned long)Read(g_count.rootFrees), (unsigned long)Read(g_count.passes),
                (unsigned long)Read(g_count.spaceRepairs), (unsigned long)Read(g_count.spaceSkips));
    }
}

} // namespace

// ---- public -----------------------------------------------------------------

void FaultGuardCrumb(uint32_t cpu, Crumb kind, uint32_t pid, uint32_t otherPid, uint64_t a, uint64_t b, bool clock)
{
    if (cpu >= MAX_CPUS) return;
    CrumbEntry e{};
    e.ns = clock ? ElapsedClockNs() : 0;
    e.a = a; e.b = b; e.pid = pid; e.otherPid = otherPid;
    e.kind = static_cast<uint8_t>(kind);
    CrumbPush(g_rings[cpu], e);
    // Mirror into the reset-surviving ring (same kind numbers 1-9).
    LastGaspEvent(cpu, static_cast<lastgasp::Event>(kind), pid, otherPid, a, b);
}

void FaultGuardBeforeLoad(uint32_t cpu, const Process* from, const Process* to, bool exiting)
{
    const uint64_t loaded = ReadCr3();
    const uint64_t next = to->savedCtx.cr3;
    if (exiting && from) FaultGuardCrumb(cpu, Crumb::Exit, from->pid, to->pid, next, loaded);
    if ((next & Cr3FrameMask) == (loaded & Cr3FrameMask)) return;
    FaultGuardCrumb(cpu, Crumb::Switch, to->pid, from ? from->pid : 0, next, loaded);
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || !__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    Bump(g_count.cr3Checks);
    const AddressSpaceState* space = to->addressSpace;
    const uint64_t taskRoot = space ? space->pageTable.pml4.raw() : 0;
    const Cr3Inputs in{next, g_kernelRoot, taskRoot,
                       PmmGetTag(PhysicalAddress(next & Cr3FrameMask)) == MemTag::PageTable, RootView(next)};
    const auto& slots = ActiveSlots();
    int slot = -1;
    Cr3Verdict verdict = Cr3Check(in, slots, &slot);
    if (verdict == Cr3Verdict::KernelHalf && slot >= 0) {
        // The snapshot can trail a legitimate master change by up to a second:
        // decide against the live master entry.
        const auto* master = RootView(g_kernelRoot);
        const uint16_t index = slots.slot[slot].index;
        if (master && !((in.pml4[index] ^ master[index]) & Pml4CompareMask)) verdict = Cr3Verdict::Ok;
    }
    if (verdict != Cr3Verdict::Ok) Cr3Reject(cpu, from, to, next, taskRoot, verdict, slot);
}

void FaultGuardRootFree(uint64_t root)
{
    root &= Cr3FrameMask;
    const uint32_t self = SmpCurrentCpuIndex();
    const uint64_t loaded = ReadCr3();
    FaultGuardCrumb(self, Crumb::RootFree, 0, 0, root, loaded);
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || !__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    Bump(g_count.rootFrees);
    uint32_t holder = ~0u;
    if ((loaded & Cr3FrameMask) == root) holder = self;
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t i = 0; holder == ~0u && i < cpus && i < MAX_CPUS; ++i) {
        const CpuInfo* info = SmpGetCpu(i);
        if (info && (__atomic_load_n(&info->currentCr3, __ATOMIC_ACQUIRE) & Cr3FrameMask) == root) holder = i;
    }
    if (holder == ~0u) return;
    SerialPrintf("FAULT_GUARD root_free root=0x%lx still loaded on cpu=%u (self=%u loaded=0x%lx)\n",
                 root, holder, self, loaded);
    FaultGuardFatal("page-table root freed while a CPU still has it in CR3");
}

void FaultGuardExecRoot(uint32_t cpu, uint32_t pid, uint64_t oldRoot)
{
    FaultGuardCrumb(cpu, Crumb::ExecRoot, pid, 0, oldRoot, g_kernelRoot);
}

void FaultGuardTick(uint32_t cpu)
{
    if (cpu >= MAX_CPUS || !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = ElapsedClockNs();
    if (now - g_cpuCheckNs[cpu] < CheckIntervalNs) return;
    g_cpuCheckNs[cpu] = now;
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) return;
    uint32_t bits = GdtIntegrityCheck(cpu, true);
    if (!IdtLiveDescriptorOk()) bits |= IdtrBad;
    if (bits != g_cpuBits[cpu]) {
        g_cpuBits[cpu] = bits;
        if (bits) {
            ReportCpu(cpu, bits);
            LastLogRequestFlush();
        }
    }
    if (bits & (GdtBadIstDoubleFault | GdtBadIstNmi | GdtBadIstMachineCheck)) {
        GdtIntegrityRepair(cpu);
        SerialPrintf("FAULT_GUARD integrity cpu=%u tss ist pointers repaired\n", cpu);
    }
    uint64_t last = __atomic_load_n(&g_globalNs, __ATOMIC_RELAXED);
    if (now - last < CheckIntervalNs ||
        !__atomic_compare_exchange_n(&g_globalNs, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    GlobalPass(cpu);
}

void FaultGuardDumpCrumbs(void (*put)(const char*), uint32_t perCpu)
{
    // No clock read here (fatal paths): t_ms is the elapsed clock at record time.
    char line[192];
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
        for (uint32_t i = 0; i < perCpu; ++i) {
            CrumbEntry e{};
            if (!CrumbAt(g_rings[c], i, e)) break;
            CompatText t(line, sizeof(line));
            CrumbLine(t, c, e, 0);
            put(line);
        }
    }
}

uint32_t FaultGuardFormat(char* out, uint32_t capacity)
{
    CompatText t(out, capacity);
    t.str("fault_guard enabled="); t.num(__atomic_load_n(&g_enabled, __ATOMIC_RELAXED));
    t.str(" ready="); t.num(__atomic_load_n(&g_ready, __ATOMIC_RELAXED));
    t.str(" cr3_checks="); t.num(Read(g_count.cr3Checks));
    t.str(" cr3_rejects="); t.num(Read(g_count.cr3Rejects));
    t.str(" root_frees="); t.num(Read(g_count.rootFrees));
    t.str(" passes="); t.num(Read(g_count.passes));
    t.str(" cpu_findings="); t.num(Read(g_count.cpuFindings));
    t.str(" idt_repairs="); t.num(Read(g_count.idtRepairs));
    t.str(" master_changes="); t.num(Read(g_count.masterChanges));
    t.str(" space_repairs="); t.num(Read(g_count.spaceRepairs));
    t.str(" space_skips="); t.num(Read(g_count.spaceSkips));
    t.str(" mc_events="); t.num(Read(g_count.mcEvents));
    t.str(" kernel_slots="); t.num(ActiveSlots().count);
    t.str("\n");
    const uint64_t now = ElapsedClockNs();
    const uint32_t cpus = SmpGetCpuCount();
    for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c)
        for (uint32_t i = 0; i < 6; ++i) {
            CrumbEntry e{};
            if (!CrumbAt(g_rings[c], i, e)) break;
            CrumbLine(t, c, e, now);
        }
    return t.used;
}

[[noreturn]] void FaultGuardFatal(const char* what)
{
    const uint32_t cpu = SmpCurrentCpuIndex();
    SerialPrintf("FAULT_GUARD fatal cpu=%u: %s\n", cpu, what);
    FaultGuardDumpCrumbs(SerialPutsLine, 8);
    // Not running any user root from here on: TLB shootdowns stop waiting for
    // this CPU after one round instead of stalling the store path we need.
    SmpSetCurrentCr3(cpu, 0);
    const uint64_t target = SerialTailTotal();
    LastLogRequestFlush();
    const bool persisted = WaitForLastLog(target);
    SerialPrintf("FAULT_GUARD fatal lastlog=%s\n", persisted ? "persisted" : (LastLogReady() ? "timeout" : "unavailable"));
    // The panic stops the deferred UART drain: send the report first (bounded).
    (void)SerialWaitForPowerOff();
    KernelPanic("fault guard: %s", what);
}

bool FaultGuardHandleCommand(const char* cmd)
{
    if (strncmp(cmd, "faultguard", 10) != 0) return false;
    const char* rest = cmd + 10;
    if (!strcmp(rest, " on") || !strcmp(rest, " off")) {
        __atomic_store_n(&g_enabled, uint8_t(rest[2] == 'n'), __ATOMIC_RELEASE);
    } else if (*rest && strcmp(rest, " status") != 0) {
        DebugChannelSend("{\"faultguard_error\":\"Usage: faultguard status|on|off\"}\n");
        return true;
    }
    static char text[4096];
    const uint32_t n = FaultGuardFormat(text, sizeof(text) - 256);
    (void)n;
    // Status as one JSON string field (newline-separated lines inside).
    static char reply[4608];
    CompatText r(reply, sizeof(reply));
    r.str("{\"faultguard\":\"");
    for (const char* p = text; *p; ++p) {
        if (*p == '\n') r.str("\\n");
        else if (*p == '"' || *p == '\\') { char e[3] = {'\\', *p, 0}; r.str(e); }
        else { char c[2] = {*p, 0}; r.str(c); }
    }
    r.str("\",\"scope\":\"enabled = CR3 guard + 1 Hz IDT/GDT/TSS/IST/kernel-PML4 checks; breadcrumbs always on\"}\n");
    DebugChannelSend(reply);
    return true;
}

void FaultGuardMachineCheck(const InterruptFrameView& frame, void (*put)(const char*), void (*hex)(uint64_t))
{
    // No GS access anywhere on this path (#MC can land on a user GS base).
    const uint32_t cpu = FaultGuardCpuFromIstAddress(reinterpret_cast<uint64_t>(&frame));
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    const bool mca = (edx >> 14) & 1;
    const uint64_t cap = mca ? Rdmsr(0x179) : 0;
    const uint64_t mcg = mca ? Rdmsr(0x17A) : 0;
    uint32_t banks = static_cast<uint32_t>(cap & 0xFF);
    if (banks > 32) banks = 32;
    Bump(g_count.mcEvents);
    put("\nFAULT_GUARD machine_check cpu="); hex(cpu);
    put(" mcg_status="); hex(mcg); put(" mcg_cap="); hex(cap);
    put(" rip="); hex(frame.ip); put(" cs="); hex(frame.cs); put(" rsp="); hex(frame.sp); put("\n");
    bool fatal = false;
    for (uint32_t b = 0; b < banks; ++b) {
        const uint64_t status = Rdmsr(0x401 + 4 * b);
        if (!(status & McStatusVal)) continue;
        put("FAULT_GUARD machine_check bank="); hex(b); put(" status="); hex(status);
        if (status & (1ull << 58)) { put(" addr="); hex(Rdmsr(0x402 + 4 * b)); }
        if (status & (1ull << 59)) { put(" misc="); hex(Rdmsr(0x403 + 4 * b)); }
        put(McBankFatal(status) ? " fatal\n" : " corrected\n");
        fatal = fatal || McBankFatal(status);
    }
    // The banks are left as they are: the next boot's reset-cause reader
    // (reset_cause.*) wants them.
    bool owns = false;
    if (fatal || !(mcg & McgStatusMcip)) {
        uint32_t expected = 0;
        owns = __atomic_compare_exchange_n(&g_mcOwner, &expected, cpu + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
               expected == cpu + 1;
    }
    const McAction action = McDecide(mcg, fatal, owns);
    FaultGuardCrumb(cpu, Crumb::MachineCheck, 0, 0, frame.ip, mcg, false);
    if (action != McAction::Return) {
        LastGaspFatal(cpu, 18, frame.ip, frame.sp, mcg);
        LastGaspSetState(lastgasp::State::FatalHalt, 18);
    }
    LastLogRequestFlush();
    if (action == McAction::Return) {
        put("FAULT_GUARD machine_check action=return\n");
        if (mca) Wrmsr(0x17A, 0);  // clear MCIP: a second #MC with it set shuts the CPU down
        return;
    }
    // Stop this CPU only. The others keep running so lastlog can write the
    // dump; the stall watchdog then resets the machine (hard stall, ~13 s).
    SerialTailKeepAfterPanic();
    put("FAULT_GUARD machine_check action=halt (this CPU only; stall watchdog resets)\n");
    FaultGuardDumpCrumbs(put, 8);
    if (mca) Wrmsr(0x17A, 0);
    for (;;) __asm__ volatile("cli; hlt");
}

uint32_t FaultGuardCpuFromIstAddress(uint64_t address) { return GdtIstCpuFromAddress(address); }

void FaultGuardBootStart()
{
    g_kernelRoot = VmmKernelCR3().pml4.raw() & Cr3FrameMask;
    if (const auto* master = RootView(g_kernelRoot)) KernelSlotsBuild(master, g_slotBuffers[0]);
    __atomic_store_n(&g_slotActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ready, uint8_t(1), __ATOMIC_RELEASE);
    const auto& slots = ActiveSlots();
    KPrintf("fault guard: on (cr3 guard, 1 Hz descriptor/IST/kernel-PML4 checks), kernel slots %u%s\n",
            slots.count, slots.overflow ? " (overflow)" : "");
    const uint32_t previousFaults = ReportPreviousBoot();
    const uint32_t n = FwCfgReadFile("opt/brook/fault-guard-test", g_testMode, sizeof(g_testMode) - 1);
    if (n > 0 && n < sizeof(g_testMode)) {
        g_testMode[n] = 0;
        // A fatal self-test resets the machine (stall watchdog); run it once,
        // then let the next boot report what the record carried.
        const bool fatal = strcmp(g_testMode, "idt") != 0 && strcmp(g_testMode, "stress") != 0;
        const auto previousClass = LastGaspPreviousClass();
        const bool previousFatal = previousClass == lastgasp::ResetClass::Silent ||
            previousClass == lastgasp::ResetClass::Watchdog || previousClass == lastgasp::ResetClass::Panic;
        if (fatal && (previousFaults || previousFatal)) {
            KPrintf("FAULT_GUARD_SELFTEST %s already ran (previous record); not repeating\n", g_testMode);
            return;
        }
        if (Process* t = KernelThreadCreate("fg_test", SelfTestThread, nullptr, 2)) SchedulerAddProcess(t);
    }
}

} // namespace brook
