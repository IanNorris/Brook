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

// A single attempt with a ten-minute total timeout. A recovery key echoes in
// groups of four with hyphens added and a [n/56] count; a passphrase echoes
// '*'. On any failure or cancellation no credential bytes remain in out.
BootCredentialStatus ReadBootCredential(EFI_SYSTEM_TABLE* system, BootCredential& out);
void BootVolumeMessage(EFI_SYSTEM_TABLE* system, const char16_t* text);
// Wait for any key, at most `seconds`.
void BootVolumeWaitKey(EFI_SYSTEM_TABLE* system, unsigned seconds);

} // namespace brook::bootloader
