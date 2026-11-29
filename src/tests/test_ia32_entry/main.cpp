#include "../../kernel/src/gdt.h"
#include "../../kernel/src/ia32_tls.h"
#include "../../kernel/src/signal_return.h"
#include <cstdio>

static_assert(sizeof(GdtEntry) == 8);
static_assert(sizeof(TssDescriptor) == 16);
static_assert(GDT_KERNEL_CODE == 0x08 && GDT_KERNEL_DATA == 0x10);
static_assert((GdtUser64Segment.access & 0xf8) == 0xf8);
static_assert((GdtUser64Segment.granularity & 0xf0) == 0x20);
static_assert((GdtUserDataSegment.access & 0xf8) == 0xf0);
static_assert(GDT_TSS + (GDT_MAX_CPUS - 1) * sizeof(TssDescriptor) < 4096);

#ifdef BROOK_IA32_ENTRY
static_assert(BROOK_SEL_USER32_CODE == 0x23);
static_assert(GDT_USER_DATA == 0x2b && GDT_USER_CODE == 0x33 && GDT_TSS == 0x38);
static_assert(GDT_STAR_USER == 0x20);
static_assert(GdtIsCompatCode(0x23) && !GdtIsCompatCode(0x33));
static_assert(GdtUser32Segment.access == 0xfb && GdtUserDataSegment.access == 0xf3);
static_assert(GdtUser32Segment.granularity == 0xcf && GdtUserDataSegment.granularity == 0xcf);
static_assert(GdtUser32Segment.limitLow == 0xffff && GdtUserDataSegment.limitLow == 0xffff);
#else
static_assert(GDT_USER_DATA == 0x23 && GDT_USER_CODE == 0x2b && GDT_TSS == 0x30);
static_assert(GDT_STAR_USER == 0x18 && !GdtIsCompatCode(0x23));
#endif

using namespace brook;
static_assert(Ia32TlsSlot(0x63) == 0 && Ia32TlsSlot(0x6b) == 1 && Ia32TlsSlot(0x73) == 2);
static_assert(Ia32TlsSlot(0x67) < 0 && Ia32TlsSlot(0xfffb) < 0);

constexpr bool TlsDescriptors()
{
    Ia32TlsState tls{};
    if (tls.FirstFreeIndex() != 12) return false;

    auto& entry = tls.entries[0];
    if (!Ia32TlsEncode({12, 0xfedcba98, 0x123abcde,
                        Ia32Tls32Bit | Ia32TlsPageLimit | Ia32TlsUsable | 0xffffff80u}, entry))
        return false;
    if (entry.access != 0xf3 || entry.granularity != 0xda || tls.FirstFreeIndex() != 13)
        return false;
    const auto user = Ia32TlsDecode(12, entry);
    if (user.entry != 12 || user.base != 0xfedcba98 || user.limit != 0xabcde ||
        user.flags != (Ia32Tls32Bit | Ia32TlsPageLimit | Ia32TlsUsable))
        return false;

    if (!Ia32TlsEncode({13, 0x12345000, 0xfff, Ia32Tls32Bit | 2 | Ia32TlsReadOnly},
                       tls.entries[1]) || tls.entries[1].access != 0xf5)
        return false;
    if (Ia32TlsEncode({14, 1, 100, 0}, tls.entries[2]) ||
        Ia32TlsEncode({14, 1, 100, Ia32Tls32Bit | 4}, tls.entries[2]) ||
        Ia32TlsEncode({14, 1, 100, Ia32Tls32Bit | Ia32TlsNotPresent}, tls.entries[2]))
        return false;
    if (!Ia32TlsEncode({14, 0, 0, Ia32Tls32Bit}, tls.entries[2]) ||
        tls.FirstFreeIndex() != -1)
        return false;
    if (!Ia32TlsEncode({13, 0, 0, Ia32TlsReadOnly | Ia32TlsNotPresent}, tls.entries[1]) ||
        tls.FirstFreeIndex() != 13 ||
        Ia32TlsDecode(13, tls.entries[1]).flags != (Ia32TlsReadOnly | Ia32TlsNotPresent))
        return false;
    return Ia32TlsEncode({12, 0, 0, 0}, entry) && tls.FirstFreeIndex() == 12;
}
static_assert(TlsDescriptors());

#ifdef BROOK_IA32_ENTRY
constexpr bool Ia32SignalReturn()
{
    constexpr uint64_t excludedFlags = 0x1a7000;
    SyscallReturnState state{};
    if (!PrepareIa32SignalReturn(state, 0x10000, UINT32_MAX, UINT64_MAX, 42,
                                 BROOK_SEL_USER32_CODE, GDT_USER_DATA))
        return false;
    if (state.mode != 1 || state.cs != BROOK_SEL_USER32_CODE || state.ss != GDT_USER_DATA ||
        state.rip != 0x10000 || state.rsp != UINT32_MAX || state.rcx != 42 ||
        (state.flags & excludedFlags) || (state.flags & 0x202) != 0x202)
        return false;
    return !PrepareIa32SignalReturn(state, 0x10000, 0x10000, 0, 0,
                                    GDT_KERNEL_CODE, GDT_USER_DATA) &&
           !PrepareIa32SignalReturn(state, 0x10000, 0x10000, 0, 0,
                                    GDT_USER_CODE, GDT_USER_DATA) &&
           !PrepareIa32SignalReturn(state, 0x10000, 0x10000, 0, 0,
                                    BROOK_SEL_USER32_CODE, GDT_KERNEL_DATA) &&
           !PrepareIa32SignalReturn(state, 1ULL << 32, 0x10000, 0, 0,
                                    BROOK_SEL_USER32_CODE, GDT_USER_DATA) &&
           !PrepareIa32SignalReturn(state, 0x10000, 1ULL << 32, 0, 0,
                                    BROOK_SEL_USER32_CODE, GDT_USER_DATA) &&
           !PrepareIa32SignalReturn(state, 0xffff, 0x10000, 0, 0,
                                    BROOK_SEL_USER32_CODE, GDT_USER_DATA);
}
static_assert(Ia32SignalReturn());

constexpr bool Ia32NativeDispatch()
{
    constexpr uint64_t high = 0x120000000ULL;
    constexpr uint64_t limit = 0x0000800000000000ULL;
    SyscallReturnState state{};
    if (!PrepareIa32NativeDispatch(state, high, high + 4096, 0, 42, GDT_USER_CODE, GDT_USER_DATA) ||
        state.mode != 1 || state.rip != high || state.rsp != high + 4096 ||
        state.cs != GDT_USER_CODE || state.ss != GDT_USER_DATA)
        return false;
    return !PrepareIa32NativeDispatch(state, limit, high, 0, 0, GDT_USER_CODE, GDT_USER_DATA) &&
           !PrepareIa32NativeDispatch(state, high, limit, 0, 0, GDT_USER_CODE, GDT_USER_DATA) &&
           !PrepareIa32NativeDispatch(state, high, high, 0, 0, GDT_USER_DATA, GDT_USER_DATA) &&
           !PrepareIa32NativeDispatch(state, high, high, 0, 0, GDT_USER_CODE, GDT_KERNEL_DATA);
}
static_assert(Ia32NativeDispatch());
#endif

int main()
{
    puts("GDT map, STAR selector arithmetic and i386 TLS descriptor validation verified");
}
