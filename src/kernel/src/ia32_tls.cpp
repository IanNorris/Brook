#ifdef BROOK_IA32_ENTRY

#include "ia32_tls.h"
#include "ia32_signal.h"
#include "cpu.h"
#include "process.h"
#include "scheduler.h"
#include "syscall_internal.h"
#include "user_copy.h"

namespace brook {

Ia32Selectors Ia32ReadSelectors()
{
    Ia32Selectors selectors;
    __asm__ volatile("mov %%ds, %0; mov %%es, %1; mov %%fs, %2; mov %%gs, %3"
                     : "=r"(selectors.ds), "=r"(selectors.es),
                       "=r"(selectors.fs), "=r"(selectors.gs));
    return selectors;
}

static void LoadGs(uint16_t selector)
{
    // SWAPGS changes the base, not the visible selector. Load the selector
    // with the user base active so the per-CPU kernel base stays intact.
    // Paranoid interrupt entry handles the transient user base if an NMI lands.
    __asm__ volatile("swapgs; mov %0, %%gs; swapgs" :: "r"(selector) : "memory");
}

void Ia32ClearGs()
{
    LoadGs(0);
}

static void LoadFs(uint16_t selector)
{
    __asm__ volatile("mov %0, %%fs" :: "r"(selector) : "memory");
}

void Ia32ClearFs()
{
    LoadFs(0);
}

static void LoadDs(uint16_t selector)
{
    __asm__ volatile("mov %0, %%ds" :: "r"(selector) : "memory");
}

static void LoadEs(uint16_t selector)
{
    __asm__ volatile("mov %0, %%es" :: "r"(selector) : "memory");
}

static uint16_t RestorableSelector(uint16_t selector, const Ia32TlsState& state)
{
    const int32_t slot = Ia32TlsSlot(selector);
    if (slot >= 0) return state.entries[slot].access ? selector : 0;
    const uint16_t entry = selector & ~3u;
    if (!entry || entry == (GDT_USER_DATA & ~3u) ||
        entry == (GDT_USER_CODE & ~3u) || entry == (BROOK_SEL_USER32_CODE & ~3u))
        return selector;
    return 0;
}

extern "C" void Ia32SwitchTls(SavedContext* oldCtx, const SavedContext* newCtx)
{
    // context_switch has saved the outgoing bases and disabled IRQs. Replace
    // the GDT entries before reloading selectors, then let assembly restore
    // the incoming MSR bases (which may differ from the descriptor bases).
    oldCtx->ia32Tls.selectors = Ia32ReadSelectors();
    const auto& tls = newCtx->ia32Tls;
    GdtInstallTls(tls);
    LoadDs(RestorableSelector(tls.selectors.ds, tls));
    LoadEs(RestorableSelector(tls.selectors.es, tls));
    LoadFs(RestorableSelector(tls.selectors.fs, tls));
    LoadGs(RestorableSelector(tls.selectors.gs, tls));
}

void Ia32ResetTls(Ia32TlsState& state)
{
    state = {};
    GdtInstallTls(state);
    LoadDs(0);
    LoadEs(0);
    Ia32ClearFs();
    Ia32ClearGs();
}

static bool Ia32SignalDescriptor(const Ia32TlsState& tls, uint16_t selector, GdtEntry& entry)
{
    if (!selector || selector == GDT_USER_DATA) {
        entry = {};
        return true;
    }
    const int32_t slot = Ia32TlsSlot(selector);
    if (slot < 0 || (selector & 3) != 3 || !tls.entries[slot].access)
        return false;
    entry = tls.entries[slot];
    return true;
}

bool Ia32CaptureFaultSignal(const Process& proc, Ia32FaultSignal& signal)
{
    // The native bases are the values established by the loader or arch_prctl.
    // The checkpoint does not model user WRFSBASE/WRGSBASE writes.
    uint64_t cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (cr4 & (1ULL << 16)) return false;

    signal.selectors = Ia32ReadSelectors();
    signal.interruptedBases = {ReadMsr(0xC0000100U), ReadMsr(MSR_KERNEL_GS_BASE)};
    const auto& [ds, es, fs, gs] = signal.selectors;
    const auto& tls = proc.savedCtx.ia32Tls;
    return (!ds || ds == GDT_USER_DATA) && (!es || es == GDT_USER_DATA) &&
           UserSegmentBaseValid(proc.ia32NativeBases.fs) &&
           UserSegmentBaseValid(proc.ia32NativeBases.gs) &&
           UserSegmentBaseValid(signal.interruptedBases.fs) &&
           UserSegmentBaseValid(signal.interruptedBases.gs) &&
           Ia32SignalDescriptor(tls, fs, signal.fsDescriptor) &&
           Ia32SignalDescriptor(tls, gs, signal.gsDescriptor);
}

void Ia32EnterFaultHandler(Process& proc, const Ia32FaultSignal& signal)
{
    proc.ia32FaultSignal = signal;
    Ia32ClearFs();
    Ia32ClearGs();
    WriteMsr(0xC0000100U, proc.ia32NativeBases.fs);
    WriteMsr(MSR_KERNEL_GS_BASE, proc.ia32NativeBases.gs);
}

static bool SameDescriptor(const GdtEntry& a, const GdtEntry& b)
{
    return a.limitLow == b.limitLow && a.baseLow == b.baseLow &&
           a.baseMiddle == b.baseMiddle && a.access == b.access &&
           a.granularity == b.granularity && a.baseHigh == b.baseHigh;
}

bool Ia32FaultSignalTlsValid(const Process& proc)
{
    const auto& signal = proc.ia32FaultSignal;
    const auto& tls = proc.savedCtx.ia32Tls;
    GdtEntry fs{}, gs{};
    return Ia32SignalDescriptor(tls, signal.selectors.fs, fs) &&
           Ia32SignalDescriptor(tls, signal.selectors.gs, gs) &&
           SameDescriptor(fs, signal.fsDescriptor) &&
           SameDescriptor(gs, signal.gsDescriptor);
}

void Ia32RestoreFaultSignal(Process& proc)
{
    const auto signal = proc.ia32FaultSignal;
    proc.ia32FaultSignal = {};
    LoadDs(signal.selectors.ds);
    LoadEs(signal.selectors.es);
    LoadFs(signal.selectors.fs);
    LoadGs(signal.selectors.gs);
    WriteMsr(0xC0000100U, signal.interruptedBases.fs);
    WriteMsr(MSR_KERNEL_GS_BASE, signal.interruptedBases.gs);
}

static void RefreshSlot(int32_t slot, const GdtEntry& entry)
{
    const auto selectors = Ia32ReadSelectors();
    if (Ia32TlsSlot(selectors.ds) == slot) LoadDs(entry.access ? selectors.ds : 0);
    if (Ia32TlsSlot(selectors.es) == slot) LoadEs(entry.access ? selectors.es : 0);
    const uint64_t base = Ia32TlsDecode(0, entry).base;
    if (Ia32TlsSlot(selectors.fs) == slot) {
        LoadFs(entry.access ? selectors.fs : 0);
        WriteMsr(0xC0000100U, base);
    }
    if (Ia32TlsSlot(selectors.gs) == slot) {
        LoadGs(entry.access ? selectors.gs : 0);
        WriteMsr(MSR_KERNEL_GS_BASE, base);
    }
}

int64_t Ia32ThreadArea(Process* proc, bool set, uint32_t address, uint16_t userSs)
{
    auto& tls = proc->savedCtx.ia32Tls;
    Ia32UserDesc user{};
    if (!set) {
        if (!CopyFromUser(&user.entry, address, sizeof(user.entry))) return -EFAULT;
        if (!Ia32TlsIndex(user.entry)) return -EINVAL;
        user = Ia32TlsDecode(user.entry, tls.entries[user.entry - Ia32TlsFirst]);
        return CopyToUser(address, &user, sizeof(user)) ? 0 : -EFAULT;
    }

    if (!CopyFromUser(&user, address, sizeof(user))) return -EFAULT;
    GdtEntry entry{};
    if (!Ia32TlsEncode(user, entry)) return -EINVAL;
    if (user.entry == -1) {
        user.entry = tls.FirstFreeIndex();
        if (user.entry < 0) return -ESRCH;
        if (!CopyToUser(address, &user.entry, sizeof(user.entry))) return -EFAULT;
    }
    if (!Ia32TlsIndex(user.entry)) return -EINVAL;
    const int32_t slot = user.entry - Ia32TlsFirst;
    // IRET reloads SS. Reject changes that would leave it without a
    // present, writable stack segment and fault during the kernel return.
    if (Ia32TlsSlot(userSs) == slot && !(entry.access & 2)) return -EINVAL;

    // User copies may block. Disable IRQs only to update the current CPU's
    // table and hidden selector caches together with the per-task state.
    __asm__ volatile("cli" ::: "memory");
    tls.entries[slot] = entry;
    GdtInstallTls(tls);
    RefreshSlot(slot, entry);
    __asm__ volatile("sti" ::: "memory");
    return 0;
}

}
#endif
