#include "last_gasp.h"
#include "panic_test_reset.h"
#if defined(BROOK_AHCI_PANIC_TEST) || defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
#include "ahci_readonly.h"
#endif
#include "panic_stack.h"
#include "idt.h"
#include "gdt.h"
#include "serial.h"
#include "panic.h"
#include "display.h"
#include "display_power.h"
#include "panic_screen.h"
#include "panic_qr.h"
#include "panic_pairing_privacy.h"
#include "process.h"
#include "pid_namespace.h"
#include "scheduler.h"
#include "vfs.h"
#include "../../shared/inc_um/crash_dump.h"
#include "apic.h"
#include "hard_lockup.h"
#include "smp.h"
#include "compositor.h"
#include "ksym_addrs.h"
#include "exception_info.h"
#include "build_info.h"
#include "tty.h"
#include "memory/virtual_memory.h"
#include "memory/user_mapping.h"
#include "memory/mapping_fault.h"
#include "memory/physical_memory.h"
#include "memory/heap.h"
#include "string.h"
#include "irq_wrapper.h"
#include "user_copy_fault.h"
#include "user_copy.h"
#include "signal_frame_layout.h"
#include "signal_altstack.h"
#include "fault_signal_log.h"
#include "fault_dump_policy.h"
#include "signal_fp_user.h"
#ifdef BROOK_IA32_ENTRY
#include "seccomp.h"
#endif
#include "ia32_policy.h"
#include "fault_guard.h"
#include "lastlog.h"

using brook::SerialPrintf;
using brook::IoApicUnmaskIrq;
using brook::IoApicMaskIrq;
using brook::ApicSendEoi;

// Global page-fault counter for profiling (shared with syscall.cpp)
namespace brook { volatile uint64_t g_profFaultCount = 0; }

// ---- IDT storage ----
alignas(16) static IdtEntry g_idt[256];
static IdtDescriptor g_idtDesc;
// Fault guard: every legitimate IDT write also goes here; the periodic check
// (IdtIntegrityCheck) compares the live table with it. A damaged #DF/#PF/#GP
// gate turns the next fault into a triple fault.
alignas(16) static IdtEntry g_idtShadow[256];

// ---- Full exception frame (matches exception_stubs.S push order) ----
// Assembly stubs for vectors 13/14 push all GPRs before calling
// HandleExceptionFull, allowing signal delivery to modify return registers.
#include "register_test.h"

// ---- Helper to fill one IDT entry ----
static void SetIdtEntry(uint8_t vector, void* handler, uint8_t ist = 0,
                        uint8_t dpl = 0)
{
    uintptr_t addr = reinterpret_cast<uintptr_t>(handler);
    IdtEntry e{};
    e.offsetLow  = static_cast<uint16_t>(addr & 0xFFFF);
    e.selector   = GDT_KERNEL_CODE;
    e.ist        = ist;
    // P=1 | DPL | 0 | type=1110 (interrupt gate)
    e.typeAttr   = 0x8E | static_cast<uint8_t>((dpl & 0x3) << 5);
    e.offsetMid  = static_cast<uint16_t>((addr >> 16) & 0xFFFF);
    e.offsetHigh = static_cast<uint32_t>((addr >> 32) & 0xFFFFFFFF);
    e._reserved  = 0;
    // Runtime installs (MSI vectors, the NMI handler on each AP, int 0x80)
    // race the fault guard's 1 Hz IdtIntegrityCheck repair on another CPU.
    // Field-by-field stores let that repair copy the old shadow over a
    // half-written gate, and the finished torn gate then matched the shadow
    // forever. Publish the shadow first, then the gate as two aligned 64-bit
    // stores (the high word is the same for every kernel handler), so a repair
    // can only ever write a whole old or whole new gate, and a stale one is
    // repaired to the new shadow on the next pass.
    uint64_t words[2];
    __builtin_memcpy(words, &e, sizeof(words));
    auto* shadow = reinterpret_cast<uint64_t*>(&g_idtShadow[vector]);
    auto* live = reinterpret_cast<uint64_t*>(&g_idt[vector]);
    __atomic_store_n(&shadow[1], words[1], __ATOMIC_RELAXED);
    __atomic_store_n(&shadow[0], words[0], __ATOMIC_RELEASE);
    __atomic_store_n(&live[1], words[1], __ATOMIC_RELAXED);
    __atomic_store_n(&live[0], words[0], __ATOMIC_RELEASE);
}

uint32_t IdtIntegrityCheck(bool repair, uint32_t* firstVector)
{
    uint32_t bad = 0;
    for (uint32_t v = 0; v < 256; ++v) {
        if (__builtin_memcmp(&g_idt[v], &g_idtShadow[v], sizeof(IdtEntry)) == 0) continue;
        if (!bad && firstVector) *firstVector = v;
        ++bad;
        if (repair) __builtin_memcpy(&g_idt[v], &g_idtShadow[v], sizeof(IdtEntry));
    }
    return bad;
}

bool IdtLiveDescriptorOk()
{
    IdtDescriptor live{};
    __asm__ volatile("sidt %0" : "=m"(live) :: "memory");
    return live.base == reinterpret_cast<uint64_t>(&g_idt) && live.limit == sizeof(g_idt) - 1;
}

void IdtFaultGuardTestCorrupt(uint8_t vector)
{
    // Self-test only: flip the high handler bits of an unused vector.
    g_idt[vector].offsetHigh ^= 0x5a5a;
}

// ---- Exception name table ----
static const char* const g_excNames[32] = {
    "#DE Divide Error",            // 0
    "#DB Debug",                   // 1
    "NMI",                         // 2
    "#BP Breakpoint",              // 3
    "#OF Overflow",                // 4
    "#BR Bound Range Exceeded",    // 5
    "#UD Invalid Opcode",          // 6
    "#NM Device Not Available",    // 7
    "#DF Double Fault",            // 8
    "Coprocessor Segment Overrun", // 9
    "#TS Invalid TSS",             // 10
    "#NP Segment Not Present",     // 11
    "#SS Stack-Segment Fault",     // 12
    "#GP General Protection",      // 13
    "#PF Page Fault",              // 14
    "Reserved (15)",               // 15
    "#MF x87 FPU Exception",       // 16
    "#AC Alignment Check",         // 17
    "#MC Machine Check",           // 18
    "#XF SIMD Exception",          // 19
    "#VE Virtualization Exception",// 20
    "#CP Control Protection",      // 21
    "Reserved (22)",               // 22
    "Reserved (23)",               // 23
    "Reserved (24)",               // 24
    "Reserved (25)",               // 25
    "Reserved (26)",               // 26
    "Reserved (27)",               // 27
    "#HV Hypervisor Injection",    // 28
    "#VC VMM Communication",       // 29
    "#SX Security Exception",      // 30
    "Reserved (31)",               // 31
};

// ---- Common exception dispatch ----
// Called from the __attribute__((interrupt)) stubs below.
// KernelPanic is [[noreturn]] so this never returns.

// ---------------------------------------------------------------------------
// Lockless serial output for exception handlers.
// These bypass the serial spinlock entirely — during a fault we cannot risk
// spinning on a lock that another CPU (or this CPU's interrupted code) holds.
// Output may interleave with other CPUs but will always make progress.
// ---------------------------------------------------------------------------

extern "C" void ExcForceSerialLock();
extern "C" bool ExcPanicLockTry(uint32_t cpuId);
extern "C" bool ExcPanicLockHeldBy(uint32_t cpuId);

// Exception output bypasses the serial lock. Only a declared panic (kernel
// fault, #DF: ExcForceSerialLock ran first) writes the UART synchronously, and
// gives up on a stuck one. A user-mode fault's output is appended to the
// deferred serial tail: at 115200 baud the polled path held the faulting CPU
// with interrupts off for 200-480 ms per dump (no ticks, no TLB acks).
static void ExcPutCharRaw(char c)
{
    brook::SerialFaultPutChar(c);
}

// For a CPU that is about to halt for good without declaring a panic.
static void ExcHaltPutsRaw(const char* s)
{
    while (*s) brook::SerialPanicPutChar(*s++);
}

