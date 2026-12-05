#pragma once

#include <Uefi.h>
#include <stdint.h>

namespace brook::bootloader {

// On success the caller owns both verified EFI page buffers.
bool LoadGenericSignedBoot(EFI_HANDLE image, EFI_BOOT_SERVICES* services, bool requestRecovery,
                           uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd,
                           UINTN& initrdSize, bool& recovery);

} // namespace brook::bootloader
