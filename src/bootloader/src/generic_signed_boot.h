#pragma once

#include <Uefi.h>
#include <stdint.h>
#include "boot_protocol/boot_install_access.h"
#include "boot_protocol/boot_install_policy.h"
#include "boot_protocol/boot_install_storage.h"

namespace brook { struct BootVerifiedKernel; }
namespace brook::bootloader {

// On success the caller owns both verified EFI page buffers.
bool LoadGenericSignedBoot(EFI_HANDLE image, EFI_BOOT_SERVICES* services, bool requestRecovery,
                           uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd,
                           UINTN& initrdSize, bool& recovery, BootInstallVolumes& volumes,
                           BootInstallPolicy& policy, BootInstallAccess& access,
                           BootInstallStorage& storage, BootInstallRecoveryLog& recoveryLog,
                           BootVerifiedKernel& verifiedKernel);

} // namespace brook::bootloader