static void ExcHaltPutHex(uint64_t v)
{
    ExcHaltPutsRaw("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        brook::SerialPanicPutChar("0123456789abcdef"[(v >> shift) & 0xF]);
}

static void ExcPutsRaw(const char* s)
{
    if (!s) return;
    while (*s) ExcPutCharRaw(*s++);
}

static void ExcPutHex(uint64_t v)
{
    ExcPutsRaw("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
    {
        int nib = static_cast<int>((v >> shift) & 0xF);
        ExcPutCharRaw(static_cast<char>(nib < 10 ? '0' + nib : 'a' + nib - 10));
    }
}

// Frame-pointer-based stack walk.  RBP chain: [RBP] → saved_RBP, [RBP+8] → return_RIP.
struct StackFrame {
    StackFrame* rbp;
    uint64_t    rip;
};

static void ExcStackWalk(uint64_t rbp, int maxFrames, const char* tag)
{
    ExcPutsRaw(tag); ExcPutsRaw("  --- stack trace ---\n");
    auto* fp = reinterpret_cast<StackFrame*>(rbp);
    const auto stack=brook::PanicCurrentStackBounds();

    for (int i = 0; i < maxFrames; ++i)
    {
        auto addr = reinterpret_cast<uint64_t>(fp);
        if ((addr&7) || !stack.Contains(addr,sizeof(StackFrame))) break;
        if (fp->rip == 0) break;

        ExcPutsRaw(tag); ExcPutsRaw("  #");
        ExcPutCharRaw(static_cast<char>('0' + (i / 10) % 10));
        ExcPutCharRaw(static_cast<char>('0' + i % 10));
        ExcPutsRaw("  ");
        ExcPutHex(fp->rip);

        // Symbolicate if possible
        const char* symName = nullptr;
        uint64_t symOff = 0;
        if (brook::KsymFindByAddr(fp->rip, &symName, &symOff))
        {
            ExcPutsRaw("  ");
            ExcPutsRaw(symName);
            ExcPutsRaw("+0x");
            // Print offset in hex (compact)
            if (symOff == 0) {
                ExcPutCharRaw('0');
            } else {
                char obuf[17];
                int oi = 0;
                uint64_t v = symOff;
                while (v) { obuf[oi++] = "0123456789abcdef"[v & 0xf]; v >>= 4; }
                while (oi > 0) ExcPutCharRaw(obuf[--oi]);
            }
        }
        ExcPutsRaw("\n");

        auto* next=fp->rbp;
        if(reinterpret_cast<uint64_t>(next)<=addr)break;
        fp=next;
    }
    ExcPutsRaw(tag); ExcPutsRaw("  --- end trace ---\n");
}

// BRO-194 forensic dump for the rare gltron AVX-memcpy crash (and any wild
// user #PF): classify a faulting user address against every tracked mapping so
// the next occurrence tells us immediately whether CR2 is a buffer OVERRUN just
// past the end of a real mapping (e.g. a too-short texture/file mmap that glibc
// memcpy ran off) or a genuinely wild pointer. Also attributes the faulting RIP
// to its backing file via cacheId (ext2: upper 32 bits = mount namespace,
// lower 32 bits = inode — resolve on that mount with `find ... -inum N`).
// cacheId zero denotes uncached files and cannot identify their backing inode.
// Lock-free, allocation-free, serial-locked caller — safe in the fault path.
// `addr` is CR2; `rip` is the faulting IP.
static void ExcDumpUserAddrSpace(brook::Process* p, uint64_t addr, uint64_t rip,
                                 const char* tag)
{
    if (!p) return;

    // Scan a list of {vaddr,length} mappings, tracking: a mapping containing
    // `addr` (sanity), the nearest below (by end), the nearest above (by start),
    // and the mapping containing `rip`.
    uint64_t bestBelowEnd = 0;     uint64_t bestBelowStart = 0; bool haveBelow = false;
    uint64_t bestAboveStart = ~0ULL; uint64_t bestAboveLen = 0;  bool haveAbove = false;
    const char* containKind = nullptr; uint64_t containStart = 0, containLen = 0;
    const char* ripKind = nullptr; uint64_t ripStart = 0; uint64_t ripInode = 0;

    auto consider = [&](uint64_t vaddr, uint64_t len, const char* kind, uint64_t inode) {
        if (vaddr == 0 || len == 0) return;
        uint64_t end = vaddr + len;
        if (addr >= vaddr && addr < end) { containKind = kind; containStart = vaddr; containLen = len; }
        if (end <= addr && (!haveBelow || end > bestBelowEnd)) { haveBelow = true; bestBelowEnd = end; bestBelowStart = vaddr; }
        if (vaddr > addr && (!haveAbove || vaddr < bestAboveStart)) { haveAbove = true; bestAboveStart = vaddr; bestAboveLen = len; }
        if (rip >= vaddr && rip < end) { ripKind = kind; ripStart = vaddr; ripInode = inode; }
    };

    // Fatal exception context must not sleep or traverse a mutable linked list.
    // Keep only scalar summaries, then release the lock before serial output.
    auto* space=p->addressSpace;
    if (!brook::KRwLockTryWriteLock(&space->mutation)) {
        ExcPutsRaw("  addr-space map unavailable: mutation lock busy\n");return;
    }
    const uint64_t programBreak=space->programBreak,mmapNext=space->mmapNext;
    const char* kinds[]={"anonymous","file","memfd","device","image","stack","heap"};
    for (auto* node=space->ranges.head;node;node=node->next) {
        const auto& range=node->range;unsigned kind=static_cast<unsigned>(range.kind);
        consider(range.begin,range.end-range.begin,kind<7?kinds[kind]:"unknown",range.identity);
    }
    brook::KRwLockWriteUnlock(&space->mutation);

    ExcPutsRaw(tag); ExcPutsRaw("  --- BRO-194 addr-space map (CR2=");
    ExcPutHex(addr); ExcPutsRaw(") ---\n");

    // Arena classification.
    ExcPutsRaw(tag); ExcPutsRaw("    arena: ");
    if (addr >= p->stackBase && addr < p->stackTop)            ExcPutsRaw("STACK\n");
    else if (addr >= p->elf.programBreakLow && addr < programBreak) ExcPutsRaw("HEAP/brk\n");
    else if (addr >= brook::USER_MMAP_BASE && addr < mmapNext)  ExcPutsRaw("MMAP-ARENA (below high-water)\n");
    else if (addr >= brook::USER_MMAP_BASE && addr < brook::USER_MMAP_END) ExcPutsRaw("MMAP-ARENA (ABOVE high-water — never allocated)\n");
    else                                                       ExcPutsRaw("UNCLASSIFIED (outside heap/stack/mmap)\n");
    ExcPutsRaw(tag); ExcPutsRaw("    brk=["); ExcPutHex(p->elf.programBreakLow);
    ExcPutsRaw(".."); ExcPutHex(programBreak); ExcPutsRaw(") stack=[");
    ExcPutHex(p->stackBase); ExcPutsRaw(".."); ExcPutHex(p->stackTop);
    ExcPutsRaw(") mmapNext="); ExcPutHex(mmapNext); ExcPutsRaw("\n");

    if (containKind) {
        ExcPutsRaw(tag); ExcPutsRaw("    CR2 INSIDE a tracked ");
        ExcPutsRaw(containKind); ExcPutsRaw(" map ["); ExcPutHex(containStart);
        ExcPutsRaw(".."); ExcPutHex(containStart + containLen);
        ExcPutsRaw(") — tracked extent; check mapping permissions and fault flags\n");
    } else {
        ExcPutsRaw(tag); ExcPutsRaw("    CR2 in a HOLE (no tracked file/memfd/fb map covers it)\n");
    }
    if (haveBelow) {
        ExcPutsRaw(tag); ExcPutsRaw("    nearest map BELOW: ["); ExcPutHex(bestBelowStart);
        ExcPutsRaw(".."); ExcPutHex(bestBelowEnd); ExcPutsRaw(")  gap CR2-end=");
        ExcPutHex(addr - bestBelowEnd);
        if (addr - bestBelowEnd < 0x10000)
            ExcPutsRaw("  <<< OVERRUN-SUSPECT (CR2 just past a mapping end)");
        ExcPutsRaw("\n");
    }
    if (haveAbove) {
        ExcPutsRaw(tag); ExcPutsRaw("    nearest map ABOVE: ["); ExcPutHex(bestAboveStart);
        ExcPutsRaw(".."); ExcPutHex(bestAboveStart + bestAboveLen);
        ExcPutsRaw(")  gap start-CR2="); ExcPutHex(bestAboveStart - addr); ExcPutsRaw("\n");
    }

    ExcPutsRaw(tag); ExcPutsRaw("    faulting RIP="); ExcPutHex(rip);
    if (ripKind) {
        ExcPutsRaw(" in "); ExcPutsRaw(ripKind); ExcPutsRaw(" map @");
        ExcPutHex(ripStart); ExcPutsRaw(" off="); ExcPutHex(rip - ripStart);
        ExcPutsRaw(" mappingId="); ExcPutHex(ripInode);
        ExcPutsRaw("\n");
    } else {
        ExcPutsRaw(" (not in any tracked file map)\n");
    }
    ExcPutsRaw(tag); ExcPutsRaw("  --- end addr-space map ---\n");
}

extern "C" int PmmDumpFreeLog(uint64_t phys);  // BRO-176 diag (physical_memory.cpp)
extern "C" bool PmmTryDumpFreeLog(uint64_t phys);

extern "C" void PmmDescribe(uint64_t phys, uint32_t* used, uint32_t* refCount,
                            uint32_t* mapCount, uint32_t* tag, uint32_t* ownerPid);
extern "C" void ProcessDumpFrameMappers(uint64_t targetPhys);  // BRO-179 (scheduler.cpp)
extern "C" bool PmmDecodePoison(uint64_t qword);  // BRO-179 forensic (physical_memory.cpp)
extern "C" int  PmmDumpFreeLogNoLock(uint64_t phys);   // BRO-179 fault-context (no g_pmmLock)
extern "C" bool PmmDecodePoisonNoLock(uint64_t qword); // BRO-179 fault-context (no g_pmmLock)

static int ExceptionToSignal(uint8_t vector)
{
    switch (vector) {
        case 0: case 16: case 19: return 8; // SIGFPE
        case 1: case 3: return 5; // SIGTRAP
        case 6: return 4; // SIGILL
        case 17: return 7; // SIGBUS
        default: return 11; // SIGSEGV
    }
}

static constexpr int32_t SI_KERNEL = 0x80;
static constexpr int32_t SEGV_MAPERR = 1;
static constexpr int32_t SEGV_ACCERR = 2;

// Compact record of a fatal user fault. Runs with interrupts enabled, takes the
// ordinary serial lock (memory-only once deferred output is on) and is
// rate-limited machine-wide, so a crash loop costs no IRQ-off time.
static void ExcUserFaultSummary(brook::Process* proc, uint8_t vector, int signal, const InterruptFrame* frame,
                                uint64_t errorCode, uint64_t cr2, const FullExceptionFrame* regs)
{
    const auto admission = brook::FaultFatalSummaryAdmit();
    if (!admission.admitted) return;
    if (admission.suppressed)
        SerialPrintf("[FAULT] User fault summaries suppressed=%u (limit %u per %lu ms)\n", admission.suppressed,
                     brook::FaultDumpLimits::FatalBurst, brook::FaultDumpLimits::WindowMs);
    char comm[sizeof(proc->name) + 1] = {'?', 0};
    unsigned pid = 0, tid = 0;
    if (proc) {
        pid = proc->tgid; tid = proc->pid;
        unsigned i = 0;
        for (; i < sizeof(proc->name) && proc->name[i]; ++i) {
            const auto byte = static_cast<unsigned char>(proc->name[i]);
            comm[i] = byte >= 33 && byte <= 126 ? proc->name[i] : '_';
        }
        if (i) comm[i] = 0;
    }
    // CR2 is only this fault's address for #PF.
    SerialPrintf("[FAULT] User fault vec=%u err=0x%lx rip=0x%lx pid=%u tid=%u sig=%d cr2=0x%lx rsp=0x%lx "
                 "rflags=0x%lx comm=%s\n", unsigned(vector), errorCode, frame->ip, pid, tid, signal,
                 vector == 14 ? cr2 : 0, frame->sp, frame->flags, comm);
    if (regs) {
        SerialPrintf("[FAULT]   pid=%u rax=0x%lx rbx=0x%lx rcx=0x%lx rdx=0x%lx rsi=0x%lx rdi=0x%lx rbp=0x%lx\n",
                     pid, regs->rax, regs->rbx, regs->rcx, regs->rdx, regs->rsi, regs->rdi, regs->rbp);
        SerialPrintf("[FAULT]   pid=%u r8=0x%lx r9=0x%lx r10=0x%lx r11=0x%lx r12=0x%lx r13=0x%lx r14=0x%lx "
                     "r15=0x%lx\n", pid, regs->r8, regs->r9, regs->r10, regs->r11, regs->r12, regs->r13,
                     regs->r14, regs->r15);
    }
    SerialPrintf("[FAULT]   pid=%u === KILLING PROCESS ===\n", pid);
}

// A fatal fault from ring 3: record it, then end the thread group. `verbose`
// means the caller already wrote the long dump (to the deferred tail).
[[noreturn]] static void ExcUserFaultExit(uint8_t vector, const InterruptFrame* frame, uint64_t errorCode,
                                          uint64_t cr2, bool swapgsDone, int signalOverride, volatile int* depth,
                                          const char* cpuTag, const FullExceptionFrame* regs, bool verbose)
{
    brook::Process* diagProc = brook::ProcessCurrent();
    const int faultSignal = signalOverride ? signalOverride : ExceptionToSignal(vector);
    if (diagProc && !swapgsDone && vector < 32) {
        const auto action = brook::ReadSignalAction(diagProc->tgid, faultSignal - 1);
        const uint64_t address = vector == 0 || vector == 16 || vector == 19 ? frame->ip : 0;
        brook::QueueFaultSignalLog(diagProc, faultSignal, SI_KERNEL, frame->ip, address,
                                  action.handler > 1, false, brook::FaultSignalSource::LegacyException);
    }
    if (verbose) {
        // Print ELF bounds to disambiguate which binary the process was actually running.
        // Useful when the process name may be stale (e.g. after exec before name update).
        if (diagProc)
        {
            ExcPutsRaw(cpuTag); ExcPutsRaw("  ELF base=");
            ExcPutHex(diagProc->elf.baseAddress);
            ExcPutsRaw(" breakLow=");
            ExcPutHex(diagProc->elf.programBreakLow);
            ExcPutsRaw(" entry=");
            ExcPutHex(diagProc->elf.entryPoint);
            ExcPutsRaw("\n");
        }
        ExcPutsRaw(cpuTag); ExcPutsRaw("=== KILLING PROCESS ===\n");
    }
    --*depth;
    __asm__ volatile("sti");
    // Everything the summary reads is on this never-unwound stack or belongs
    // to the current task, so it is formatted here, with interrupts on.
    if (!verbose) ExcUserFaultSummary(diagProc, vector, faultSignal, frame, errorCode, cr2, regs);
    // An unhandled fatal user fault ends the entire thread group, including
    // when a worker faults. Handled faults returned through the earlier
    // signal path. Use the same quiescing helper as default-fatal signal
    // delivery; final scheduler/AS reference drops notify the leader's
    // parent even when that leader never executes its own exit cleanup.
    // The quiesce wait requires interrupts enabled (sti above).
    // Record a fatal signal separately from the diagnostic exception
    // vector, so wait4 reports a crash rather than a normal exit code.
    if (diagProc)
        brook::SchedulerKillThreadGroup(diagProc->tgid, diagProc,
                                        -static_cast<int>(vector), faultSignal);
    brook::SchedulerExitCurrentProcess(-static_cast<int>(vector), faultSignal);
    for (;;) __asm__ volatile("cli; hlt"); // never reached
}

// Per-CPU exception nesting depth, by LAPIC ID. File scope, not local to HandleException: each
// instantiation would get its own copy, and an NMI and another vector would no longer see each other.
static volatile int g_excDepthPerCpu[64] = {};

// MayEndProcess is false only for the boot-time NMI stub (ExceptionHandler2). Ending a process sleeps,
// which its 4 KiB IST stack cannot do, and closes sockets, which reaches Rust (check_rust_objects.py
// forbids that in NMI context). That instantiation treats every NMI as fatal to the machine.
template <bool MayEndProcess = true>
static void HandleException(uint8_t vector, InterruptFrame* frame, uint64_t errorCode, bool hasErrorCode, bool swapgsDone = false,
                            const uint64_t* capturedFaultAddress = nullptr,int signalOverride = 0,
                            const FullExceptionFrame* fullRegs = nullptr)
{
    __asm__ volatile("cli");
    uint64_t cr2 = 0;
    if (capturedFaultAddress) cr2 = *capturedFaultAddress;
    else __asm__ volatile("movq %%cr2, %0" : "=r"(cr2));

    // BRO-178: decide SWAPGS by the ACTUAL GS base, not the saved CS RPL.
    // The __attribute__((interrupt)) stubs do NOT perform SWAPGS, so this C path
    // owns the decision for every vector routed through it — including #DB (1)
    // and #MC (18), which IGNORE IF and so can fire in a ring-0 window where the
    // user GS base is still live. There the saved CS is ring 0 but GS is user;
    // the old `frame->cs & 3` test skipped the swap and ran this handler at
    // gs:176 → #PF CR2=0xB0. Read IA32_GS_BASE via rdmsr (NOT a gs access, which
    // would itself fault when the base is 0) and swap iff it is a user
    // (non-canonical-high) base. `swapgsDone` covers the vec 13/14 asm stubs
    // that already swapped (their GS is kernel ⇒ rdmsr sees kernel ⇒ no swap).
    bool fromUser = (frame->cs & 3) != 0;
    if (!swapgsDone)
    {
        uint32_t gsLo, gsHi;
        __asm__ volatile("rdmsr" : "=a"(gsLo), "=d"(gsHi) : "c"(0xC0000101u));
        (void)gsLo;
        bool gsIsUser = (gsHi & 0x80000000u) == 0;  // kernel base is canonical-high
        if (gsIsUser)
            __asm__ volatile("swapgs");
    }
    brook::LastGaspVector(brook::LastGaspCpu(), vector, static_cast<uint32_t>(errorCode), frame->ip);

    // Per-CPU nesting guard — uses LAPIC ID to index, avoiding any lock.
    // 64 entries covers typical SMP configs.  Falls back to entry 0 for
    // LAPIC IDs >= 64 (safe — two CPUs sharing an entry just means a
    // slightly wider nesting window, still no deadlock).
    uint32_t lapicId;
    __asm__ volatile("mov $1, %%eax; cpuid; shr $24, %%ebx; mov %%ebx, %0"
                     : "=r"(lapicId) : : "eax","ebx","ecx","edx");
    uint32_t cpuSlot = (lapicId < 64) ? lapicId : 0;

    if (g_excDepthPerCpu[cpuSlot] > 0)
    {
        brook::LastGaspFatal(brook::LastGaspCpu(), vector, frame->ip, frame->sp, cr2);
        brook::LastGaspSetState(brook::lastgasp::State::FatalHalt, vector);
        // This CPU never runs again, so nothing here may depend on the
        // deferred tail being drained by a healthy machine.
        const char cpuDigit[2] = {static_cast<char>('0' + cpuSlot % 10), 0};
        ExcHaltPutsRaw("\n=== NESTED EXCEPTION on CPU ");
        ExcHaltPutsRaw(cpuDigit);
        ExcHaltPutsRaw(" — halting ===\n");
        ExcHaltPutsRaw("  RIP   "); ExcHaltPutHex(frame->ip); ExcHaltPutsRaw("\n");
        ExcHaltPutsRaw("  RSP   "); ExcHaltPutHex(frame->sp); ExcHaltPutsRaw("\n");
        if (brook::SmpIsPanicHaltOwner()) {
            ExcHaltPutsRaw("PANIC_OWNER_EXCEPTION\n");
            brook::PanicTestResetAfterDump();
        }
        for (;;) __asm__ volatile("cli; hlt");
    }
    ++g_excDepthPerCpu[cpuSlot];

    // If a panic is already active (another CPU called KernelPanic and
    // SmpHaltAllAPs), this CPU should NOT produce any output or render
    // a panic screen — it would garble the output. Just spin forever.
    // The panicking CPU's SmpHaltAllAPs sets g_panicHaltActive before
    // broadcasting NMI. If the NMI didn't reach us (or we faulted before
    // it arrived), this guard catches us.
    if (brook::SmpIsPanicActive())
    {
        if (brook::SmpIsPanicHaltOwner()) {
            ExcPutsRaw("PANIC_OWNER_EXCEPTION\n");
            brook::PanicTestResetAfterDump();
        }
        for (;;) __asm__ volatile("cli; hlt");
    }

    // For kernel-mode faults: halt all other CPUs and stop compositor
    // before producing any output, so nothing overwrites the crash screen.
    const bool machineFatal = !MayEndProcess || (frame->cs & 3) == 0;
    if (machineFatal)
    {
        brook::LastGaspFatal(brook::LastGaspCpu(), vector, frame->ip, frame->sp, cr2);
        brook::LastGaspSetState(brook::lastgasp::State::Panic, vector);
        // Acquire the global panic-print lock.  If another CPU has already
        // started a kernel-fault dump, just halt silently — its dump is
        // the authoritative one and our concurrent output would garble it.
        if (!ExcPanicLockTry(cpuSlot))
        {
            for (;;) __asm__ volatile("cli; hlt");
        }
        brook::SmpHaltAllAPs();
        brook::CompositorHalt();
    }

    // Build a CPU tag prefix like "[C3] " so interleaved lockless output
    // from multiple CPUs can be disambiguated.
    char cpuTag[6] = {'[','C','0',']',' ','\0'};
    cpuTag[2] = static_cast<char>('0' + cpuSlot % 10);

    // A user fault kills one process; the machine keeps running. Unless the
    // forensic dump was asked for (`fault dump verbose on`), write nothing
    // with interrupts off: the summary is emitted after `sti`.
    if constexpr (MayEndProcess) {
        const bool userVerbose = brook::FaultDumpVerbose() && !brook::PanicPairingProtectRawState();
        if ((frame->cs & 3) == 3 && !userVerbose)
            ExcUserFaultExit(vector, frame, errorCode, cr2, swapgsDone, signalOverride,
                             &g_excDepthPerCpu[cpuSlot], cpuTag, fullRegs, false);
    }

    uint64_t rbp = 0;
    __asm__ volatile("movq %%rbp, %0" : "=r"(rbp));

    const char* name = (vector < 32) ? g_excNames[vector] : "Unknown";

    // Direct serial dump — guaranteed to produce readable output regardless
    // of va_list ABI issues or format buffer corruption.
    // Every line is prefixed with [CN] so interleaved output from multiple
    // CPUs is still parseable.
    // BRO-198: only a genuine KERNEL panic may ExcForceSerialLock(), which
    // PERMANENTLY sets g_panicInProgress (silencing every later SerialPrintf for
    // the rest of the boot) and RESETS the serial ticket lock out from under any
    // CPU spinning in SerialLockAcquire (which can then wedge -> watchdog panic).
    // That is correct for a kernel panic — SmpHaltAllAPs already fired and the
    // machine is going down. But a fatal USER fault kills only the faulting
    // process; the kernel keeps running, so it must NOT poison the global serial
    // state. The dump below is written with ExcPutsRaw (lock-free), so it still
    // prints; the only cost of not silencing is that another CPU's concurrent
    // SerialPrintf may interleave into this user-crash dump (cosmetic, and the
    // [CN] line tags already account for interleaved multi-CPU output).
    if (machineFatal)
        ExcForceSerialLock();
    ExcPutsRaw("\n"); ExcPutsRaw(cpuTag); ExcPutsRaw("=== EXCEPTION ===\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("Vector: ");
    {
        char vbuf[4] = {'0','0','0','\0'};
        vbuf[0] = static_cast<char>('0' + (vector / 100) % 10);
        vbuf[1] = static_cast<char>('0' + (vector / 10) % 10);
        vbuf[2] = static_cast<char>('0' + vector % 10);
        ExcPutsRaw(vbuf);
    }
    ExcPutsRaw(" ("); ExcPutsRaw(name); ExcPutsRaw(")\n");

    // Print current process info if available.
    // Defensive: cur could be a stale pointer if the panic is itself
    // related to process-table corruption (BRO-005-style migration races,
    // freed Process*, etc).  Validate it's a plausible kernel direct-map
    // pointer and cap name printing to the field length, stopping at
    // any non-printable byte.  Without this, a wild pointer floods the
    // serial log with thousands of bytes of garbage and obscures the
    // real diagnostics.
    brook::Process* cur = brook::ProcessCurrent();
    auto plausibleKernelPtr = [](const void* p) -> bool {
        uint64_t v = reinterpret_cast<uint64_t>(p);
        if (v < 0xffff800000000000ULL) return false;     // not high-half
        if ((v & 0x7) != 0) return false;                // misaligned
        return true;
    };
    if (cur && plausibleKernelPtr(cur)) {
        ExcPutsRaw(cpuTag); ExcPutsRaw("  PID   ");
        {
            char pbuf[6];
            uint16_t pid = cur->pid;
            pbuf[0] = static_cast<char>('0' + (pid / 10000) % 10);
            pbuf[1] = static_cast<char>('0' + (pid / 1000) % 10);
            pbuf[2] = static_cast<char>('0' + (pid / 100) % 10);
            pbuf[3] = static_cast<char>('0' + (pid / 10) % 10);
            pbuf[4] = static_cast<char>('0' + pid % 10);
            pbuf[5] = '\0';
            // Skip leading zeros.
            const char* p = pbuf;
            while (*p == '0' && p[1] != '\0') ++p;
            ExcPutsRaw(p);
        }
        ExcPutsRaw(" (");
        for (int i = 0; i < 32; i++) {
            char ch = cur->name[i];
            if (ch == '\0') break;
            if (ch < 0x20 || ch > 0x7e) { ExcPutsRaw("?"); break; }
            ExcPutCharRaw(ch);
        }
        ExcPutsRaw(")\n");
    } else if (cur) {
        ExcPutsRaw(cpuTag); ExcPutsRaw("  PID   <bogus Process* ");
        ExcPutHex(reinterpret_cast<uint64_t>(cur));
        ExcPutsRaw(">\n");
    }

    ExcPutsRaw(cpuTag); ExcPutsRaw("  RIP   "); ExcPutHex(frame->ip);
    // Symbolicate RIP
    {
        const char* symName = nullptr;
        uint64_t symOff = 0;
        if (brook::KsymFindByAddr(frame->ip, &symName, &symOff))
        {
            ExcPutsRaw("  ");
            ExcPutsRaw(symName);
            ExcPutsRaw("+0x");
            if (symOff == 0) { ExcPutCharRaw('0'); }
            else {
                char obuf[17]; int oi = 0;
                uint64_t v = symOff;
                while (v) { obuf[oi++] = "0123456789abcdef"[v & 0xf]; v >>= 4; }
                while (oi > 0) ExcPutCharRaw(obuf[--oi]);
            }
        }
    }
    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  RSP   "); ExcPutHex(frame->sp);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CS    "); ExcPutHex(frame->cs);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  SS    "); ExcPutHex(frame->ss);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  FLAGS "); ExcPutHex(frame->flags); ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CR2   "); ExcPutHex(cr2);          ExcPutsRaw("\n");
    if (hasErrorCode) {
        ExcPutsRaw(cpuTag); ExcPutsRaw("  ERR   "); ExcPutHex(errorCode);
        if (vector == 14) {
            ExcPutsRaw(" [");
            ExcPutsRaw((errorCode & 1) ? "P " : "NP ");
            ExcPutsRaw((errorCode & 2) ? "W " : "R ");
            ExcPutsRaw((errorCode & 4) ? "U " : "K ");
            if (errorCode & 8) ExcPutsRaw("RSVD ");
            ExcPutsRaw("]");
        }
        ExcPutsRaw("\n");
    }

    // Preserve the core serial fault record before attempting optional MMIO.
    if (machineFatal)
        brook::DisplayPowerPanicRestore();

    // Human-readable exception description
    {
        const char* desc = brook::ExceptionDescribe(vector, errorCode, cr2,
                                                     frame->ip, fromUser);
        ExcPutsRaw(cpuTag); ExcPutsRaw("  DESC  "); ExcPutsRaw(desc); ExcPutsRaw("\n");
    }

    // For #GP in user mode, dump bytes at the faulting RIP via direct map.
    if (vector == 13 && fromUser)
    {
        static constexpr uint64_t DMAP_USR = 0xFFFF800000000000ULL;
        uint64_t cr3val;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
        cr3val &= 0x000FFFFFFFFFF000ULL;

        uint64_t ripAddr = frame->ip;
        // Walk page tables to get physical address of RIP page
        uint64_t* pml4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
        uint64_t pml4e = pml4[(ripAddr >> 39) & 0x1FF];
        if (pml4e & 1) {
            uint64_t* pdpt = reinterpret_cast<uint64_t*>(DMAP_USR + (pml4e & 0x000FFFFFFFFFF000ULL));
            uint64_t pdpte = pdpt[(ripAddr >> 30) & 0x1FF];
            if (pdpte & 1) {
                uint64_t* pd = reinterpret_cast<uint64_t*>(DMAP_USR + (pdpte & 0x000FFFFFFFFFF000ULL));
                uint64_t pde = pd[(ripAddr >> 21) & 0x1FF];
                if ((pde & 1) && !(pde & (1ULL << 7))) {
                    uint64_t* pt = reinterpret_cast<uint64_t*>(DMAP_USR + (pde & 0x000FFFFFFFFFF000ULL));
                    uint64_t pte = pt[(ripAddr >> 12) & 0x1FF];
                    ExcPutsRaw(cpuTag); ExcPutsRaw("  RIP PTE "); ExcPutHex(pte); ExcPutsRaw("\n");
                    if (pte & 1) {
                        uint64_t physPage = pte & 0x000FFFFFFFFFF000ULL;
                        uint64_t pageOff = ripAddr & 0xFFF;
                        uint8_t* kPtr = reinterpret_cast<uint8_t*>(DMAP_USR + physPage + pageOff);
                        // Dump 32 bytes at RIP
                        ExcPutsRaw(cpuTag); ExcPutsRaw("  CODE@RIP: ");
                        for (int i = 0; i < 32 && (pageOff + i) < 4096; ++i) {
                            uint8_t b = kPtr[i];
                            const char hex[] = "0123456789ABCDEF";
                            ExcPutCharRaw(hex[b >> 4]);
                            ExcPutCharRaw(hex[b & 0xF]);
                            ExcPutCharRaw(' ');
                        }
                        ExcPutsRaw("\n");
                        // Also dump 16 bytes BEFORE RIP for context
                        if (pageOff >= 16) {
                            ExcPutsRaw(cpuTag); ExcPutsRaw("  CODE@RIP-16: ");
                            for (int i = -16; i < 0; ++i) {
                                uint8_t b = kPtr[i];
                                const char hex[] = "0123456789ABCDEF";
                                ExcPutCharRaw(hex[b >> 4]);
                                ExcPutCharRaw(hex[b & 0xF]);
                                ExcPutCharRaw(' ');
                            }
                            ExcPutsRaw("\n");
                        }
                    }
                }
            }
        }
    }

    // For page faults, walk the page table hierarchy to diagnose the mapping.
    // Uses the direct physical map (DIRECT_MAP_BASE) to read page tables safely.
    if (vector == 14)
    {
        static constexpr uint64_t DMAP_USR = 0xFFFF800000000000ULL;

        uint64_t cr3val;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
        cr3val &= 0x000FFFFFFFFFF000ULL;

        ExcPutsRaw(cpuTag); ExcPutsRaw("  --- page table walk ---\n");
        ExcPutsRaw(cpuTag); ExcPutsRaw("  CR3   "); ExcPutHex(cr3val); ExcPutsRaw("\n");

        uint64_t* pml4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
        uint64_t pml4idx = (cr2 >> 39) & 0x1FF;
        uint64_t pml4e = pml4[pml4idx];
        ExcPutsRaw(cpuTag); ExcPutsRaw("  PML4["); ExcPutHex(pml4idx); ExcPutsRaw("] = ");
        ExcPutHex(pml4e); ExcPutsRaw("\n");

        if (pml4e & 1)
        {
            uint64_t* pdpt = reinterpret_cast<uint64_t*>(DMAP_USR + (pml4e & 0x000FFFFFFFFFF000ULL));
            uint64_t pdptidx = (cr2 >> 30) & 0x1FF;
            uint64_t pdpte = pdpt[pdptidx];
            ExcPutsRaw(cpuTag); ExcPutsRaw("  PDPT["); ExcPutHex(pdptidx); ExcPutsRaw("] = ");
            ExcPutHex(pdpte); ExcPutsRaw("\n");

            if (pdpte & 1)
            {
                uint64_t* pd = reinterpret_cast<uint64_t*>(DMAP_USR + (pdpte & 0x000FFFFFFFFFF000ULL));
                uint64_t pdidx = (cr2 >> 21) & 0x1FF;
                uint64_t pde = pd[pdidx];
                ExcPutsRaw(cpuTag); ExcPutsRaw("  PD["); ExcPutHex(pdidx); ExcPutsRaw("] = ");
                ExcPutHex(pde); ExcPutsRaw("\n");

                if ((pde & 1) && !(pde & (1ULL << 7)))
                {
                    uint64_t* pt = reinterpret_cast<uint64_t*>(DMAP_USR + (pde & 0x000FFFFFFFFFF000ULL));
                    uint64_t ptidx = (cr2 >> 12) & 0x1FF;
                    uint64_t pte = pt[ptidx];
                    ExcPutsRaw(cpuTag); ExcPutsRaw("  PT["); ExcPutHex(ptidx); ExcPutsRaw("] = ");
                    ExcPutHex(pte); ExcPutsRaw("\n");
                }
            }
            else
            {
                ExcPutsRaw(cpuTag); ExcPutsRaw("  PDPT entry NOT PRESENT\n");
                ExcPutsRaw(cpuTag); ExcPutsRaw("  PDPT page dump:\n");
                for (int d = 0; d < 8; ++d)
                {
                    ExcPutsRaw(cpuTag); ExcPutsRaw("    ["); ExcPutHex(static_cast<uint64_t>(d));
                    ExcPutsRaw("] = "); ExcPutHex(pdpt[d]);
                    ExcPutsRaw("\n");
                }
            }
        }
        ExcPutsRaw(cpuTag); ExcPutsRaw("  --- end walk ---\n");
    }

    // For user-mode faults, dump a few values from the user stack.
    if ((frame->cs & 3) == 3)
    {
        ExcPutsRaw(cpuTag); ExcPutsRaw("  --- user stack dump (RSP) ---\n");
        auto userRsp = frame->sp;
        static constexpr uint64_t DMAP_USR2 = 0xFFFF800000000000ULL;
        uint64_t cr3val;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3val));
        for (int i = 0; i < 8; ++i)
        {
            auto addr = userRsp + static_cast<uint64_t>(i) * 8;
            if (addr >= 0x800000000000ULL) break;

            uint64_t* l4 = reinterpret_cast<uint64_t*>(DMAP_USR2 + (cr3val & 0x000FFFFFFFFFF000ULL));
            uint64_t l4e = l4[(addr >> 39) & 0x1FF];
            if (!(l4e & 1)) { ExcPutsRaw(cpuTag); ExcPutsRaw("    (unmapped PML4)\n"); break; }
            uint64_t* l3 = reinterpret_cast<uint64_t*>(DMAP_USR2 + (l4e & 0x000FFFFFFFFFF000ULL));
            uint64_t l3e = l3[(addr >> 30) & 0x1FF];
            if (!(l3e & 1)) { ExcPutsRaw(cpuTag); ExcPutsRaw("    (unmapped PDPT)\n"); break; }
            uint64_t* l2 = reinterpret_cast<uint64_t*>(DMAP_USR2 + (l3e & 0x000FFFFFFFFFF000ULL));
            uint64_t l2e = l2[(addr >> 21) & 0x1FF];
            if (!(l2e & 1)) { ExcPutsRaw(cpuTag); ExcPutsRaw("    (unmapped PD)\n"); break; }
            uint64_t physPage;
            if (l2e & 0x80) {
                physPage = (l2e & 0x000FFFFFFFE00000ULL) + (addr & 0x1FFFFF);
            } else {
                uint64_t* l1 = reinterpret_cast<uint64_t*>(DMAP_USR2 + (l2e & 0x000FFFFFFFFFF000ULL));
                uint64_t l1e = l1[(addr >> 12) & 0x1FF];
                if (!(l1e & 1)) { ExcPutsRaw(cpuTag); ExcPutsRaw("    (unmapped PT)\n"); break; }
                physPage = (l1e & 0x000FFFFFFFFFF000ULL) + (addr & 0xFFF);
            }
            uint64_t val = *reinterpret_cast<uint64_t*>(DMAP_USR2 + physPage);

            ExcPutsRaw(cpuTag); ExcPutsRaw("    [RSP+");
            ExcPutHex(static_cast<uint64_t>(i * 8));
            ExcPutsRaw("] = ");
            ExcPutHex(val);
            ExcPutsRaw("\n");
        }
        ExcPutsRaw(cpuTag); ExcPutsRaw("  --- end user stack ---\n");
    }
    ExcStackWalk(rbp, 32, cpuTag);

    // Detect kernel stack guard page hits for #PF.
    if (vector == 14)
    {
        brook::Process* guardProc = brook::ProcessCurrent();
        if (guardProc && guardProc->kernelStackBase)
        {
            // Guard page is one page below kernelStackBase.
            uint64_t guardLow  = guardProc->kernelStackBase - 4096;
            // Guard page is one page above kernelStackTop.
            uint64_t guardHigh = guardProc->kernelStackBase + brook::KERNEL_STACK_SIZE;
            if (cr2 >= guardLow && cr2 < guardProc->kernelStackBase)
            {
                ExcPutsRaw(cpuTag); ExcPutsRaw("\n*** KERNEL STACK OVERFLOW (bottom guard page hit) ***\n");
            }
            else if (cr2 >= guardHigh && cr2 < guardHigh + 4096)
            {
                ExcPutsRaw(cpuTag); ExcPutsRaw("\n*** KERNEL STACK OVERFLOW (top guard page hit) ***\n");
            }
        }
    }

    // If the fault came from user mode (ring 3), kill the process and continue.
    // Kernel-mode faults are unrecoverable — halt.
    if constexpr (MayEndProcess) {
        if ((frame->cs & 3) == 3)
            ExcUserFaultExit(vector, frame, errorCode, cr2, swapgsDone, signalOverride,
                             &g_excDepthPerCpu[cpuSlot], cpuTag, fullRegs, true);
    }

    ExcPutsRaw(cpuTag); ExcPutsRaw("=== HALTED ===\n");

    // Halt here — kernel-mode exception is unrecoverable.
    // Use cli before hlt so timer interrupts don't wake us.
    for (;;) { __asm__ volatile("cli; hlt"); }
}

