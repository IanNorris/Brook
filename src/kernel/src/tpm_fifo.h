#pragma once
#include "tpm_wire.h"

namespace brook::tpm::fifo {

constexpr uint32_t Access = 0, Status = 0x18;
constexpr uint8_t AccessValid = 0x80, Active = 0x20, Seized = 0x10, Pending = 4, Use = 2;
constexpr uint8_t Ready = 0x40, Available = 0x10, Expect = 8;
constexpr uint32_t Tpm20StatusFamily = 1u << 26, StatusFamilyMask = 3u << 26;

inline bool LocalityZeroOwned(uint8_t access) {
    return access != 0xff &&
           (access & (AccessValid | Active | Seized | Use)) == (AccessValid | Active);
}

template<class Read8, class Read32, class Write8, class Before, class Wait>
TpmResult ClaimLocalityZero(Read8 read8, Read32 read32, Write8 write8,
                            Before before, Wait wait, bool& requested) {
    requested = false;
    uint8_t access = read8(Access);
    if (access == 0xff) return TpmResult::InterfaceError;
    if (!(access & AccessValid)) {
        // tpmRegValidSts can be clear while the previous relinquish completes.
        if (!wait([&] {
                const uint8_t current = read8(Access);
                return current != 0xff && (current & AccessValid);
            })) return TpmResult::Timeout;
        access = read8(Access);
        if (access == 0xff || !(access & AccessValid)) return TpmResult::InterfaceError;
    }
    if (access & (Seized | Pending | Use)) return TpmResult::Busy;
    if (access & Active) {
        // EFI's last command must have drained the response and left an
        // empty FIFO in its Ready state before its existing grant is renewed.
        const uint32_t status = read32(Status);
        if (status == ~uint32_t{0} ||
            (status & (StatusFamilyMask | Ready | Available | Expect)) != (Tpm20StatusFamily | Ready))
            return TpmResult::Busy;
    }
    if (!before()) return TpmResult::Timeout;
    write8(Access, Use);
    requested = true;
    return wait([&] {
        const uint8_t current = read8(Access);
        return LocalityZeroOwned(current) && !(current & Pending);
    }) ?
        TpmResult::Success : TpmResult::Timeout;
}

} // namespace brook::tpm::fifo
