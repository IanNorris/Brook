#pragma once

#include <Uefi.h>
#include "boot_protocol/boot_protocol.h"
#include "update/boot_encryption_authority.h"

namespace brook::bootloader {

// Call only after the normal RTX selection path has checked both on-disk bytes
// against the digests it returns in the BootStick.
boot_encryption::Authorization ReadRtxEncryptionAuthorization(
    EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const BootStick& selected,
    const BootCatalogHandoff& catalog);

} // namespace brook::bootloader