// Lockless read-only page-table walk for use in the #DF handler.
// Returns true if the virtual address has a present mapping via the given CR3.
// No locks, no allocations, no side effects — safe even on a corrupt stack.
static bool DfProbePageMapped(uint64_t cr3val, uint64_t va)
{
    static constexpr uint64_t HHDM = 0xFFFF800000000000ULL;
    static constexpr uint64_t PHYS = 0x000FFFFFFFFFF000ULL;
    uint64_t ptBase = cr3val & PHYS;
    if (!ptBase) return false;
    // A bad root (the case that brings us here) can hold any value: never
    // follow a table address outside the direct map, which would fault here.
    const uint64_t mapEnd = brook::VmmDirectMapEnd();
    auto outside = [mapEnd](uint64_t phys) { return mapEnd && (phys & PHYS) >= mapEnd; };
    if (outside(ptBase)) return false;

    auto* pml4 = reinterpret_cast<volatile uint64_t*>(ptBase + HHDM);
    uint64_t e4 = pml4[(va >> 39) & 0x1FF];
    if (!(e4 & 1) || outside(e4)) return false;

    auto* pdpt = reinterpret_cast<volatile uint64_t*>((e4 & PHYS) + HHDM);
    uint64_t e3 = pdpt[(va >> 30) & 0x1FF];
    if (!(e3 & 1)) return false;
    if (e3 & (1ULL << 7)) return true; // 1GB page
    if (outside(e3)) return false;

    auto* pd = reinterpret_cast<volatile uint64_t*>((e3 & PHYS) + HHDM);
    uint64_t e2 = pd[(va >> 21) & 0x1FF];
    if (!(e2 & 1)) return false;
    if (e2 & (1ULL << 7)) return true; // 2MB page
    if (outside(e2)) return false;

    auto* pt = reinterpret_cast<volatile uint64_t*>((e2 & PHYS) + HHDM);
    uint64_t e1 = pt[(va >> 12) & 0x1FF];
    return (e1 & 1) != 0;
}

