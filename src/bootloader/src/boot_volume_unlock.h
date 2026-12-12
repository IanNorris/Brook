#pragma once

#include "boot_encryption.h"
#include "../../kernel/src/tpm2/tpm2_brkvol.h"

namespace brook::bootloader {

struct BootEncryptedVolumeIdentity {
    uint8_t diskGuid[16]{}, dataGuid[16]{}, uuid[16]{};
    uint32_t partition = 0;
    uint64_t first = 0, sectors = 0;
};

enum class BootVolumeStatus {
    Unqualified, AlreadyAttempted, MeasurementFailed, Cancelled, CredentialFailed,
    MediumChanged, ResealFailed, CapFailed, Ready
};

struct BootVolumeAttempt {
    BootVolumeStatus status;
    bool humanAuthenticated = false;
    bool enrolled = false;
    tpm2::ResealStep reseal = tpm2::ResealStep::NoLocalSlot;
    const char16_t* reason = nullptr;   // operator text (CRLF) when status != Ready
};

// Internal EFI result. Only the negotiated handoff producer may copy the
// key out, and only once the authenticated volume and cap are confirmed.
class BootUnlockedVolume {
public:
    BootUnlockedVolume() = default;
    BootUnlockedVolume(const BootUnlockedVolume&) = delete;
    BootUnlockedVolume& operator=(const BootUnlockedVolume&) = delete;
    ~BootUnlockedVolume();

    const uint8_t* Key() const { return ready ? vmk : nullptr; }
    const BootEncryptedVolumeIdentity& Identity() const { return identity; }
    void Clear();

private:
    uint8_t vmk[32]{};
    BootEncryptedVolumeIdentity identity{};
    bool attempted = false, ready = false;

    friend BootVolumeAttempt UnlockRtxBootVolume(EFI_HANDLE, EFI_SYSTEM_TABLE*,
        const boot_encryption::Authorization&, BootUnlockedVolume&);
};

BootVolumeAttempt UnlockRtxBootVolume(EFI_HANDLE image, EFI_SYSTEM_TABLE* system,
    const boot_encryption::Authorization& authority, BootUnlockedVolume& output);

// The caller supplies an owned, aligned, full page and advertises it only
// after final memory-map qualification.
bool WriteBootVolumeKeyRecord(uint8_t* page, const BootUnlockedVolume& volume);

} // namespace brook::bootloader
