#pragma once
#include <stdint.h>
#include "gdt.h"

namespace brook {
constexpr bool UserReturnAddress(uint64_t address) {
    return address>=0x10000 && address<0x0000800000000000ULL;
}
// Appended above the original 128-byte syscall frame. Stack-local on every
// entry, never inherited or shared through a process/per-CPU return-mode flag.
struct SyscallReturnState {
    uint64_t mode,rcx,rip,cs,flags,rsp,ss,padding;
};
static_assert(sizeof(SyscallReturnState)==64);
static_assert(__builtin_offsetof(SyscallReturnState,rcx)==8);
static_assert(__builtin_offsetof(SyscallReturnState,rip)==16);
constexpr uint64_t UserReturnFlags(uint64_t flags) {
    // Retain user condition/debug/direction/alignment flags only. Force
    // IF/bit1 and clear IOPL, NT, VM, VIF, VIP and reserved bits before IRET.
    return (flags&0x250dd5ULL)|0x202ULL;
}
constexpr bool PrepareSignalReturn(SyscallReturnState& state,uint64_t rip,uint64_t rsp,
                                uint64_t flags,uint64_t rcx) {
    if(!UserReturnAddress(rip) || !UserReturnAddress(rsp))return false;
    state={1,rcx,rip,GDT_USER_CODE,UserReturnFlags(flags),rsp,GDT_USER_DATA,0};
    return true;
}
#ifdef BROOK_IA32_ENTRY
constexpr bool UserCompatReturnAddress(uint64_t address) {
    return address >= 0x10000 && address < (1ULL << 32);
}

constexpr bool PrepareIa32SignalReturn(SyscallReturnState& state, uint64_t rip, uint64_t rsp,
                                      uint64_t flags, uint64_t rcx, uint16_t cs, uint16_t ss) {
    if (!GdtIsCompatCode(cs) || ss != GDT_USER_DATA ||
        !UserCompatReturnAddress(rip) || !UserCompatReturnAddress(rsp))
        return false;
    state = {1,rcx,rip,cs,UserReturnFlags(flags),rsp,ss,0};
    return true;
}

constexpr bool PrepareIa32NativeDispatch(SyscallReturnState& state, uint64_t rip, uint64_t rsp,
                                         uint64_t flags, uint64_t rcx, uint16_t cs, uint16_t ss) {
    return cs == GDT_USER_CODE && ss == GDT_USER_DATA &&
           PrepareSignalReturn(state,rip,rsp,flags,rcx);
}
#endif

}