static void HandleDoubleFault(InterruptFrame* frame, uint64_t errorCode)
{
    __asm__ volatile("cli");
    // Last gasp first (plain NT stores, no GS): if anything below faults, the
    // CPU shuts down and only this survives.
    {
        uint64_t cr2Early;
        __asm__ volatile("movq %%cr2, %0" : "=r"(cr2Early));
        const uint32_t cpuEarly = brook::FaultGuardCpuFromIstAddress(reinterpret_cast<uint64_t>(&cr2Early));
        brook::LastGaspFatal(cpuEarly, 8, frame->ip, frame->sp, cr2Early);
        brook::LastGaspSetState(brook::lastgasp::State::FatalHalt, 8);
    }

    uint32_t lapicId;
    __asm__ volatile("mov $1, %%eax; cpuid; shr $24, %%ebx; mov %%ebx, %0"
                     : "=r"(lapicId) : : "eax","ebx","ecx","edx");
    uint32_t cpuSlot = (lapicId < 64) ? lapicId : 0;

    char cpuTag[6] = {'[','C','0',']',' ','\0'};
    cpuTag[2] = static_cast<char>('0' + cpuSlot % 10);

    uint64_t cr2 = 0;
    uint64_t cr3 = 0;
    uint64_t rbp = 0;
    uint64_t currentProcRaw = 0;
    __asm__ volatile("movq %%cr2, %0" : "=r"(cr2));

    __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("movq %%rbp, %0" : "=r"(rbp));
    // The per-CPU environment (KernelCpuEnv, currentProcess at +184) without a
    // GS access: #DF can arrive in a window where GS still holds the user base
    // (or 0), and a #PF here would run on this IST stack. Take the kernel base
    // from IA32_GS_BASE if it is a kernel address, else IA32_KERNEL_GS_BASE,
    // and read it only through a mapped page.
    {
        auto rdmsr64 = [](uint32_t msr) {
            uint32_t lo, hi;
            __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
            return (static_cast<uint64_t>(hi) << 32) | lo;
        };
        uint64_t env = rdmsr64(0xC0000101u);
        if (env < 0xFFFF800000000000ULL) env = rdmsr64(0xC0000102u);
        if (env >= 0xFFFF800000000000ULL && (env & 7) == 0 && DfProbePageMapped(cr3, env + 184))
            currentProcRaw = *reinterpret_cast<volatile uint64_t*>(env + 184);
    }
    const uint32_t dfCpu = brook::FaultGuardCpuFromIstAddress(reinterpret_cast<uint64_t>(&cr2));
    if (dfCpu < 64) cpuTag[2] = static_cast<char>('0' + dfCpu % 10);

    // Keep #DF diagnostics independent of scheduler/process/compositor state.
    // A double fault can be caused by a bad kernel stack or wrong GS base, and
    // the generic handler's ProcessCurrent() path can fault before printing RIP.
    // Only this CPU stops; the others keep running. Keep the dump (and their
    // later output) in the serial tail so lastlog and the RAM stall record can
    // carry it to the next boot: on the RTX there is no UART, and the stall
    // watchdog resets the machine ~13 s later.
    brook::SerialTailKeepAfterPanic();
    // Silence normal serial output, but do not take over the serial ticket
    // lock as ExcForceSerialLock does: the other CPUs are not halted here, and
    // a lock left owned by nobody wedged every later KPrintf caller with
    // interrupts off (QEMU fault-guard df test, 17 Dec). The polled panic
    // path below needs no lock.
    brook::SerialPanicBegin();
    ExcPutsRaw("\n"); ExcPutsRaw(cpuTag); ExcPutsRaw("=== EXCEPTION ===\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("Vector: 008 (#DF Double Fault)\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  RIP   "); ExcPutHex(frame->ip);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  RSP   "); ExcPutHex(frame->sp);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CS    "); ExcPutHex(frame->cs);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  SS    "); ExcPutHex(frame->ss);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  FLAGS "); ExcPutHex(frame->flags); ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  ERR   "); ExcPutHex(errorCode);    ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CR2   "); ExcPutHex(cr2);          ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CR3   "); ExcPutHex(cr3);          ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  RBP   "); ExcPutHex(rbp);          ExcPutsRaw("\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  CURPROC_RAW "); ExcPutHex(currentProcRaw); ExcPutsRaw("\n");
    // Only dereference the process pointer if the page is provably mapped.
    // Use lockless PT walk to avoid faulting inside #DF (which = triple fault).
    if (currentProcRaw >= 0xFFFF800000000000ULL && (currentProcRaw & 0x7) == 0)
    {
        if (DfProbePageMapped(cr3, currentProcRaw))
        {
            auto* cur = reinterpret_cast<brook::Process*>(currentProcRaw);
            ExcPutsRaw(cpuTag); ExcPutsRaw("  CUR_PID "); ExcPutHex(cur->pid);
            ExcPutsRaw("  KSTACK_BASE "); ExcPutHex(cur->kernelStackBase);
            ExcPutsRaw("  KSTACK_TOP "); ExcPutHex(cur->kernelStackTop);
            ExcPutsRaw("\n");
            // BRO-179 forensic: dump the first struct qwords raw. With encoded
            // heap poison armed, a word reused from a kfree reads 0xDFDF<pid>_
            // DFDF<seq> — the FREEING pid (high marker, low payload) is readable
            // by eye here even though the #DF context is too fragile to run the
            // (serial-locking) HeapDecodePoison; the enqueue/#PF paths decode the
            // seq to the kfree callstack.
            if (!brook::PanicPairingProtectRawState()) {
                const uint64_t* praw = reinterpret_cast<const uint64_t*>(cur);
                for (uint32_t w = 0; w < 4; w++)
                {
                    ExcPutsRaw(cpuTag); ExcPutsRaw("  PROC[+"); ExcPutHex(w * 8);
                    ExcPutsRaw("] = "); ExcPutHex(praw[w]); ExcPutsRaw("\n");
                }
            }
        }
        else
        {
            ExcPutsRaw(cpuTag); ExcPutsRaw("  CUR_PROC page UNMAPPED — skipping dereference\n");
        }
    }
    ExcPutsRaw(cpuTag); ExcPutsRaw("  DESC  A second exception occurred while handling the first.\n");
    ExcPutsRaw(cpuTag); ExcPutsRaw("  NOTE  Minimal #DF dump: skipped ProcessCurrent(), stack walk, compositor halt.\n");

    if (frame->sp >= 0xFFFF800000000000ULL && DfProbePageMapped(cr3, frame->sp))
    {
        auto* sp = reinterpret_cast<uint64_t*>(frame->sp);
        uint64_t handlerRet = sp[5];
        uint64_t savedFramePtr = sp[6];
        ExcPutsRaw(cpuTag); ExcPutsRaw("  HANDLER_RET "); ExcPutHex(handlerRet); ExcPutsRaw("\n");
        ExcPutsRaw(cpuTag); ExcPutsRaw("  FULL_FRAME  "); ExcPutHex(savedFramePtr); ExcPutsRaw("\n");

        if (savedFramePtr >= frame->sp && savedFramePtr < frame->sp + 4096
            && DfProbePageMapped(cr3, savedFramePtr))
        {
            auto* ef = reinterpret_cast<FullExceptionFrame*>(savedFramePtr);
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_RIP   "); ExcPutHex(ef->rip);       ExcPutsRaw("\n");
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_RSP   "); ExcPutHex(ef->rsp);       ExcPutsRaw("\n");
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_CS    "); ExcPutHex(ef->cs);        ExcPutsRaw("\n");
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_FLAGS "); ExcPutHex(ef->rflags);    ExcPutsRaw("\n");
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_ERR   "); ExcPutHex(ef->errorCode); ExcPutsRaw("\n");
            if (!brook::PanicPairingProtectRawState()) {
                ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_RAX   "); ExcPutHex(ef->rax);       ExcPutsRaw("  FIRST_RBX "); ExcPutHex(ef->rbx); ExcPutsRaw("\n");
                ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_RDI   "); ExcPutHex(ef->rdi);       ExcPutsRaw("  FIRST_RSI "); ExcPutHex(ef->rsi); ExcPutsRaw("\n");
            }
            ExcPutsRaw(cpuTag); ExcPutsRaw("  FIRST_RBP   "); ExcPutHex(ef->rbp);       ExcPutsRaw("\n");
        }
    }

    if (cr2 >= frame->sp - 4096 && cr2 < frame->sp)
    {
        ExcPutsRaw(cpuTag);
        ExcPutsRaw("  HINT  CR2 is just below RSP; likely stack overflow/guard-page push fault.\n");
    }

    // Breadcrumbs: the last address-space switches, exits and root frees on
    // every CPU (fault_guard.h), then ask lastlog for a record. The flag is a
    // plain store; the lastlog thread on another CPU does the write.
    if (dfCpu < 64)
        brook::FaultGuardCrumb(dfCpu, brook::faultguard::Crumb::DoubleFault,
                               0, 0, frame->ip, cr2, false);
    brook::FaultGuardDumpCrumbs(ExcPutsRaw, 8);
    brook::LastLogRequestFlush();
    ExcPutsRaw(cpuTag); ExcPutsRaw("=== HALTED ===\n");
#if defined(BROOK_SSD_AUTO_RECOVERY)
    if (brook::PanicRecoveryResetArmed()) {
        // #DF may interrupt another panic before it stopped peers. Ask them to
        // halt before the reset; never attempt filesystem or journal writes on
        // this fragile exception stack. The serial dump above is best effort.
        brook::SmpHaltAllAPs();
        brook::PanicTestResetAfterDump();
    }
#endif
    for (;;) { __asm__ volatile("cli; hlt"); }
}

// ---------------------------------------------------------------------------
// HandleExceptionFull — called from assembly stubs (exception_stubs.S)
// for exceptions that need full GPR capture (#UD/#GP/#PF).
//
// Has access to all GPRs via FullExceptionFrame, enabling signal delivery
// that redirects user-mode execution to a registered signal handler.
// ---------------------------------------------------------------------------

namespace {
struct UserExceptionAffinityExit {
    bool active;
    ~UserExceptionAffinityExit()
    {
        if (!active) return;
        // Yield only from ordinary user-origin exceptions on the task stack.
        // The IRET frame, rather than the C interrupt state, restores user IF.
        __asm__ volatile("cli" ::: "memory");
        brook::SchedulerRespectCurrentAffinity();
    }
};
}
#ifdef BROOK_IA32_ENTRY
extern "C" void ExceptionStub128();

// One-way (ia32_policy.h): present the compat CS on every CPU, then open
// user int 0x80 to HandleIa32Int80.
bool brook::Ia32EntryArm()
{
    GdtEnableCompatCode();
    // Shadow first: the fault guard's repair copies shadow -> live.
    __atomic_store_n(&g_idtShadow[0x80].typeAttr, uint8_t(0x8E | (3u << 5)), __ATOMIC_RELEASE);
    __atomic_store_n(&g_idt[0x80].typeAttr, uint8_t(0x8E | (3u << 5)), __ATOMIC_RELEASE);
    return true;
}

extern "C" void HandleIa32Int80(FullExceptionFrame* frame)
{
    constexpr uint32_t Ia32Getpid = 20;
    constexpr uint32_t Ia32SetThreadArea = 243;
    constexpr uint32_t Ia32GetThreadArea = 244;
    constexpr int64_t Unsupported = -38;
    const auto number = static_cast<uint32_t>(frame->rax);
    frame->rax = Unsupported;
    if (frame->cs != GDT_USER_CODE && !GdtIsCompatCode(frame->cs)) return;
    const UserExceptionAffinityExit affinityExit{true};
    auto* proc = brook::ProcessCurrent();
    // The checkpoint has no i386 seccomp filter ABI. Deny even getpid
    // in processes that installed native filters instead of bypassing them.
    if (!proc || proc->isKernelThread || brook::SeccompLoad(proc)) return;
    if (number == Ia32Getpid) {
        frame->rax = brook::ProcessVisibleTgid(proc, brook::ProcessPidView(proc));
    } else if (number == Ia32SetThreadArea || number == Ia32GetThreadArea) {
        // The user copy may fault and sleep. Hold the task's kernel region
        // until the return boundary, as on the native syscall path.
        brook::SchedulerKernelRegionEnter(proc);
        __asm__ volatile("sti" ::: "memory");
        frame->rax = brook::Ia32ThreadArea(proc, number == Ia32SetThreadArea,
                                          static_cast<uint32_t>(frame->rbx),
                                          static_cast<uint16_t>(frame->ss));
        __asm__ volatile("cli" ::: "memory");
        brook::SchedulerKernelRegionLeave(proc);
        if (brook::SchedulerKernelOperationBoundary()) {
            brook::SchedulerYield();
            __builtin_trap();
        }
    }
}
#endif

extern "C" void HandleExceptionFull(FullExceptionFrame* ef, uint64_t vector,
                                    brook::FxsaveArea* entryFp)
{
    int mappingSignal=0,mappingSignalCode=0;
    if (vector == 13 && !(ef->cs & 3) && brook::HardLockupProbeFault(ef->rip, ef->rip)) return;
    // The assembly stub has already done SWAPGS if needed.
    __asm__ volatile("cli");
    // Nested, recoverable faults while resolving or diagnosing this exception
    // can overwrite CR2, even with IRQs disabled (for example a user-stack CoW
    // fault during a register dump). Retain this exception's original address.
    uint64_t cr2 = 0;
    __asm__ volatile("movq %%cr2, %0" : "=r"(cr2));
    // Kernel-mode #UD/#GP/#PF (user-copy faults included): vector + RIP breadcrumb.
    if (!(ef->cs & 3))
        brook::LastGaspVector(brook::LastGaspCpu(), static_cast<uint32_t>(vector),
                              static_cast<uint32_t>(ef->errorCode), ef->rip);

    if(brook::RegisterTestException(ef,vector,cr2))return;

    // If a panic is already active, this CPU must not produce output or
    // render a panic screen — it would garble the panicking CPU's work.
    // This catches CPUs that enter via ExceptionStub13/14 (which bypass
    // HandleException where the main guard lives).
    if (brook::SmpIsPanicActive())
    {
        if (brook::SmpIsPanicHaltOwner()) {
            ExcPutsRaw("PANIC_OWNER_EXCEPTION\n");
            brook::PanicTestResetAfterDump();
        }
        for (;;) __asm__ volatile("cli; hlt");
    }

    const bool fromUser = (ef->cs & 3) != 0;
    const UserExceptionAffinityExit affinityExit{fromUser && vector != 2 &&
                                                 vector != 8 && vector != 18};
    const auto captureFatalRegisters=[&]{
        if(!fromUser)return;
        if(auto* task=brook::ProcessCurrent())brook::CoreDumpPublishRegisters(task,{
            ef->r15,ef->r14,ef->r13,ef->r12,ef->rbp,ef->rbx,ef->r11,ef->r10,ef->r9,ef->r8,
            ef->rax,ef->rcx,ef->rdx,ef->rsi,ef->rdi,~uint64_t{0},ef->rip,ef->cs,ef->rflags,
            ef->rsp,ef->ss,task->fsBase,task->savedCtx.gsBase,0,0,0,0
        });
    };

    // Only the two explicit user-copy instructions can recover here. No locks,
    // lazy faults or scheduling: return through that stub's residual-count RET,
    // keeping every caller frame/guard alive and IRET's saved flags unchanged.
    if(vector==14) {
        const uint64_t fixup=brook::UserCopyFaultFixup({ef->rip,cr2,ef->rsi,ef->rdi,
            ef->rcx,ef->errorCode,ef->cs,ef->rflags});
        if(fixup) {
            __atomic_fetch_add(&brook::g_profFaultCount,1,__ATOMIC_RELAXED);
            ef->rip=fixup;return;
        }
    }

    // --- COW page fault handling (both kernel and user mode) ---
    // The kernel writes to user COW pages via sys_wait4, sys_read, etc.
    // These are kernel-mode writes (error code bit 2 = 0) to user-space
    // addresses that have COW protection. Handle them before the kernel
    // fault path to avoid a spurious panic.
    if (vector == 14)
    {
        __atomic_fetch_add(&brook::g_profFaultCount, 1, __ATOMIC_RELAXED);

        const uint64_t cr2cow = cr2;

        bool pfPresent = (ef->errorCode & 1) != 0;
        bool pfWrite   = (ef->errorCode & 2) != 0;
        // COW applies to user-mapped pages regardless of CPL
        bool isUserAddr = (cr2cow < 0x0000800000000000ULL);

        brook::Process* cowProc = brook::ProcessCurrent();
        if (pfPresent && pfWrite && isUserAddr && cowProc) {
            auto status=brook::UserMappingPageAccess(cowProc,cowProc->addressSpace,cr2cow,2,true);
            if (fromUser && brook::SchedulerKernelOperationBoundary()) {
                brook::SchedulerYield();__builtin_trap();
            }
            if (status==brook::UserPageAccess::Ready) {
                __asm__ volatile("invlpg (%0)"::"r"(cr2cow&~0xFFFULL):"memory");
                __asm__ volatile("sti");return;
            }
        }

        // Fault transactions finish before the user boundary, including failed
        // captures. Kernel-origin faults retain their outer operation boundary.
        if (fromUser && !pfPresent && isUserAddr && cowProc) {
            // This user-origin, nonpresent fault owns no outer kernel locks.
            // Paging may sleep/yield for storage; exception bookkeeping below
            // resumes with IF clear, as at entry.
            __asm__ volatile("sti":::"memory");
            const auto outcome=brook::ResolveUserMappingFault(cr2cow,ef->errorCode,brook::UserFaultOrigin::UserInstruction);
            __asm__ volatile("cli":::"memory");
            if (brook::SchedulerKernelOperationBoundary()) {
                brook::SchedulerYield();__builtin_trap();
            }
            if (outcome==brook::MappingFaultResult::Resolved) { __asm__ volatile("sti");return; }
            if(outcome==brook::MappingFaultResult::EndOfFile || outcome==brook::MappingFaultResult::IoError) {
                mappingSignal=7; // SIGBUS: BUS_ADRERR=2 / BUS_OBJERR=3
                mappingSignalCode=outcome==brook::MappingFaultResult::EndOfFile?2:3;
            }
        }

        // Kernel syscalls still copy some user buffers directly.  Until the
        // full BRO-004 uaccess sweep lands, let those kernel-mode reads fault
        // in lazy user VMAs and retry the instruction instead of panicking on
        // a valid-but-not-present user page.
        if (!fromUser && !pfPresent && isUserAddr && cowProc) {
            extern bool MemFdHandleUserFault(uint64_t, uint64_t);
            extern bool FileMapHandleUserFault(uint64_t, uint64_t);
            // Resolve with the interrupted kernel context's interrupt state.
            // If it had interrupts on it held no IRQ-off lock, and this same
            // resolver already runs with interrupts on in that context from
            // CopyToUser/CopyFromUser (user_copy.cpp EnsurePage). Kernel code
            // is not preempted by the tick, so this only lets IRQs (ticks, TLB
            // acks) through while the resolver does page-cache or file work.
            // A context that faulted with interrupts off keeps them off.
            const bool interruptible = (ef->rflags & 0x200) != 0;
            if (interruptible) __asm__ volatile("sti" ::: "memory");
            const bool resolved = MemFdHandleUserFault(cr2cow, ef->errorCode) ||
                                  FileMapHandleUserFault(cr2cow, ef->errorCode);
            __asm__ volatile("cli" ::: "memory");
            if (resolved) {
                __asm__ volatile("sti");
                return;
            }
        }
    }

    // For kernel-mode faults, dump full GPRs then delegate for diagnostics + halt.
    if (!fromUser)
    {
        // Acquire the panic-print lock so concurrent kernel faults on
        // other CPUs don't garble this dump.  Late-arriving CPUs halt
        // silently; the first faulting CPU produces the canonical dump.
        uint32_t cpuId = brook::SmpCurrentCpuIndex();
        if (!ExcPanicLockTry(cpuId))
        {
            for (;;) __asm__ volatile("cli; hlt");
        }
        // Silence SerialPuts/SerialPrintf on other CPUs so concurrent
        // SCHED/CLOSE/etc. messages don't interleave with this dump.
        ExcForceSerialLock();
        // Print all GPRs before delegating — HandleException only gets basic frame
        ExcPutsRaw("\n=== KERNEL FAULT ===\n");
        ExcPutsRaw("  VEC ");
        {
            char vbuf[4] = {'0','0','0','\0'};
            vbuf[0] = static_cast<char>('0' + (vector / 100) % 10);
            vbuf[1] = static_cast<char>('0' + (vector / 10) % 10);
            vbuf[2] = static_cast<char>('0' + vector % 10);
            ExcPutsRaw(vbuf);
        }
        ExcPutsRaw(" (");
        {
            static const char* excNames[] = {
                "#DE","#DB","NMI","#BP","#OF","#BR","#UD","#NM",
                "#DF","---","#TS","#NP","#SS","#GP","#PF","---"
            };
            ExcPutsRaw(vector < 16 ? excNames[vector] : "???");
        }
        ExcPutsRaw(")\n");
        ExcPutsRaw("  RIP "); ExcPutHex(ef->rip); ExcPutsRaw("  RSP "); ExcPutHex(ef->rsp); ExcPutsRaw("\n");
        ExcPutsRaw("  ERR "); ExcPutHex(ef->errorCode); ExcPutsRaw("  RFLAGS "); ExcPutHex(ef->rflags); ExcPutsRaw("\n");
        if (!brook::PanicPairingProtectRawState()) {
            ExcPutsRaw("  RAX "); ExcPutHex(ef->rax); ExcPutsRaw("  RBX "); ExcPutHex(ef->rbx); ExcPutsRaw("\n");
            ExcPutsRaw("  RCX "); ExcPutHex(ef->rcx); ExcPutsRaw("  RDX "); ExcPutHex(ef->rdx); ExcPutsRaw("\n");
            ExcPutsRaw("  RSI "); ExcPutHex(ef->rsi); ExcPutsRaw("  RDI "); ExcPutHex(ef->rdi); ExcPutsRaw("\n");
            ExcPutsRaw("  RBP "); ExcPutHex(ef->rbp); ExcPutsRaw("\n");
            ExcPutsRaw("  R8  "); ExcPutHex(ef->r8);  ExcPutsRaw("  R9  "); ExcPutHex(ef->r9);  ExcPutsRaw("\n");
            ExcPutsRaw("  R10 "); ExcPutHex(ef->r10); ExcPutsRaw("  R11 "); ExcPutHex(ef->r11); ExcPutsRaw("\n");
            ExcPutsRaw("  R12 "); ExcPutHex(ef->r12); ExcPutsRaw("  R13 "); ExcPutHex(ef->r13); ExcPutsRaw("\n");
            ExcPutsRaw("  R14 "); ExcPutHex(ef->r14); ExcPutsRaw("  R15 "); ExcPutHex(ef->r15); ExcPutsRaw("\n");
        }
        // CR2 is essential for #PF diagnosis
        {
            const uint64_t cr2val = cr2;
            ExcPutsRaw("  CR2 "); ExcPutHex(cr2val); ExcPutsRaw("\n");
        }
        // Symbolicate faulting RIP
        {
            const char* symName = nullptr;
            uint64_t symOff = 0;
            if (brook::KsymFindByAddr(ef->rip, &symName, &symOff))
            {
                ExcPutsRaw("  SYM "); ExcPutsRaw(symName);
                ExcPutsRaw("+0x"); ExcPutHex(symOff); ExcPutsRaw("\n");
            }
        }

        brook::Process* faultProc = brook::ProcessCurrent();
        if (faultProc && faultProc->kernelStackBase &&
            ef->rip >= faultProc->kernelStackBase &&
            ef->rip < faultProc->kernelStackTop)
        {
            ExcPutsRaw("  DIAG RIP is inside current process kernel stack [");
            ExcPutHex(faultProc->kernelStackBase);
            ExcPutsRaw(", ");
            ExcPutHex(faultProc->kernelStackTop);
            ExcPutsRaw(") - likely corrupted return/indirect branch target\n");
        }

        // Reserve while a peer can finish normal I/O. A reserved-bit page
        // fault intentionally avoids journal I/O on possibly corrupt tables.
#if defined(BROOK_AHCI_PANIC_TEST) || defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
        if(vector!=14 || !(ef->errorCode&8))brook::AhciPanicReserveBeforeHalt();
#endif
        // Halt all other CPUs and stop the compositor before rendering
        // the panic screen — otherwise the compositor will overwrite it.
        brook::SmpHaltAllAPs();
        brook::CompositorHalt();

        // BRO-176/SIG1 frame-attribution: a #PF whose error code has the
        // RESERVED bit (0x8) set means a paging-structure entry had a reserved
        // bit set — a CORRUPT page-table entry, the signature of a page-table
        // frame that was freed and reused (cross-domain frame reuse). CR2 is
        // the (direct-map) linear address whose translation tripped the reserved
        // bit; if it lies in the kernel direct map, CR2 - DIRECTMAP_BASE is the
        // physical frame whose entry we were reading. Dump that frame's PMM
        // descriptor + alloc/free history NOW (all other CPUs halted, so the
        // lock-free read is safe) — this names the corrupt frame and its owner
        // trail even if the QR render below re-faults on the same corruption
        // (which is why these crashes have produced no QR). vector 14 == #PF.
        if (vector == 14 && (ef->errorCode & 0x8))
        {
            const uint64_t cr2val = cr2;
            constexpr uint64_t kDirectMapBase = 0xFFFF800000000000ULL;
            constexpr uint64_t kDirectMapEnd  = 0xFFFFC00000000000ULL;
            ExcPutsRaw("  RSVD-BIT #PF — corrupt paging entry (reused page-table frame?)\n");
            if (cr2val >= kDirectMapBase && cr2val < kDirectMapEnd)
            {
                uint64_t phys = (cr2val - kDirectMapBase) & ~0xFFFULL;
                ExcPutsRaw("  corrupt-table frame phys "); ExcPutHex(phys); ExcPutsRaw("\n");
                uint32_t used = 0, ref = 0, mapc = 0, tag = 0, owner = 0;
                PmmDescribe(phys, &used, &ref, &mapc, &tag, &owner);
                static const char* tagName[8] = {
                    "Free","KernelCode","KernelData","PageTable",
                    "Heap","Device","User","System"
                };
                ExcPutsRaw("  [PMM used="); ExcPutHex(used);
                ExcPutsRaw(" ref=");  ExcPutHex(ref);
                ExcPutsRaw(" map=");  ExcPutHex(mapc);
                ExcPutsRaw(" tag=");  ExcPutsRaw(tag < 8 ? tagName[tag] : "?");
                ExcPutsRaw(" owner=pid"); ExcPutHex(owner); ExcPutsRaw("]\n");
                // A halted peer may own the PMM lock. Never wait for it here.
                if (!PmmTryDumpFreeLog(phys))
                    ExcPutsRaw("  PMM history unavailable: lock busy\n");

                bool recoveryResetArmed = false;
#if defined(BROOK_SSD_AUTO_RECOVERY)
                recoveryResetArmed = brook::PanicRecoveryResetArmed();
#endif
                if (recoveryResetArmed) {
                    // The reverse-map walk and direct frame reads can fault or
                    // run indefinitely on corrupt tables, before reset.
                    ExcPutsRaw("  unsafe page-table scan skipped for armed recovery\n");
                } else {

                    // BRO-179: name the leaking mapper FIRST — scan every live
                    // process's user page table for a present PTE still pointing at
                    // this recycled frame. Authoritative (PMM mapCount is
                    // unreliable). Done BEFORE the frame[0..7] dump because that dump
                    // reads the corrupt frame through the direct map and has been
                    // observed to nested-fault (the corruption can hit the direct-map
                    // tables themselves), truncating output. The reverse-map reads
                    // OTHER processes' tables, so it survives. All APs are halted and
                    // every table pointer is range-checked.
                    ProcessDumpFrameMappers(phys);

                    // Dump the corrupt frame's first 8 qwords + the faulting entry.
                    // CLASSIFIES the corruption: if this "page table" is full of
                    // user data (ASCII, 0x00007fff... stack pointers) the frame was
                    // written THROUGH A STALE TLB mapping after being reused — a
                    // missing cross-CPU shootdown on free (the leading hypothesis:
                    // VmmFreePages only does a local Invlpg). If instead a single
                    // entry is a plausible-but-misflagged PTE, it's a torn/garbage
                    // PTE write. The faulting entry index is (CR2 & 0xFFF) / 8.
                    if (!brook::PanicPairingProtectRawState()) {
                        const uint64_t* frame =
                            reinterpret_cast<const uint64_t*>(kDirectMapBase + phys);
                        ExcPutsRaw("  frame[0..7]:\n");
                        for (uint32_t q = 0; q < 8; q++)
                        {
                            ExcPutsRaw("    +"); ExcPutHex(q * 8);
                            ExcPutsRaw(" "); ExcPutHex(frame[q]); ExcPutsRaw("\n");
                        }
                        uint32_t fidx = static_cast<uint32_t>((cr2val & 0xFFF) / 8);
                        ExcPutsRaw("  faulting entry["); ExcPutHex(fidx);
                        ExcPutsRaw("] = "); ExcPutHex(frame[fidx]); ExcPutsRaw("\n");

                        // BRO-179 forensic: if any of these qwords carries the 0xDFDF
                        // poison marker, decode the ORIGINAL owner PID + free-seq and
                        // dump that frame's alloc/free callstack history — the
                        // corruption names the frame's previous life and who freed it.
                        // Try both the heap (kfree-over-live) and PMM (frame) decoders.
                        ExcPutsRaw("  [BRO179 poison decode of corrupt qwords]\n");
                        for (uint32_t q = 0; q < 8; q++)
                        {
                            PmmDecodePoison(frame[q]);
                            brook::HeapDecodePoison(frame[q]);
                        }
                        PmmDecodePoison(frame[fidx]);
                        brook::HeapDecodePoison(frame[fidx]);
                    }
                }
            }
            // These RSVD/corrupt-table faults make the QR renderer re-fault
            // (it walks memory through the same corrupt tables) — that nested
            // fault is the "no panic, CPU pegged" livelock. The serial dump
            // above IS the canonical record for this crash class, so halt this
            // CPU cleanly now instead of entering the doomed render. Other
            // CPUs were already halted by SmpHaltAllAPs() above.
            ExcPutsRaw("  [RSVD-corrupt-table: halting; serial dump above is the record]\n");
            brook::DisplayPowerPanicRestore();
#if defined(BROOK_SSD_AUTO_RECOVERY)
            // Do not attempt the QR renderer or journal on corrupt page tables.
            // If recovery has already armed reset, the bounded panic delay can
            // still give the serial diagnostic time to reach the receiver.
            brook::PanicTestResetAfterDump();
#endif
            for (;;) __asm__ volatile("cli; hlt");
        }

        brook::DisplayPowerPanicRestore();
        // Render visual panic screen with full register state + QR code
        {
            uint32_t physStride = 0;
            volatile uint32_t* physFb = brook::CompositorGetPhysFb(&physStride);
            uint32_t fbW = 0, fbH = 0;
            brook::CompositorGetPhysDims(&fbW, &fbH);
            if (physFb && fbW && fbH && !brook::PanicTestHeadlessEnabled())
            {
                uint32_t fbStride = physStride * 4; // pixel stride → byte stride
                brook::PanicCPURegs pregs = {};
                pregs.rax = ef->rax; pregs.rbx = ef->rbx;
                pregs.rcx = ef->rcx; pregs.rdx = ef->rdx;
                pregs.rsi = ef->rsi; pregs.rdi = ef->rdi;
                pregs.r8  = ef->r8;  pregs.r9  = ef->r9;
                pregs.r10 = ef->r10; pregs.r11 = ef->r11;
                pregs.r12 = ef->r12; pregs.r13 = ef->r13;
                pregs.r14 = ef->r14; pregs.r15 = ef->r15;
                pregs.rip = ef->rip; pregs.rsp = ef->rsp;
                pregs.rbp = ef->rbp; pregs.rflags = ef->rflags;
                pregs.cs  = static_cast<uint16_t>(ef->cs);
                pregs.ss  = static_cast<uint16_t>(ef->ss);
                __asm__ volatile("movq %%cr0, %0" : "=r"(pregs.cr0));
                pregs.cr2 = cr2;
                __asm__ volatile("movq %%cr3, %0" : "=r"(pregs.cr3));
                __asm__ volatile("movq %%cr4, %0" : "=r"(pregs.cr4));

                // Walk stack for trace
                brook::PanicStackTrace ptrace = {};
                uint64_t* rbpPtr = reinterpret_cast<uint64_t*>(ef->rbp);
                const auto stackBounds=brook::PanicCurrentStackBounds();
                ptrace.rip[0] = ef->rip;
                ptrace.depth = 1;
                for (uint8_t d = 1; d < brook::PANIC_MAX_STACK_DEPTH; d++)
                {
                    uint64_t addr = reinterpret_cast<uint64_t>(rbpPtr);
                    if ((addr&7) || !stackBounds.Contains(addr,16)) break;
                    ptrace.rip[d] = rbpPtr[1];
                    ptrace.depth = d + 1;
                    const uint64_t next=rbpPtr[0];
                    if(next<=addr)break;
                    rbpPtr = reinterpret_cast<uint64_t*>(next);
                }

                // Exception info
                brook::PanicExceptionInfo excInfo = {};
                excInfo.vector    = static_cast<uint8_t>(vector);
                excInfo.errorCode = static_cast<uint32_t>(ef->errorCode);
                brook::Process* curProc  = brook::ProcessCurrent();
                excInfo.pid       = curProc ? curProc->pid : 0;

                // Process list snapshot (all CPUs halted, no lock needed)
                static brook::PanicProcessList procList;
                procList.count = 0;
                uint32_t nProcs = brook::PanicGetProcessCount();
                for (uint32_t pi = 0; pi < nProcs && procList.count < brook::PANIC_MAX_PROCESSES; pi++)
                {
                    brook::Process* p = brook::PanicGetProcess(pi);
                    if (!p) continue;
                    auto& e = procList.entries[procList.count];
                    // SIG2: validate before deref (see panic.cpp) so a corrupt
                    // Process* can't fault the panic handler into a hung double-panic.
                    uint64_t pv = reinterpret_cast<uint64_t>(p);
                    bool plausible = pv >= 0xFFFF800000000000ULL && (pv & 0x7) == 0;
                    if (!plausible || p->magic != brook::PROCESS_MAGIC)
                    {
                        e.pid = 0xFFFF; e.state = 0xFF; e.cpu = 0xFF; e.rip = pv;
                        e.name[0] = '?'; e.name[1] = '\0';
                        e.tgid = 0; e.asLiveThreads = -1; e.refCount = 0;
                        e.flags = brook::PANIC_PROC_MAGIC_BAD;
                        procList.count++;
                        continue;
                    }
                    e.pid   = p->pid;
                    e.state = static_cast<uint8_t>(p->state);
                    e.cpu   = (p->runningOnCpu >= 0) ? static_cast<uint8_t>(p->runningOnCpu) : 0xFF;
                    e.rip   = p->savedCtx.rip;
                    for (uint32_t j = 0; j < brook::PANIC_PROCESS_NAME_LEN; j++)
                        e.name[j] = (p->name[j]) ? p->name[j] : '\0';
                    e.tgid = p->tgid;
                    bool leader = !p->isThread;
                    e.asLiveThreads = leader
                        ? static_cast<int16_t>(__atomic_load_n(&p->asLiveThreads, __ATOMIC_RELAXED))
                        : static_cast<int16_t>(-1);
                    e.refCount = static_cast<int16_t>(__atomic_load_n(&p->refCount, __ATOMIC_RELAXED));
                    e.flags = 0;
                    if (p->isThread)        e.flags |= brook::PANIC_PROC_IS_THREAD;
                    if (p->reapable)        e.flags |= brook::PANIC_PROC_REAPABLE;
                    if (p->isKernelThread)  e.flags |= brook::PANIC_PROC_IS_KTHREAD;
                    procList.count++;
                }

                // System metadata
                static brook::PanicSystemInfo sysInfo = {};
                {
                    uint32_t cpuIdx = brook::SmpCurrentCpuIndex();
                    sysInfo.cpuIndex = static_cast<uint8_t>(cpuIdx);
                    sysInfo.cpuCount = static_cast<uint8_t>(brook::SmpGetCpuCount());
                    uint32_t lo, hi;
                    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
                    sysInfo.tscTicks = (static_cast<uint64_t>(hi) << 32) | lo;
                    auto* tss = GdtGetTss(cpuIdx);
                    sysInfo.tssRsp0 = tss ? tss->rsp[0] : 0;
                    const char* hash = brook::BuildGitHash();
                    for (uint32_t j = 0; j < brook::PANIC_GIT_HASH_LEN - 1 && hash[j]; j++)
                        sysInfo.gitHash[j] = hash[j];
                    sysInfo.gitHash[brook::PANIC_GIT_HASH_LEN - 1] = '\0';
                }

                static brook::PanicCpuList cpuList;
                brook::PanicCaptureCpuList(&cpuList);
                brook::PanicScreenInfo psi = {};
                psi.message   = "Unrecoverable kernel exception";
                psi.regs      = &pregs;
                psi.trace     = &ptrace;
                psi.excInfo   = &excInfo;
                psi.procList  = &procList;
                psi.sysInfo   = &sysInfo;
                psi.cpuList   = &cpuList;
                psi.vector    = vector;
                psi.errorCode = ef->errorCode;
                brook::PanicScreenRender(const_cast<uint32_t*>(physFb), fbW, fbH, fbStride, &psi);

                // Present the panic screen to the actual scanout (no-op for
                // direct-mapped FBs; virtio-gpu reverts scanout + transfers/flushes).
                brook::DisplayPanicPresent();
            }
            else
            {
                // Do not walk a potentially corrupt exception stack merely
                // to produce a headless packet. Keep the original RIP and
                // registers even when no display exists.
                brook::PanicCPURegs regs = {};
                regs.rax=ef->rax; regs.rbx=ef->rbx; regs.rcx=ef->rcx; regs.rdx=ef->rdx;
                regs.rsi=ef->rsi; regs.rdi=ef->rdi;
                regs.r8=ef->r8; regs.r9=ef->r9; regs.r10=ef->r10; regs.r11=ef->r11;
                regs.r12=ef->r12; regs.r13=ef->r13; regs.r14=ef->r14; regs.r15=ef->r15;
                regs.rip=ef->rip; regs.rsp=ef->rsp; regs.rbp=ef->rbp; regs.rflags=ef->rflags;
                regs.cs=static_cast<uint16_t>(ef->cs); regs.ss=static_cast<uint16_t>(ef->ss);
                __asm__ volatile("movq %%cr0, %0" : "=r"(regs.cr0));
                regs.cr2=cr2;
                __asm__ volatile("movq %%cr3, %0" : "=r"(regs.cr3));
                __asm__ volatile("movq %%cr4, %0" : "=r"(regs.cr4));
                brook::PanicStackTrace trace = {};trace.rip[0]=ef->rip;trace.depth=1;
                brook::PanicExceptionInfo exception = {};
                exception.vector=static_cast<uint8_t>(vector);
                exception.errorCode=static_cast<uint32_t>(ef->errorCode);
                auto* current=brook::ProcessCurrent();exception.pid=current?current->pid:0;
                brook::PanicSystemInfo system = {};
                const uint32_t cpu=brook::SmpCurrentCpuIndex();
                system.cpuIndex=static_cast<uint8_t>(cpu);
                system.cpuCount=static_cast<uint8_t>(brook::SmpGetCpuCount());
                uint32_t lo,hi;__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
                system.tscTicks=(static_cast<uint64_t>(hi)<<32)|lo;
                auto* tss=GdtGetTss(cpu);system.tssRsp0=tss?tss->rsp[0]:0;
                const char* hash=brook::BuildGitHash();
                for(uint32_t i=0;i<brook::PANIC_GIT_HASH_LEN-1 && hash[i];++i)system.gitHash[i]=hash[i];
                const char* branch=brook::BuildGitBranch();
                for(uint32_t i=0;i<brook::PANIC_GIT_BRANCH_LEN-1 && branch[i];++i)system.gitBranch[i]=branch[i];
                static brook::PanicCpuList cpus;
                brook::PanicCaptureCpuList(&cpus);
                brook::PanicRenderQR(nullptr,0,0,0,&regs,&trace,&exception,nullptr,&system,nullptr,
                                     &cpus,"Unrecoverable kernel exception");
            }
        }

        // This path already owns the panic print lock. HandleException below
        // deliberately halts a second lock claimant, so the opt-in test reset
        // must run after the visual dump but before that fallback.
        brook::PanicTestResetAfterDump();

        InterruptFrame ifrm;
        ifrm.ip    = ef->rip;
        ifrm.cs    = ef->cs;
        ifrm.flags = ef->rflags;
        ifrm.sp    = ef->rsp;
        ifrm.ss    = ef->ss;
        HandleException(static_cast<uint8_t>(vector), &ifrm, ef->errorCode, true, false, &cr2);
        // HandleException never returns for kernel faults.
        for (;;) __asm__ volatile("cli; hlt");
    }

    // --- User-mode fault ---
    auto* proc = brook::ProcessCurrent();
    const int signum = mappingSignal ? mappingSignal : ExceptionToSignal(static_cast<uint8_t>(vector));
    const int32_t signalCode = mappingSignal ? mappingSignalCode :
        vector == 14 ? ((ef->errorCode & 1) ? SEGV_ACCERR : SEGV_MAPERR) : SI_KERNEL;
    const uint64_t faultAddress = vector == 14 ? cr2 : vector == 6 ? ef->rip : 0;
    const auto sa = proc ? brook::ReadSignalAction(proc->tgid, signum - 1) : brook::KernelSigaction{};
    const bool hasHandler = sa.handler > 1;
    const bool deliver = hasHandler && !(proc->sigMask & (1ULL << (signum - 1)));
    const int previousStackFlags = deliver ?
        brook::SignalAltstackFlags(proc->sigAltstackSp, proc->sigAltstackSize, proc->sigAltstackFlags, ef->rsp) : 2;
    const bool useAlt = (sa.flags & brook::SA_ONSTACK) && previousStackFlags == 0;
    brook::QueueFaultSignalLog(proc, signum, signalCode, ef->rip, faultAddress, hasHandler,
                              useAlt || previousStackFlags == 1, brook::FaultSignalSource::Exception);

    // Debug switch, off at boot (`fault dump verbose on`). Everything it gates
    // below runs with interrupts off and used to be written straight to the
    // UART for every user fault, handled ones included: 200 ms (handled) to
    // 480 ms (fatal) per fault with no ticks and no TLB acks on this CPU. The
    // default record is the queued FAULT_SIG pair above, plus the compact
    // fatal summary in ExcUserFaultExit.
    const bool verboseDump = brook::FaultDumpVerbose() && !brook::PanicPairingProtectRawState();

    // For user faults that can carry corruption (#GP non-canonical
    // pointer, #SS bad stack op, #PF unmapped deref), dump all GPRs plus the
    // BRO-179 poison-origin trace. The corruption surfaces through whichever
    // vector the bad value happens to hit, so cover all three.
    if (verboseDump && (vector == 13 || vector == 12 || vector == 14))
    {
        // BRO-198: do NOT ExcForceSerialLock() here — this is the USER-fault
        // dump and the kernel survives the fault. Permanently silencing serial /
        // resetting the ticket lock for a recoverable user crash is the bug.
        // The dump uses lock-free ExcPutsRaw and prints without it.
        ExcPutsRaw("\n[FAULT] User fault vec="); ExcPutHex(vector);
        ExcPutsRaw(" — full register dump:\n");
        ExcPutsRaw("  RIP "); ExcPutHex(ef->rip); ExcPutsRaw("\n");
        ExcPutsRaw("  RSP "); ExcPutHex(ef->rsp); ExcPutsRaw("\n");
        ExcPutsRaw("  RDI "); ExcPutHex(ef->rdi); ExcPutsRaw("\n");
        ExcPutsRaw("  RSI "); ExcPutHex(ef->rsi); ExcPutsRaw("\n");
        ExcPutsRaw("  RAX "); ExcPutHex(ef->rax); ExcPutsRaw("\n");
        ExcPutsRaw("  RCX "); ExcPutHex(ef->rcx); ExcPutsRaw("\n");
        ExcPutsRaw("  RDX "); ExcPutHex(ef->rdx); ExcPutsRaw("\n");
        ExcPutsRaw("  RBX "); ExcPutHex(ef->rbx); ExcPutsRaw("\n");
        ExcPutsRaw("  RBP "); ExcPutHex(ef->rbp); ExcPutsRaw("\n");
        ExcPutsRaw("  R8  "); ExcPutHex(ef->r8);  ExcPutsRaw("\n");
        ExcPutsRaw("  R9  "); ExcPutHex(ef->r9);  ExcPutsRaw("\n");
        ExcPutsRaw("  R10 "); ExcPutHex(ef->r10); ExcPutsRaw("\n");
        ExcPutsRaw("  R11 "); ExcPutHex(ef->r11); ExcPutsRaw("\n");
        ExcPutsRaw("  R12 "); ExcPutHex(ef->r12); ExcPutsRaw("\n");
        ExcPutsRaw("  R13 "); ExcPutHex(ef->r13); ExcPutsRaw("\n");
        ExcPutsRaw("  R14 "); ExcPutHex(ef->r14); ExcPutsRaw("\n");
        ExcPutsRaw("  R15 "); ExcPutHex(ef->r15); ExcPutsRaw("\n");
        ExcPutsRaw("  ERR "); ExcPutHex(ef->errorCode); ExcPutsRaw("\n");

        // Dump code bytes at RIP via direct map
        static constexpr uint64_t DMAP_USR = 0xFFFF800000000000ULL;
        uint64_t cr3val;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
        cr3val &= 0x000FFFFFFFFFF000ULL;
        uint64_t ripAddr = ef->rip;
        uint64_t* pml4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
        uint64_t pml4e = pml4[(ripAddr >> 39) & 0x1FF];
        if (pml4e & 1) {
            uint64_t* pdpt = reinterpret_cast<uint64_t*>(DMAP_USR + (pml4e & 0x000FFFFFFFFFF000ULL));
            uint64_t pdpte = pdpt[(ripAddr >> 30) & 0x1FF];
            if (pdpte & 1) {
                uint64_t* pd = reinterpret_cast<uint64_t*>(DMAP_USR + (pdpte & 0x000FFFFFFFFFF000ULL));
                uint64_t pde = pd[(ripAddr >> 21) & 0x1FF];
                if ((pde & 1) && !(pde & (1ULL << 7))) {
                    uint64_t* pt = reinterpret_cast<uint64_t*>(DMAP_USR + (pde & 0x000FFFFFFFFFF000ULL));
                    uint64_t pte = pt[(ripAddr >> 12) & 0x1FF];
                    if (pte & 1) {
                        uint64_t physPage = pte & 0x000FFFFFFFFFF000ULL;
                        uint64_t pageOff = ripAddr & 0xFFF;
                        uint8_t* kPtr = reinterpret_cast<uint8_t*>(DMAP_USR + physPage + pageOff);
                        ExcPutsRaw("  CODE@RIP: ");
                        for (int i = -16; i < 32 && (pageOff + i) < 4096 && (pageOff + i) >= 0; ++i) {
                            if (i == 0) ExcPutsRaw(">> ");
                            uint8_t b = kPtr[i];
                            const char hex[] = "0123456789ABCDEF";
                            ExcPutCharRaw(hex[b >> 4]);
                            ExcPutCharRaw(hex[b & 0xF]);
                            ExcPutCharRaw(' ');
                        }
                        ExcPutsRaw("\n");
                    }
                }
            }
        }
        // Read a user qword via a manual page-table walk + direct map. This
        // bypasses the TLB (it walks the in-memory tables directly), so it
        // reflects the CURRENT mapping regardless of stale TLB state — used by
        // the USER_RSP / RBP-chain dumps and the BRO-179 poison-origin trace.
        auto readUser64 = [&](uint64_t uva) -> uint64_t {
            uint64_t* p4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
            uint64_t e4 = p4[(uva >> 39) & 0x1FF];
            if (!(e4 & 1)) return 0xDEAD1;
            uint64_t* p3 = reinterpret_cast<uint64_t*>(DMAP_USR + (e4 & 0x000FFFFFFFFFF000ULL));
            uint64_t e3 = p3[(uva >> 30) & 0x1FF];
            if (!(e3 & 1)) return 0xDEAD2;
            uint64_t* p2 = reinterpret_cast<uint64_t*>(DMAP_USR + (e3 & 0x000FFFFFFFFFF000ULL));
            uint64_t e2 = p2[(uva >> 21) & 0x1FF];
            if (!(e2 & 1)) return 0xDEAD3;
            if (e2 & (1ULL << 7)) { // 2MB page
                uint64_t phys = (e2 & 0x000FFFFFFFE00000ULL) | (uva & 0x1FFFFFULL);
                return *reinterpret_cast<uint64_t*>(DMAP_USR + phys);
            }
            uint64_t* p1 = reinterpret_cast<uint64_t*>(DMAP_USR + (e2 & 0x000FFFFFFFFFF000ULL));
            uint64_t e1 = p1[(uva >> 12) & 0x1FF];
            if (!(e1 & 1)) return 0xDEAD4;
            uint64_t phys = (e1 & 0x000FFFFFFFFFF000ULL) | (uva & 0xFFF);
            return *reinterpret_cast<uint64_t*>(DMAP_USR + phys);
        };

        ExcPutsRaw("  USER_RSP: ");
        for (int i = 0; i < 8; ++i) {
            ExcPutHex(readUser64(ef->rsp + static_cast<uint64_t>(i) * 8));
            ExcPutCharRaw(' ');
        }
        ExcPutsRaw("\n");
        ExcPutsRaw("  USER_RBP_CHAIN:\n");
        uint64_t rbp = ef->rbp;
        for (int i = 0; i < 8 && rbp >= 0x1000 && rbp < 0x800000000000ULL; ++i) {
            uint64_t next = readUser64(rbp);
            uint64_t ret  = readUser64(rbp + 8);
            ExcPutsRaw("    ");
            ExcPutHex(rbp);
            ExcPutsRaw(" -> ");
            ExcPutHex(next);
            ExcPutsRaw(" ret=");
            ExcPutHex(ret);
            ExcPutsRaw("\n");
            if (next <= rbp || next >= 0x800000000000ULL) break;
            rbp = next;
        }

        // BRO-179 poison-origin trace: the freed-while-mapped sweep below is
        // capped at 16 hits and only catches frames already in the free-log;
        // it has been missing the EXACT frame the program dereferenced
        // (0xDFDFDFDF, the heap kfree-poison written ONLY at heap.cpp:142).
        // Here we find the first poison qword on the user stack, resolve its
        // backing VA->phys, and dump that frame's CURRENT PMM descriptor +
        // free-log. This names the poison-bearing frame's provenance (tag/pid
        // transitions) directly, regardless of the sweep cap. Crash-only.
        {
            auto vaToPhys = [&](uint64_t uva) -> uint64_t {
                uint64_t* p4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
                uint64_t e4 = p4[(uva >> 39) & 0x1FF]; if (!(e4 & 1)) return 0;
                uint64_t* p3 = reinterpret_cast<uint64_t*>(DMAP_USR + (e4 & 0x000FFFFFFFFFF000ULL));
                uint64_t e3 = p3[(uva >> 30) & 0x1FF]; if (!(e3 & 1)) return 0;
                uint64_t* p2 = reinterpret_cast<uint64_t*>(DMAP_USR + (e3 & 0x000FFFFFFFFFF000ULL));
                uint64_t e2 = p2[(uva >> 21) & 0x1FF]; if (!(e2 & 1)) return 0;
                if (e2 & (1ULL << 7)) return (e2 & 0x000FFFFFFFE00000ULL) | (uva & 0x1FFFFFULL);
                uint64_t* p1 = reinterpret_cast<uint64_t*>(DMAP_USR + (e2 & 0x000FFFFFFFFFF000ULL));
                uint64_t e1 = p1[(uva >> 12) & 0x1FF]; if (!(e1 & 1)) return 0;
                return (e1 & 0x000FFFFFFFFFF000ULL) | (uva & 0xFFF);
            };
            auto describePoisonFrame = [&](const char* label, uint64_t uva) {
                uint64_t phys = vaToPhys(uva);
                ExcPutsRaw("  POISON-ORIGIN "); ExcPutsRaw(label);
                ExcPutsRaw(" VA="); ExcPutHex(uva);
                ExcPutsRaw(" phys="); ExcPutHex(phys & ~0xFFFULL);
                ExcPutsRaw(phys ? "\n" : " (unmapped)\n");
                // BRO-179: dump this frame's PMM alloc/free history (with the
                // symbolized callstacks) so we see its cross-domain transition
                // (e.g. freed by pid X via path A, then handed to this process)
                // EVEN when the corruption is non-poison data and the co-owner
                // mapping has already gone — the historical reflog survives.
                // Lock-free (no g_pmmLock): safe only because all APs are halted
                // here (SmpHaltAllAPs above); taking the lock at IF=0 could
                // deadlock against an AP halted mid-critical-section.
                if (phys)
                    PmmDumpFreeLogNoLock(phys & ~0xFFFULL);
            };
            // Always describe the frame backing the faulting stack pointer.
            describePoisonFrame("RSP", ef->rsp);
            // Scan the user stack upward for the first poison qword and describe
            // the frame it lives in (may differ from RSP's page).
            uint64_t lastPoisonVA = 0;
            uint64_t poisonPhys = 0;
            for (int i = 0; i < 512; ++i) {
                uint64_t slotVA = ef->rsp + static_cast<uint64_t>(i) * 8;
                uint64_t v = readUser64(slotVA);
                // BRO-179: match the 0xDFDF marker in the high 16 bits of either
                // 32-bit half — catches BOTH the plain 0xDFDFDFDF poison and the
                // PID/seq-encoded forensic poison (0xDFDF<pid>_DFDF<seq>).
                bool isPoison = ((v >> 48) == 0xDFDFULL) ||
                                (((v >> 16) & 0xFFFFULL) == 0xDFDFULL);
                if (isPoison) {
                    uint64_t pageVA = slotVA & ~0xFFFULL;
                    if (pageVA != lastPoisonVA) {
                        describePoisonFrame("STACK-POISON", slotVA);
                        // Lock-free decode: name the kfree (pid + callstack) that
                        // wrote this poison. HeapDecodePoison only reads static
                        // rings (no g_pmmLock), safe with APs halted at IF=0.
                        brook::HeapDecodePoison(v);
                        lastPoisonVA = pageVA;
                        if (!poisonPhys) poisonPhys = vaToPhys(slotVA) & ~0xFFFULL;
                    }
                }
            }
            // BRO-179: name every live process that maps the poison-bearing
            // stack frame. Authoritative (lock-free direct-map page walk; all
            // APs already halted by SmpHaltAllAPs above). If a process OTHER than
            // the faulting one maps it, this frame was handed to two owners at
            // once (cross-domain reuse) — names the leaking co-owner. Uses the
            // RSP frame if no explicit poison qword was localized.
            {
                uint64_t pp = poisonPhys ? poisonPhys
                                         : (vaToPhys(ef->rsp) & ~0xFFFULL);
                if (pp)
                    ProcessDumpFrameMappers(pp);
            }
        }
    }

    // BRO-194: classify the faulting user address against every tracked mapping
    // (overrun-past-a-mapping vs wild pointer) for the rare gltron AVX-memcpy
    // crash. Runs once per fatal user fault, before signal delivery / exit.
    if (vector == 14 && fromUser && cr2 < 0x800000000000ULL) {
        if (verboseDump) ExcDumpUserAddrSpace(proc, cr2, ef->rip, "");
        // Even an unsuccessful diagnostic try-lock (here or in the fault-signal
        // log's module lookup) has completed a kernel operation. Clear its
        // cancellation latch before signal/crash handling.
        if (brook::SchedulerKernelOperationBoundary()) {
            brook::SchedulerYield();__builtin_trap();
        }
    }

    // BRO-176 diagnostic: on a fatal user fault, sweep the faulting process's
    // entire user page table and look up every mapped frame in the PMM free-log.
    // A hit means this LIVE process maps a physical frame already freed (and
    // recycled) — the freed-while-mapped UAF (signature 1) — and the free-log
    // names who freed it and via which path. One-off at fault time.
    //
    // DISABLED (BRO-179): this sweep calls PmmDumpFreeLog / PmmDescribe (which
    // take g_pmmLock / g_procFreeLogLock) for up to 16 frames from inside the
    // exception handler with IF=0. A CPU spinning for g_pmmLock while another
    // CPU is blocked waiting for a TLB-shootdown IPI ack from THIS faulted CPU
    // deadlocks the whole machine (observed: VM hung mid-sweep ~2 min into a
    // run, killing the run before the kernel-side RWLOCKFIELD-POISON detector
    // could fire). It already served its purpose (it confirmed the user crash
    // frames are cleanly-owned User frames, ruling out freed-while-mapped). The
    // lock-free POISON-ORIGIN trace above retains the useful VA->phys info.
    if (false && (vector == 13 || vector == 14))
    {
        static constexpr uint64_t DMAP = 0xFFFF800000000000ULL;
        static constexpr uint64_t PMASK = 0x000FFFFFFFFFF000ULL;
        uint64_t cr3val = 0;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
        cr3val &= PMASK;
        ExcPutsRaw("  --- BRO176 freed-while-mapped sweep ---\n");
        int hits = 0, looked = 0;
        uint64_t* pml4 = reinterpret_cast<uint64_t*>(DMAP + cr3val);
        for (uint64_t i4 = 0; i4 < 256 && hits < 16; ++i4)
        {
            if (!(pml4[i4] & 1)) continue;
            uint64_t* pdpt = reinterpret_cast<uint64_t*>(DMAP + (pml4[i4] & PMASK));
            for (uint64_t i3 = 0; i3 < 512 && hits < 16; ++i3)
            {
                if (!(pdpt[i3] & 1) || (pdpt[i3] & (1ULL << 7))) continue;
                uint64_t* pd = reinterpret_cast<uint64_t*>(DMAP + (pdpt[i3] & PMASK));
                for (uint64_t i2 = 0; i2 < 512 && hits < 16; ++i2)
                {
                    if (!(pd[i2] & 1) || (pd[i2] & (1ULL << 7))) continue;
                    uint64_t* pt = reinterpret_cast<uint64_t*>(DMAP + (pd[i2] & PMASK));
                    for (uint64_t i1 = 0; i1 < 512 && hits < 16; ++i1)
                    {
                        if (!(pt[i1] & 1)) continue;
                        ++looked;
                        uint64_t phys = pt[i1] & PMASK;
                        if (PmmDumpFreeLog(phys) > 0)
                        {
                            uint64_t va = (i4 << 39) | (i3 << 30) | (i2 << 21) | (i1 << 12);
                            ExcPutsRaw("    ^ mapped at user VA "); ExcPutHex(va);
                            // BRO-176 discriminator: the PMM's CURRENT view of this
                            // frame. tag=4 (Heap)/2(KernelData) or used=0 while it is
                            // mapped present here = a user PTE pointing at a frame the
                            // kernel owns/freed (the 0xDF source). pteW shows if the
                            // stale mapping is WRITABLE (privesc surface).
                            uint32_t used=0, rc=0, mc=0, tg=0, op=0;
                            PmmDescribe(phys, &used, &rc, &mc, &tg, &op);
                            bool pteW = (pt[i1] & (1ULL << 1)) != 0;
                            ExcPutsRaw(" [PMM used="); ExcPutHex(used);
                            ExcPutsRaw(" ref="); ExcPutHex(rc);
                            ExcPutsRaw(" map="); ExcPutHex(mc);
                            ExcPutsRaw(" tag="); ExcPutHex(tg);
                            ExcPutsRaw(" owner="); ExcPutHex(op);
                            ExcPutsRaw(" pteW="); ExcPutHex(pteW ? 1 : 0);
                            ExcPutsRaw("]");
                            if (used == 0)        ExcPutsRaw("  <<< FRAME IS FREE while mapped!");
                            else if (tg != 6)     ExcPutsRaw("  <<< NON-USER frame (tag!=User) mapped by user!");
                            ExcPutsRaw("\n");
                            ++hits;
                        }
                    }
                }
            }
        }
        ExcPutsRaw("  --- end sweep ("); ExcPutHex(static_cast<uint64_t>(hits));
        ExcPutsRaw(" freed-while-mapped of "); ExcPutHex(static_cast<uint64_t>(looked));
        ExcPutsRaw(" mapped) ---\n");
    }

    // Note: COW page faults are handled above (before the kernel/user split)
    // for both kernel-mode and user-mode writes to COW-protected user pages.

#ifdef BROOK_IA32_ENTRY
    const bool compatFault = GdtIsCompatCode(ef->cs);
    brook::Ia32FaultSignal compatSignal{};
    if (compatFault && proc &&
        (vector != 6 || ef->ss != GDT_USER_DATA ||
         !brook::UserCompatReturnAddress(ef->rip) || !brook::UserCompatReturnAddress(ef->rsp) ||
         !hasHandler || !brook::UserReturnAddress(sa.restorer) ||
         !brook::Ia32CaptureFaultSignal(*proc, compatSignal))) {
        captureFatalRegisters();
        __asm__ volatile("sti" ::: "memory");
        brook::SchedulerKillThreadGroup(proc->tgid, proc, 128 + signum, signum);
        brook::SchedulerExitCurrentProcess(128 + signum, signum);
    }
#endif

    // A blocked synchronous hardware fault is fatal. A prior handler may have
    // left by nonlocal context restoration, so its diagnostic flag is irrelevant.
    if (deliver)
    {
        if(!brook::UserReturnAddress(sa.handler)) {
            SerialPrintf("SIGNAL: invalid fault handler pid %u address=%lx\n",proc->pid,sa.handler);
            captureFatalRegisters();
            __asm__ volatile("sti":::"memory");
            brook::SchedulerKillThreadGroup(proc->tgid,proc,128+11,11);
            brook::SchedulerExitCurrentProcess(128+11,11);
        }

        // Handled faults are routine (Wine, JITs, Chromium): no per-fault lines
        // beyond the rate-limited FAULT_SIG pair unless the dump is switched on.
        if (verboseDump)
            SerialPrintf("[SIG] Delivering signal %u to pid %u (handler=0x%lx faultAddr=0x%lx RIP=0x%lx)\n",
                         signum, proc->pid, sa.handler, cr2, ef->rip);

        if (verboseDump && vector == 14 && cr2) {
            static constexpr uint64_t DMAP_USR_PT = 0xFFFF800000000000ULL;
            uint64_t cr3val = 0;
            __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
            cr3val &= ~0xFFFULL;
            uint64_t* p4 = reinterpret_cast<uint64_t*>(DMAP_USR_PT + cr3val);
            uint64_t i4 = (cr2 >> 39) & 0x1FF, i3 = (cr2 >> 30) & 0x1FF;
            uint64_t i2 = (cr2 >> 21) & 0x1FF, i1 = (cr2 >> 12) & 0x1FF;
            uint64_t e4 = p4[i4], e3 = 0, e2 = 0, e1 = 0;
            const char* missing = nullptr;
            if (!(e4 & 1)) missing = "PML4";
            else {
                uint64_t* p3 = reinterpret_cast<uint64_t*>(DMAP_USR_PT + (e4 & 0x000FFFFFFFFFF000ULL));
                e3 = p3[i3];
                if (!(e3 & 1)) missing = "PDPT";
                else if (e3 & (1ULL << 7)) {
                    SerialPrintf("[SIG] PT walk cr2=0x%lx cr3=0x%lx PML4=0x%lx PDPT=0x%lx (1G page)\n",
                                 cr2, cr3val, e4, e3);
                } else {
                    uint64_t* p2 = reinterpret_cast<uint64_t*>(DMAP_USR_PT + (e3 & 0x000FFFFFFFFFF000ULL));
                    e2 = p2[i2];
                    if (!(e2 & 1)) missing = "PD";
                    else if (e2 & (1ULL << 7)) {
                        SerialPrintf("[SIG] PT walk cr2=0x%lx cr3=0x%lx PML4=0x%lx PDPT=0x%lx PD=0x%lx (2M page)\n",
                                     cr2, cr3val, e4, e3, e2);
                    } else {
                        uint64_t* p1 = reinterpret_cast<uint64_t*>(DMAP_USR_PT + (e2 & 0x000FFFFFFFFFF000ULL));
                        e1 = p1[i1];
                        if (!(e1 & 1)) missing = "PT";
                        else SerialPrintf("[SIG] PT walk cr2=0x%lx cr3=0x%lx PML4=0x%lx PDPT=0x%lx PD=0x%lx PT=0x%lx (mapped)\n",
                                          cr2, cr3val, e4, e3, e2, e1);
                    }
                }
            }
            if (missing)
                SerialPrintf("[SIG] PT walk cr2=0x%lx cr3=0x%lx UNMAPPED at level %s (PML4=0x%lx PDPT=0x%lx PD=0x%lx PT=0x%lx)\n",
                             cr2, cr3val, missing, e4, e3, e2, e1);
        }

        const uint64_t savedMask=proc->sigMask;
        const uint64_t handlerMask=(savedMask|sa.mask|
                                  ((sa.flags&brook::SA_NODEFER)?0:(1ULL<<(signum-1)))) &
                                  ~((1ULL<<8)|(1ULL<<18));
        uint64_t userRsp=0;
        if(!brook::PlaceSignalFrame(ef->rsp,proc->sigAltstackSp,proc->sigAltstackSize,
                                    useAlt,sizeof(brook::SignalFrame)+brook::SIGNAL_FP_EXTRA,&userRsp,
                                    previousStackFlags==1)) {
            SerialPrintf("SIGNAL: invalid fault-frame location pid %u signal %u\n",proc->pid,signum);
            captureFatalRegisters();
            __asm__ volatile("sti":::"memory");
            brook::SchedulerKillThreadGroup(proc->tgid,proc,128+11,11);
            brook::SchedulerExitCurrentProcess(128+11,11);
        }
        brook::SignalFrame localFrame{};
        auto* sf=&localFrame;

        // Return address: sa_restorer (musl's __restore_rt → rt_sigreturn)
        sf->pretcode = sa.restorer;

        // Fill ucontext
        sf->uc.uc_sigmask = savedMask;
        sf->uc.uc_flags = 1; // UC_FP_XSTATE
        sf->uc.uc_mcontext.fpstate=brook::SignalFpUserAddress(userRsp,sizeof(*sf));
        sf->uc.uc_stack.ss_sp    = proc->sigAltstackSp;
        sf->uc.uc_stack.ss_size  = proc->sigAltstackSize;
        sf->uc.uc_stack.ss_flags = proc->sigAltstackSize ? proc->sigAltstackFlags : 2;

        // Save all registers from the fault context into mcontext
        brook::SignalMcontext& mc = sf->uc.uc_mcontext;
        mc.r8     = ef->r8;
        mc.r9     = ef->r9;
        mc.r10    = ef->r10;
        mc.r11    = ef->r11;
        mc.r12    = ef->r12;
        mc.r13    = ef->r13;
        mc.r14    = ef->r14;
        mc.r15    = ef->r15;
        mc.rdi    = ef->rdi;
        mc.rsi    = ef->rsi;
        mc.rbp    = ef->rbp;
        mc.rbx    = ef->rbx;
        mc.rdx    = ef->rdx;
        mc.rax    = ef->rax;
        mc.rcx    = ef->rcx;
        mc.rsp    = ef->rsp;
        mc.rip    = ef->rip;
        mc.eflags = ef->rflags;
        mc.cs     = GDT_USER_CODE;
        mc.ss     = static_cast<uint16_t>(ef->ss);
        mc.err    = ef->errorCode;
        mc.trapno = vector;
        mc.cr2    = cr2;

        // Fill siginfo
        sf->info.si_signo = signum;
        sf->info.si_errno = 0;
        sf->info.si_code = signalCode;
        // Store faulting address in si_addr (first 8 bytes of _data)
#ifdef BROOK_IA32_ENTRY
        if (compatFault) {
            sf->uc.uc_flags |= 2 | 4; // UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS
            mc.cs = static_cast<uint16_t>(ef->cs);
            sf->info.si_code = 2; // ILL_ILLOPN
        }
#endif
        *reinterpret_cast<uint64_t*>(&sf->info._data[0]) = faultAddress;

        __asm__ volatile("sti":::"memory");
        const bool copied=brook::SignalFpSaveToUser(mc.fpstate,entryFp->data) &&
                          brook::CopyToUser(userRsp,sf,sizeof(*sf));
        __asm__ volatile("cli":::"memory");
        if(brook::SchedulerKernelOperationBoundary()) {brook::SchedulerYield();__builtin_trap();}
        if(!copied) {
            SerialPrintf("SIGNAL: inaccessible fault frame pid %u signal %u rsp=%lx\n",proc->pid,signum,userRsp);
            captureFatalRegisters();
            __asm__ volatile("sti":::"memory");
            brook::SchedulerKillThreadGroup(proc->tgid,proc,128+11,11);
            brook::SchedulerExitCurrentProcess(128+11,11);
        }
        // Linux handlers start in initial FP state, with the interrupted state
        // available in ucontext. Commit only after both user copies succeed.
        brook::SignalFpReset(entryFp->data);
        proc->sigSavedMask=savedMask;
        proc->sigMask=handlerMask;
        proc->inSignalHandler=true;
        if(useAlt)proc->inSignalHandlerOnAltStack=true;

#ifdef BROOK_IA32_ENTRY
        if (compatFault) {
            compatSignal.ucontext = userRsp + __builtin_offsetof(brook::SignalFrame, uc);
            brook::Ia32EnterFaultHandler(*proc, compatSignal);
            ef->cs = GDT_USER_CODE;
            ef->ss = GDT_USER_DATA;
        }
#endif

        // Redirect execution: modify the FullExceptionFrame so IRETQ returns
        // to the signal handler with the right arguments.
        ef->rip    = sa.handler;               // RIP → handler
        ef->rsp    = userRsp;                  // RSP → signal frame
        ef->rflags &= ~uint64_t{0x10500};       // C handler: clear DF/TF/RF
        ef->rdi    = static_cast<uint64_t>(signum);        // arg1 = signum
        if (sa.flags & brook::SA_SIGINFO)
        {
            ef->rsi = userRsp+__builtin_offsetof(brook::SignalFrame,info);  // arg2 = siginfo
            ef->rdx = userRsp+__builtin_offsetof(brook::SignalFrame,uc);    // arg3 = ucontext
        }

        // Re-enable interrupts; the assembly stub will IRETQ back to the handler.
        __asm__ volatile("sti");
        return;
    }

    // No handler registered — print diagnostics and kill the process.
    // For user-mode #PF, dump all GPRs first — critical for diagnosing
    // stray RIPs / corrupted control flow after syscalls or signal returns.
    if (verboseDump && vector == 14 && fromUser)
    {
        // BRO-198: the kernel survives a user fault. Keep the serial ticket
        // lock intact; panic-only force locking strands later UART writers.
        // These raw diagnostic writes do not need the normal serial lock.
        ExcPutsRaw("\n[PF] User #PF — full register dump:\n");
        ExcPutsRaw("  RIP "); ExcPutHex(ef->rip);     ExcPutsRaw("\n");
        ExcPutsRaw("  RSP "); ExcPutHex(ef->rsp);     ExcPutsRaw("\n");
        ExcPutsRaw("  RAX "); ExcPutHex(ef->rax);     ExcPutsRaw("\n");
        ExcPutsRaw("  RBX "); ExcPutHex(ef->rbx);     ExcPutsRaw("\n");
        ExcPutsRaw("  RCX "); ExcPutHex(ef->rcx);     ExcPutsRaw("\n");
        ExcPutsRaw("  RDX "); ExcPutHex(ef->rdx);     ExcPutsRaw("\n");
        ExcPutsRaw("  RDI "); ExcPutHex(ef->rdi);     ExcPutsRaw("\n");
        ExcPutsRaw("  RSI "); ExcPutHex(ef->rsi);     ExcPutsRaw("\n");
        ExcPutsRaw("  RBP "); ExcPutHex(ef->rbp);     ExcPutsRaw("\n");
        ExcPutsRaw("  R8  "); ExcPutHex(ef->r8);      ExcPutsRaw("\n");
        ExcPutsRaw("  R9  "); ExcPutHex(ef->r9);      ExcPutsRaw("\n");
        ExcPutsRaw("  R10 "); ExcPutHex(ef->r10);     ExcPutsRaw("\n");
        ExcPutsRaw("  R11 "); ExcPutHex(ef->r11);     ExcPutsRaw("\n");
        ExcPutsRaw("  R12 "); ExcPutHex(ef->r12);     ExcPutsRaw("\n");
        ExcPutsRaw("  R13 "); ExcPutHex(ef->r13);     ExcPutsRaw("\n");
        ExcPutsRaw("  R14 "); ExcPutHex(ef->r14);     ExcPutsRaw("\n");
        ExcPutsRaw("  R15 "); ExcPutHex(ef->r15);     ExcPutsRaw("\n");

        static constexpr uint64_t DMAP_USR = 0xFFFF800000000000ULL;
        uint64_t cr3val;
        __asm__ volatile("movq %%cr3, %0" : "=r"(cr3val));
        cr3val &= 0x000FFFFFFFFFF000ULL;
        auto readUser64 = [&](uint64_t uva) -> uint64_t {
            uint64_t* p4 = reinterpret_cast<uint64_t*>(DMAP_USR + cr3val);
            uint64_t e4 = p4[(uva >> 39) & 0x1FF];
            if (!(e4 & 1)) return 0xDEAD1;
            uint64_t* p3 = reinterpret_cast<uint64_t*>(DMAP_USR + (e4 & 0x000FFFFFFFFFF000ULL));
            uint64_t e3 = p3[(uva >> 30) & 0x1FF];
            if (!(e3 & 1)) return 0xDEAD2;
            uint64_t* p2 = reinterpret_cast<uint64_t*>(DMAP_USR + (e3 & 0x000FFFFFFFFFF000ULL));
            uint64_t e2 = p2[(uva >> 21) & 0x1FF];
            if (!(e2 & 1)) return 0xDEAD3;
            if (e2 & (1ULL << 7)) {
                uint64_t phys = (e2 & 0x000FFFFFFFE00000ULL) | (uva & 0x1FFFFFULL);
                return *reinterpret_cast<uint64_t*>(DMAP_USR + phys);
            }
            uint64_t* p1 = reinterpret_cast<uint64_t*>(DMAP_USR + (e2 & 0x000FFFFFFFFFF000ULL));
            uint64_t e1 = p1[(uva >> 12) & 0x1FF];
            if (!(e1 & 1)) return 0xDEAD4;
            uint64_t phys = (e1 & 0x000FFFFFFFFFF000ULL) | (uva & 0xFFF);
            return *reinterpret_cast<uint64_t*>(DMAP_USR + phys);
        };
        ExcPutsRaw("  CODE@RIP_QWORDS: ");
        for (int i = -2; i < 4; ++i) {
            ExcPutHex(readUser64(ef->rip + static_cast<int64_t>(i) * 8));
            ExcPutCharRaw(' ');
        }
        ExcPutsRaw("\n  USER_RBP_CHAIN:\n");
        uint64_t rbp = ef->rbp;
        for (int i = 0; i < 8 && rbp >= 0x1000 && rbp < 0x800000000000ULL; ++i) {
            uint64_t next = readUser64(rbp);
            uint64_t ret  = readUser64(rbp + 8);
            ExcPutsRaw("    ");
            ExcPutHex(rbp);
            ExcPutsRaw(" -> ");
            ExcPutHex(next);
            ExcPutsRaw(" ret=");
            ExcPutHex(ret);
            ExcPutsRaw("\n");
            if (next <= rbp || next >= 0x800000000000ULL) break;
            rbp = next;
        }

        // If the crash is a null-deref inside ld-linux (RIP in interpreter
        // region) and R12 looks like a link_map pointer, dump the first
        // few fields of that link_map so we can identify which library has
        // corrupt metadata.  This targets the _dl_check_map_versions crash
        // where l_info[DT_STRTAB] (offset 0x68) is NULL.
        constexpr uint64_t INTERP_BASE_DIAG = 0x7F0000000000ULL;
        constexpr uint64_t INTERP_END_DIAG  = INTERP_BASE_DIAG + 0x100000;
        if (ef->rip >= INTERP_BASE_DIAG && ef->rip < INTERP_END_DIAG
            && cr2 < 0x1000
            && ef->r12 >= 0x10000 && ef->r12 < 0x800000000000ULL)
        {
            ExcPutsRaw("  LD-LINUX DIAG: link_map at R12=");
            ExcPutHex(ef->r12);
            ExcPutsRaw("\n");
            for (uint64_t off = 0; off <= 0x70; off += 8) {
                uint64_t val = readUser64(ef->r12 + off);
                ExcPutsRaw("    [+"); ExcPutHex(off); ExcPutsRaw("] = ");
                ExcPutHex(val); ExcPutsRaw("\n");
            }
            uint64_t namePtr = readUser64(ef->r12 + 0x08);
            if (namePtr >= 0x1000 && namePtr < 0x800000000000ULL) {
                ExcPutsRaw("    l_name=\"");
                for (int ci = 0; ci < 80; ++ci) {
                    uint64_t cWord = readUser64(namePtr + (ci & ~7));
                    uint8_t ch = static_cast<uint8_t>(cWord >> ((ci & 7) * 8));
                    if (ch == 0 || ch < 0x20 || ch > 0x7e) break;
                    char buf[2] = {static_cast<char>(ch), 0};
                    ExcPutsRaw(buf);
                }
                ExcPutsRaw("\"\n");
            }
            if (ef->r15 >= 0x10000 && ef->r15 < 0x800000000000ULL) {
                uint64_t r15name = readUser64(ef->r15 + 0x08);
                if (r15name >= 0x1000 && r15name < 0x800000000000ULL) {
                    ExcPutsRaw("    R15 l_name=\"");
                    for (int ci = 0; ci < 80; ++ci) {
                        uint64_t cWord = readUser64(r15name + (ci & ~7));
                        uint8_t ch = static_cast<uint8_t>(cWord >> ((ci & 7) * 8));
                        if (ch == 0 || ch < 0x20 || ch > 0x7e) break;
                        char buf[2] = {static_cast<char>(ch), 0};
                        ExcPutsRaw(buf);
                    }
                    ExcPutsRaw("\"\n");
                }
            }
        }
    }

    // ---- User-mode crash-dump redirect -----------------------------------
    // If the process has registered a user-mode crash-dump writer (syscall
    // 502) and we're not already dumping, inject a new thread in this
    // process that runs the writer with a CrashCtx built from the fault
    // frame.  Writer does its work in user mode — kernel stays out of
    // the filesystem.  See files/crash-dump-plan.md.
    if (fromUser && proc) {
        // Guard against use-after-free: the thread leader may have been
        // reaped by exit_group on another CPU while this thread faulted.
        // Check the pointer is a valid kernel-heap address before deref.
        brook::Process* rawLeader = proc->threadLeader;
        brook::Process* leader = proc;
        if (rawLeader &&
            reinterpret_cast<uint64_t>(rawLeader) >= 0xffffc00000000000ULL &&
            reinterpret_cast<uint64_t>(rawLeader) < 0xffffd00000000000ULL &&
            rawLeader->magic == brook::PROCESS_MAGIC) {
            leader = rawLeader;
        }

        if (leader->crashEntry && !leader->crashInProgress) {
            leader->crashInProgress = true;

            BrookCrashCtx ctx = {};
            ctx.magic     = BROOK_CRASH_CTX_MAGIC;
            ctx.version   = BROOK_CRASH_CTX_VER;
            ctx.signum    = static_cast<uint32_t>(signum);
            ctx.vector    = static_cast<uint32_t>(vector);
            ctx.errorCode = ef->errorCode;
            ctx.faultAddr = (vector == 14) ? cr2 : 0;
            ctx.rip = ef->rip; ctx.rflags = ef->rflags;
            ctx.cs  = ef->cs;  ctx.ss     = ef->ss;
            ctx.rax = ef->rax; ctx.rbx = ef->rbx;
            ctx.rcx = ef->rcx; ctx.rdx = ef->rdx;
            ctx.rsi = ef->rsi; ctx.rdi = ef->rdi;
            ctx.rbp = ef->rbp; ctx.rsp = ef->rsp;
            ctx.r8  = ef->r8;  ctx.r9  = ef->r9;
            ctx.r10 = ef->r10; ctx.r11 = ef->r11;
            ctx.r12 = ef->r12; ctx.r13 = ef->r13;
            ctx.r14 = ef->r14; ctx.r15 = ef->r15;
            ctx.tid = brook::ProcessVisibleTid(proc, brook::ProcessPidView(proc));
            for (uint32_t i = 0; i < sizeof(ctx.commName) - 1; ++i) {
                char ch = leader->name[i];
                ctx.commName[i] = ch;
                if (!ch) break;
            }
            ctx.commName[sizeof(ctx.commName) - 1] = 0;

            uint16_t wtid = brook::CreateRemoteThread(
                leader, leader->crashEntry, 128 * 1024,
                &ctx, sizeof(ctx));

            // Remote stack preparation owns cancellation protection through
            // publication/retirement. Release its completed-operation latch
            // before parking, on both construction success and failure.
            if (brook::SchedulerKernelOperationBoundary()) {
                brook::SchedulerYield();__builtin_trap();
            }
            if (wtid) {
                SerialPrintf("CRASHDUMP: spawned writer tid=%u for pid=%u "
                             "('%s') sig=%d vec=%lu addr=0x%lx\n",
                             wtid, leader->pid, leader->name,
                             signum, vector, ctx.faultAddr);

                // Faulting thread can't return to user mode.  Park it in
                // Stopped state so its Process struct stays alive (the
                // writer holds a threadLeader pointer to it).  When the
                // writer calls sys_brook_crash_complete, it tears down
                // the whole group including this parked thread.
                __asm__ volatile("sti");
                brook::SchedulerStop(proc);
                // SchedulerStop yields; if we ever come back here the
                // process is being torn down — don't return to user.
                for (;;) __asm__ volatile("cli; pause");
            }

            leader->crashInProgress = false;
            SerialPrintf("CRASHDUMP: CreateRemoteThread failed for pid=%u — "
                         "falling back to hard kill\n", leader->pid);
        }
    }

    InterruptFrame ifrm;
    ifrm.ip    = ef->rip;
    ifrm.cs    = ef->cs;
    ifrm.flags = ef->rflags;
    ifrm.sp    = ef->rsp;
    ifrm.ss    = ef->ss;
    captureFatalRegisters();
    HandleException(static_cast<uint8_t>(vector), &ifrm, ef->errorCode, true, true /*swapgsDone*/, &cr2,mappingSignal,ef);
    // HandleException never returns for user-mode faults (it exits the process).
    for (;;) __asm__ volatile("cli; pause");
}

// ---- Exception stubs: no error code ----
#define EXC_NOERR(N) \
    __attribute__((interrupt)) \
    static void ExceptionHandler##N(InterruptFrame* frame) { \
        HandleException(N, frame, 0, false); \
    }

// ---- Exception stubs: with error code ----
#define EXC_ERR(N) \
    __attribute__((interrupt)) \
    static void ExceptionHandler##N(InterruptFrame* frame, uintptr_t err) { \
        HandleException(N, frame, static_cast<uint64_t>(err), true); \
    }

