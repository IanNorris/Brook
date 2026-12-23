// The check of a saved interrupt frame before IRETQ (iret_frame.h): nothing a
// program can load may halt a CPU, and every damaged kernel frame must.
#include "iret_frame.h"
#include "ia32_tls.h"
#include <cstdio>
#include <initializer_list>

using namespace brook;

static int g_failures;
#define CHECK(condition) \
    do { if (!(condition)) { std::printf("FAIL %d: %s\n", __LINE__, #condition); ++g_failures; } } while (0)

namespace {
constexpr unsigned Slots = 16;
constexpr uint64_t UserText = 0x401000, UserStack = 0x7fffff000000, KernelText = 0xffffffff80100000,
                   KernelStack = 0xffffc00001a4d000, FirstNonCanonical = uint64_t{1} << 47,
                   LastNonCanonical = 0xffff7fffffffffff, Flags = 0x202;

struct Table {
    GdtEntry entries[Slots]{};
    Table()
    {
        entries[GDT_KERNEL_CODE >> 3] = GdtSegment(0, 0xffff, 0x9a, 0x20);
        entries[GDT_KERNEL_DATA >> 3] = GdtSegment(0, 0xffff, 0x92, 0x00);
        entries[GDT_USER_DATA >> 3] = GdtUserDataSegment;
        entries[GDT_USER_CODE >> 3] = GdtUser64Segment;
#ifdef BROOK_IA32_ENTRY
        entries[BROOK_SEL_USER32_CODE >> 3] = GdtUser32Segment;
#endif
    }
    IretFrameAction Check(const IretFrame& frame) const { return IretFrameCheck(frame, entries, sizeof(entries)); }
};

constexpr IretFrame User() { return {UserText, GDT_USER_CODE, Flags, UserStack, GDT_USER_DATA}; }
constexpr IretFrame Kernel() { return {KernelText, GDT_KERNEL_CODE, Flags, KernelStack, GDT_KERNEL_DATA}; }

void WhatAProgramCanLoad()
{
    const Table table;
    CHECK(table.Check(User()) == IretFrameAction::Resume);
    for (uint64_t rsp : {uint64_t{0}, FirstNonCanonical, uint64_t{0xdeadbeefdeadbeef}, LastNonCanonical, KernelStack,
                         ~uint64_t{0}}) {
        auto frame = User();
        frame.rsp = rsp;
        CHECK(table.Check(frame) == IretFrameAction::Resume);
    }
    for (uint64_t rflags : {uint64_t{0}, ~uint64_t{0}}) {
        auto frame = User();
        frame.rflags = rflags;
        CHECK(table.Check(frame) == IretFrameAction::Resume);
    }
    // A jump to a kernel address completes; the fetch faults in ring 3 later.
    auto frame = User();
    frame.rip = KernelText;
    CHECK(table.Check(frame) == IretFrameAction::Resume);
#ifdef BROOK_IA32_ENTRY
    frame = User();
    frame.cs = BROOK_SEL_USER32_CODE;
    CHECK(table.Check(frame) == IretFrameAction::Resume);
    Table own;
    for (uint32_t contents : {0u, 1u}) { // ordinary and expand-down
        const Ia32UserDesc segment{Ia32TlsFirst, 0, 0xfffff, Ia32Tls32Bit | (contents << 1) | Ia32TlsPageLimit};
        CHECK(Ia32TlsEncode(segment, own.entries[Ia32TlsFirst]));
        frame = User();
        frame.ss = Ia32TlsFirst * 8 + 3;
        CHECK(own.Check(frame) == IretFrameAction::Resume);
        frame.cs = BROOK_SEL_USER32_CODE;
        CHECK(own.Check(frame) == IretFrameAction::Resume);
    }
#endif
}

// A program cannot produce these, but IRETQ would fault on them in the kernel.
void WhatIretqRefuses()
{
    Table table;
    const auto ends = [&](IretFrame frame) { return table.Check(frame) == IretFrameAction::EndProgram; };
    for (uint64_t rip : {FirstNonCanonical, LastNonCanonical}) {
        auto frame = User();
        frame.rip = rip;
        CHECK(ends(frame));
    }
    constexpr uint64_t Ring3 = 3, LocalTable = 4;
    for (uint64_t selector : {Ring3, uint64_t{GDT_KERNEL_DATA} | Ring3, uint64_t{GDT_TSS} | Ring3, uint64_t{Slots * 8} | Ring3,
                              uint64_t{0xfff8} | Ring3, uint64_t{GDT_USER_DATA} | LocalTable}) {
        auto frame = User();
        frame.ss = selector;
        CHECK(ends(frame));
        frame = User();
        frame.cs = selector;
        CHECK(ends(frame));
    }
    auto frame = User();
    frame.ss = GDT_USER_CODE;
    CHECK(ends(frame));
    frame = User();
    frame.cs = GDT_USER_DATA;
    CHECK(ends(frame));
    for (uint64_t ss : {uint64_t{0}, uint64_t{GDT_USER_DATA} & ~Ring3, uint64_t{GDT_KERNEL_DATA}}) {
        frame = User();
        frame.ss = ss;
        CHECK(ends(frame));
    }
    table.entries[GDT_USER_DATA >> 3].access &= static_cast<uint8_t>(~0x80); // not present
    CHECK(ends(User()));
    table.entries[GDT_USER_DATA >> 3].access = 0xf1; // present, read-only
    CHECK(ends(User()));
}

void KernelFramesStayStrict()
{
    Table table;
    const auto halts = [&](IretFrame frame) { return table.Check(frame) == IretFrameAction::Halt; };
    CHECK(table.Check(Kernel()) == IretFrameAction::Resume);
    auto frame = Kernel();
    frame.ss = 0; // interrupt on an IST stack
    CHECK(table.Check(frame) == IretFrameAction::Resume);
    for (uint64_t bad : {FirstNonCanonical, LastNonCanonical}) {
        frame = Kernel();
        frame.rip = bad;
        CHECK(halts(frame));
        frame = Kernel();
        frame.rsp = bad;
        CHECK(halts(frame));
    }
    for (uint64_t cs : {uint64_t{0}, uint64_t{GDT_KERNEL_DATA}, uint64_t{GDT_USER_CODE} & ~uint64_t{3},
                        uint64_t{GDT_KERNEL_CODE} | 1, uint64_t{GDT_KERNEL_CODE} | 2}) {
        frame = Kernel();
        frame.cs = cs;
        CHECK(halts(frame));
    }
    for (uint64_t ss : {uint64_t{GDT_USER_DATA}, uint64_t{GDT_KERNEL_CODE}, uint64_t{3}, uint64_t{Ia32TlsFirst * 8 + 3}}) {
        frame = Kernel();
        frame.ss = ss;
        CHECK(halts(frame));
    }
    // A damaged table is the kernel's problem whoever was interrupted.
    table.entries[GDT_KERNEL_DATA >> 3].access = 0xf2;
    CHECK(halts(Kernel()));
    CHECK(halts(User()));
}
} // namespace

int main()
{
    WhatAProgramCanLoad();
    WhatIretqRefuses();
    KernelFramesStayStrict();
    std::printf("test_iret_frame: %s\n", g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
