#pragma once

#include <Uefi.h>
#include "update/boot_encryption_authority.h"

struct tdEFI_TCG2_PROTOCOL;

namespace brook::bootloader {

// One non-copyable attempt per boot. The caller keeps keys private and may
// write the handoff only after a confirmed cap. PCR values for the seal policy
// are obtained by the caller after Measure and before CapAfterUnlock.
class BootEncryptionMeasurement {
public:
    BootEncryptionMeasurement() = default;
    BootEncryptionMeasurement(const BootEncryptionMeasurement&) = delete;
    BootEncryptionMeasurement& operator=(const BootEncryptionMeasurement&) = delete;

    bool Measure(EFI_BOOT_SERVICES* bs, const boot_encryption::Authorization& authority);
    bool CanUnlock() const { return state == State::Measured; }
    tdEFI_TCG2_PROTOCOL* UnlockProtocol() const { return CanUnlock() ? tpm : nullptr; }

    // Call only after successful unlock and any required reseal.
    bool CapAfterUnlock();
    bool CanHandoff() const { return state == State::Capped; }
    // Why Measure failed (13 Dec diagnostics): 1 unauthorized/reused, 2 no
    // usable TCG2 protocol, 3 HashLogExtendEvent (status in FailStatus).
    uint8_t FailStep() const { return failStep; }
    uint64_t FailStatus() const { return failStatus; }

private:
    enum class State { New, Measured, Capped, Failed };
    State state = State::New;
    tdEFI_TCG2_PROTOCOL* tpm = nullptr;
    uint8_t failStep = 0;
    uint64_t failStatus = 0;
};

} // namespace brook::bootloader