EXC_NOERR(0)   // #DE Divide Error
EXC_NOERR(1)   // #DB Debug
// NMI until SmpInit installs PanicNmiHandlerAsm (smp.cpp), which is before any user code. The stub
// stays live under user code only if SmpInit never does: no usable ACPI tables, or an oversized AP
// trampoline. An NMI then halts the machine with the full dump, from ring 3 as from ring 0.
__attribute__((interrupt))
static void ExceptionHandler2(InterruptFrame* frame)
{
    HandleException<false>(2, frame, 0, false);
}
EXC_NOERR(3)   // #BP Breakpoint
EXC_NOERR(4)   // #OF Overflow
EXC_NOERR(5)   // #BR Bound Range
EXC_NOERR(6)   // #UD Invalid Opcode
EXC_NOERR(7)   // #NM Device Not Available
__attribute__((interrupt))
static void ExceptionHandler8(InterruptFrame* frame, uintptr_t err)
{
    HandleDoubleFault(frame, static_cast<uint64_t>(err));
}
EXC_NOERR(9)   // Coprocessor Segment Overrun (legacy)
EXC_ERR(10)    // #TS Invalid TSS
EXC_ERR(11)    // #NP Segment Not Present
EXC_ERR(12)    // #SS Stack-Segment Fault
// Vectors 6 (#UD), 13 (#GP), and 14 (#PF) use assembly stubs from
// exception_stubs.S that provide full GPR access for signal delivery and
// kernel panic QR rendering.
extern "C" void ExceptionStub6();
extern "C" void ExceptionStub13();
extern "C" void ExceptionStub14();
EXC_NOERR(15)  // Reserved
EXC_NOERR(16)  // #MF x87 FPU Exception
EXC_ERR(17)    // #AC Alignment Check
// #MC Machine Check: IST3 and the fault guard's handler (fault_guard.cpp),
// which logs MCG_STATUS and the banks, keeps the dump in the serial tail and
// halts only the CPU that owns a fatal error.
__attribute__((interrupt))
static void ExceptionHandler18(InterruptFrame* frame)
{
    const brook::InterruptFrameView view{frame->ip, frame->cs, frame->flags, frame->sp, frame->ss};
    brook::FaultGuardMachineCheck(view, ExcPutsRaw, ExcPutHex);
}
EXC_NOERR(19)  // #XM/#XF SIMD Exception
EXC_NOERR(20)  // #VE Virtualization Exception
EXC_ERR(21)    // #CP Control Protection
EXC_NOERR(22)  // Reserved
EXC_NOERR(23)  // Reserved
EXC_NOERR(24)  // Reserved
EXC_NOERR(25)  // Reserved
EXC_NOERR(26)  // Reserved
EXC_NOERR(27)  // Reserved
EXC_NOERR(28)  // #HV Hypervisor Injection
EXC_ERR(29)    // #VC VMM Communication
EXC_ERR(30)    // #SX Security Exception
EXC_NOERR(31)  // Reserved

