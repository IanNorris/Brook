#pragma once

#include <Uefi.h>
#include <stdint.h>

namespace brook::bootloader {

enum class BootCredentialKind { Passphrase, RecoveryKey };
enum class BootCredentialStatus { Ready, Cancelled, Unavailable, InvalidCharacter, TooLong };

struct BootCredential {
    BootCredential() = default;
    BootCredential(const BootCredential&) = delete;
    BootCredential& operator=(const BootCredential&) = delete;
    ~BootCredential();
    void Clear();
    BootCredentialKind kind = BootCredentialKind::Passphrase;
    uint8_t bytes[256]{};
    UINTN length = 0;
};

// A single, no-echo attempt, with a two-minute total timeout. On any failure
// or cancellation no credential bytes remain in out.
BootCredentialStatus ReadBootCredential(EFI_SYSTEM_TABLE* system, BootCredential& out);
void BootVolumeMessage(EFI_SYSTEM_TABLE* system, const char16_t* text);

} // namespace brook::bootloader
