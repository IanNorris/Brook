#pragma once
// Fault guard: pure logic behind the triple-fault hardening (host tested).
//
// Why: the RTX reset itself during a BG3 load with nothing logged (T32,
// 17 Dec). A triple fault resets the machine with no handler running, so the
// only evidence is what was written before it. The guard turns the paths that
// end in a triple fault into checks that log first:
//   - a page-table root that is about to be loaded into CR3 must be the task's
//     own live root (or the kernel's) and carry the master kernel half;
//   - a root being freed must not be any CPU's current CR3;
//   - the IDT, GDT, TSS, IST stacks and the kernel half of every live address
//     space are compared against known-good copies once a second;
//   - a small per-CPU breadcrumb ring keeps the last address-space switches,
//     exits and root frees for the fatal dumps and the lastlog record.
// This header holds the parts that need no kernel state.
#include <stdint.h>

namespace brook::faultguard {

// ---------------------------------------------------------------------------
// Breadcrumbs
// ---------------------------------------------------------------------------
enum class Crumb : uint8_t {
    None = 0,
    Switch = 1,       // CR3 changes at a context switch: a = new CR3, b = old CR3
    Exit = 2,         // exiting task leaves the CPU: a = next CR3
    ExecRoot = 3,     // exec dropped to the kernel root: a = old root
    RootFree = 4,     // user page-table root freed: a = root
    Cr3Reject = 5,    // CR3 guard refused a root: a = root, b = verdict
    DoubleFault = 6,  // a = RIP, b = CR2
    MachineCheck = 7, // a = RIP, b = MCG_STATUS
    Integrity = 8,    // a = check id, b = detail
    Test = 9,
};

inline const char* CrumbName(uint8_t kind)
{
    switch (static_cast<Crumb>(kind)) {
    case Crumb::Switch: return "switch";
    case Crumb::Exit: return "exit";
    case Crumb::ExecRoot: return "exec_root";
    case Crumb::RootFree: return "root_free";
    case Crumb::Cr3Reject: return "cr3_reject";
    case Crumb::DoubleFault: return "double_fault";
    case Crumb::MachineCheck: return "machine_check";
    case Crumb::Integrity: return "integrity";
    case Crumb::Test: return "test";
    case Crumb::None: break;
    }
    return "?";
}

struct CrumbEntry {
    uint64_t ns;       // elapsed clock
    uint64_t a, b;
    uint32_t pid;      // task the event is about (the incoming one for Switch)
    uint32_t otherPid; // the outgoing task for Switch/Exit
    uint8_t kind;
    uint8_t reserved[7];
};
static_assert(sizeof(CrumbEntry) == 40, "breadcrumb entry layout");

inline constexpr uint32_t CrumbsPerCpu = 32;
static_assert((CrumbsPerCpu & (CrumbsPerCpu - 1)) == 0, "ring size is a power of two");

// One writer CPU per ring, but an interrupt (or #MC/#DF) on that CPU can
// interleave with a push. The slot is reserved atomically, so an interleaved
// push takes the next slot; at worst a reader sees a half-written entry.
struct CrumbRing {
    uint64_t next;
    CrumbEntry entries[CrumbsPerCpu];
};

inline void CrumbPush(CrumbRing& ring, const CrumbEntry& entry)
{
    const uint64_t n = __atomic_fetch_add(&ring.next, 1, __ATOMIC_RELAXED);
    ring.entries[n & (CrumbsPerCpu - 1)] = entry;
}

// Entries newest first: `index` 0 is the newest. False past the oldest kept.
inline bool CrumbAt(const CrumbRing& ring, uint32_t index, CrumbEntry& out)
{
    const uint64_t next = __atomic_load_n(&ring.next, __ATOMIC_ACQUIRE);
    if (index >= CrumbsPerCpu || index >= next) return false;
    out = ring.entries[(next - 1 - index) & (CrumbsPerCpu - 1)];
    return true;
}

// ---------------------------------------------------------------------------
// Kernel half of a PML4
// ---------------------------------------------------------------------------
// The CPU sets the accessed bit (5) in each PML4 copy independently, and bit 6
// is ignored in non-leaf entries, so neither takes part in the comparison.
inline constexpr uint64_t Pml4CompareMask = ~uint64_t(0x60);
inline constexpr uint32_t KernelHalfFirst = 256;
inline constexpr uint32_t Pml4Entries = 512;
inline constexpr uint32_t MaxKernelSlots = 16;

struct KernelSlot { uint16_t index; uint64_t value; };
struct KernelSlots {
    uint32_t count;
    bool overflow;    // more present kernel entries than MaxKernelSlots
    KernelSlot slot[MaxKernelSlots];
};

// The present entries of the master kernel half.
inline void KernelSlotsBuild(const volatile uint64_t* masterPml4, KernelSlots& out)
{
    out.count = 0;
    out.overflow = false;
    for (uint32_t i = KernelHalfFirst; i < Pml4Entries; ++i) {
        const uint64_t e = masterPml4[i];
        if (!(e & 1)) continue;
        if (out.count == MaxKernelSlots) { out.overflow = true; break; }
        out.slot[out.count++] = {static_cast<uint16_t>(i), e};
    }
}

inline bool KernelSlotsEqual(const KernelSlots& a, const KernelSlots& b)
{
    if (a.count != b.count || a.overflow != b.overflow) return false;
    for (uint32_t i = 0; i < a.count; ++i)
        if (a.slot[i].index != b.slot[i].index ||
            ((a.slot[i].value ^ b.slot[i].value) & Pml4CompareMask)) return false;
    return true;
}

// Index of the first kernel slot that `pml4` does not carry, or -1.
inline int KernelHalfMismatch(const volatile uint64_t* pml4, const KernelSlots& slots)
{
    for (uint32_t i = 0; i < slots.count; ++i) {
        const auto& s = slots.slot[i];
        if ((pml4[s.index] ^ s.value) & Pml4CompareMask) return static_cast<int>(i);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// CR3 guard
// ---------------------------------------------------------------------------
enum class Cr3Verdict : uint8_t {
    Ok = 0,
    BadBits = 1,       // bits outside the frame address (no PCID in use)
    WrongSpace = 2,    // neither the kernel root nor the task's own root
    NotPageTable = 3,  // the frame is free or reused for something else
    KernelHalf = 4,    // the kernel half differs from the master copy
};

inline const char* Cr3VerdictName(Cr3Verdict v)
{
    switch (v) {
    case Cr3Verdict::Ok: return "ok";
    case Cr3Verdict::BadBits: return "bad_bits";
    case Cr3Verdict::WrongSpace: return "wrong_space";
    case Cr3Verdict::NotPageTable: return "not_page_table";
    case Cr3Verdict::KernelHalf: return "kernel_half";
    }
    return "?";
}

inline constexpr uint64_t Cr3FrameMask = 0x000FFFFFFFFFF000ull;
// PWT (3) and PCD (4) are legal without PCID; Brook sets neither.
inline constexpr uint64_t Cr3AllowedLowBits = 0x18;

// Inputs a caller gathers before loading `cr3`:
//   kernelRoot   the master kernel root
//   taskRoot     the incoming task's address-space root (0 if it has none)
//   tagIsPageTable  the PMM tag of the frame says PageTable
//   pml4         the frame's contents (direct map); read only for user roots
struct Cr3Inputs {
    uint64_t cr3, kernelRoot, taskRoot;
    bool tagIsPageTable;
    const volatile uint64_t* pml4;
};

inline Cr3Verdict Cr3Check(const Cr3Inputs& in, const KernelSlots& slots, int* slotOut = nullptr)
{
    if (in.cr3 & ~(Cr3FrameMask | Cr3AllowedLowBits)) return Cr3Verdict::BadBits;
    const uint64_t root = in.cr3 & Cr3FrameMask;
    if (root == (in.kernelRoot & Cr3FrameMask)) return Cr3Verdict::Ok;
    // A task may resume on the kernel root (exec between dropping the old
    // image and entering the new one); otherwise it must be its own root.
    if (!in.taskRoot || root != (in.taskRoot & Cr3FrameMask)) return Cr3Verdict::WrongSpace;
    if (!in.tagIsPageTable) return Cr3Verdict::NotPageTable;
    const int slot = in.pml4 ? KernelHalfMismatch(in.pml4, slots) : -1;
    if (slotOut) *slotOut = slot;
    return slot >= 0 ? Cr3Verdict::KernelHalf : Cr3Verdict::Ok;
}

// ---------------------------------------------------------------------------
// Machine check
// ---------------------------------------------------------------------------
inline constexpr uint64_t McgStatusRipv = 1ull << 0;
inline constexpr uint64_t McgStatusEipv = 1ull << 1;
inline constexpr uint64_t McgStatusMcip = 1ull << 2;
inline constexpr uint64_t McStatusVal = 1ull << 63;
inline constexpr uint64_t McStatusOver = 1ull << 62;
inline constexpr uint64_t McStatusUc = 1ull << 61;
inline constexpr uint64_t McStatusEn = 1ull << 60;
inline constexpr uint64_t McStatusPcc = 1ull << 57;

// A logged error this CPU cannot continue past: processor context corrupt, or
// an enabled uncorrected error.
inline constexpr bool McBankFatal(uint64_t status)
{
    return (status & McStatusVal) &&
        ((status & McStatusPcc) || ((status & McStatusUc) && (status & McStatusEn)));
}

enum class McAction : uint8_t { Return, Halt };

// Intel broadcasts most machine checks to every CPU, and shared (uncore) banks
// read the same on all of them. If every CPU halted, nothing would be left to
// write the lastlog record, so only one CPU (the first to claim ownership of a
// fatal error) halts; the others return if their interrupted context is valid
// (RIPV). A CPU whose context is not restartable always halts.
// MCIP clear means the vector was raised by software (`int $18`), which the
// QEMU self-test uses: treat it as a fatal check owned by this CPU.
inline McAction McDecide(uint64_t mcgStatus, bool fatalBankSeen, bool ownsFatal)
{
    if (!(mcgStatus & McgStatusMcip)) return McAction::Halt;
    if (!(mcgStatus & McgStatusRipv)) return McAction::Halt;
    if (fatalBankSeen && ownsFatal) return McAction::Halt;
    return McAction::Return;
}

// ---------------------------------------------------------------------------
// IST stack canaries
// ---------------------------------------------------------------------------
// The bottom words of every IST stack hold this pattern. They are the first
// bytes an overflow overwrites, and the periodic check reports them.
inline constexpr uint64_t IstCanary = 0x4b434154534b5453ull;  // "STKSTACK"
inline constexpr uint32_t IstCanaryWords = 8;

inline void IstCanaryWrite(uint64_t* bottom)
{
    for (uint32_t i = 0; i < IstCanaryWords; ++i) bottom[i] = IstCanary ^ i;
}

inline bool IstCanaryIntact(const volatile uint64_t* bottom)
{
    for (uint32_t i = 0; i < IstCanaryWords; ++i)
        if (bottom[i] != (IstCanary ^ i)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Fatal-path flush
// ---------------------------------------------------------------------------
// A detected fatal condition first asks lastlog for a record and waits until a
// record holding its own report is on disk, then panics (which halts every
// CPU, after which nothing reaches the disk on the RTX). `persisted` is the
// serial-tail position the newest durable record was cut at (~0: none yet),
// `target` the tail position just after the report. A write already in flight
// when the report was printed was cut earlier and does not count. The wait is
// bounded so a dead store path still ends in the panic.
inline constexpr uint64_t FlushWaitNs = 3000ull * 1000000ull;
inline constexpr bool FlushDone(uint64_t persisted, uint64_t target)
{
    return persisted != ~uint64_t(0) && persisted >= target;
}

} // namespace brook::faultguard