// ---- Spurious IRQ stubs (vectors 32-47) ----
// The legacy 8259 PIC is disabled and fully masked during ApicInit().
// These vectors should never fire; if they do, panic rather than silently ignore.
#define IRQ_SPURIOUS(N) \
    __attribute__((interrupt)) \
    static void IrqHandler##N(InterruptFrame* frame) { \
        HandleException(N, frame, 0, false); \
    }

IRQ_SPURIOUS(32)
IRQ_SPURIOUS(33)
IRQ_SPURIOUS(34)
IRQ_SPURIOUS(35)
IRQ_SPURIOUS(36)
IRQ_SPURIOUS(37)
IRQ_SPURIOUS(38)
IRQ_SPURIOUS(39)
IRQ_SPURIOUS(40)
IRQ_SPURIOUS(41)
IRQ_SPURIOUS(42)
IRQ_SPURIOUS(43)
IRQ_SPURIOUS(44)
IRQ_SPURIOUS(45)
IRQ_SPURIOUS(46)
IRQ_SPURIOUS(47)

// ---------------------------------------------------------------------------
// Shared IRQ handler chain — supports multiple drivers on the same IOAPIC IRQ
// ---------------------------------------------------------------------------

#include "shared_irq_registry.h"
static void SharedIrqDispatch(unsigned slot);

