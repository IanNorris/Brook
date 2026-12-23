#pragma once
// What to do with a saved interrupt frame before IRETQ loads it.
//
// A program chooses much of its own frame, so nothing it can load may stop a
// CPU. Intel SDM volume 2A (IRET, 64-bit mode exceptions) and AMD APM volume 3
// (IRET) agree on what faults when returning to ring 3: a code or stack segment
// that is not a usable ring 3 segment, and a RIP that is not canonical. RSP is
// loaded without a check; a bad one faults in the program at its next use.
// The kernel's own frames have fixed values, so any other value is corruption.
#include <stdint.h>
#include "gdt.h"

namespace brook {

struct IretFrame {
    uint64_t rip, cs, rflags, rsp, ss;
};

enum class IretFrameAction {
    Resume,
    EndProgram, // IRETQ would fault inside the kernel, but only this program is affected
    Halt,       // kernel state is corrupt
};

constexpr bool IretAddressCanonical(uint64_t address)
{
    const uint64_t top = address >> 47;
    return top == 0 || top == 0x1ffff;
}

// The access byte of the descriptor IRETQ would load, or 0 if there is none.
// IRETQ uses only the low 16 bits of the saved selector.
constexpr uint8_t IretDescriptorAccess(const GdtEntry* table, uint64_t tableBytes, uint64_t selector)
{
    constexpr uint64_t LocalTable = 4; // Brook has no local descriptor table
    const uint64_t offset = selector & 0xfff8;
    if ((selector & LocalTable) || !offset || offset + sizeof(GdtEntry) > tableBytes) return 0;
    return table[offset / sizeof(GdtEntry)].access;
}

constexpr bool IretUserCodeAccess(uint8_t access)
{
    return (access & 0xfc) == 0xf8; // present, ring 3, non-conforming code
}

constexpr bool IretUserStackAccess(uint8_t access)
{
    return (access & 0xfa) == 0xf2; // present, ring 3, writable data
}

constexpr IretFrameAction IretFrameCheck(const IretFrame& frame, const GdtEntry* table, uint64_t tableBytes)
{
    // Not under a program's control in any frame.
    const uint8_t kernelData = IretDescriptorAccess(table, tableBytes, GDT_KERNEL_DATA);
    if (kernelData != 0x92 && kernelData != 0x93) return IretFrameAction::Halt;

    constexpr uint64_t RingMask = 3;
    if ((frame.cs & RingMask) == RingMask) {
        const bool loadable = IretUserCodeAccess(IretDescriptorAccess(table, tableBytes, frame.cs)) &&
                              (frame.ss & RingMask) == RingMask &&
                              IretUserStackAccess(IretDescriptorAccess(table, tableBytes, frame.ss)) &&
                              IretAddressCanonical(frame.rip);
        return loadable ? IretFrameAction::Resume : IretFrameAction::EndProgram;
    }

    // Entering ring 0 from ring 3 sets SS to null, so a nested frame may hold 0.
    const bool intact = frame.cs == GDT_KERNEL_CODE && (frame.ss == GDT_KERNEL_DATA || frame.ss == 0) &&
                        IretAddressCanonical(frame.rip) && IretAddressCanonical(frame.rsp);
    return intact ? IretFrameAction::Resume : IretFrameAction::Halt;
}

} // namespace brook
