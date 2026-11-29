#pragma once

#include "gdt.h"

namespace brook {

// Linux x86-64's GDT indices and i386 struct user_desc byte layout.
inline constexpr int32_t Ia32TlsFirst = 12;
inline constexpr int32_t Ia32TlsCount = 3;
static_assert(GDT_TSS / sizeof(GdtEntry) + 2 <= Ia32TlsFirst);

struct Ia32UserDesc {
    int32_t entry;
    uint32_t base, limit, flags;
};
static_assert(sizeof(Ia32UserDesc) == 16);

enum Ia32TlsFlag : uint32_t {
    Ia32Tls32Bit = 1u << 0,
    Ia32TlsContents = 3u << 1,
    Ia32TlsReadOnly = 1u << 3,
    Ia32TlsPageLimit = 1u << 4,
    Ia32TlsNotPresent = 1u << 5,
    Ia32TlsUsable = 1u << 6,
};

constexpr bool Ia32TlsIndex(int32_t index)
{
    return index >= Ia32TlsFirst && index < Ia32TlsFirst + Ia32TlsCount;
}

constexpr int32_t Ia32TlsSlot(uint16_t selector)
{
    const int32_t index = selector >> 3;
    return !(selector & 4) && Ia32TlsIndex(index) ? index - Ia32TlsFirst : -1;
}

constexpr bool Ia32TlsEncode(const Ia32UserDesc& user, GdtEntry& entry)
{
    // The i386 bitfield doesn't define LM or its padding. Ignore them.
    const uint32_t flags = user.flags & 0x7f;
    if (!user.base && !user.limit &&
        (!flags || flags == (Ia32TlsReadOnly | Ia32TlsNotPresent))) {
        entry = {};
        return true;
    }
    const uint8_t contents = (flags & Ia32TlsContents) >> 1;
    if (!(flags & Ia32Tls32Bit) || contents > 1 || (flags & Ia32TlsNotPresent))
        return false;

    // Always an accessed, present ring-3 data descriptor with D/B=1.
    const uint8_t access = 0xf1 | (contents << 2) | ((flags & Ia32TlsReadOnly) ? 0 : 2);
    const uint8_t granularity = 0x40 | ((flags & Ia32TlsPageLimit) ? 0x80 : 0) |
                                      ((flags & Ia32TlsUsable) ? 0x10 : 0);
    entry = GdtSegment(user.base, user.limit, access, granularity);
    return true;
}

constexpr Ia32UserDesc Ia32TlsDecode(int32_t index, const GdtEntry& entry)
{
    const uint32_t base = entry.baseLow | (uint32_t{entry.baseMiddle} << 16) |
                                           (uint32_t{entry.baseHigh} << 24);
    const uint32_t limit = entry.limitLow | ((entry.granularity & 0xfu) << 16);
    uint32_t flags = (entry.access & 0xcu) >> 1;
    if (!(entry.access & 2)) flags |= Ia32TlsReadOnly;
    if (!(entry.access & 0x80)) flags |= Ia32TlsNotPresent;
    if (entry.granularity & 0x40) flags |= Ia32Tls32Bit;
    if (entry.granularity & 0x80) flags |= Ia32TlsPageLimit;
    if (entry.granularity & 0x10) flags |= Ia32TlsUsable;
    return {index, base, limit, flags};
}

struct Ia32Selectors {
    uint16_t ds, es, fs, gs;
};

struct Ia32TlsState {
    GdtEntry entries[Ia32TlsCount];
    Ia32Selectors selectors;

    constexpr int32_t FirstFreeIndex() const
    {
        for (int32_t slot = 0; slot < Ia32TlsCount; ++slot)
            if (!entries[slot].access) return Ia32TlsFirst + slot;
        return -1;
    }
};

#ifdef BROOK_IA32_ENTRY
struct Process;
Ia32Selectors Ia32ReadSelectors();
void Ia32ClearFs();
void Ia32ClearGs();
void Ia32ResetTls(Ia32TlsState& state);
int64_t Ia32ThreadArea(Process* proc, bool set, uint32_t address, uint16_t userSs);
#endif

}