// Per-IRQ dispatch stubs with proper SWAPGS handling.
// Each inner function iterates handlers[0..count) for one SharedIrqEntry,
// then sends EOI.  The naked wrapper handles SWAPGS + GPR save/restore.
#define SHARED_IRQ_INNER(N) \
    extern "C" void SharedIrqInner##N(void) { \
        SharedIrqDispatch(N); \
    }

#define SHARED_IRQ_STUB(N) \
    SHARED_IRQ_INNER(N) \
    IRQ_NAKED_HANDLER(SharedIrqStub##N, SharedIrqInner##N)

SHARED_IRQ_STUB(0)
SHARED_IRQ_STUB(1)
SHARED_IRQ_STUB(2)
SHARED_IRQ_STUB(3)

using StubFn = void (*)(void);
static StubFn g_sharedIrqStubs[] = {
    SharedIrqStub0, SharedIrqStub1, SharedIrqStub2, SharedIrqStub3
};

#include "shared_irq_registration.inc"

void IdtInstallHandler(uint8_t vector, void* handler)
{
    if (!SharedIrqMayInstall(vector, handler))
        KernelPanic("direct IDT install conflicts with shared IRQ vector %u", vector);
    // Preserve the IST setting from the existing entry
    uint8_t ist = g_idt[vector].ist;
    SetIdtEntry(vector, handler, ist);
    __asm__ volatile("lidt %0" : : "m"(g_idtDesc));
}

void IdtInit(brook::Framebuffer* fb)
{
    (void)fb; // KernelPanic handles the framebuffer via TtyReady()

    // Exception handlers 0-31
    SetIdtEntry( 0, reinterpret_cast<void*>(ExceptionHandler0));
    SetIdtEntry( 1, reinterpret_cast<void*>(ExceptionHandler1));
    SetIdtEntry( 2, reinterpret_cast<void*>(ExceptionHandler2), IST_NMI);
    SetIdtEntry( 3, reinterpret_cast<void*>(ExceptionHandler3), 0, /*dpl=*/3);
    SetIdtEntry( 4, reinterpret_cast<void*>(ExceptionHandler4), 0, /*dpl=*/3);
    SetIdtEntry( 5, reinterpret_cast<void*>(ExceptionHandler5));
    SetIdtEntry( 6, reinterpret_cast<void*>(ExceptionStub6));   // full-GPR stub for SIGILL + QR panic
    SetIdtEntry( 7, reinterpret_cast<void*>(ExceptionHandler7));
    // #DF double-fault MUST use IST1 so it fires even if the kernel stack is corrupt.
    SetIdtEntry( 8, reinterpret_cast<void*>(ExceptionHandler8),  IST_DOUBLE_FAULT);
    SetIdtEntry( 9, reinterpret_cast<void*>(ExceptionHandler9));
    SetIdtEntry(10, reinterpret_cast<void*>(ExceptionHandler10));
    SetIdtEntry(11, reinterpret_cast<void*>(ExceptionHandler11));
    // #SS, #GP, #PF use the normal kernel stack (ist=0) — it's safe now that
    // we have a dedicated 32KB stack.  Only #DF needs IST1.
    SetIdtEntry(12, reinterpret_cast<void*>(ExceptionHandler12));
    SetIdtEntry(13, reinterpret_cast<void*>(ExceptionStub13));  // asm stub for SIGSEGV delivery
    SetIdtEntry(14, reinterpret_cast<void*>(ExceptionStub14));  // asm stub for SIGSEGV delivery
    SetIdtEntry(15, reinterpret_cast<void*>(ExceptionHandler15));
    SetIdtEntry(16, reinterpret_cast<void*>(ExceptionHandler16));
    SetIdtEntry(17, reinterpret_cast<void*>(ExceptionHandler17));
    SetIdtEntry(18, reinterpret_cast<void*>(ExceptionHandler18), IST_MACHINE_CHECK);
    SetIdtEntry(19, reinterpret_cast<void*>(ExceptionHandler19));
    SetIdtEntry(20, reinterpret_cast<void*>(ExceptionHandler20));
    SetIdtEntry(21, reinterpret_cast<void*>(ExceptionHandler21));
    SetIdtEntry(22, reinterpret_cast<void*>(ExceptionHandler22));
    SetIdtEntry(23, reinterpret_cast<void*>(ExceptionHandler23));
    SetIdtEntry(24, reinterpret_cast<void*>(ExceptionHandler24));
    SetIdtEntry(25, reinterpret_cast<void*>(ExceptionHandler25));
    SetIdtEntry(26, reinterpret_cast<void*>(ExceptionHandler26));
    SetIdtEntry(27, reinterpret_cast<void*>(ExceptionHandler27));
    SetIdtEntry(28, reinterpret_cast<void*>(ExceptionHandler28));
    SetIdtEntry(29, reinterpret_cast<void*>(ExceptionHandler29));
    SetIdtEntry(30, reinterpret_cast<void*>(ExceptionHandler30));
    SetIdtEntry(31, reinterpret_cast<void*>(ExceptionHandler31));

    // Spurious IRQ stubs 32-47 (PIC disabled; these should never fire)
    SetIdtEntry(32, reinterpret_cast<void*>(IrqHandler32));
    SetIdtEntry(33, reinterpret_cast<void*>(IrqHandler33));
    SetIdtEntry(34, reinterpret_cast<void*>(IrqHandler34));
    SetIdtEntry(35, reinterpret_cast<void*>(IrqHandler35));
    SetIdtEntry(36, reinterpret_cast<void*>(IrqHandler36));
    SetIdtEntry(37, reinterpret_cast<void*>(IrqHandler37));
    SetIdtEntry(38, reinterpret_cast<void*>(IrqHandler38));
    SetIdtEntry(39, reinterpret_cast<void*>(IrqHandler39));
    SetIdtEntry(40, reinterpret_cast<void*>(IrqHandler40));
    SetIdtEntry(41, reinterpret_cast<void*>(IrqHandler41));
    SetIdtEntry(42, reinterpret_cast<void*>(IrqHandler42));
    SetIdtEntry(43, reinterpret_cast<void*>(IrqHandler43));
    SetIdtEntry(44, reinterpret_cast<void*>(IrqHandler44));
    SetIdtEntry(45, reinterpret_cast<void*>(IrqHandler45));
    SetIdtEntry(46, reinterpret_cast<void*>(IrqHandler46));
    SetIdtEntry(47, reinterpret_cast<void*>(IrqHandler47));

#ifdef BROOK_IA32_ENTRY
    // DPL 0 until Ia32EntryEnable(): a user int 0x80 raises #GP (SIGSEGV).
    SetIdtEntry(0x80, reinterpret_cast<void*>(ExceptionStub128), 0, /*dpl=*/0);
#endif

    g_idtDesc.limit = static_cast<uint16_t>(sizeof(g_idt) - 1);
    g_idtDesc.base  = reinterpret_cast<uint64_t>(&g_idt);

    __asm__ volatile("lidt %0" : : "m"(g_idtDesc));
}
